#include "ImGuiManager.h"

#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_vulkan.h>

#include <algorithm>
#include <cstdio>
#include <new>
#include <stdexcept>
#include <vector>

#include "VulkanUtils.h"  // srgbToLinear

// PipelineInfoMain was introduced 2025-09-26 and shipped in Dear ImGui v1.92.4,
// but the backend-owned descriptor pool sizing below also uses
// IMGUI_IMPL_VULKAN_MINIMUM_SAMPLED_IMAGE_POOL_SIZE, which only exists from
// v1.92.8. Require the higher version so both features are available.
static_assert(IMGUI_VERSION_NUM >= 19280,
              "Dear ImGui >= 1.92.8 is required "
              "(IMGUI_IMPL_VULKAN_MINIMUM_SAMPLED_IMAGE_POOL_SIZE)");

namespace {

// Non-throwing VkResult logger for the ImGui Vulkan backend. The backend calls
// it from its internal checks (descriptor-pool/command-buffer creation, etc.),
// so it must not throw; report failures on stderr instead of silently ignoring
// them (which is what the previous nullptr handler did).
void logImGuiVulkanResult(VkResult result) {
  if (result != VK_SUCCESS) {
    std::fprintf(stderr, "ImGui Vulkan backend: VkResult %d\n",
                 static_cast<int>(result));
  }
}

// The main-viewport pipeline description: subpass 0 of `renderPass`, no MSAA.
// Shared by backend init and by the pipeline swap after a surface-format
// change, so the two can't drift apart.
auto mainPipelineInfo(VkRenderPass renderPass)
    -> ImGui_ImplVulkan_PipelineInfo {
  ImGui_ImplVulkan_PipelineInfo pipelineInfo{};
  pipelineInfo.RenderPass = renderPass;
  pipelineInfo.Subpass = 0;
  pipelineInfo.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
  return pipelineInfo;
}

// When viewports are enabled an ImGui window dragged out becomes a real OS
// window. Rounded corners look wrong against a rectangular OS frame, and a
// translucent WindowBg blends with whatever's behind the host window. The
// ImGui docs' recommended adjustment is to square the rounding and force
// full opacity in that mode. A no-op when multi-viewport is off (the default).
void squareWindowsForViewports(ImGuiStyle &style) {
#ifdef IMGUI_HAS_DOCK
  if ((ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_ViewportsEnable) != 0) {
    style.WindowRounding = 0.f;
    style.Colors[ImGuiCol_WindowBg].w = 1.f;
  }
#else
  (void)style;
#endif
}

// The ImGui contexts owned by live managers, oldest first. Only consulted when
// a manager dies while its context is the current one: the current-context
// slot is then handed to the most recently created manager that is still
// alive, instead of being left null for the surviving Application's own code
// to trip over. ImGui (like GLFW) is driven from one thread, so no locking.
auto liveContexts() -> std::vector<ImGuiContext *> & {
  static std::vector<ImGuiContext *> contexts;
  return contexts;
}

}  // namespace

ImGuiManager::ImGuiManager(const ImGuiBackendInfo &backendInfo)
    : info(backendInfo) {
  IMGUI_CHECKVERSION();
  // CreateContext() only makes the new context current when no other context
  // exists. With a second manager alive it would leave *that* one current, and
  // everything below would configure the wrong context — so select ours
  // explicitly, here and at every other entry point (see makeCurrent()).
  context = ImGui::CreateContext();
  // CreateContext() returns null only if its allocation fails. Guard here
  // rather than in the catch below: DestroyContext(nullptr) acts on the
  // *current* context (which may belong to another Application), not on ours.
  if (context == nullptr) {
    throw std::bad_alloc();
  }
  try {
    liveContexts().push_back(context);
  } catch (...) {
    ImGui::DestroyContext(context);
    throw;
  }
  makeCurrent();

  ImGuiIO &io = ImGui::GetIO();
  io.IniFilename = nullptr;  // Disable layout persistence (stateless UI)

#ifdef IMGUI_HAS_DOCK
  // Dear ImGui docking branch: enable docking. Master-branch ImGui (no
  // IMGUI_HAS_DOCK) skips this entire block.
  io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;

  // ImGuiConfigFlags_ViewportsEnable (multi-viewport: real OS windows for
  // ImGui windows dragged out of the main viewport) is deliberately left
  // off. The vendored ImGui 1.92.9b Vulkan backend submits a layout
  // transition on swap-chain images it has never acquired every time it
  // creates or resizes one of its viewport swap chains
  // (ImGui_ImplVulkanH_CreateOrResizeWindow, deps/ImGui/backends/
  // imgui_impl_vulkan.cpp:1961-1987). The validation layer reports that as
  // an error ("performs a layout transition on presentable VkImage ... but
  // the image has not been acquired"), which aborts the process whenever
  // VULKANWINDOW_VALIDATION_ABORT is set. Upstream: ocornut/imgui#9496.
  //
  // An app that wants multi-viewport back (e.g. after patching or upgrading
  // the backend) sets the flag before the backends are initialised — from a
  // style callback, or directly on ImGui::GetIO() before run().
#endif

  applyBuiltInTheme();
}

