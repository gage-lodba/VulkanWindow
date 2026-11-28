#pragma once

#include <vulkan/vulkan.h>

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string_view>
#include <vector>

#include "RendererTypes.h"          // PresentMode, SurfaceFormatPreference, ...
#include "SwapchainRecreateInfo.h"  // payload of setSwapchainRecreatedCallback

class ImGuiManager;
class Swapchain;
class VulkanContext;

/// Construction-time settings for VulkanRenderer. Application fills this from
/// its own ApplicationConfig.
struct RendererConfig {
  PresentMode presentMode{PresentMode::Vsync};
  /// Frames the CPU may queue ahead of the GPU. Must be > 0.
  uint32_t framesInFlight{2};
  SurfaceFormatPreference formatPreference{SurfaceFormatPreference::Unorm};
  /// Namespaces the on-disk pipeline cache and is reported to the driver. Only
  /// read during construction.
  std::string_view appName{"VulkanWindow"};
  /// Max user textures registered with ImGui_ImplVulkan_AddTexture at once.
  uint32_t imguiTextureSlots{100};
  ValidationMode validation{ValidationMode::Default};
};

class VulkanRenderer {
 public:
  explicit VulkanRenderer(GLFWwindow *window,
                          const RendererConfig &config = {});
  ~VulkanRenderer();

  VulkanRenderer(const VulkanRenderer &) = delete;
  auto operator=(const VulkanRenderer &) -> VulkanRenderer & = delete;
  VulkanRenderer(VulkanRenderer &&) = delete;
  auto operator=(VulkanRenderer &&) -> VulkanRenderer & = delete;

  void drawFrame();
  void notifyResized() noexcept { rebuildRequested = true; }

  /// Complete ImGui initialisation (GLFW + Vulkan backends). Idempotent; a
  /// no-op once the backends are up. It is separate from construction because
  /// the backends read `io.ConfigFlags` as they initialise, and the app can
  /// only set those (directly or from a style callback) once the renderer
  /// exists. Application::run() calls it; an app that needs the backends
  /// earlier — e.g. to register textures with ImGui_ImplVulkan_AddTexture
  /// before the first frame — calls it itself. Throws on failure.
  void finalizeInit();

  /// Change the preferred present mode at runtime. Triggers a swap-chain
  /// rebuild on the next frame — unless the swap-chain already runs the mode
  /// this preference resolves to (a mode the surface doesn't offer resolves to
  /// FIFO), in which case nothing is rebuilt. No-op if `mode` matches the
  /// current preference.
  void setPresentMode(PresentMode mode);

  /// The preferred (requested) mode. The mode actually in effect is
  /// `getSwapchain().presentMode`.
  [[nodiscard]] auto getPresentMode() const noexcept -> PresentMode {
    return preferredPresentMode;
  }

  /// Set a callback invoked each frame between ImGui::NewFrame() and
  /// ImGui::Render(). Use this to issue your own ImGui draw calls.
  /// Must be called from the thread that drives drawFrame() (i.e. the main
  /// thread); not safe to invoke concurrently with drawFrame().
  void setUICallback(std::function<void()> callback);

  /// Set a callback invoked each frame inside the render pass, before ImGui
  /// records its draw commands. The command buffer is in a recording state
  /// with the main render pass already begun; record draws against it
  /// directly. `extent` is the current swap-chain extent in pixels (use for
  /// viewport/scissor). ImGui composites on top of whatever is rendered here.
  /// Must be called from the thread that drives drawFrame(); not safe to
  /// invoke concurrently with drawFrame().
  void setRenderCallback(
      std::function<void(VkCommandBuffer, VkExtent2D)> callback);

  /// Customise the ImGui style/theme. The callback is invoked exactly once,
  /// immediately, on top of the built-in dark theme; an empty function
  /// restores the built-in theme. Call it before finalizeInit()/run() when it
  /// sets `io.ConfigFlags` the backends read at initialisation.
  /// Must be called from the thread that drives drawFrame(); not safe to
  /// invoke concurrently with drawFrame().
  void setStyleCallback(const std::function<void()> &callback);

  /// Load custom fonts into ImGui's atlas. The callback is invoked exactly
  /// once, immediately; the fonts then live as long as the renderer. Inside
  /// it, add fonts via `ImGui::GetIO().Fonts->AddFontFromFileTTF(path, sizePx)`
  /// — Dear ImGui (>= 1.92) uploads the atlas lazily, so no manual texture
  /// build is needed. Must be called from the thread that drives drawFrame().
  void setFontCallback(const std::function<void()> &callback);

