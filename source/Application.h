#pragma once
#include <vulkan/vulkan.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include "RendererTypes.h"  // PresentMode, SurfaceFormatPreference, ...

class VulkanRenderer;
class Window;
class VulkanContext;
class Swapchain;
struct SwapchainRecreateInfo;
struct GLFWwindow;

/// Construction-time settings for Application. An aggregate with sensible
/// defaults — set only the fields you care about:
///
///     ApplicationConfig config;
///     config.title = "My App";
///     config.width = 1280;
///     config.height = 720;
///     config.presentMode = PresentMode::Mailbox;
///     Application app(config);
struct ApplicationConfig {
  /// Window size in window coordinates (the framebuffer is larger on HiDPI).
  /// Both must be > 0.
  int width{800};
  int height{600};
  bool resizable{true};
  /// Window title. Also names the per-app pipeline-cache directory.
  std::string title{"Vulkan Window"};
  /// Frames the CPU may queue ahead of the GPU. Must be > 0. Size your
  /// per-frame resources by Application::getFramesInFlight().
  uint32_t framesInFlight{2};
  /// Swap-chain colour encoding. The default (Unorm) presents ImGui colours
  /// verbatim — correct for UI-centric apps; pick Srgb for linear-space 3D
  /// rendering (see SurfaceFormatPreference).
  SurfaceFormatPreference surfaceFormat{SurfaceFormatPreference::Unorm};
  /// Present mode the first swap-chain is created with. Can be changed later
  /// with Application::setPresentMode().
  PresentMode presentMode{PresentMode::Vsync};
  /// How many textures the app may have registered with
  /// ImGui_ImplVulkan_AddTexture at the same time (the ImGui font atlas is
  /// accounted for separately). Fixed for the Application's lifetime.
  uint32_t imguiTextureSlots{100};
  /// Whether to request the Khronos validation layer (see ValidationMode). The
  /// default follows the `VULKANWINDOW_VALIDATION` environment variable and
  /// then the library's build type.
  ValidationMode validation{ValidationMode::Default};
};

class Application {
 public:
  /// An 800×600 resizable window titled "Vulkan Window" — the defaults of
  /// ApplicationConfig.
  Application();
  explicit Application(const ApplicationConfig& config);
  /// Positional shorthand for the most common settings; everything else keeps
  /// its ApplicationConfig default. `formatPreference` selects the swap-chain
  /// colour encoding (see ApplicationConfig::surfaceFormat) and `title` also
  /// names the per-app pipeline-cache directory.
  explicit Application(int width, int height, bool resizable = true,
                       std::string_view title = "Vulkan Window",
                       uint32_t framesInFlight = 2,
                       SurfaceFormatPreference formatPreference =
                           SurfaceFormatPreference::Unorm);

  ~Application();

  // Non-copyable, non-movable
  Application(const Application&) = delete;
  auto operator=(const Application&) -> Application& = delete;
  Application(Application&&) = delete;
  auto operator=(Application&&) -> Application& = delete;

  /// Finish ImGui initialisation (its GLFW and Vulkan backends) now instead of
  /// at the start of run(). Call it when you need the backends before the
  /// first frame — typically to register textures:
  ///
  ///     Application app;
  ///     app.finalizeInit();
  ///     VkDescriptorSet icon = ImGui_ImplVulkan_AddTexture(
  ///         view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  ///     app.run();
  ///
  /// The backends read `ImGui::GetIO().ConfigFlags` while they initialise, so
  /// set such flags (e.g. ImGuiConfigFlags_ViewportsEnable, directly or from
  /// setStyleCallback) *before* calling this. Idempotent; run() calls it for
  /// you, so most apps never need to. Throws on failure.
  void finalizeInit();

  void run();

  /// Set a callback invoked each frame to issue ImGui draw calls.
  /// Must be called from the thread that constructed Application; not safe to
  /// invoke concurrently with run().
  void setUICallback(std::function<void()> callback);

