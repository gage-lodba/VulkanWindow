#include "VulkanContext.h"

#include <vk_mem_alloc.h>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "GlfwError.h"
#include "PipelineCacheStore.h"
#include "VulkanSelectors.h"
#include "VulkanUtils.h"

using vkutil::querySwapChainSupport;
using vkutil::vkCheck;

namespace {

auto createDebugUtilsMessengerEXT(
    VkInstance instance, const VkDebugUtilsMessengerCreateInfoEXT *pCreateInfo,
    VkDebugUtilsMessengerEXT *pDebugMessenger) -> VkResult {
  auto func = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
      vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
  if (func != nullptr) {
    return func(instance, pCreateInfo, nullptr, pDebugMessenger);
  }
  return VK_ERROR_EXTENSION_NOT_PRESENT;
}

void destroyDebugUtilsMessengerEXT(VkInstance instance,
                                   VkDebugUtilsMessengerEXT debugMessenger) {
  auto func = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
      vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
  if (func != nullptr) {
    func(instance, debugMessenger, nullptr);
  }
}

// Vulkan ABI callback — VKAPI_ATTR/VKAPI_CALL don't combine cleanly with
// trailing-return syntax, so suppress the modernize check on the signature.
VKAPI_ATTR VkBool32 VKAPI_CALL
// NOLINTNEXTLINE(modernize-use-trailing-return-type)
debugCallback(VkDebugUtilsMessageSeverityFlagBitsEXT messageSeverity,
              VkDebugUtilsMessageTypeFlagsEXT /*messageType*/,
              const VkDebugUtilsMessengerCallbackDataEXT *pCallbackData,
              void * /*pUserData*/) {
  if (messageSeverity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
    std::cerr << "Validation layer: " << pCallbackData->pMessage << '\n';
  }

  // Opt-in for headless / CI runs: abort the process on any error-severity
  // message (real spec violations and synchronization-validation hazards) so a
  // validation failure surfaces as a non-zero exit. Best-practices and other
  // warnings are WARNING severity and never abort. Resolved once; disabled
  // unless VULKANWINDOW_VALIDATION_ABORT is set to a non-empty, non-"0" value.
  static const bool abortOnError = []() -> bool {
    const char *env = std::getenv("VULKANWINDOW_VALIDATION_ABORT");
    return env != nullptr && env[0] != '\0' && env[0] != '0';
  }();
  if (abortOnError &&
      (messageSeverity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0) {
    std::cerr << "Aborting: Vulkan validation error and "
                 "VULKANWINDOW_VALIDATION_ABORT is set.\n";
    std::abort();
  }

  return VK_FALSE;
}

// Resolve ValidationMode to a yes/no once, at construction. `Default` defers
// to VULKANWINDOW_VALIDATION when that is set to a non-empty value ("0"
// disables, anything else enables) and otherwise to how this library was
// compiled: on in a Debug build, off when NDEBUG is defined. Deciding this at
// run time — rather than baking NDEBUG into the class — is what lets an
// installed Release build of the library still be run under validation.
auto resolveValidationRequested(ValidationMode mode) -> bool {
  switch (mode) {
    case ValidationMode::Enabled:
      return true;
    case ValidationMode::Disabled:
      return false;
    case ValidationMode::Default:
      break;
  }

  if (const char *env = std::getenv("VULKANWINDOW_VALIDATION");
      env != nullptr && env[0] != '\0') {
    return env[0] != '0';
  }
#ifdef NDEBUG
  return false;
#else
  return true;
#endif
}

void fillDebugMessengerCreateInfo(VkDebugUtilsMessengerCreateInfoEXT &info) {
  info = {};
  info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
  // Verbose/info aren't requested — debugCallback only prints >= warning.
  info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                         VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
  info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                     VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                     VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
  info.pfnUserCallback = debugCallback;
}

}  // namespace

VulkanContext::VulkanContext(GLFWwindow *window,
                             bool enableBestPracticesValidation,
                             std::string_view appName,
                             ValidationMode validation)
    : cacheName(vkutil::sanitizeCacheName(appName)),
      pipelineCacheFile(vkutil::defaultPipelineCachePath(cacheName)),
      applicationName(appName),
      validationRequested(resolveValidationRequested(validation)) {
  try {
    createInstance(enableBestPracticesValidation);
    setupDebugMessenger();
    createSurface(window);
    pickPhysicalDevice();
    createLogicalDevice();
    createAllocator();
    createPipelineCache();
  } catch (...) {
    cleanup();
    throw;
  }
}

VulkanContext::~VulkanContext() { cleanup(); }

auto VulkanContext::checkValidationLayerSupport() const -> bool {
  uint32_t layerCount = 0;
  vkEnumerateInstanceLayerProperties(&layerCount, nullptr);

  std::vector<VkLayerProperties> availableLayers(layerCount);
  vkEnumerateInstanceLayerProperties(&layerCount, availableLayers.data());

  for (const char *layerName : validationLayers) {
    bool layerFound = false;

    for (const auto &layerProperties : availableLayers) {
      if (std::string_view(layerName) == layerProperties.layerName) {
        layerFound = true;
        break;
      }
    }

    if (!layerFound) {
      return false;
    }
  }

  return true;
}

void VulkanContext::createInstance(bool enableBestPracticesValidationArg) {
  // Decide once whether validation will actually be used. If it was requested
  // but the system doesn't have VK_LAYER_KHRONOS_validation installed, warn
  // and continue without it instead of fatally exiting.
  validationLayersActive = validationRequested;
  if (validationRequested && !checkValidationLayerSupport()) {
    std::cerr << "Warning: VK_LAYER_KHRONOS_validation not available; "
                 "running without validation. Install your distro's Vulkan "
                 "validation-layer package to enable it.\n";
    validationLayersActive = false;
  }

  // VK_EXT_validation_features is provided by the validation layer. Per spec,
  // chaining VkValidationFeaturesEXT into pNext requires the extension to be
  // explicitly enabled. Probe the layer's extensions once.
  validationFeaturesAvailable = false;
  if (validationLayersActive) {
    uint32_t extCount = 0;
    vkEnumerateInstanceExtensionProperties(validationLayers[0], &extCount,
                                           nullptr);
    std::vector<VkExtensionProperties> layerExts(extCount);
    vkEnumerateInstanceExtensionProperties(validationLayers[0], &extCount,
                                           layerExts.data());
    for (const auto &e : layerExts) {
      if (std::string_view(e.extensionName) ==
          VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME) {
        validationFeaturesAvailable = true;
        break;
      }
    }
    if (!validationFeaturesAvailable) {
      // Both synchronization validation (always enabled when available) and
      // best-practices (compile-time opt-in) are routed through
      // VK_EXT_validation_features. If the layer doesn't expose it, both are
      // silently dropped — warn so the loss is visible at startup.
      std::cerr
          << "Warning: VK_EXT_validation_features not exposed by the installed "
             "validation layer; synchronization validation"
          << (enableBestPracticesValidationArg
                  ? " and best-practices validation"
                  : "")
          << " will not be enabled.\n";
    }
  }

  VkApplicationInfo appInfo{};
  appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
  // Surface the consumer's app name to the driver (applicationName is the
  // unsanitised constructor argument, stable for this object's lifetime).
  appInfo.pApplicationName = applicationName.c_str();
  appInfo.applicationVersion = VK_MAKE_API_VERSION(0, 1, 0, 0);
  appInfo.pEngineName = "VulkanWindow";
  appInfo.engineVersion = VK_MAKE_API_VERSION(0, 1, 0, 0);

  // Request the highest API the loader supports, capped at 1.3. On a Vulkan
  // 1.0 loader vkEnumerateInstanceVersion isn't exported, so fall back to 1.0.
  uint32_t loaderVersion = VK_API_VERSION_1_0;
  auto enumerateInstanceVersion =
      reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
          vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceVersion"));
  if (enumerateInstanceVersion != nullptr) {
    enumerateInstanceVersion(&loaderVersion);
  }
  appInfo.apiVersion = std::min(loaderVersion, VK_API_VERSION_1_3);
  instanceApiVersion = appInfo.apiVersion;

  // Probe for VK_KHR_portability_enumeration. A modern loader hides physical
  // devices that only implement the portability subset (notably MoltenVK on
  // macOS) unless this extension is enabled and the ENUMERATE_PORTABILITY flag
  // is set below. Not platform-gated: any portability ICD benefits, and the
  // extension simply won't be present on loaders that don't need it.
  portabilityEnumerationEnabled = false;
  {
    uint32_t extCount = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &extCount, nullptr);
    std::vector<VkExtensionProperties> instanceExts(extCount);
    vkEnumerateInstanceExtensionProperties(nullptr, &extCount,
                                           instanceExts.data());
    for (const auto &e : instanceExts) {
      if (std::string_view(e.extensionName) ==
          VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME) {
        portabilityEnumerationEnabled = true;
        break;
      }
    }
  }

