// Regression smoke test for swap-chain recreation and for everything that has
// to survive it. It drives the real Application (window, device, swap-chain,
// ImGui), so it is deliberately NOT registered with ctest — the smoke CI job
// runs the binary directly.
//
// What it exercises:
//   * window resizes at frames 5 and 15 (800x600 -> 1000x700 -> 800x600), which
//     force extent-changing rebuilds. This needs a platform whose clients can
//     resize their own windows (X11, Cocoa/macOS, Win32, or GLFW's null
//     platform); on Wayland the requests are skipped and the resize assertions
//     are replaced by a note (xdg-shell gives clients no way to resize
//     themselves),
//   * the documented runtime present-mode API (Mailbox at frame 10, Immediate
//     at frame 20, Vsync at frame 30). A switch must rebuild the swap-chain
//     exactly when the request resolves to a different Vulkan present mode,
//     and must NOT rebuild it when it resolves to the mode already in use
//     (e.g. a mode the surface doesn't offer falls back to FIFO),
//   * SwapchainRecreateInfo coherence: the image-count flag must match the
//     actual image count, and the reported extent must agree with the rebuilt
//     swap-chain and with the live framebuffer size (allowing for a window
//     manager that coalesces or ignores a resize — at least one
//     extent-changing rebuild is required),
//   * the ImGui context must survive EVERY rebuild — including the ones that
//     change the image count (tracked with a marker in ImGuiIO::UserData). It
//     used to be torn down and recreated there, wiping window layout, fonts
//     and every registered texture,
//   * a texture registered with ImGui_ImplVulkan_AddTexture *before* run()
//     (through Application::finalizeInit()) is drawn every frame, across all
//     the rebuilds, under validation,
//   * the style and font callbacks each run exactly once for the whole run, so
//     a non-idempotent style callback (ScaleAllSizes) is applied once, not
//     compounded,
//   * a second Application constructed and destroyed while the first is alive
//     leaves the first one's ImGui context intact and current,
//   * the app keeps rendering after the rebuilds (ImGui draw calls every
//     frame).
//
// Wayland note: xdg-shell gives clients no way to resize their own windows
// (glfwSetWindowSize only changes GLFW's local notion of the size, which the
// compositor then overrides). On Linux with an X display (native X11 or
// XWayland) the test therefore asks GLFW for the X11 backend before
// initialisation, and fails with a clear message if X11 support is unavailable;
// the resize assertions then run strictly. On a Wayland-only host every other
// assertion still runs strictly, and the test prints "recreation smoke note:
// Wayland cannot client-resize; extent-change assertions skipped". CI smoke
// runners are X11 (xvfb) or macOS.
//
// Headless: set VULKANWINDOW_TEST_HEADLESS=1 to run on GLFW's null platform —
// no window appears, and the surface is a VK_EXT_headless_surface. That needs
// a driver whose headless surface supports swap-chains (recent Mesa does), and
// is the quickest way to run this locally.
//
// Run with VULKANWINDOW_MAX_FRAMES=40 and VULKANWINDOW_VALIDATION_ABORT=1 set:
//   ./VulkanWindowSwapchainRecreation
// Expect exactly "recreation smoke OK" on stdout and exit status 0. If
// VULKANWINDOW_MAX_FRAMES is unset, the test closes the window after a fallback
// number of frames so a manual run still terminates.

#include <imgui.h>
#include <imgui_impl_vulkan.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>

#include "Application.h"
#include "RendererTypes.h"
#include "Swapchain.h"
#include "SwapchainRecreateInfo.h"
#include "VulkanContext.h"
#include "VulkanResources.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