  /// Set a callback invoked each frame inside the main render pass, before
  /// ImGui records its draw commands. Use this to draw your own geometry; the
  /// command buffer is already in a recording state with the render pass
  /// begun. `extent` is the current swap-chain extent in pixels. ImGui
  /// composites on top of whatever is rendered here.
  /// Must be called from the thread that constructed Application; not safe to
  /// invoke concurrently with run().
  void setRenderCallback(
      std::function<void(VkCommandBuffer, VkExtent2D)> callback);

  /// Customise the ImGui style/theme. The callback is invoked exactly once,
  /// immediately, on top of the built-in dark theme — the ImGui context lives
  /// as long as the Application, so there is never a second context to replay
  /// it on, and a callback is free to do non-idempotent things such as
  /// `ImGui::GetStyle().ScaleAllSizes(dpiScale)`. Passing an empty function
  /// restores the built-in theme.
  ///
  /// Call it before run() (or finalizeInit()) when it sets `io.ConfigFlags`
  /// the backends read while initialising — e.g.
  /// `ImGuiConfigFlags_ViewportsEnable` to opt into multi-viewport. Later calls
  /// only affect the theme.
  /// Must be called from the thread that constructed Application; not safe to
  /// invoke concurrently with run().
  void setStyleCallback(const std::function<void()>& callback);

  /// Load custom fonts into ImGui's atlas. The callback is invoked exactly
  /// once, immediately, and the fonts persist for the Application's lifetime.
  /// Inside it add fonts with
  /// `ImGui::GetIO().Fonts->AddFontFromFileTTF(path, sizePx)` — Dear ImGui
  /// (>= 1.92) uploads the atlas lazily, so no manual texture build is needed.
  /// Must be called from the thread that constructed Application; not safe to
  /// invoke concurrently with run().
  void setFontCallback(const std::function<void()>& callback);

  /// Set a callback invoked after the swap-chain is rebuilt (resize, present-
  /// mode switch, surface-format change). Use it to recreate pipelines or
  /// resources that depend on the render pass, formats, or extent; the
  /// `SwapchainRecreateInfo` argument flags whether the format / image count
  /// changed and carries the new extent. The device is idle when it fires.
  ///
  /// Nothing ImGui-related needs redoing here: the ImGui context, its fonts
  /// and every texture handle from ImGui_ImplVulkan_AddTexture survive a
  /// rebuild.
  /// Not called for the initial swap-chain — create those resources up front
  /// (see getContext() / getSwapchain()). Include "SwapchainRecreateInfo.h"
  /// for the definition (forward-declared here so this header stays light).
  /// Must be called from the thread that constructed Application; not safe to
  /// invoke concurrently with run().
  void setSwapchainRecreatedCallback(
      std::function<void(const SwapchainRecreateInfo&)> callback);

  /// Input callbacks. Each replaces any previously set callback of the same
  /// kind; pass an empty std::function to clear. ImGui's GLFW backend chains
  /// alongside these, so the callback fires for events ImGui consumed too.
  /// Filter on `ImGui::GetIO()` `WantCaptureKeyboard` / `WantCaptureMouse`
  /// if the app should ignore events ImGui is using.
  ///
  /// A callback may throw: the exception propagates out of run() like one
  /// thrown from the UI or render callback.
  void setKeyCallback(
      std::function<void(int key, int scancode, int action, int mods)>
          callback);
  void setCursorPosCallback(
      std::function<void(double xpos, double ypos)> callback);
  void setMouseButtonCallback(
      std::function<void(int button, int action, int mods)> callback);
  void setScrollCallback(
      std::function<void(double xoffset, double yoffset)> callback);
  void setCharCallback(std::function<void(unsigned int codepoint)> callback);

  /// Change the renderer's preferred present mode at runtime. Triggers a
  /// swap-chain rebuild on the next frame, unless the swap-chain already runs
  /// the mode the request resolves to: a mode the surface doesn't support
  /// falls back to vsync (FIFO).
  void setPresentMode(PresentMode mode);
  /// The preferred (requested) present mode. The mode actually in effect is
  /// `getSwapchain().presentMode`.
  [[nodiscard]] auto getPresentMode() const noexcept -> PresentMode;