  VkInstanceCreateInfo createInfo{};
  createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
  createInfo.pApplicationInfo = &appInfo;
  if (portabilityEnumerationEnabled) {
    createInfo.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
  }

  auto extensions = getRequiredExtensions();
  createInfo.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
  createInfo.ppEnabledExtensionNames = extensions.data();

  // Setup debug messenger info for instance creation/destruction
  VkDebugUtilsMessengerCreateInfoEXT debugCreateInfo{};
  VkValidationFeaturesEXT validationFeatures{};
  std::vector<VkValidationFeatureEnableEXT> enabledValidationFeatures;

  if (validationLayersActive) {
    enabledValidationFeatures.push_back(
        VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT);
    if (enableBestPracticesValidationArg) {
      enabledValidationFeatures.push_back(
          VK_VALIDATION_FEATURE_ENABLE_BEST_PRACTICES_EXT);
    }

    createInfo.enabledLayerCount =
        static_cast<uint32_t>(validationLayers.size());
    createInfo.ppEnabledLayerNames = validationLayers.data();

    // Enable debug messenger during instance creation/destruction.
    fillDebugMessengerCreateInfo(debugCreateInfo);

    // Enable best practices and synchronization validation. Only chain
    // VkValidationFeaturesEXT when the extension is actually enabled —
    // otherwise the loader will reject the unknown structure in pNext.
    if (validationFeaturesAvailable) {
      validationFeatures.sType = VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT;
      validationFeatures.enabledValidationFeatureCount =
          static_cast<uint32_t>(enabledValidationFeatures.size());
      validationFeatures.pEnabledValidationFeatures =
          enabledValidationFeatures.data();
      validationFeatures.pNext = &debugCreateInfo;
      createInfo.pNext = &validationFeatures;
    } else {
      createInfo.pNext = &debugCreateInfo;
    }
  } else {
    createInfo.enabledLayerCount = 0;
    createInfo.pNext = nullptr;
  }

