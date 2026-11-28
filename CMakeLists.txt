# 3.18, not 3.12: the test build relies on FetchContent_Declare(SOURCE_SUBDIR)
# to skip the doctest subbuild (that option is CMake 3.18+), the vendored
# submodules need more than 3.12 anyway (GLFW 3.16, VulkanMemoryAllocator
# 3.15), and target_link_options()/LINKER: below needs 3.13. Declaring less
# only postpones the failure into one of those subdirectories' configure.
cmake_minimum_required(VERSION 3.18)
project(VulkanWindow VERSION 0.5.0)

# True iff this CMakeLists is the top-level build, not a child of someone
# else's add_subdirectory(). Used to gate settings that should only affect
# stand-alone builds — never the parent project.
set(VULKANWINDOW_IS_TOP_LEVEL OFF)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  set(VULKANWINDOW_IS_TOP_LEVEL ON)
endif()

if(VULKANWINDOW_IS_TOP_LEVEL)
  # Always emit compile_commands.json for clangd/clang-tidy. Top-level only
  # so we don't override a consuming project's tooling preference.
  set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

  # Default to Release on single-config generators when no build type is
  # given. Top-level only so we never force a build type on the parent.
  if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
  endif()
endif()

# Project options
option(VULKANWINDOW_BUILD_DEMO
  "Build the VulkanWindow demo executable"
  ${VULKANWINDOW_IS_TOP_LEVEL})
option(VULKANWINDOW_BUILD_EXAMPLES
  "Build the example executables (needs glslc from the Vulkan SDK)"
  ${VULKANWINDOW_IS_TOP_LEVEL})
option(VULKANWINDOW_BEST_PRACTICES
  "Add Vulkan best-practices checks whenever validation is active"
  OFF)
# Off by default (even top-level) because the test target fetches doctest via
# FetchContent — we don't want to force a network dependency on an ordinary
# build. CI turns it on explicitly. Always off for consumers.
option(VULKANWINDOW_BUILD_TESTS
  "Build the unit tests (fetches doctest via FetchContent). Requires CMake >= 3.18."
  OFF)
# When ON, install rules are emitted AND glfw3 / VulkanMemoryAllocator are
# resolved via find_package instead of their vendored submodules. Dear ImGui is
# the exception: there is no system-package contract for it here, so the
# bundled target is still compiled from deps/ImGui and installed with the
# package. Off by default because the bundled-submodule build is the
# dev-friendly default; installation is a vcpkg/Conan/system-packager concern.
option(VULKANWINDOW_INSTALL
  "Generate install rules. Requires find_package(glfw3, VulkanMemoryAllocator); Dear ImGui is still built from deps/ImGui."
  OFF)
# Turns the project's own strict warning set (see
# vulkanwindow_apply_project_warnings below) into hard errors: -Werror with
# GCC/Clang, /WX with MSVC. OFF by default so a plain checkout builds on a
# newer compiler without forcing unrelated warning churn; CI enables it.
option(VULKANWINDOW_WARNINGS_AS_ERRORS
  "Treat the project's own compiler warnings (strict warning set) as errors"
  OFF)