ImGuiManager::~ImGuiManager() {
  // Another context may be the current one; shut down *ours* and then hand
  // the current-context slot back (see the end of this function).
  ImGuiContext *previous = ImGui::GetCurrentContext();
  makeCurrent();

  // Backends first (ImGui_ImplVulkan_Shutdown also destroys the descriptor pool
  // the backend created), then the context. Guarded so a manager whose
  // finalizeInit() never ran still tears down cleanly.
  if (backendsInited) {
    ImGui_ImplVulkan_Shutdown();
    ImGui_ImplGlfw_Shutdown();
  }
  ImGui::DestroyContext(context);

  std::vector<ImGuiContext *> &live = liveContexts();
  std::erase(live, context);

  // If some other context was current, it still is. If ours was, fall back to
  // the newest surviving manager's context (null when this was the last one),
  // so another Application that is still alive keeps a usable ImGui.
  if (previous != context) {
    ImGui::SetCurrentContext(previous);
  } else {
    ImGui::SetCurrentContext(live.empty() ? nullptr : live.back());
  }
}

void ImGuiManager::makeCurrent() const { ImGui::SetCurrentContext(context); }

void ImGuiManager::finalizeInit() {
  if (backendsInited) return;
  makeCurrent();

  // The app has had its chance to configure ImGui by now. Multi-viewport can
  // only have been switched on after construction, so adapt the built-in theme
  // to it here. A user style callback owns the style; leave that alone.
  if (!hasUserStyle) {
    squareWindowsForViewports(ImGui::GetStyle());
  }

  initBackends();
}

void ImGuiManager::initBackends() {
  bool glfwInited = false;
  bool vulkanInited = false;

  try {
    // install_callbacks=true makes the ImGui backend chain its callbacks with
    // whatever was registered before, so Window's input thunks (installed
    // during Window construction) keep firing. If ImGui init is ever moved
    // earlier than Window setup, that chaining order flips and the app's input
    // callbacks silently stop firing.
    if (!ImGui_ImplGlfw_InitForVulkan(info.window, true)) {
      throw std::runtime_error("Failed to initialize ImGui GLFW backend");
    }
    glfwInited = true;

    ImGui_ImplVulkan_InitInfo initInfo{};
    initInfo.ApiVersion = info.apiVersion;
    initInfo.Instance = info.instance;
    initInfo.PhysicalDevice = info.physicalDevice;
    initInfo.Device = info.device;
    initInfo.QueueFamily = info.queueFamily;
    initInfo.Queue = info.queue;
    initInfo.PipelineCache = info.pipelineCache;
    // Let the backend create and own a correctly-typed descriptor pool rather
    // than hand-rolling one. ImGui 1.92 split the texture descriptor from a
    // single COMBINED_IMAGE_SAMPLER into separate SAMPLED_IMAGE + SAMPLER
    // descriptors; delegating pool creation (via DescriptorPoolSize, with
    // DescriptorPool left null) keeps us correct across future backend
    // descriptor changes. DescriptorPoolSize is the SAMPLED_IMAGE budget:
    // `textureSlots` user textures + 1 for the font atlas, floored at the
    // backend's documented minimum so a small slot count can't trip its assert.
    initInfo.DescriptorPool = VK_NULL_HANDLE;
    initInfo.DescriptorPoolSize =
        std::max(info.textureSlots + 1,
                 static_cast<uint32_t>(
                     IMGUI_IMPL_VULKAN_MINIMUM_SAMPLED_IMAGE_POOL_SIZE));
    initInfo.PipelineInfoMain = mainPipelineInfo(info.renderPass);
    // MinImageCount only feeds the swap chains the backend creates for
    // secondary viewports. ImageCount is, for the main viewport, nothing more
    // than the number of vertex/index buffer sets the backend cycles through
    // (one per rendered frame) — it is never compared against our swap chain,
    // which is why a later change in the swap chain's image count needs no
    // backend work at all.
    initInfo.MinImageCount = info.minImageCount;
    initInfo.ImageCount = info.frameBufferSets;
#ifdef IMGUI_HAS_DOCK
    // For secondary viewports (multi-viewport). Backend creates the swap-
    // chain + render pass per viewport; we just pin the sample count.
    // PipelineInfoForViewports only exists in the docking branch.
    initInfo.PipelineInfoForViewports.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
#endif
    initInfo.Allocator = nullptr;
    initInfo.CheckVkResultFn = logImGuiVulkanResult;

    if (!ImGui_ImplVulkan_Init(&initInfo)) {
      throw std::runtime_error("Failed to initialize ImGui Vulkan backend");
    }
    vulkanInited = true;
  } catch (...) {
    // ImGui_ImplVulkan_Shutdown destroys the backend-owned descriptor pool, so
    // no separate pool teardown is needed on the failure path.
    if (vulkanInited) ImGui_ImplVulkan_Shutdown();
    if (glfwInited) ImGui_ImplGlfw_Shutdown();
    throw;
  }

  backendsInited = true;
}