  // vkCreateInstance leaves its output undefined on failure; create into a
  // local and publish only on success so cleanup() never destroys garbage.
  VkInstance newInstance = VK_NULL_HANDLE;
  vkCheck(vkCreateInstance(&createInfo, nullptr, &newInstance),
          "Failed to create Vulkan instance");
  instance = newInstance;
}

void VulkanContext::setupDebugMessenger() {
  if (!validationLayersActive) return;

  VkDebugUtilsMessengerCreateInfoEXT createInfo{};
  fillDebugMessengerCreateInfo(createInfo);

  // Same failure-path rule as the other creators: publish only on success.
  VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
  vkCheck(createDebugUtilsMessengerEXT(instance, &createInfo, &messenger),
          "Failed to set up debug messenger");
  debugMessenger = messenger;
}

void VulkanContext::createSurface(GLFWwindow *window) {
  // glfwCreateWindowSurface follows the Vulkan convention of leaving its
  // output undefined on failure; publish only on success.
  VkSurfaceKHR newSurface = VK_NULL_HANDLE;
  if (const VkResult result =
          glfwCreateWindowSurface(instance, window, nullptr, &newSurface);
      result != VK_SUCCESS) {
    // GLFW keeps the platform-specific reason in its error state; include it.
    throw std::runtime_error(vkutil::describeGlfwFailure(
        std::string("Failed to create window surface: ") +
        vkutil::vkResultString(result)));
  }
  surface = newSurface;
}