namespace {

constexpr int kInitialWidth = 800;
constexpr int kInitialHeight = 600;
constexpr int kWideWidth = 1000;
constexpr int kWideHeight = 700;

constexpr int kFirstResizeFrame = 5;
constexpr int kSecondResizeFrame = 15;
constexpr int kMailboxFrame = 10;
constexpr int kImmediateFrame = 20;
constexpr int kVsyncFrame = 30;
// A present-mode switch is requested from the UI callback and takes effect
// after that frame's present; two frames later the outcome is settled.
constexpr int kSettleFrames = 2;
constexpr int kFallbackFrameCap = 40;

// Deliberately not idempotent: applying the style callback twice would scale
// twice, which is exactly the regression this guards against.
constexpr float kStyleScale = 2.0F;

// Marker stored in ImGuiIO::UserData so a recreated context (whose UserData is
// null again) can be told apart from the surviving one. Comparing
// ImGui::GetCurrentContext() pointers is not enough: the allocator may reuse
// the freed context's address.
int contextMarker = 0;

int failures = 0;

void fail(const char *what) {
  std::fprintf(stderr, "recreation smoke FAILED: %s\n", what);
  ++failures;
}

auto envFlag(const char *name) -> bool {
  const char *env = std::getenv(name);
  return env != nullptr && env[0] != '\0' && env[0] != '0';
}

auto maxFramesProvided() -> bool {
  const char *env = std::getenv("VULKANWINDOW_MAX_FRAMES");
  return env != nullptr && env[0] != '\0';
}

// Only these platforms let a client resize its own window: X11, Cocoa (macOS),
// Win32, and GLFW's null platform (which simply records the new size).
// Wayland's xdg-shell deliberately cannot.
auto platformSupportsClientResize(int platform) -> bool {
  return platform == GLFW_PLATFORM_X11 || platform == GLFW_PLATFORM_COCOA ||
         platform == GLFW_PLATFORM_WIN32 || platform == GLFW_PLATFORM_NULL;
}

// Resize requests are asynchronous and the present-mode switches later in this
// test make the frame loop uncapped — without waiting, the window system could
// respond after the whole 40-frame budget has already elapsed. Push the
// request, then pump events (bounded) until the window reports the requested
// size. Pumping here is safe: GLFW input callbacks only queue ImGui events for
// the next frame and set the Window resize flag that Application::run() picks
// up on its next iteration. Only called on platforms that can client-resize
// (see platformSupportsClientResize).
void requestWindowSize(GLFWwindow *window, int width, int height) {
  glfwSetWindowSize(window, width, height);
  for (int attempt = 0; attempt < 100; ++attempt) {
    int windowWidth = 0;
    int windowHeight = 0;
    glfwGetWindowSize(window, &windowWidth, &windowHeight);
    if (windowWidth == width && windowHeight == height) return;
    glfwWaitEventsTimeout(0.005);  // bounded: at most ~0.5 s total
  }
}

// A texture registered with the ImGui Vulkan backend, released (in the right
// order, with the device idle) when it goes out of scope — including when the
// test is unwinding from an exception. Must be destroyed before the
// Application it was created from.
class RegisteredTexture {
 public:
  explicit RegisteredTexture(const Application &app) : ctx(app.getContext()) {
    // 2x2 RGBA8: red, green, blue, white.
    constexpr std::array<uint8_t, 16> kPixels = {
        255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255};
    image = vkutil::createTexture2D(
        ctx.allocator, ctx.physicalDevice, ctx.device, ctx.graphicsQueue,
        ctx.graphicsQueueFamily, kPixels.data(), kPixels.size(), 2, 2,
        VK_FORMAT_R8G8B8A8_UNORM, /*generateMipmaps=*/false);
    descriptorSet = ImGui_ImplVulkan_AddTexture(
        image.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  }
  ~RegisteredTexture() {
    vkDeviceWaitIdle(ctx.device);
    if (descriptorSet != VK_NULL_HANDLE) {
      ImGui_ImplVulkan_RemoveTexture(descriptorSet);
    }
    vkutil::destroyImage(ctx.allocator, ctx.device, image);
  }
  RegisteredTexture(const RegisteredTexture &) = delete;
  auto operator=(const RegisteredTexture &) -> RegisteredTexture & = delete;
  RegisteredTexture(RegisteredTexture &&) = delete;
  auto operator=(RegisteredTexture &&) -> RegisteredTexture & = delete;

  [[nodiscard]] auto id() const -> ImTextureID {
    return reinterpret_cast<ImTextureID>(descriptorSet);
  }

 private:
  const VulkanContext &ctx;
  vkutil::Image image;
  VkDescriptorSet descriptorSet{VK_NULL_HANDLE};
};

}  // namespace

auto main() -> int {
  bool forcedX11 = false;
  bool appConstructed = false;
  if (envFlag("VULKANWINDOW_TEST_HEADLESS")) {
    // No window system at all: GLFW's null platform plus a headless surface.
    // glfwInitHint is documented to be called before glfwInit, which
    // Application's ctor runs.
    glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_NULL);
  } else {
#if defined(__linux__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
    defined(__NetBSD__) || defined(__DragonFly__)
#if defined(GLFW_PLATFORM_X11)
    // See the Wayland note above: force X11 when an X display exists so resize
    // requests are honoured (XWayland under a Wayland desktop).
    if (std::getenv("DISPLAY") != nullptr) {
      if (glfwPlatformSupported(GLFW_PLATFORM_X11) == GLFW_FALSE) {
        std::fprintf(stderr,
                     "recreation smoke FAILED: DISPLAY is set but this GLFW "
                     "binary has no X11 support, so the window-resize path "
                     "cannot be exercised (run on X11/XWayland, or unset "
                     "DISPLAY to exercise the Wayland path)\n");
        return 1;
      }
      glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_X11);
      forcedX11 = true;
    }
#endif
#endif
  }

  try {
    Application app(kInitialWidth, kInitialHeight, /*resizable=*/true,
                    "VW swapchain recreation", /*framesInFlight=*/2,
                    SurfaceFormatPreference::Unorm);
    appConstructed = true;

    // Detect the platform actually in use after GLFW initialisation (X11 even
    // on a Wayland desktop if DISPLAY was set above). Only some platforms can
    // honour a client resize request, so only there are extent-change rebuilds
    // required.
    const int platform = glfwGetPlatform();
    const bool resizeSupported = platformSupportsClientResize(platform);

    // ImGui context exists once Application is constructed; mark it so a
    // rebuilt (or foreign) context can be detected later.
    ImGui::GetIO().UserData = &contextMarker;

    // A second Application, alive at the same time, owns its own ImGui context
    // and must neither configure nor destroy this one's. Once it is gone, the
    // first Application's context has to be the current one again — application
    // code calls ImGui directly between frames.
    {
      const Application second(320, 240, /*resizable=*/false,
                               "VW swapchain recreation second");
      if (ImGui::GetIO().UserData == &contextMarker) {
        fail("a second Application did not get an ImGui context of its own");
      }
    }
    if (ImGui::GetCurrentContext() == nullptr) {
      fail("destroying a second Application left no ImGui context current");
    } else if (ImGui::GetIO().UserData != &contextMarker) {
      fail(
          "destroying a second Application lost the first one's ImGui context");
    }

    int styleCallbackCalls = 0;
    int fontCallbackCalls = 0;
    int rebuilds = 0;
    int sameExtentRebuilds = 0;
    int extentChanges = 0;
    int expectedModeRebuilds = 0;
    int frame = 0;
    size_t imageCount = app.getSwapchain().images.size();
    VkExtent2D lastExtent = app.getSwapchain().extent;

    // Both run once, immediately, and never again: the ImGui context they
    // configure lives as long as the Application.
    const float defaultWindowPadding = ImGui::GetStyle().WindowPadding.x;
    app.setStyleCallback([&styleCallbackCalls]() {
      ++styleCallbackCalls;
      ImGui::GetStyle().ScaleAllSizes(kStyleScale);
    });
    if (styleCallbackCalls != 1) {
      fail("style callback did not run exactly once when registered");
    }
    app.setFontCallback([&fontCallbackCalls]() { ++fontCallbackCalls; });
    if (fontCallbackCalls != 1) {
      fail("font callback did not run exactly once when registered");
    }

    // The documented way to use the ImGui Vulkan backend before the first
    // frame: bring the backends up explicitly, then register textures.
    app.finalizeInit();
    if (ImGui::GetIO().BackendPlatformUserData == nullptr ||
        ImGui::GetIO().BackendRendererUserData == nullptr) {
      fail("finalizeInit() did not initialise the ImGui backends");
    }
    const RegisteredTexture texture(app);

    app.setSwapchainRecreatedCallback([&](const SwapchainRecreateInfo &info) {
      ++rebuilds;
      const Swapchain &swapchain = app.getSwapchain();

      if (swapchain.renderPass == VK_NULL_HANDLE) {
        fail("renderPass is null inside the rebuild callback");
      }
      if (swapchain.images.empty()) {
        fail("swap-chain has no images inside the rebuild callback");
      }
      if (swapchain.depthImageView == VK_NULL_HANDLE) {
        fail("swap-chain has no depth attachment inside the rebuild callback");
      }
      if (info.extent.width == 0 || info.extent.height == 0) {
        fail("rebuild callback reported a zero extent");
      }
      if (info.extent.width != swapchain.extent.width ||
          info.extent.height != swapchain.extent.height) {
        fail("reported extent disagrees with the new swap-chain extent");
      }

      // The extent is in framebuffer pixels, so it must agree with the live
      // framebuffer size too (this holds across HiDPI: both are pixel sizes).
      int fbWidth = 0;
      int fbHeight = 0;
      glfwGetFramebufferSize(app.getWindow(), &fbWidth, &fbHeight);
      if (fbWidth <= 0 || fbHeight <= 0) {
        fail("framebuffer has a non-positive size inside the rebuild callback");
      } else if (info.extent.width != static_cast<uint32_t>(fbWidth) ||
                 info.extent.height != static_cast<uint32_t>(fbHeight)) {
        fail("reported extent disagrees with the live framebuffer size");
      }

      // Track extent-changing rebuilds: the resize requests must produce at
      // least one of them (present-mode switches don't change the extent).
      if (info.extent.width != lastExtent.width ||
          info.extent.height != lastExtent.height) {
        ++extentChanges;
      } else {
        ++sameExtentRebuilds;
      }
      lastExtent = info.extent;

      const bool actualImageCountChanged =
          swapchain.images.size() != imageCount;
      if (actualImageCountChanged != info.imageCountChanged) {
        fail("imageCountChanged flag disagrees with the new image count");
      }

      // The heart of this test: no rebuild — extent, image count, present
      // mode — may replace the ImGui context, and its backends must still be
      // up, so ImGui (and every registered texture) is usable from here.
      if (ImGui::GetIO().UserData != &contextMarker) {
        fail("a swap-chain rebuild replaced the ImGui context");
      }
      const ImGuiIO &io = ImGui::GetIO();
      if (io.BackendPlatformUserData == nullptr) {
        fail("ImGui platform backend is not initialised inside the callback");
      }
      if (io.BackendRendererUserData == nullptr) {
        fail("ImGui renderer backend is not initialised inside the callback");
      }

      imageCount = swapchain.images.size();
    });

    // What the most recent present-mode switch is expected to have done; read
    // back kSettleFrames later by checkLastSwitch().
    VkPresentModeKHR expectedMode = app.getSwapchain().presentMode;
    bool lastSwitchRebuilds = false;
    int rebuildsAtLastSwitch = 0;
    int sameExtentRebuildsAtLastSwitch = 0;

    const auto switchPresentMode = [&](PresentMode mode) {
      const Swapchain &swapchain = app.getSwapchain();
      // Independent oracle: what the surface resolves this request to, right
      // now. Only a change of the resolved mode is worth a rebuild.
      expectedMode = swapchain.resolvePresentMode(mode);
      lastSwitchRebuilds = expectedMode != swapchain.presentMode;
      if (lastSwitchRebuilds) ++expectedModeRebuilds;
      rebuildsAtLastSwitch = rebuilds;
      sameExtentRebuildsAtLastSwitch = sameExtentRebuilds;
      app.setPresentMode(mode);
      if (app.getPresentMode() != mode) {
        fail("getPresentMode() does not report the requested mode");
      }
    };

    const auto checkLastSwitch = [&]() {
      if (app.getSwapchain().presentMode != expectedMode) {
        fail("swap-chain present mode is not what the request resolves to");
      }
      if (lastSwitchRebuilds) {
        if (rebuilds == rebuildsAtLastSwitch) {
          fail(
              "a present-mode switch that changes the resolved mode did not "
              "rebuild the swap-chain");
        }
      } else if (sameExtentRebuilds != sameExtentRebuildsAtLastSwitch) {
        // Extent-changing rebuilds are excluded: a late resize notification is
        // not this switch's doing.
        fail(
            "a present-mode switch that resolves to the mode already in use "
            "rebuilt the swap-chain");
      }
    };

    app.setUICallback([&]() {
      ++frame;
      switch (frame) {
        case kFirstResizeFrame:
          if (resizeSupported) {
            requestWindowSize(app.getWindow(), kWideWidth, kWideHeight);
          }
          break;
        case kMailboxFrame:
          switchPresentMode(PresentMode::Mailbox);
          break;
        case kSecondResizeFrame:
          if (resizeSupported) {
            requestWindowSize(app.getWindow(), kInitialWidth, kInitialHeight);
          }
          break;
        case kImmediateFrame:
          switchPresentMode(PresentMode::Immediate);
          break;
        case kVsyncFrame:
          switchPresentMode(PresentMode::Vsync);
          break;
        case kMailboxFrame + kSettleFrames:
        case kImmediateFrame + kSettleFrames:
        case kVsyncFrame + kSettleFrames:
          checkLastSwitch();
          break;
        default:
          break;
      }
      // Exercise the ImGui draw path every frame, including the frames after a
      // rebuild — with the texture registered before run(), which must stay
      // valid throughout.
      ImGui::Begin("recreation smoke");
      ImGui::Text("frame %d", frame);
      ImGui::Image(texture.id(), ImVec2(32.0F, 32.0F));
      ImGui::End();
      if (!maxFramesProvided() && frame >= kFallbackFrameCap) {
        glfwSetWindowShouldClose(app.getWindow(), GLFW_TRUE);
      }
    });

    app.run();

    if (frame < kVsyncFrame + kSettleFrames) {
      fail("frame loop ended before every present-mode switch was checked");
    }
    // At least: every switch that changed the resolved mode, plus (where the
    // platform can resize) one extent change — the window manager may coalesce
    // the two resize requests into one.
    const int expectedRebuilds =
        expectedModeRebuilds + (resizeSupported ? 1 : 0);
    if (rebuilds < expectedRebuilds) {
      fail(
          "fewer rebuilds than the effective present-mode switches plus a "
          "window resize");
    }
    if (resizeSupported) {
      if (extentChanges == 0) {
        fail("window resizes never produced an extent-changing rebuild");
      }
    } else if (platform == GLFW_PLATFORM_WAYLAND) {
      std::fprintf(stderr,
                   "recreation smoke note: Wayland cannot client-resize; "
                   "extent-change assertions skipped\n");
    } else {
      std::fprintf(stderr,
                   "recreation smoke note: platform %d cannot client-resize; "
                   "extent-change assertions skipped\n",
                   platform);
    }

    if (ImGui::GetIO().UserData != &contextMarker) {
      fail("the ImGui context did not survive the run");
    }
    if (styleCallbackCalls != 1) {
      fail("style callback ran more than once");
    }
    if (fontCallbackCalls != 1) {
      fail("font callback ran more than once");
    }
    // One application of the (non-idempotent) style callback, no more.
    const float expectedWindowPadding = defaultWindowPadding * kStyleScale;
    if (std::fabs(ImGui::GetStyle().WindowPadding.x - expectedWindowPadding) >
        0.01F) {
      fail("style callback was applied more than once (sizes compounded)");
    }

    std::fprintf(stderr,
                 "recreation smoke: frames=%d rebuilds=%d (mode switches that "
                 "rebuilt: %d) extentChanges=%d\n",
                 frame, rebuilds, expectedModeRebuilds, extentChanges);
    // Not a failure: on a surface that offers neither MAILBOX nor IMMEDIATE
    // every request resolves to FIFO, so no switch rebuilds anything.
    if (expectedModeRebuilds == 0) {
      std::fprintf(stderr,
                   "recreation smoke note: no present-mode switch changed the "
                   "resolved mode on this surface\n");
    }
    if (failures != 0) {
      std::fprintf(stderr, "recreation smoke FAILED with %d problem(s)\n",
                   failures);
      return 1;
    }

    std::printf("recreation smoke OK\n");
    return 0;
  } catch (const std::exception &e) {
    std::fprintf(stderr, "recreation smoke exception: %s\n", e.what());
    if (forcedX11 && !appConstructed) {
      std::fprintf(stderr,
                   "recreation smoke note: GLFW was asked for the X11 backend "
                   "because DISPLAY is set; check that X11/XWayland is "
                   "available\n");
    }
    return 1;
  } catch (...) {
    std::fprintf(stderr, "recreation smoke unknown exception\n");
    return 1;
  }
}