# ---- Project warning / language policy -------------------------------------
#
# Applied to every target this project defines — library, demo, examples,
# tests — and to nothing else:
#   * PRIVATE compile options, so consumers of VulkanWindow::VulkanWindow do
#     not inherit warning flags or -Werror;
#   * third-party code (deps/GLFW, deps/ImGui, deps/VulkanMemoryAllocator) is
#     not passed through this helper, and the bundled ImGui include
#     directories are marked SYSTEM, so third-party headers included from our
#     translation units don't emit warnings under our strict set;
#   * CXX_EXTENSIONS OFF keeps the project on strict ISO C++20
#     (-std=c++20, not gnu++20).
function(vulkanwindow_apply_project_warnings target)
  # Strict ISO C++20 for the project's own targets: -std=c++20, never gnu++20
  # (CXX_EXTENSIONS OFF). CXX_STANDARD is stated explicitly so the compiler
  # flag is emitted deterministically instead of depending on the compiler's
  # default standard, and REQUIRED so an old toolchain fails loudly.
  set_target_properties(${target} PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF)

  if(MSVC)
    # /W4 is the baseline warning level; /WX is the opt-in error upgrade.
    # /utf-8: the sources are UTF-8 (comments, and a few string literals such
    # as window titles, contain non-ASCII characters). Without it MSVC decodes
    # them in the machine's ANSI code page, which on a non-Western locale
    # misreads those bytes — warning C4819 at best (an error under /WX), a
    # mangled literal at worst. It also makes narrow string literals UTF-8 at
    # run time, which is what GLFW expects for window titles.
    target_compile_options(${target} PRIVATE /W4 /utf-8)
    if(VULKANWINDOW_WARNINGS_AS_ERRORS)
      target_compile_options(${target} PRIVATE /WX)
    endif()
  else()
    target_compile_options(${target} PRIVATE
      # Baseline.
      -Wall
      -Wextra
      -Wpedantic
      # Curated strict set: conversions, casts, object lifetime, formatting,
      # and switch/override mistakes that a C++20 scaffold should not ship.
      -Wconversion
      -Wsign-conversion
      -Wold-style-cast
      -Wnon-virtual-dtor
      -Wcast-align
      -Wnull-dereference
      -Wformat=2
      -Wimplicit-fallthrough
      -Woverloaded-virtual)
    if(VULKANWINDOW_WARNINGS_AS_ERRORS)
      target_compile_options(${target} PRIVATE -Werror)
    endif()
  endif()
endfunction()

# Vulkan
find_package(Vulkan REQUIRED)

# Shader helper: defines vulkanwindow_add_shaders() and locates glslc. Made
# available to consumers via add_subdirectory/FetchContent (CMake functions are
# global once defined) and via the installed package config below.
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/VulkanWindowShaders.cmake")

# VulkanMemoryAllocator — when install is ON, require a system/find_package
# version so the export set can reference it cleanly. Otherwise, fall back to
# the vendored submodule (which doesn't ship its own install rules in a way
# our export can consume).
if(VULKANWINDOW_INSTALL)
  if(NOT TARGET GPUOpen::VulkanMemoryAllocator)
    find_package(VulkanMemoryAllocator CONFIG REQUIRED)
  endif()
elseif(NOT TARGET GPUOpen::VulkanMemoryAllocator)
  add_subdirectory(deps/VulkanMemoryAllocator)
endif()

# GLFW — same story. With install ON we require find_package(glfw3); without,
# we use the submodule. We only seed our preferred GLFW cache defaults when
# GLFW isn't already a target *and* the values aren't already cached.
#
# 3.4 is the floor: the null-platform window tests use GLFW_PLATFORM_NULL,
# glfwGetPlatform() and glfwPlatformSupported(), all introduced there, and the
# library's own sources are written against the vendored 3.5.1. An unversioned
# find_package() would accept a 3.3 package and fail only when the tests are
# switched on.
if(VULKANWINDOW_INSTALL)
  if(NOT TARGET glfw)
    find_package(glfw3 3.4 CONFIG REQUIRED)
  endif()
elseif(NOT TARGET glfw)
  set(GLFW_BUILD_DOCS OFF CACHE BOOL "")
  set(GLFW_BUILD_TESTS OFF CACHE BOOL "")
  set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "")
  set(GLFW_INSTALL OFF CACHE BOOL "")
  add_subdirectory(deps/GLFW)
endif()