void VulkanContext::pickPhysicalDevice() {
  uint32_t deviceCount = 0;
  // Both enumeration calls write deviceCount: on failure its contents (and the
  // device list) are undefined, so check the results before trusting either.
  vkCheck(vkEnumeratePhysicalDevices(instance, &deviceCount, nullptr),
          "Failed to enumerate physical devices");

  if (deviceCount == 0) {
    throw std::runtime_error("Failed to find GPUs with Vulkan support");
  }

  std::vector<VkPhysicalDevice> devices(deviceCount);
  vkCheck(vkEnumeratePhysicalDevices(instance, &deviceCount, devices.data()),
          "Failed to enumerate physical devices");

  // Score all suitable devices and pick the best one. An optional
  // VULKANWINDOW_DEVICE_INDEX env var forces a specific enumeration index
  // (useful for testing); otherwise we use strict >  comparison so ties go
  // to the lower enumeration index — driver enumeration order is stable
  // across runs on a given system, making selection reproducible.
  int forcedIndex = -1;
  if (const char *forced = std::getenv("VULKANWINDOW_DEVICE_INDEX");
      forced != nullptr && forced[0] != '\0') {
    // All-or-nothing parse so trailing garbage (e.g. "2x") cannot force a
    // device by prefix. Non-numeric, negative and out-of-range values fall back
    // to auto-scoring, as documented.
    const std::string_view forcedValue(forced);
    int parsedIndex = 0;
    const auto [end, error] =
        std::from_chars(forcedValue.data(),
                        forcedValue.data() + forcedValue.size(), parsedIndex);
    if (error == std::errc{} &&
        end == forcedValue.data() + forcedValue.size()) {
      forcedIndex = parsedIndex;
    }
  }

  if (forcedIndex >= 0 && std::cmp_less(forcedIndex, devices.size())) {
    // The comparison above guarantees forcedIndex is non-negative, so the cast
    // to the vector's size type cannot change the value.
    const auto forcedDeviceIndex = static_cast<size_t>(forcedIndex);
    if (isDeviceSuitable(devices[forcedDeviceIndex])) {
      physicalDevice = devices[forcedDeviceIndex];
    }
  } else {
    int bestScore = -1;
    for (const auto &dev : devices) {
      if (!isDeviceSuitable(dev)) continue;

      int score = rateDeviceSuitability(dev);
      if (score > bestScore) {
        bestScore = score;
        physicalDevice = dev;
      }
    }
  }

  if (physicalDevice == VK_NULL_HANDLE) {
    throw std::runtime_error("Failed to find a suitable GPU");
  }

  // Cache queue families now so createLogicalDevice / createSwapChain don't
  // repeat the enumeration. Suitability already confirmed both are present.
  const vkutil::QueueFamilyIndices indices =
      vkutil::findQueueFamilies(physicalDevice, surface);
  graphicsQueueFamily = indices.graphicsFamily.value();
  presentQueueFamily = indices.presentFamily.value();

  // Cache the properties of the selected device — they're queried in several
  // places (logical-device creation, pipeline-cache header validation).
  vkGetPhysicalDeviceProperties(physicalDevice, &physicalDeviceProperties);
  std::cout << "Selected GPU: " << physicalDeviceProperties.deviceName
            << " (Vulkan "
            << VK_API_VERSION_MAJOR(physicalDeviceProperties.apiVersion) << "."
            << VK_API_VERSION_MINOR(physicalDeviceProperties.apiVersion) << "."
            << VK_API_VERSION_PATCH(physicalDeviceProperties.apiVersion)
            << ")\n";
}

