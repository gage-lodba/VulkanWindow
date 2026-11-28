#include "Window.h"

#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>

#include "GlfwError.h"

namespace {

// GLFW callbacks only identify the GLFWwindow. It is mapped back to its Window
// here instead of through the window's user pointer: a window has exactly one,
// and Application::getWindow() hands the raw handle to the application, which
// is entitled to use it. GLFW's window functions (and therefore every access
// to this map) are main-thread-only, so no locking is needed.
auto windowRegistry() -> std::unordered_map<GLFWwindow *, Window *> & {
  static std::unordered_map<GLFWwindow *, Window *> registry;
  return registry;
}

}  // namespace

Window::Window(int width, int height, std::string_view title, bool resizable) {
  initWindow(width, height, title, resizable);
}

Window::~Window() { cleanup(); }

void Window::initWindow(int width, int height, std::string_view title,
                        bool resizable) {
  // Reset hints to defaults so any prior state (e.g. a previous Window in the
  // process leaving GLFW_TRANSPARENT_FRAMEBUFFER set) doesn't leak in.
  glfwDefaultWindowHints();
  glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
  glfwWindowHint(GLFW_RESIZABLE, resizable ? GLFW_TRUE : GLFW_FALSE);
  // Explicit: under Wayland an opaque framebuffer is required for the
  // compositor to honor VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR reliably.
  glfwWindowHint(GLFW_TRANSPARENT_FRAMEBUFFER, GLFW_FALSE);

  // string_view isn't guaranteed null-terminated; copy into a std::string for
  // glfwCreateWindow which takes a C string.
  const std::string titleStr(title);
  // width/height passed to glfwCreateWindow are in window coords; on HiDPI
  // the resulting framebuffer is larger.
  window = glfwCreateWindow(width, height, titleStr.c_str(), nullptr, nullptr);
  if (!window) {
    throw std::runtime_error(
        vkutil::describeGlfwFailure("Failed to create GLFW window"));
  }

  // Register before installing any callback, so a thunk can always resolve the
  // Window. The destructor won't run if this throws, so undo the creation.
  try {
    windowRegistry().emplace(window, this);
  } catch (...) {
    glfwDestroyWindow(window);
    window = nullptr;
    throw;
  }

  // Seed the cached framebuffer dimensions with actual pixel values so HiDPI
  // consumers get correct values before the first resize callback fires.
  glfwGetFramebufferSize(window, &framebufferWidth, &framebufferHeight);

  glfwSetFramebufferSizeCallback(window, framebufferResizeCallback);

  // Install input thunks now, before ImGui's GLFW backend is initialised
  // (ImGui_ImplGlfw_InitForVulkan with install_callbacks=true snapshots the
  // current callbacks and chains them, so our thunks must already be in place
  // for chaining to work). The thunks themselves no-op when no std::function
  // is set, so consumers pay nothing for unused inputs.
  glfwSetKeyCallback(window, keyCallbackThunk);
  glfwSetCursorPosCallback(window, cursorPosCallbackThunk);
  glfwSetMouseButtonCallback(window, mouseButtonCallbackThunk);
  glfwSetScrollCallback(window, scrollCallbackThunk);
  glfwSetCharCallback(window, charCallbackThunk);
}

auto Window::fromGlfw(GLFWwindow *glfwWindow) noexcept -> Window * {
  const auto &registry = windowRegistry();
  const auto it = registry.find(glfwWindow);
  return it != registry.end() ? it->second : nullptr;
}

template <typename Callback, typename... Args>
void Window::dispatch(GLFWwindow *glfwWindow, Callback Window::*member,
                      Args... args) noexcept {
  Window *self = fromGlfw(glfwWindow);
  if (self == nullptr || !(self->*member)) return;
  // A callback already failed during this round of event processing: the app
  // is about to be told (pollEvents() rethrows), so don't feed it more input
  // on top of state it may have left half-updated.
  if (self->pendingCallbackError) return;

  // GLFW is a C library; letting a C++ exception unwind through its frames is
  // undefined behaviour (and, at best, an immediate std::terminate with no
  // cleanup). Park the exception and rethrow it once GLFW has returned.
  try {
    (self->*member)(args...);
  } catch (...) {
    self->pendingCallbackError = std::current_exception();
  }
}

void Window::rethrowPendingCallbackError() {
  if (pendingCallbackError) {
    std::rethrow_exception(std::exchange(pendingCallbackError, nullptr));
  }
}

void Window::framebufferResizeCallback(GLFWwindow *window, int width,
                                       int height) {
  Window *self = fromGlfw(window);
  if (!self) return;
  self->framebufferWidth = width;
  self->framebufferHeight = height;
  self->framebufferResized = true;
}

void Window::keyCallbackThunk(GLFWwindow *window, int key, int scancode,
                              int action, int mods) {
  dispatch(window, &Window::keyCallback, key, scancode, action, mods);
}

void Window::cursorPosCallbackThunk(GLFWwindow *window, double xpos,
                                    double ypos) {
  dispatch(window, &Window::cursorPosCallback, xpos, ypos);
}

void Window::mouseButtonCallbackThunk(GLFWwindow *window, int button,
                                      int action, int mods) {
  dispatch(window, &Window::mouseButtonCallback, button, action, mods);
}

void Window::scrollCallbackThunk(GLFWwindow *window, double xoffset,
                                 double yoffset) {
  dispatch(window, &Window::scrollCallback, xoffset, yoffset);
}

void Window::charCallbackThunk(GLFWwindow *window, unsigned int codepoint) {
  dispatch(window, &Window::charCallback, codepoint);
}

void Window::cleanup() noexcept {
  if (window) {
    // Unregister first: glfwDestroyWindow can still deliver callbacks (focus
    // loss, for one), and they must not reach a Window that is going away.
    windowRegistry().erase(window);
    glfwDestroyWindow(window);
    window = nullptr;
  }
}

auto Window::shouldClose() const noexcept -> bool {
  return glfwWindowShouldClose(window) != 0;
}

void Window::pollEvents() {
  glfwPollEvents();
  rethrowPendingCallbackError();
}

void Window::waitEvents() {
  glfwWaitEvents();
  rethrowPendingCallbackError();
}

void Window::setKeyCallback(KeyCallback callback) {
  keyCallback = std::move(callback);
}

void Window::setCursorPosCallback(CursorPosCallback callback) {
  cursorPosCallback = std::move(callback);
}

void Window::setMouseButtonCallback(MouseButtonCallback callback) {
  mouseButtonCallback = std::move(callback);
}

void Window::setScrollCallback(ScrollCallback callback) {
  scrollCallback = std::move(callback);
}

void Window::setCharCallback(CharCallback callback) {
  charCallback = std::move(callback);
}