# ImGui — compiled as a separate static library so a parent project that
# already brings its own ImGui (own add_library, FetchContent, etc.) can
# provide it instead of getting duplicate-symbol link errors. If the parent
# defines an `imgui` target before add_subdirectory'ing us, that target is
# used as-is and must include the Vulkan and GLFW backends compatible with our
# renderer. The hard floor is Dear ImGui 1.92.8: ImGuiManager.cpp needs
# `PipelineInfoMain` (introduced in 1.92.4) and
# `IMGUI_IMPL_VULKAN_MINIMUM_SAMPLED_IMAGE_POOL_SIZE` (introduced in 1.92.8,
# where the Vulkan backend split combined-image-sampler descriptors into
# separate sampled-image + sampler descriptors). Docking requires a
# docking-branch build (IMGUI_HAS_DOCK).
#
# VULKANWINDOW_OWNS_IMGUI records whether we created that target ourselves.
# Only a target this project defined may be installed/exported — a parent's
# imported or ALIAS target cannot — so the install rules and the PUBLIC link
# below are both gated on it.
set(VULKANWINDOW_OWNS_IMGUI OFF)
if(NOT TARGET imgui)
  set(VULKANWINDOW_OWNS_IMGUI ON)
  add_library(imgui STATIC
    deps/ImGui/imgui.cpp
    deps/ImGui/imgui.h
    deps/ImGui/imgui_draw.cpp
    deps/ImGui/imgui_internal.h
    deps/ImGui/imgui_tables.cpp
    deps/ImGui/imgui_widgets.cpp
    # imgui_demo.cpp is intentionally excluded
    deps/ImGui/backends/imgui_impl_vulkan.cpp
    deps/ImGui/backends/imgui_impl_vulkan.h
    deps/ImGui/backends/imgui_impl_glfw.cpp
    deps/ImGui/backends/imgui_impl_glfw.h
    # std::string overloads for InputText etc. Compiled in (and its dir put on
    # the include path below) so consumers can `#include "imgui_stdlib.h"`
    # without reaching into the nested submodule path themselves.
    deps/ImGui/misc/cpp/imgui_stdlib.cpp
    deps/ImGui/misc/cpp/imgui_stdlib.h)
  # SYSTEM: the bundled ImGui is third-party code. Marking its include dirs as
  # system means our strict warning set (in particular -Wold-style-cast and the
  # conversion warnings) is not applied to the ImGui headers that our own
  # translation units include; diagnostics from our TUs stay actionable.
  # This is also exported to consumers through the build/install interfaces,
  # which is desirable for the same reason.
  target_include_directories(imgui SYSTEM PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/deps/ImGui>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/deps/ImGui/backends>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/deps/ImGui/misc/cpp>
    $<INSTALL_INTERFACE:include/VulkanWindow/imgui>
    $<INSTALL_INTERFACE:include/VulkanWindow/imgui/backends>
    $<INSTALL_INTERFACE:include/VulkanWindow/imgui/misc/cpp>)
  # Backends need GLFW headers and Vulkan; pinning these PUBLIC means
  # consumers linking imgui get the transitive deps for free.
  target_link_libraries(imgui PUBLIC glfw Vulkan::Vulkan)
  # The target keeps its conventional name (`imgui`, exported as
  # VulkanWindow::imgui), but the archive on disk does not: a bare libimgui.a /
  # imgui.lib installed into a shared prefix collides with any other package
  # that ships Dear ImGui there (distro and vcpkg packages use exactly that
  # name), and this build is specific to us anyway — fixed backends, our
  # imconfig. Consumers link the target, so the file name is not part of the
  # interface.
  set_target_properties(imgui PROPERTIES OUTPUT_NAME VulkanWindow_imgui)
endif()

# A parent-supplied imgui cannot be exported: install(TARGETS) rejects imported
# and ALIAS targets, and a normal target defined by the parent is not in our
# export set (CMake fails at generate time, or worse: our install rules would
# silently skip the imgui archive, headers and link dependency). Fail with an
# actionable message instead of producing an incomplete package.
if(VULKANWINDOW_INSTALL AND NOT VULKANWINDOW_OWNS_IMGUI)
  message(FATAL_ERROR
    "VULKANWINDOW_INSTALL=ON requires VulkanWindow to build its bundled Dear "
    "ImGui: an `imgui` target already exists in this build, so the generated "
    "VulkanWindow package would be incomplete (no imgui archive, headers or "
    "link dependency). Link the parent's imgui target directly and keep "
    "VULKANWINDOW_INSTALL=OFF, or remove the parent's imgui target before "
    "add_subdirectory'ing VulkanWindow so the bundled copy is used.")
endif()

