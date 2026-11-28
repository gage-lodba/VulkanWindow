#include <doctest/doctest.h>

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include <stdexcept>
#include <string>
#include <vector>

#include "Window.h"

// Window is exercised against GLFW's "null" platform: a complete, in-memory
// windowing backend with no display server behind it. That is what lets these
// cases run on any machine — a headless CI runner included — without a window
// ever appearing, while still going through the real GLFW callback plumbing.

namespace {

/// GLFW initialised on its null platform for the lifetime of the object.
class NullPlatformGlfw {
 public:
  NullPlatformGlfw() {
    glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_NULL);
    initialised_ = glfwInit() == GLFW_TRUE;
  }
  ~NullPlatformGlfw() {
    if (initialised_) glfwTerminate();
  }
  NullPlatformGlfw(const NullPlatformGlfw &) = delete;
  auto operator=(const NullPlatformGlfw &) -> NullPlatformGlfw & = delete;
  NullPlatformGlfw(NullPlatformGlfw &&) = delete;
  auto operator=(NullPlatformGlfw &&) -> NullPlatformGlfw & = delete;

  explicit operator bool() const noexcept { return initialised_; }

 private:
  bool initialised_{false};
};

/// The key callback GLFW currently holds for `window`. Calling it is exactly
/// what GLFW does when a key event arrives, which makes it the way to inject an
/// event: the null platform has no input devices to produce one.
auto installedKeyCallback(GLFWwindow *window) -> GLFWkeyfun {
  const GLFWkeyfun installed = glfwSetKeyCallback(window, nullptr);
  glfwSetKeyCallback(window, installed);
  return installed;
}

}  // namespace

TEST_CASE("Window reports GLFW's reason when the window cannot be created") {
  const NullPlatformGlfw glfw;
  REQUIRE(glfw);

  // GLFW refuses a zero-sized window. All it returns is a null handle; the
  // reason lives in its error state, and an exception that drops it ("Failed
  // to create GLFW window", full stop) leaves the user guessing — on a real
  // system the reason is typically a missing display or an unsupported
  // platform.
  const std::string prefix = "Failed to create GLFW window: ";
  try {
    const Window window(0, 0, "invalid size");
    FAIL("expected the Window constructor to throw");
  } catch (const std::runtime_error &e) {
    const std::string message = e.what();
    CHECK(message.rfind(prefix, 0) == 0);
    // Something of GLFW's own follows the prefix.
    CHECK(message.size() > prefix.size());
  }
}

TEST_CASE("Window forwards input events to the registered callback") {
  const NullPlatformGlfw glfw;
  REQUIRE(glfw);

  Window window(320, 240, "events");
  GLFWwindow *handle = window.getGLFWWindow();
  const GLFWkeyfun deliverKey = installedKeyCallback(handle);
  REQUIRE(deliverKey != nullptr);

  std::vector<int> keys;
  window.setKeyCallback(
      [&keys](int key, int /*scancode*/, int action, int /*mods*/) -> void {
        if (action == GLFW_PRESS) keys.push_back(key);
      });

  deliverKey(handle, GLFW_KEY_A, 0, GLFW_PRESS, 0);
  deliverKey(handle, GLFW_KEY_B, 0, GLFW_PRESS, 0);
  CHECK(keys == std::vector<int>{GLFW_KEY_A, GLFW_KEY_B});

  // An empty function clears the callback; events are then simply dropped.
  window.setKeyCallback({});
  CHECK_NOTHROW(deliverKey(handle, GLFW_KEY_C, 0, GLFW_PRESS, 0));
  CHECK(keys.size() == 2);
}

