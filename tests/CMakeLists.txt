# Unit tests for the library. doctest is fetched only here, so it never
# touches a consumer build.
#
# Most tests are pure-logic (no Vulkan instance / device / window); the GPU-
# resource tests (test_resources.cpp, test_descriptors.cpp, test_utils_gpu.cpp)
# need a Vulkan ICD at runtime and self-skip when none is present. In CI, the
# linux job installs mesa-vulkan-drivers (lavapipe) and sets VK_ICD_FILENAMES so
# those tests run against the software ICD.
#
# test_window.cpp and test_imgui_manager.cpp exercise the window and ImGui
# plumbing without a display: the former on GLFW's null platform, the latter on
# an ImGui context whose backends are never initialised. They run anywhere.

# Both test programs need GLFW 3.4, the release that introduced runtime
# platform selection: test_window.cpp runs on the null platform, and
# test_swapchain_recreation.cpp picks and queries the platform at run time
# (GLFW_PLATFORM init hint, glfwPlatformSupported(), glfwGetPlatform()). The
# library itself still builds against 3.3 — that is what Ubuntu 24.04 ships and
# what the install-mode consumer job uses — so requiring 3.4 at the top level
# would break that path. Fail here instead, only when the tests are actually
# enabled against an older find_package()d GLFW, rather than with compile
# errors deep inside those two files. The check covers this whole directory, so
# keep it ahead of both targets. The vendored submodule is 3.5.1 and is not
# found through find_package(), so glfw3_VERSION is unset there and the check
# is skipped.
if(DEFINED glfw3_VERSION AND glfw3_VERSION VERSION_LESS 3.4)
  message(FATAL_ERROR
    "The VulkanWindow tests need GLFW >= 3.4, but found ${glfw3_VERSION} "
    "(glfw3_DIR=${glfw3_DIR}): test_window.cpp and "
    "test_swapchain_recreation.cpp use GLFW 3.4's runtime platform "
    "selection. Point glfw3_DIR at a GLFW >= 3.4 package (it is cached, so "
    "changing CMAKE_PREFIX_PATH alone keeps finding this one), use the "
    "bundled deps/GLFW (-DVULKANWINDOW_INSTALL=OFF, with no glfw target "
    "supplied by a parent project), or configure with "
    "-DVULKANWINDOW_BUILD_TESTS=OFF.")
endif()

include(FetchContent)
FetchContent_Declare(
  doctest
  GIT_REPOSITORY https://github.com/doctest/doctest.git
  GIT_TAG v2.4.11
  # doctest is header-only; its bundled CMakeLists declares an ancient
  # cmake_minimum_required that modern CMake rejects. Point SOURCE_SUBDIR at a
  # path with no CMakeLists.txt so MakeAvailable downloads the source but skips
  # add_subdirectory — we wrap the header in our own interface target below.
  SOURCE_SUBDIR do-not-configure)
FetchContent_MakeAvailable(doctest)

add_library(doctest INTERFACE)
add_library(doctest::doctest ALIAS doctest)
# The header is at <doctest/doctest.h> relative to the repo root. SYSTEM: doctest
# is third-party code, so its headers must not leak diagnostics into our TUs
# under the project's strict warning set (-Wall -Wextra -Wpedantic + curated
# strict flags + -Werror). Our own test sources keep the full strict set.
target_include_directories(doctest SYSTEM INTERFACE ${doctest_SOURCE_DIR})

add_executable(VulkanWindowTests
  test_main.cpp
  test_utils.cpp
  test_selectors.cpp
  test_pipeline_cache_store.cpp
  test_resources.cpp
  test_descriptors.cpp
  test_utils_gpu.cpp
  test_window.cpp
  test_imgui_manager.cpp)

# Link the library to reach its headers + the functions under test. Its
# transitive deps (Vulkan, GLFW, VMA, imgui) come along with it. None of the
# tests needs a display; the GPU-resource ones need a Vulkan ICD at run time
# and skip themselves when there is none (see the header comment above).
target_link_libraries(VulkanWindowTests PRIVATE
  VulkanWindow::VulkanWindow
  doctest::doctest)
# So that #include "test_fixture.h" resolves from within test TUs.
target_include_directories(VulkanWindowTests PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR})

add_test(NAME VulkanWindowUnitTests COMMAND VulkanWindowTests)

# Swap-chain-recreation smoke binary (B1 regression). It needs a real
# window/display and the full GPU path, so it is deliberately NOT registered
# with ctest: the smoke CI job runs the binary directly in a Debug build with
# VULKANWINDOW_MAX_FRAMES=40 and VULKANWINDOW_VALIDATION_ABORT=1 and expects
# "recreation smoke OK" on stdout plus a zero exit status.
add_executable(VulkanWindowSwapchainRecreation
  test_swapchain_recreation.cpp)

target_link_libraries(VulkanWindowSwapchainRecreation PRIVATE
  VulkanWindow::VulkanWindow)