# Library sources
set(lib_sources
  source/Application.cpp
  source/Application.h
  source/GlfwError.h
  source/ImGuiManager.cpp
  source/ImGuiManager.h
  source/PipelineCacheStore.cpp
  source/PipelineCacheStore.h
  source/VulkanDescriptors.cpp
  source/VulkanDescriptors.h
  source/Swapchain.cpp
  source/Swapchain.h
  source/SwapchainRecreateInfo.h
  source/UserInterface.cpp
  source/UserInterface.h
  source/VulkanContext.cpp
  source/VulkanContext.h
  source/VulkanRenderer.cpp
  source/VulkanRenderer.h
  source/VulkanResources.cpp
  source/VulkanResources.h
  source/VulkanSelectors.cpp
  source/VulkanSelectors.h
  source/VulkanUtils.cpp
  source/VulkanUtils.h
  source/Window.cpp
  source/Window.h
  source/vma_impl.cpp)

# Static library target. The target is named `VulkanWindow`; consumers
# should reference it via the namespaced alias `VulkanWindow::VulkanWindow`
# so the same call site works whether the lib was pulled in via
# add_subdirectory, FetchContent, or an installed package
# (VULKANWINDOW_INSTALL=ON).
add_library(VulkanWindow STATIC)
add_library(VulkanWindow::VulkanWindow ALIAS VulkanWindow)

target_sources(VulkanWindow PRIVATE ${lib_sources})
# Wrap source paths in BUILD_INTERFACE so they apply to in-tree consumers
# but not to any future install() of this target — installed consumers
# would get a relative include path instead of one referencing this
# build-tree's absolute paths. ImGui include dirs propagate transitively
# from the `imgui` target via the PUBLIC link below.
target_include_directories(VulkanWindow PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/source>
  $<INSTALL_INTERFACE:include/VulkanWindow>)
# Treat the VMA headers as SYSTEM so third-party code doesn't emit warnings
# under our strict set (the vendored target is not IMPORTED, so CMake would
# otherwise pass its include directory with a plain -I).
#
# The directories are taken from whichever GPUOpen::VulkanMemoryAllocator target
# is actually in use — the vendored submodule, a parent project's target, or
# the find_package()d one under VULKANWINDOW_INSTALL — never from a hard-coded
# deps/ path. Hard-coding it made every build compile vma_impl.cpp against the
# submodule's header whenever the submodule happened to be checked out, even
# when a different VMA had been selected: the library then carried one VMA
# version while its consumers were handed the headers of another.
target_include_directories(VulkanWindow SYSTEM PUBLIC
  $<BUILD_INTERFACE:$<TARGET_PROPERTY:GPUOpen::VulkanMemoryAllocator,INTERFACE_INCLUDE_DIRECTORIES>>)
# imgui is named plainly only when we created the target: then it is part of
# our export set and installed consumers must link it. A parent-supplied imgui
# is build-tree-only for us — naming it in the install interface would make
# install(EXPORT) demand a target that is not in any export set, and an ALIAS
# target cannot be named there at all.
if(VULKANWINDOW_OWNS_IMGUI)
  set(VULKANWINDOW_IMGUI_LINK imgui)
else()
  set(VULKANWINDOW_IMGUI_LINK "$<BUILD_INTERFACE:imgui>")
endif()
target_link_libraries(VulkanWindow PUBLIC
  glfw
  Vulkan::Vulkan
  GPUOpen::VulkanMemoryAllocator
  ${VULKANWINDOW_IMGUI_LINK})
# Require C++20 at the target level so consumers inherit the requirement
# without us forcing CMAKE_CXX_STANDARD on the parent project.
target_compile_features(VulkanWindow PUBLIC cxx_std_20)

# Strict project warnings + optional warnings-as-errors (see the helper above).
# PRIVATE, so nothing here leaks into consumers of VulkanWindow::VulkanWindow.
vulkanwindow_apply_project_warnings(VulkanWindow)

# Optional best-practices validation (read by VulkanRenderer.h to request
# VK_VALIDATION_FEATURE_ENABLE_BEST_PRACTICES_EXT whenever validation is on).
if(VULKANWINDOW_BEST_PRACTICES)
  target_compile_definitions(VulkanWindow PRIVATE VULKAN_WINDOW_BEST_PRACTICES)
endif()