void ImGuiManager::newFrame() {
  makeCurrent();
  // No-op once the backends are up; makes a frame started before the app
  // called finalizeInit() itself well-defined instead of a null dereference.
  finalizeInit();

  ImGui_ImplVulkan_NewFrame();
  ImGui_ImplGlfw_NewFrame();
  ImGui::NewFrame();
}

void ImGuiManager::render(VkCommandBuffer commandBuffer) {
  ImGui::Render();
  ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), commandBuffer);
}

void ImGuiManager::renderPlatformWindows() {
#ifdef IMGUI_HAS_DOCK
  const ImGuiIO &io = ImGui::GetIO();
  if ((io.ConfigFlags & ImGuiConfigFlags_ViewportsEnable) != 0) {
    // Spawns/destroys/resizes platform windows for secondary viewports, then
    // dispatches each viewport's Renderer_RenderWindow + Platform_RenderWindow
    // callbacks installed by the Vulkan/GLFW backends. Each secondary viewport
    // submits and presents its own commands; we don't have to thread them
    // through our own queue.
    // ViewportsEnable is off by default (see the constructor), so this is a
    // no-op unless the app opted in. Do NOT enable that flag just to exercise
    // this path: with the vendored ImGui 1.92.9b backend it emits a validation
    // error on every viewport-window creation or resize
    // (ocornut/imgui#9496).
    ImGui::UpdatePlatformWindows();
    ImGui::RenderPlatformWindowsDefault();
  }
#endif
}

void ImGuiManager::setStyleCallback(const std::function<void()> &callback) {
  makeCurrent();
  hasUserStyle = static_cast<bool>(callback);
  if (!callback) {
    applyBuiltInTheme();
    return;
  }
  // Exactly once, on top of the built-in theme applied at construction. The
  // context is never rebuilt, so there is nothing to replay later — which is
  // what makes non-idempotent callbacks (ScaleAllSizes, ...) safe.
  callback();
}

void ImGuiManager::setFontCallback(const std::function<void()> &callback) {
  makeCurrent();
  // Exactly once: fonts added here persist in the context's atlas for its
  // whole lifetime, and the Vulkan backend (re)uploads the atlas lazily on the
  // next frame (dynamic font atlas, Dear ImGui >= 1.92).
  if (callback) {
    callback();
  }
}

void ImGuiManager::setRenderPass(VkRenderPass renderPass,
                                 bool linearizeStyleColors) {
  makeCurrent();

  const bool encodingChanged =
      linearizeStyleColors != info.linearizeStyleColors;
  info.renderPass = renderPass;
  info.linearizeStyleColors = linearizeStyleColors;

  if (backendsInited) {
    // Swap just the main pipeline: descriptor pool, sampler, font atlas and
    // every ImGui_ImplVulkan_AddTexture handle live on. Before the backends
    // are up there is no pipeline yet; initBackends() picks up the stored
    // render pass.
    const ImGui_ImplVulkan_PipelineInfo pipelineInfo =
        mainPipelineInfo(renderPass);
    ImGui_ImplVulkan_CreateMainPipeline(&pipelineInfo);
  }

  // The built-in palette is stored already converted for the swap-chain
  // encoding, so a flip between sRGB and UNORM needs it rebuilt. A user style
  // callback's colours are the app's to convert (it is told via
  // SwapchainRecreateInfo::formatChanged).
  if (encodingChanged && !hasUserStyle) {
    applyBuiltInTheme();
  }
}

void ImGuiManager::applyBuiltInTheme() const {
  ImGui::StyleColorsDark();

  ImGuiStyle &style = ImGui::GetStyle();
  style.WindowRounding = 8.f;
  style.FrameRounding = 8.f;
  style.WindowBorderSize = 0.f;

  style.Colors[ImGuiCol_WindowBg] = ImColor(24, 24, 24, 255);
  style.Colors[ImGuiCol_Text] = ImColor(255, 255, 255, 255);
  style.Colors[ImGuiCol_Button] = ImColor(1.0f, 1.0f, 1.0f, 0.125f);
  style.Colors[ImGuiCol_ButtonHovered] = ImColor(1.0f, 1.0f, 1.0f, 0.25f);
  style.Colors[ImGuiCol_ButtonActive] = ImColor(1.0f, 1.0f, 1.0f, 0.5f);

  squareWindowsForViewports(style);

  // On an sRGB swap-chain the GPU applies a linear→sRGB encode on store. ImGui
  // authors its palette in sRGB, so without compensation every colour is
  // double-encoded and washes out. Convert the whole palette to linear here so
  // the hardware encode reproduces the authored colours. Consumer-pushed
  // ImGuiCol_* / PushStyleColor values aren't covered — apply vkutil::
  // srgbToLinear to those yourself (see SurfaceFormatPreference::Srgb).
  if (info.linearizeStyleColors) {
    for (ImVec4 &c : style.Colors) {
      c.x = vkutil::srgbToLinear(c.x);
      c.y = vkutil::srgbToLinear(c.y);
      c.z = vkutil::srgbToLinear(c.z);
      // Alpha is not gamma-encoded; leave it.
    }
  }
}
