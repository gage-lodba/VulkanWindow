# VulkanWindowShaders.cmake
#
# Provides vulkanwindow_add_shaders() — compile GLSL to SPIR-V with glslc and
# embed it as a C initializer list that C++ can #include, so a binary carries
# its SPIR-V with no runtime file dependency. Available after
# add_subdirectory()/FetchContent of VulkanWindow and after
# find_package(VulkanWindow).

include_guard(GLOBAL)

# Locate glslc once. Honour an explicit VULKANWINDOW_GLSLC, then CMake
# FindVulkan's result (>= 3.19), then PATH / the Vulkan SDK bin dir.
if(NOT VULKANWINDOW_GLSLC)
  if(Vulkan_GLSLC_EXECUTABLE)
    set(VULKANWINDOW_GLSLC "${Vulkan_GLSLC_EXECUTABLE}"
      CACHE FILEPATH "glslc SPIR-V compiler (from the Vulkan SDK)")
  else()
    find_program(VULKANWINDOW_GLSLC
      NAMES glslc
      HINTS "$ENV{VULKAN_SDK}/bin" "$ENV{VULKAN_SDK}/Bin"
      DOC "glslc SPIR-V compiler (from the Vulkan SDK)")
  endif()
endif()

# Cache (global) so the flag is visible in a consumer's directory scope, not
# just inside VulkanWindow's own subdirectory where this module is included.
if(VULKANWINDOW_GLSLC)
  set(VULKANWINDOW_GLSLC_FOUND TRUE CACHE INTERNAL "VulkanWindow: glslc available")
else()
  set(VULKANWINDOW_GLSLC_FOUND FALSE CACHE INTERNAL "VulkanWindow: glslc available")
endif()

# vulkanwindow_add_shaders(<target> <shader>...
#                          [OUTPUT_DIR <dir>]
#                          [FLAGS <glslc-flag>...])
#
# For each GLSL <shader> (stage inferred from its extension by glslc), compile
# it into "<filename>.spv.inc" — a brace-enclosed list of 32-bit SPIR-V words —
# under OUTPUT_DIR (default: a per-target dir in the build tree). Each generated
# file is added to <target> as a build dependency and OUTPUT_DIR is put on the
# target's private include path, so the source can write:
#
#     constexpr uint32_t kSpv[] =
#     #include "shader.vert.spv.inc"
#         ;
#
# FLAGS are passed to glslc verbatim, for every shader in the call — e.g.
# `FLAGS -O -I ${CMAKE_CURRENT_SOURCE_DIR}/shaders -DUSE_FOG=1
# --target-env=vulkan1.2`.
#
# Files a shader pulls in with #include are tracked (glslc -MD), so editing one
# rebuilds the shaders that use it. That needs CMake >= 3.21, the first release
# in which every generator understands add_custom_command(DEPFILE); with older
# CMake only the shader file itself is a dependency.
#
# The generated file is named after the shader's file name alone, because that
# is the name the C++ source #includes. Two shaders with the same file name in
# one call would therefore overwrite each other; that is reported as an error.
# Give them distinct names, or separate calls with their own OUTPUT_DIR.
#
# Requires glslc; errors if it wasn't found. Guard the call with
# if(VULKANWINDOW_GLSLC_FOUND) when a missing compiler should skip rather than
# fail (e.g. an optional example).
function(vulkanwindow_add_shaders target)
  # Key off the cache variable directly — it's global, so this is correct no
  # matter which directory scope the function is called from.
  if(NOT VULKANWINDOW_GLSLC)
    message(FATAL_ERROR
      "vulkanwindow_add_shaders(${target}): glslc not found. Install the "
      "Vulkan SDK (or set -DVULKANWINDOW_GLSLC=/path/to/glslc), or guard the "
      "call with if(VULKANWINDOW_GLSLC_FOUND).")
  endif()

  cmake_parse_arguments(PARSE_ARGV 1 arg "" "OUTPUT_DIR" "FLAGS")
  set(shaders ${arg_UNPARSED_ARGUMENTS})
  if(NOT shaders)
    message(FATAL_ERROR
      "vulkanwindow_add_shaders(${target}): no shader files given.")
  endif()

  set(out_dir "${arg_OUTPUT_DIR}")
  if(NOT out_dir)
    set(out_dir "${CMAKE_CURRENT_BINARY_DIR}/${target}_shaders")
  endif()

  # Reject clashing names up front, before any rule (or policy scope) exists.
  set(seen_names "")
  foreach(shader IN LISTS shaders)
    get_filename_component(shader_name "${shader}" NAME)
    if(shader_name IN_LIST seen_names)
      message(FATAL_ERROR
        "vulkanwindow_add_shaders(${target}): two shaders are named "
        "'${shader_name}'. Both would be written to "
        "${out_dir}/${shader_name}.spv.inc; give them distinct file names, or "
        "use separate calls with different OUTPUT_DIRs.")
    endif()
    list(APPEND seen_names "${shader_name}")
  endforeach()

  # DEPFILE is understood by every generator from CMake 3.21 (Ninja always,
  # Makefiles since 3.20, Visual Studio and Xcode since 3.21). CMP0116 (3.20)
  # makes CMake translate the paths glslc writes — absolute ones — into what
  # Ninja expects; it is set here, locally, because the policy otherwise
  # follows the *calling* project's cmake_minimum_required().
  set(use_depfile OFF)
  if(NOT CMAKE_VERSION VERSION_LESS 3.21)
    set(use_depfile ON)
    cmake_policy(PUSH)
    cmake_policy(SET CMP0116 NEW)
  endif()

  set(generated "")
  foreach(shader IN LISTS shaders)
    get_filename_component(shader_abs "${shader}" ABSOLUTE)
    get_filename_component(shader_name "${shader}" NAME)

    set(out "${out_dir}/${shader_name}.spv.inc")
    set(depfile_args "")
    set(depfile_option "")
    if(use_depfile)
      set(depfile_args -MD -MF "${out}.d")
      set(depfile_option DEPFILE "${out}.d")
    endif()
    add_custom_command(
      OUTPUT "${out}"
      # Ninja pre-creates output dirs; Unix Makefiles / VS generators do not, so
      # make the dir ourselves or glslc -o fails with "cannot open output file".
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${out_dir}"
      COMMAND "${VULKANWINDOW_GLSLC}" -mfmt=c ${arg_FLAGS} ${depfile_args}
              -o "${out}" "${shader_abs}"
      DEPENDS "${shader_abs}"
      ${depfile_option}
      COMMENT "glslc: ${shader_name} -> SPIR-V (embedded)"
      VERBATIM)
    list(APPEND generated "${out}")
  endforeach()

  if(use_depfile)
    cmake_policy(POP)
  endif()

  target_sources(${target} PRIVATE ${generated})
  target_include_directories(${target} PRIVATE "${out_dir}")
endfunction()