if(VULKANWINDOW_BUILD_DEMO)
  # Demo executable. Target name is VulkanWindowDemo so it doesn't collide
  # with the library; OUTPUT_NAME keeps the produced binary file named
  # VulkanWindow(.exe) so existing tooling (CI, packaging) still finds it.
  add_executable(VulkanWindowDemo source/main.cpp)
  set_target_properties(VulkanWindowDemo PROPERTIES OUTPUT_NAME VulkanWindow)
  target_link_libraries(VulkanWindowDemo PRIVATE VulkanWindow::VulkanWindow)
  vulkanwindow_apply_project_warnings(VulkanWindowDemo)

  # Hide console window in release builds on Windows
  if(WIN32)
    set_property(TARGET VulkanWindowDemo PROPERTY WIN32_EXECUTABLE $<NOT:$<CONFIG:Debug>>)
    if(NOT MINGW)
      target_link_options(VulkanWindowDemo PRIVATE $<$<NOT:$<CONFIG:Debug>>:LINKER:/ENTRY:mainCRTStartup>)
    endif()
  endif()
endif()

# Example executables (top-level builds only by default). Each example is
# self-contained under examples/; the triangle one compiles its GLSL via glslc
# and skips itself gracefully when glslc isn't available.
if(VULKANWINDOW_BUILD_EXAMPLES)
  add_subdirectory(examples/triangle)
  add_subdirectory(examples/textured_quad)
  # The examples' own CMakeLists keep their baseline warning level; apply the
  # project-wide strict set here (guarded because either example skips itself
  # when glslc is missing).
  if(TARGET VulkanWindowTriangle)
    vulkanwindow_apply_project_warnings(VulkanWindowTriangle)
  endif()
  if(TARGET VulkanWindowTexturedQuad)
    vulkanwindow_apply_project_warnings(VulkanWindowTexturedQuad)
  endif()
endif()

# Unit tests (off by default; see VULKANWINDOW_BUILD_TESTS above). enable_testing
# must be called in this top-level scope for `ctest` to discover the tests.
if(VULKANWINDOW_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
  if(TARGET VulkanWindowTests)
    vulkanwindow_apply_project_warnings(VulkanWindowTests)
    # doctest (third-party test framework) uses __COUNTER__ in its macros and
    # includes <ciso646>, which libstdc++ >= 16 marks with a #warning. Clang >= 22
    # reports those as -Wc2y-extensions / -W#warnings, which -Werror would turn
    # into failures from third-party code. Suppress exactly those two diagnostics
    # on the test target when using an upstream Clang new enough to emit them;
    # GCC, older Clang, and AppleClang do not. The library/demo/example targets
    # keep the full strict set.
    if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang"
       AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 22)
      target_compile_options(VulkanWindowTests PRIVATE
        -Wno-c2y-extensions
        "-Wno-#warnings")
    endif()
  endif()
  if(TARGET VulkanWindowSwapchainRecreation)
    vulkanwindow_apply_project_warnings(VulkanWindowSwapchainRecreation)
  endif()
endif()