void VulkanContext::createLogicalDevice() {
  // Queue families were cached in pickPhysicalDevice — no need to re-query.
  std::vector<VkDeviceQueueCreateInfo> queueCreateInfos;
  std::set<uint32_t> uniqueQueueFamilies = {graphicsQueueFamily,
                                            presentQueueFamily};

  float queuePriority = 1.0f;
  for (uint32_t queueFamily : uniqueQueueFamilies) {
    VkDeviceQueueCreateInfo queueCreateInfo{};
    queueCreateInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queueCreateInfo.queueFamilyIndex = queueFamily;
    queueCreateInfo.queueCount = 1;
    queueCreateInfo.pQueuePriorities = &queuePriority;
    queueCreateInfos.push_back(queueCreateInfo);
  }

  // The cached device properties were populated in pickPhysicalDevice.
  deviceApiVersion = physicalDeviceProperties.apiVersion;

  // The one optional feature the renderer uses is Vulkan 1.2's
  // imagelessFramebuffer. VkPhysicalDeviceVulkan12Features may only be queried
  // or chained when both the instance and the device are 1.2+: chaining a
  // struct newer than either is a spec violation (and warns under validation).
  const bool has12 = deviceApiVersion >= VK_API_VERSION_1_2 &&
                     instanceApiVersion >= VK_API_VERSION_1_2;

  VkPhysicalDeviceVulkan12Features features12{};
  features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;

  VkPhysicalDeviceFeatures2 features2{};
  features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  features2.pNext = &features12;

  bool chainFeatures2 = false;
  if (has12) {
    // Resolved through vkGetInstanceProcAddr instead of the statically linked
    // symbol: a Vulkan 1.0 loader does not export vkGetPhysicalDeviceFeatures2
    // at all, and referencing it directly would fail program load there even
    // though this branch is never taken on such a loader.
    const auto getFeatures2 =
        reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
            vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceFeatures2"));
    if (getFeatures2 != nullptr) {
      VkPhysicalDeviceVulkan12Features supported12{};
      supported12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
      VkPhysicalDeviceFeatures2 supportedFeatures2{};
      supportedFeatures2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
      supportedFeatures2.pNext = &supported12;
      getFeatures2(physicalDevice, &supportedFeatures2);

      features12.imagelessFramebuffer = supported12.imagelessFramebuffer;
      chainFeatures2 = true;
    }
  }

  VkDeviceCreateInfo createInfo{};
  createInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
  createInfo.queueCreateInfoCount =
      static_cast<uint32_t>(queueCreateInfos.size());
  createInfo.pQueueCreateInfos = queueCreateInfos.data();
  if (chainFeatures2) {
    createInfo.pNext = &features2;
  }
  // Build the enabled device-extension list. The Vulkan spec mandates that if a
  // physical device exposes VK_KHR_portability_subset it MUST be enabled — this
  // is how portability implementations (e.g. MoltenVK) advertise themselves.
  // The name is a beta-gated macro (VK_ENABLE_BETA_EXTENSIONS), so use the
  // string literal to avoid pulling in the provisional headers.
  std::vector<const char *> enabledDeviceExtensions(deviceExtensions.begin(),
                                                    deviceExtensions.end());
  {
    uint32_t extCount = 0;
    vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &extCount,
                                         nullptr);
    std::vector<VkExtensionProperties> available(extCount);
    vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &extCount,
                                         available.data());
    for (const auto &e : available) {
      if (std::string_view(e.extensionName) == "VK_KHR_portability_subset") {
        enabledDeviceExtensions.push_back("VK_KHR_portability_subset");
        break;
      }
    }
  }

  createInfo.enabledExtensionCount =
      static_cast<uint32_t>(enabledDeviceExtensions.size());
  createInfo.ppEnabledExtensionNames = enabledDeviceExtensions.data();

  // Device layers have been deprecated since Vulkan 1.0 — the loader ignores
  // them and only instance layers (set in createInstance) take effect. Setting
  // enabledLayerCount here triggers a validation warning, so we leave it at the
  // zero-initialized default.

  VkDevice newDevice = VK_NULL_HANDLE;
  vkCheck(vkCreateDevice(physicalDevice, &createInfo, nullptr, &newDevice),
          "Failed to create logical device");
  device = newDevice;

  vkGetDeviceQueue(device, graphicsQueueFamily, 0, &graphicsQueue);
  vkGetDeviceQueue(device, presentQueueFamily, 0, &presentQueue);

  useImagelessFramebuffer = (features12.imagelessFramebuffer == VK_TRUE);
}

void VulkanContext::createAllocator() {
  VmaAllocatorCreateInfo allocatorInfo{};
  allocatorInfo.instance = instance;
  allocatorInfo.physicalDevice = physicalDevice;
  allocatorInfo.device = device;
  // VMA looks up entry points against the instance's enabled API version;
  // using the device's reported version could probe for functions the
  // instance never loaded.
  allocatorInfo.vulkanApiVersion =
      std::min(instanceApiVersion, deviceApiVersion);

  VmaAllocator newAllocator = nullptr;
  vkCheck(vmaCreateAllocator(&allocatorInfo, &newAllocator),
          "Failed to create VMA allocator");
  allocator = newAllocator;
}

