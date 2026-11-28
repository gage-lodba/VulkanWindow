#pragma once

// Internal helper (not installed): only included from the library's own
// translation units.

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include <string>

namespace vkutil {

/// `what`, followed by GLFW's own description of the calling thread's last
/// error when it recorded one — e.g. "Failed to create GLFW window: Wayland:
/// Failed to connect to display". GLFW reports the reason for a failed call
/// only through its error state, so without this an exception carries no clue
/// about *why* the call failed. Reading the error clears it.
[[nodiscard]] inline auto describeGlfwFailure(std::string what) -> std::string {
  const char *description = nullptr;
  if (glfwGetError(&description) != GLFW_NO_ERROR && description != nullptr) {
    what += ": ";
    what += description;
  }
  return what;
}

}  // namespace vkutil