# ---- Install / export -------------------------------------------------------
#
# When VULKANWINDOW_INSTALL is ON, generate install rules that lay out the
# project as a findable CMake package:
#
#   <prefix>/include/VulkanWindow/*.h          public headers
#   <prefix>/include/VulkanWindow/imgui/...    Dear ImGui headers (bundled)
#   <prefix>/lib/libVulkanWindow.a             static library
#   <prefix>/lib/libVulkanWindow_imgui.a       bundled imgui static library
#                                              (only when we created the imgui
#                                              target — VULKANWINDOW_OWNS_IMGUI)
#   <prefix>/lib/cmake/VulkanWindow/...        package config files
#
# Consumers do `find_package(VulkanWindow CONFIG REQUIRED)` and link
# `VulkanWindow::VulkanWindow`. The exported config calls find_dependency for
# Vulkan, glfw3, and VulkanMemoryAllocator — those must be findable on the
# consumer's CMAKE_PREFIX_PATH (typically supplied by vcpkg/Conan or system
# packages). GLFW and VMA are NOT installed by us, since they're third-party
# submodules with their own versioning. Dear ImGui is the exception: it has no
# system-package contract here, so the bundled static library and headers are
# built from deps/ImGui and installed with this package (the ImGui submodule is
# therefore still required to produce an install tree). A parent-supplied
# `imgui` target is rejected at configure time above, because only a target
# this project owns can be exported into the package.
if(VULKANWINDOW_INSTALL)
  include(GNUInstallDirs)
  include(CMakePackageConfigHelpers)

  set(VULKANWINDOW_CMAKE_DIR "${CMAKE_INSTALL_LIBDIR}/cmake/VulkanWindow")

  install(TARGETS VulkanWindow
    EXPORT VulkanWindowTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/VulkanWindow)

  # imgui is a separate target (it has its own headers) but lives in the same
  # export set so a single find_package call brings both in. With INSTALL=ON the
  # configure-time guard above has already established that we own the target
  # (a parent-supplied imgui would make the package incomplete), so this is the
  # bundled target this project defined and is ours to export.
  if(VULKANWINDOW_OWNS_IMGUI)
    install(TARGETS imgui
      EXPORT VulkanWindowTargets
      ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
      LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
  endif()

  # Public headers — only the .h files from source/. .cpp files don't ship.
  # Explicitly listed rather than globbed via
  # `install(DIRECTORY source/ ... FILES_MATCHING PATTERN "*.h")`, which would
  # also publish internals. Note PipelineCacheStore.h is included by
  # VulkanContext.h, so it is part of the public surface even though consumers
  # rarely name it directly.
  install(FILES
    source/Application.h
    source/PipelineCacheStore.h
    source/RendererTypes.h
    source/Swapchain.h
    source/SwapchainRecreateInfo.h
    source/UserInterface.h
    source/VulkanContext.h
    source/VulkanDescriptors.h
    source/VulkanResources.h
    source/VulkanSelectors.h
    source/VulkanUtils.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/VulkanWindow)

  # Dear ImGui headers (matching the INSTALL_INTERFACE paths above): exactly
  # the headers of what the bundled archive contains.
  #
  # Core headers are the top-level deps/ImGui/*.h (imgui.h, imconfig.h,
  # imgui_internal.h, imstb_*.h) — matched by pattern so a header a future
  # ImGui adds next to them ships too, with every subdirectory excluded.
  # deps/ImGui/examples/ in particular carries its own copies of glfw3.h and
  # friends, which must never land in an installed prefix.
  install(DIRECTORY deps/ImGui/
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/VulkanWindow/imgui
    FILES_MATCHING
      PATTERN "*.h"
      PATTERN ".github" EXCLUDE
      PATTERN "backends" EXCLUDE
      PATTERN "docs" EXCLUDE
      PATTERN "examples" EXCLUDE
      PATTERN "misc" EXCLUDE)
  # Backends and extras are listed one by one: only the GLFW and Vulkan
  # backends and imgui_stdlib are compiled into the archive. deps/ImGui ships
  # some twenty other backend headers (DirectX, SDL, Metal, ...) whose
  # implementations are not in it, so installing those would advertise
  # functions that fail to link.
  install(FILES
    deps/ImGui/backends/imgui_impl_glfw.h
    deps/ImGui/backends/imgui_impl_vulkan.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/VulkanWindow/imgui/backends)
  install(FILES
    deps/ImGui/misc/cpp/imgui_stdlib.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/VulkanWindow/imgui/misc/cpp)

  # Export the targets into a file the consumer will include.
  install(EXPORT VulkanWindowTargets
    FILE VulkanWindowTargets.cmake
    NAMESPACE VulkanWindow::
    DESTINATION ${VULKANWINDOW_CMAKE_DIR})

  # Generate the version + config files from templates in cmake/.
  configure_package_config_file(
    cmake/VulkanWindowConfig.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/VulkanWindowConfig.cmake"
    INSTALL_DESTINATION ${VULKANWINDOW_CMAKE_DIR})

  write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/VulkanWindowConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion)

  install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/VulkanWindowConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/VulkanWindowConfigVersion.cmake"
    # The shader helper, included by VulkanWindowConfig.cmake, so
    # vulkanwindow_add_shaders() is available to installed-package consumers too.
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/VulkanWindowShaders.cmake"
    DESTINATION ${VULKANWINDOW_CMAKE_DIR})
endif()