  /// Set the colour cleared into the swap-chain image at the start of each
  /// frame. Components in [0, 1]. With the default Unorm surface they're
  /// presented verbatim (treat them as sRGB/display values, matching ImGui's
  /// colours); with an Srgb surface they're treated as linear and the GPU
  /// gamma-encodes them. Default is opaque black.
  void setClearColor(float r, float g, float b, float a = 1.0f) noexcept;

  // ---- Advanced: direct Vulkan interop ------------------------------------
  //
  // Read-only handles to the underlying Vulkan objects, so you can build your
  // own pipelines / buffers / images and record them from setRenderCallback
  // without forking the scaffold. Typical flow:
  //
  //   Application app;
  //   const VulkanContext &ctx = app.getContext();
  //   VkRenderPass pass = app.getSwapchain().renderPass;
  //   // Create a VkPipeline against ctx.device + pass + ctx.pipelineCache,
  //   // allocate buffers from ctx.allocator (VMA), and size any per-frame
  //   // data by app.getFramesInFlight().
  //   app.setRenderCallback([&](VkCommandBuffer cmd, VkExtent2D extent) {
  //     // Bind your pipeline and draw; index per-frame data by
  //     // app.getCurrentFrameIndex().
  //   });
  //   app.run();
  //
  // Include "VulkanContext.h" / "Swapchain.h" to read the members. The
  // VulkanContext reference is stable for the Application's lifetime. The
  // Swapchain object is stable too, but the handles *inside* it (renderPass,
  // imageFormat, depthFormat, extent, image views) are replaced when the
  // swap-chain is rebuilt on resize / present-mode / format change — re-read
  // them each frame and prefer dynamic viewport+scissor so a resize doesn't
  // force pipeline recreation (only a surface-format change does).

  [[nodiscard]] auto getContext() const noexcept -> const VulkanContext&;
  [[nodiscard]] auto getSwapchain() const noexcept -> const Swapchain&;
  /// Raw GLFW window handle — for calls that need the window directly
  /// (e.g. glfwSetWindowShouldClose, monitor queries). Valid for the
  /// Application's lifetime.
  ///
  /// The window's user pointer (glfwSetWindowUserPointer) is yours to use; the
  /// library does not rely on it. Do NOT install GLFW callbacks on this window
  /// yourself, though: the framebuffer-size, key, cursor-position,
  /// mouse-button, scroll and char callbacks carry the library's resize
  /// handling and ImGui's input, and glfwSet*Callback replaces them. Use the
  /// set*Callback methods above instead.
  [[nodiscard]] auto getWindow() const noexcept -> GLFWwindow*;

  /// Number of frames the renderer queues ahead of the GPU (set at
  /// construction). Size your per-frame resources by this and index them with
  /// getCurrentFrameIndex().
  [[nodiscard]] auto getFramesInFlight() const noexcept -> uint32_t;

  /// Index of the in-flight frame slot currently being recorded, in
  /// [0, getFramesInFlight()). Meaningful while a setRenderCallback invocation
  /// is running; use it to select this frame's slice of per-frame resources.
  [[nodiscard]] auto getCurrentFrameIndex() const noexcept -> uint32_t;

 private:
  static void initGLFW();
  static void terminateGLFW();

  // GLFW itself is not thread-safe — windowing calls (create/poll/destroy)
  // must run on the main thread. The mutex only serializes the init/terminate
  // refcount so that constructing/destroying Application instances back-to-back
  // (or from a thread that *only* manages lifetime) can't race the refcount.
  //
  // Several Application objects may be alive at once. Each owns its own ImGui
  // context, which it makes current whenever it is constructed, configured or
  // drawing — so ImGui calls made outside the callbacks act on the Application
  // used most recently.
  static inline std::mutex glfwInitMutex;
  static inline int glfwRefCount{0};

  std::unique_ptr<Window> window;
  std::unique_ptr<VulkanRenderer> renderer;
};
