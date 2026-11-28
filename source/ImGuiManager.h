#pragma once

// GLFW must not pull in the OpenGL headers; this project only uses Vulkan.
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <vulkan/vulkan.h>

#include <cstdint>
#include <functional>

struct ImGuiContext;

/// Everything the ImGui GLFW + Vulkan backends are initialised from. Plain data
/// so the renderer can fill it in one place.
struct ImGuiBackendInfo {
  GLFWwindow *window{nullptr};
  uint32_t apiVersion{0};
  VkInstance instance{VK_NULL_HANDLE};
  VkPhysicalDevice physicalDevice{VK_NULL_HANDLE};
  VkDevice device{VK_NULL_HANDLE};
  uint32_t queueFamily{0};
  VkQueue queue{VK_NULL_HANDLE};
  /// The main render pass ImGui draws into (subpass 0, no MSAA).
  VkRenderPass renderPass{VK_NULL_HANDLE};
  VkPipelineCache pipelineCache{VK_NULL_HANDLE};
  /// Minimum image count the backend requests for the swap chains it creates
  /// itself (secondary multi-viewport windows). Must be >= 2.
  uint32_t minImageCount{2};
  /// How many sets of vertex/index buffers the backend cycles through for the
  /// main viewport — one set per frame it renders. It must be at least the
  /// number of frames that can be in flight at once, otherwise the backend
  /// rewrites (or frees) buffers a pending command buffer still reads. Must
  /// also be >= `minImageCount` (a backend sanity check).
  uint32_t frameBufferSets{2};
  /// Caps how many user textures ImGui can hold at once: each
  /// ImGui_ImplVulkan_AddTexture consumes one slot. The backend-owned
  /// descriptor pool gets one extra slot for ImGui's own font atlas, so the
  /// count maps 1:1 to user textures.
  uint32_t textureSlots{100};
  /// Convert the built-in theme's palette from sRGB to linear. Set it when the
  /// swap-chain format is sRGB so colours aren't double-encoded. Only affects
  /// the built-in theme, never a user style callback.
  bool linearizeStyleColors{false};
};

/// Owns one ImGui context plus its GLFW and Vulkan backends for the lifetime
/// of the renderer. The context is created once and never rebuilt: swap-chain
/// recreation at most swaps the backend's main pipeline (setRenderPass), so
/// fonts, style, window layout and registered textures all persist.
///
/// Every entry point makes this manager's context current first, so several
/// managers (one per Application) can coexist in a process.
class ImGuiManager {
 public:
  /// Creates the ImGui context and applies the built-in dark theme. The
  /// backends are NOT initialised here — see finalizeInit().
  explicit ImGuiManager(const ImGuiBackendInfo &info);
  ~ImGuiManager();

  // Non-copyable, non-movable: the manager owns an ImGui context and backend
  // registrations that must not be duplicated.
  ImGuiManager(const ImGuiManager &) = delete;
  auto operator=(const ImGuiManager &) -> ImGuiManager & = delete;
  ImGuiManager(ImGuiManager &&) = delete;
  auto operator=(ImGuiManager &&) -> ImGuiManager & = delete;

  /// Initialise the GLFW + Vulkan backends. The constructor deliberately stops
  /// short of this: backends read `io.ConfigFlags` when they initialise (e.g.
  /// ImGuiConfigFlags_ViewportsEnable), and the app can only set those after
  /// the Application has been constructed. Idempotent — a no-op once the
  /// backends are up. Throws on failure, leaving the context intact.
  void finalizeInit();

  void newFrame();
  void render(VkCommandBuffer commandBuffer);

  /// Update and render ImGui's secondary platform windows (multi-viewport).
  /// Must be called AFTER the main viewport has been submitted to the GPU
  /// and BEFORE its present, on the same thread as drawFrame(). No-op when
  /// the docking branch isn't in use or `ImGuiConfigFlags_ViewportsEnable`
  /// isn't set — and this manager leaves that flag OFF by default because the
  /// vendored ImGui Vulkan backend emits a validation error on this path
  /// (ocornut/imgui#9496). Re-enable it by setting the flag (from a style
  /// callback, or directly on `ImGui::GetIO()`) before finalizeInit() runs.
  /// Note it stays off on Wayland regardless — see
  /// deps/ImGui/backends/imgui_impl_glfw.cpp.
  void renderPlatformWindows();

  /// Customise the ImGui style/theme. `callback` is invoked exactly once,
  /// immediately, on top of the built-in dark theme — so it may safely do
  /// non-idempotent things such as `ImGui::GetStyle().ScaleAllSizes(...)`.
  /// Passing an empty function restores the built-in theme.
  void setStyleCallback(const std::function<void()> &callback);

  /// Load fonts into ImGui's atlas. `callback` is invoked exactly once,
  /// immediately. Add fonts via `ImGui::GetIO().Fonts->AddFontFromFileTTF(...)`
  /// inside it; the Vulkan backend uploads the atlas lazily, so no manual
  /// texture build is needed.
  void setFontCallback(const std::function<void()> &callback);

  /// The main render pass was replaced (a surface-format change). Recreates
  /// only the backend's main pipeline against `renderPass`; the context, the
  /// font atlas and every registered texture are untouched. When the new
  /// format flips between sRGB and UNORM the built-in theme is re-applied with
  /// the matching colour encoding (a user style callback's colours are left
  /// alone). Must be called outside an ImGui frame with the device idle.
  void setRenderPass(VkRenderPass renderPass, bool linearizeStyleColors);

 private:
  /// Make this manager's context the current ImGui context.
  void makeCurrent() const;
  /// The scaffold's dark theme, in the colour encoding of the current format.
  void applyBuiltInTheme() const;
  /// GLFW + Vulkan backend init. Throws on failure, leaving the context intact.
  void initBackends();

  ImGuiBackendInfo info;
  ImGuiContext *context{nullptr};
  // True once both backends are up; makes finalizeInit() idempotent.
  bool backendsInited{false};
  // True while a user style callback is in effect: the style is the app's, so
  // the built-in theme must not be re-applied over it.
  bool hasUserStyle{false};
};