  /// Set a callback invoked right after the swap-chain is rebuilt (resize,
  /// present-mode switch, or surface-format change). The device is idle when it
  /// fires, so it's safe to destroy and recreate your own GPU resources inside
  /// it. Not called for the initial swap-chain — build those resources before
  /// run(). Must be set from / fires on the thread that drives drawFrame().
  ///
  /// ImGui state is unaffected by a rebuild: the context, fonts and every
  /// handle from ImGui_ImplVulkan_AddTexture stay valid.
  void setSwapchainRecreatedCallback(
      std::function<void(const SwapchainRecreateInfo &)> callback);

  /// Set the colour cleared into the swap-chain image at the start of each
  /// frame, before the user's render callback runs. Components are linear in
  /// [0, 1]. Default is opaque black.
  void setClearColor(float r, float g, float b, float a = 1.0f) noexcept;

  /// Read-only access to long-lived, swap-chain-independent Vulkan state
  /// (device, physical device, queues, VMA allocator, pipeline cache). Stable
  /// for the renderer's lifetime.
  [[nodiscard]] auto getContext() const noexcept -> const VulkanContext &;

  /// Read-only access to swap-chain-keyed state (render pass, extent, colour/
  /// depth formats, present mode, image views, framebuffers). The handles
  /// inside are replaced when the swap-chain is rebuilt (resize / present-mode
  /// / format change), so re-read each frame; don't cache the render pass or
  /// formats across a resize.
  [[nodiscard]] auto getSwapchain() const noexcept -> const Swapchain &;

  /// Number of frames the CPU may queue ahead of the GPU (the constructor
  /// parameter). Size per-frame resources by this; index them with
  /// getCurrentFrameIndex().
  [[nodiscard]] auto getFramesInFlight() const noexcept -> uint32_t {
    return framesInFlight;
  }

  /// Index of the in-flight frame slot currently being recorded, in
  /// [0, getFramesInFlight()). Meaningful while a render callback is running.
  [[nodiscard]] auto getCurrentFrameIndex() const noexcept -> uint32_t {
    return currentFrame;
  }

 private:
  void waitIdle() const;

  void createCommandPool();
  void createCommandBuffers();
  void createSyncObjects();
  void createPerImageSemaphores();
  // Destroy the per-image render-finished semaphores and clear the vector.
  // Safe to call with a partially-populated or empty vector.
  void destroyRenderFinishedSemaphores();
  void createImGui();
  void cleanup();

  void recreateSwapChain();

  GLFWwindow *window;
  PresentMode preferredPresentMode{PresentMode::Vsync};

  std::unique_ptr<VulkanContext> context;
  std::unique_ptr<Swapchain> swapchain;

  VkCommandPool commandPool{VK_NULL_HANDLE};
  std::vector<VkCommandBuffer> commandBuffers;

  std::vector<VkSemaphore> imageAvailableSemaphores;
  std::vector<VkSemaphore> renderFinishedSemaphores;
  std::vector<VkFence> inFlightFences;
  uint32_t currentFrame{0};
  // A swap-chain rebuild is wanted at the next opportunity (window resized,
  // present-mode change, or a suboptimal acquire). Cleared by
  // recreateSwapChain() once it commits to rebuilding — and deliberately left
  // set when it has to defer because the window is minimized.
  bool rebuildRequested{false};
  std::array<float, 4> clearColor{0.0f, 0.0f, 0.0f, 1.0f};

  std::unique_ptr<ImGuiManager> imguiManager;
  std::function<void()> uiCallback;
  std::function<void(VkCommandBuffer, VkExtent2D)> renderCallback;
  std::function<void(const SwapchainRecreateInfo &)> swapchainRecreatedCallback;

  // Number of frames the CPU may queue ahead of the GPU. Sized at construction;
  // controls the depth of the per-frame fence/semaphore/command-buffer arrays.
  uint32_t framesInFlight{2};
  // Forwarded to the ImGui backend's descriptor pool at construction.
  uint32_t imguiTextureSlots{100};

#ifdef VULKAN_WINDOW_BEST_PRACTICES
  static constexpr bool enableBestPracticesValidation = true;
#else
  static constexpr bool enableBestPracticesValidation = false;
#endif
};
