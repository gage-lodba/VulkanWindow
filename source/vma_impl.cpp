// VulkanMemoryAllocator implementation, compiled exactly once — VMA's
// integration docs require VMA_IMPLEMENTATION in a single C++ translation unit.
// Which VMA this is follows the build: the vendored submodule (pinned v3.4.0)
// by default, otherwise the GPUOpen::VulkanMemoryAllocator target the build was
// given (a parent project's, or the find_package()d one under
// VULKANWINDOW_INSTALL).
//
// VMA's defaults are deliberately kept (no VMA_*FUNCTIONS overrides). This
// library always has the Vulkan prototypes available — it calls the loader's
// entry points directly throughout — so VMA binds the linked loader symbols
// statically, and its dynamic path, which starts from the statically bound
// vkGetInstanceProcAddr / vkGetDeviceProcAddr, fills in anything newer.
// VmaAllocatorCreateInfo in VulkanContext supplies
// instance/physicalDevice/device/apiVersion.
//
// Building this library with VK_NO_PROTOTYPES (e.g. to route everything through
// volk) is not supported: VMA's dynamic path would then need those two
// *ProcAddr pointers handed over in VmaAllocatorCreateInfo::pVulkanFunctions,
// which VulkanContext does not do — and the rest of the library needs the
// prototypes regardless.
//
// The clang diagnostics below are suppressed for VMA's own
// header/implementation code only (the C API exposes incomplete nullability
// annotations, and the C++ wrapper stores private fields not every
// configuration uses). Nothing in this project's own code is covered by these
// pragmas.

#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#pragma clang diagnostic ignored "-Wnullability-extension"
#pragma clang diagnostic ignored "-Wunused-private-field"
#endif

#define VMA_IMPLEMENTATION
#include <vk_mem_alloc.h>

#ifdef __clang__
#pragma clang diagnostic pop
#endif