void VulkanContext::createPipelineCache() {
  // Deliberately NOT created with
  // VK_PIPELINE_CACHE_CREATE_EXTERNALLY_SYNCHRONIZED_BIT: the handle is public
  // (VulkanContext::pipelineCache) and apps are told to build their own
  // pipelines against it, possibly from a loader thread. Skipping the driver's
  // internal locking would turn that into a data race to save a mutex that is
  // uncontended in the single-threaded case anyway.
  VkPipelineCacheCreateInfo cacheInfo{};
  cacheInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;

  // Load any existing cache from disk. The store owns the crash-safe write and
  // the header validation; this only wraps the two Vulkan calls around it. A
  // cache built for a different device or driver is rejected by the store
  // rather than handed to the driver. With no per-user cache directory there
  // is no file, and the cache simply starts empty.
  std::optional<std::vector<std::byte>> cacheData;
  if (pipelineCacheFile.has_value()) {
    const vkutil::PipelineCacheStore store(*pipelineCacheFile);
    // The device fingerprint this cache is valid for. Inlined at its single
    // call site rather than kept as a private helper.
    const vkutil::PipelineCacheIdentity deviceIdentity{
        .vendorID = physicalDeviceProperties.vendorID,
        .deviceID = physicalDeviceProperties.deviceID,
        .pipelineCacheUUID = physicalDeviceProperties.pipelineCacheUUID,
    };
    cacheData = store.load(deviceIdentity);
  }

  // vkCreatePipelineCache leaves its output undefined on failure, so create
  // into a local and publish to the member only on success.
  VkPipelineCache newPipelineCache = VK_NULL_HANDLE;
  if (cacheData.has_value() && !cacheData->empty()) {
    cacheInfo.initialDataSize = cacheData->size();
    cacheInfo.pInitialData = cacheData->data();

    if (vkCreatePipelineCache(device, &cacheInfo, nullptr, &newPipelineCache) ==
        VK_SUCCESS) {
      pipelineCache = newPipelineCache;
      return;
    }

    // Non-fatal: a cache that passed our header check but that the driver
    // still rejects (corrupt contents, driver change) costs one recompile.
    std::cerr << "Warning: loaded pipeline cache was rejected by the driver; "
                 "rebuilding from empty.\n";
    cacheInfo.initialDataSize = 0;
    cacheInfo.pInitialData = nullptr;
  }

  if (vkCreatePipelineCache(device, &cacheInfo, nullptr, &newPipelineCache) !=
      VK_SUCCESS) {
    std::cerr << "Warning: failed to create pipeline cache; continuing "
                 "without cache.\n";
    pipelineCache = VK_NULL_HANDLE;
    return;
  }
  pipelineCache = newPipelineCache;
}

void VulkanContext::savePipelineCache() const {
  if (pipelineCache == VK_NULL_HANDLE) return;
  // No per-user cache directory: nothing to persist to (see
  // vkutil::defaultPipelineCachePath).
  if (!pipelineCacheFile.has_value()) return;

  size_t cacheSize = 0;
  // On VK_ERROR_DEVICE_LOST (or any other failure) the size is undefined and
  // the data we'd read out is meaningless — skip persistence rather than write
  // garbage that fails the header check on next start.
  if (vkGetPipelineCacheData(device, pipelineCache, &cacheSize, nullptr) !=
      VK_SUCCESS) {
    return;
  }

  if (cacheSize == 0) return;

  std::vector<std::byte> cacheData(cacheSize);
  if (vkGetPipelineCacheData(device, pipelineCache, &cacheSize,
                             cacheData.data()) != VK_SUCCESS) {
    return;
  }

  const vkutil::PipelineCacheStore store(*pipelineCacheFile);
  (void)store.save(cacheData);
}

auto VulkanContext::isDeviceSuitable(VkPhysicalDevice physDevice) const
    -> bool {
  vkutil::QueueFamilyIndices indices =
      vkutil::findQueueFamilies(physDevice, surface);

  bool extensionsSupported = checkDeviceExtensionSupport(physDevice);

  bool swapChainAdequate = false;

  if (extensionsSupported) {
    vkutil::SwapChainSupportDetails swapChainSupport =
        querySwapChainSupport(physDevice, surface);
    swapChainAdequate = !swapChainSupport.formats.empty() &&
                        !swapChainSupport.presentModes.empty();
  }

  return indices.isComplete() && extensionsSupported && swapChainAdequate;
}

auto VulkanContext::checkDeviceExtensionSupport(
    VkPhysicalDevice physDevice) const -> bool {
  uint32_t extensionCount = 0;
  vkEnumerateDeviceExtensionProperties(physDevice, nullptr, &extensionCount,
                                       nullptr);

  std::vector<VkExtensionProperties> availableExtensions(extensionCount);
  vkEnumerateDeviceExtensionProperties(physDevice, nullptr, &extensionCount,
                                       availableExtensions.data());

  std::set<std::string> requiredExtensions(deviceExtensions.begin(),
                                           deviceExtensions.end());

  for (const auto &extension : availableExtensions) {
    requiredExtensions.erase(extension.extensionName);
  }

  return requiredExtensions.empty();
}