TEST_CASE("Window parks an input callback's exception until pollEvents") {
  const NullPlatformGlfw glfw;
  REQUIRE(glfw);

  Window window(320, 240, "throwing callback");
  GLFWwindow *handle = window.getGLFWWindow();
  const GLFWkeyfun deliverKey = installedKeyCallback(handle);
  REQUIRE(deliverKey != nullptr);

  int calls = 0;
  window.setKeyCallback([&calls](int, int, int, int) -> void {
    ++calls;
    throw std::runtime_error("key handler failed");
  });

  // In production the caller of the callback is GLFW — C code. A C++ exception
  // must never unwind into it, so nothing may escape here.
  CHECK_NOTHROW(deliverKey(handle, GLFW_KEY_A, 0, GLFW_PRESS, 0));
  CHECK(calls == 1);

  // While that failure is waiting to be reported, no more input is fed to an
  // application that may have left its state half-updated.
  CHECK_NOTHROW(deliverKey(handle, GLFW_KEY_B, 0, GLFW_PRESS, 0));
  CHECK(calls == 1);

  // It surfaces from the event pump, once GLFW has returned...
  CHECK_THROWS_WITH_AS(window.pollEvents(), "key handler failed",
                       std::runtime_error);
  // ...exactly once.
  CHECK_NOTHROW(window.pollEvents());

  // Afterwards input flows again.
  window.setKeyCallback([&calls](int, int, int, int) -> void { ++calls; });
  deliverKey(handle, GLFW_KEY_C, 0, GLFW_PRESS, 0);
  CHECK(calls == 2);
  CHECK_NOTHROW(window.pollEvents());
}

TEST_CASE("Window leaves the GLFW user pointer to the application") {
  const NullPlatformGlfw glfw;
  REQUIRE(glfw);

  Window window(320, 240, "user pointer");
  GLFWwindow *handle = window.getGLFWWindow();

  // A window has a single user pointer, and Application::getWindow() hands the
  // raw handle out — so the library must not need the pointer for itself.
  CHECK(glfwGetWindowUserPointer(handle) == nullptr);
  int applicationData = 0;
  glfwSetWindowUserPointer(handle, &applicationData);

  // The library's own callbacks keep working with a foreign pointer in place:
  // resize tracking (the null platform applies a resize immediately)...
  REQUIRE_FALSE(window.wasResized());
  glfwSetWindowSize(handle, 400, 300);
  CHECK(window.wasResized());
  CHECK(window.getFramebufferWidth() == 400);
  CHECK(window.getFramebufferHeight() == 300);

  // ...and input routing.
  const GLFWkeyfun deliverKey = installedKeyCallback(handle);
  REQUIRE(deliverKey != nullptr);
  int calls = 0;
  window.setKeyCallback([&calls](int, int, int, int) -> void { ++calls; });
  deliverKey(handle, GLFW_KEY_A, 0, GLFW_PRESS, 0);
  CHECK(calls == 1);

  CHECK(glfwGetWindowUserPointer(handle) == &applicationData);
}

TEST_CASE("each Window receives only its own events") {
  const NullPlatformGlfw glfw;
  REQUIRE(glfw);

  Window first(320, 240, "first");
  int firstCalls = 0;
  first.setKeyCallback(
      [&firstCalls](int, int, int, int) -> void { ++firstCalls; });
  const GLFWkeyfun deliverKey = installedKeyCallback(first.getGLFWWindow());
  REQUIRE(deliverKey != nullptr);

  int secondCalls = 0;
  {
    Window second(320, 240, "second");
    second.setKeyCallback(
        [&secondCalls](int, int, int, int) -> void { ++secondCalls; });

    deliverKey(second.getGLFWWindow(), GLFW_KEY_A, 0, GLFW_PRESS, 0);
    CHECK(firstCalls == 0);
    CHECK(secondCalls == 1);

    deliverKey(first.getGLFWWindow(), GLFW_KEY_A, 0, GLFW_PRESS, 0);
    CHECK(firstCalls == 1);
    CHECK(secondCalls == 1);
  }

  // The first window is unaffected by the second one going away.
  deliverKey(first.getGLFWWindow(), GLFW_KEY_B, 0, GLFW_PRESS, 0);
  CHECK(firstCalls == 2);
  CHECK(secondCalls == 1);
}