auto VulkanContext::getRequiredExtensions() const -> std::vector<const char *> {
  uint32_t glfwExtensionCount = 0;
  const char **glfwExtensions =
      glfwGetRequiredInstanceExtensions(&glfwExtensionCount);
  if (glfwExtensions == nullptr) {
    // GLFW returns null when it cannot determine the platform extensions (for
    // example if GLFW is not initialised). Formatting a vector from a null
    // range would be undefined behaviour, so fail loudly instead.
    throw std::runtime_error(vkutil::describeGlfwFailure(
        "Failed to query required GLFW instance extensions"));
  }

  std::vector<const char *> extensions(glfwExtensions,
                                       glfwExtensions + glfwExtensionCount);

  if (validationLayersActive) {
    extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    if (validationFeaturesAvailable) {
      extensions.push_back(VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME);
    }
  }

  // Required alongside the ENUMERATE_PORTABILITY instance flag so portability
  // ICDs (e.g. MoltenVK) are enumerated. Probed in createInstance.
  if (portabilityEnumerationEnabled) {
    extensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
  }

  return extensions;
}

auto VulkanContext::rateDeviceSuitability(VkPhysicalDevice physDevice) -> int {
  VkPhysicalDeviceProperties props;
  vkGetPhysicalDeviceProperties(physDevice, &props);

  VkPhysicalDeviceMemoryProperties memProps;
  vkGetPhysicalDeviceMemoryProperties(physDevice, &memProps);

  int score = 0;

  // Device-type bonus dominates over heap size and API version so a discrete
  // GPU always outranks an integrated one even if the iGPU has more reported
  // device-local memory (e.g. UMA designs, ReBAR exposing all of system RAM).
  constexpr int kDiscreteBonus = 1'000'000;
  constexpr int kIntegratedBonus = 100'000;
  if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
    score += kDiscreteBonus;
  } else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
    score += kIntegratedBonus;
  }

  // Score by largest device-local heap (in MB). Summing all device-local
  // heaps double-counts ReBAR/host-coherent overlays that mirror VRAM.
  VkDeviceSize largestDeviceLocalHeap = 0;
  for (uint32_t i = 0; i < memProps.memoryHeapCount; i++) {
    if ((memProps.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) &&
        memProps.memoryHeaps[i].size > largestDeviceLocalHeap) {
      largestDeviceLocalHeap = memProps.memoryHeaps[i].size;
    }
  }
  // Cap the heap term so a huge-iGPU heap can't approach the
  // integrated/discrete gap. 64 GiB caps at ~65 000, well below the 900 000 gap
  // above.
  constexpr VkDeviceSize kBytesPerMiB = VkDeviceSize{1024} * 1024;
  constexpr VkDeviceSize kHeapCapBytes = VkDeviceSize{64} * 1024 * 1024 * 1024;
  const VkDeviceSize cappedHeap =
      std::min(largestDeviceLocalHeap, kHeapCapBytes);
  score += static_cast<int>(cappedHeap / kBytesPerMiB);

  // Prefer higher Vulkan API version support
  score += static_cast<int>(VK_API_VERSION_MINOR(props.apiVersion)) * 100;

  return score;
}

void VulkanContext::cleanup() {
  // Persist the pipeline cache before the device goes away.
  savePipelineCache();
  if (pipelineCache != VK_NULL_HANDLE) {
    vkDestroyPipelineCache(device, pipelineCache, nullptr);
    pipelineCache = VK_NULL_HANDLE;
  }

  if (allocator != VK_NULL_HANDLE) {
    vmaDestroyAllocator(allocator);
    allocator = VK_NULL_HANDLE;
  }

  if (device != VK_NULL_HANDLE) {
    vkDestroyDevice(device, nullptr);
    device = VK_NULL_HANDLE;
  }

  if (validationLayersActive && debugMessenger != VK_NULL_HANDLE) {
    destroyDebugUtilsMessengerEXT(instance, debugMessenger);
    debugMessenger = VK_NULL_HANDLE;
  }

  if (surface != VK_NULL_HANDLE) {
    vkDestroySurfaceKHR(instance, surface, nullptr);
    surface = VK_NULL_HANDLE;
  }

  if (instance != VK_NULL_HANDLE) {
    vkDestroyInstance(instance, nullptr);
    instance = VK_NULL_HANDLE;
  }
}
