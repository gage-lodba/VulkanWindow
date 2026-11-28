#include "VulkanRenderer.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <utility>

#include "ImGuiManager.h"
#include "Swapchain.h"
#include "VulkanContext.h"
#include "VulkanUtils.h"

using vkutil::vkCheck;

VulkanRenderer::VulkanRenderer(GLFWwindow *window, const RendererConfig &config)
    : window(window),
      preferredPresentMode(config.presentMode),
      framesInFlight(config.framesInFlight),
      imguiTextureSlots(config.imguiTextureSlots) {
  if (framesInFlight == 0) {
    throw std::invalid_argument("framesInFlight must be > 0");
  }
  try {
    context =
        std::make_unique<VulkanContext>(window, enableBestPracticesValidation,
                                        config.appName, config.validation);
    swapchain = std::make_unique<Swapchain>(
        *context, window, preferredPresentMode, config.formatPreference);
    createCommandPool();
    createCommandBuffers();
    createSyncObjects();
    createImGui();
  } catch (...) {
    cleanup();
    throw;
  }
}

VulkanRenderer::~VulkanRenderer() { cleanup(); }

void VulkanRenderer::waitIdle() const {
  if (context && context->device != VK_NULL_HANDLE) {
    vkDeviceWaitIdle(context->device);
  }
}

void VulkanRenderer::createCommandPool() {
  VkCommandPoolCreateInfo poolInfo{};
  poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
  poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  poolInfo.queueFamilyIndex = context->graphicsQueueFamily;

  // Create into a local: vkCreateCommandPool leaves its output undefined on
  // failure, and cleanup() must not destroy an indeterminate handle.
  VkCommandPool newCommandPool = VK_NULL_HANDLE;
  vkCheck(
      vkCreateCommandPool(context->device, &poolInfo, nullptr, &newCommandPool),
      "Failed to create command pool");
  commandPool = newCommandPool;
}

void VulkanRenderer::createCommandBuffers() {
  commandBuffers.resize(framesInFlight);

  VkCommandBufferAllocateInfo allocInfo{};
  allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
  allocInfo.commandPool = commandPool;
  allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  allocInfo.commandBufferCount = static_cast<uint32_t>(commandBuffers.size());

  vkCheck(vkAllocateCommandBuffers(context->device, &allocInfo,
                                   commandBuffers.data()),
          "Failed to allocate command buffers");
}

void VulkanRenderer::createSyncObjects() {
  imageAvailableSemaphores.assign(framesInFlight, VK_NULL_HANDLE);
  inFlightFences.assign(framesInFlight, VK_NULL_HANDLE);

  VkSemaphoreCreateInfo semaphoreInfo{};
  semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

  VkFenceCreateInfo fenceInfo{};
  fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
  fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;

  for (size_t i = 0; i < framesInFlight; i++) {
    // Create into locals and publish only on success: Vulkan leaves outputs
    // undefined on failure, and cleanup() must not destroy garbage handles.
    VkSemaphore semaphore = VK_NULL_HANDLE;
    vkCheck(
        vkCreateSemaphore(context->device, &semaphoreInfo, nullptr, &semaphore),
        "Failed to create image-available semaphore");
    imageAvailableSemaphores[i] = semaphore;

    VkFence fence = VK_NULL_HANDLE;
    vkCheck(vkCreateFence(context->device, &fenceInfo, nullptr, &fence),
            "Failed to create in-flight fence");
    inFlightFences[i] = fence;
  }

  createPerImageSemaphores();
}

void VulkanRenderer::createPerImageSemaphores() {
  // One render-finished semaphore per swapchain image, since the present
  // engine holds the semaphore until the image is re-acquired.
  renderFinishedSemaphores.assign(swapchain->images.size(), VK_NULL_HANDLE);

  VkSemaphoreCreateInfo semaphoreInfo{};
  semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

  for (size_t i = 0; i < swapchain->images.size(); i++) {
    VkSemaphore semaphore = VK_NULL_HANDLE;
    vkCheck(
        vkCreateSemaphore(context->device, &semaphoreInfo, nullptr, &semaphore),
        "Failed to create render-finished semaphore");
    renderFinishedSemaphores[i] = semaphore;
  }
}

void VulkanRenderer::destroyRenderFinishedSemaphores() {
  for (auto &semaphore : renderFinishedSemaphores) {
    if (semaphore != VK_NULL_HANDLE) {
      vkDestroySemaphore(context->device, semaphore, nullptr);
    }
  }
  renderFinishedSemaphores.clear();
}

void VulkanRenderer::createImGui() {
  // Built exactly once: the ImGui context lives as long as the renderer, and a
  // swap-chain rebuild never recreates it (see recreateSwapChain). The
  // constructor does NOT initialise the ImGui backends — finalizeInit() does,
  // after the app has had the chance to configure ImGui.
  ImGuiBackendInfo info{};
  info.window = window;
  info.apiVersion = context->instanceApiVersion;
  info.instance = context->instance;
  info.physicalDevice = context->physicalDevice;
  info.device = context->device;
  info.queueFamily = context->graphicsQueueFamily;
  info.queue = context->graphicsQueue;
  info.renderPass = swapchain->renderPass;
  info.pipelineCache = context->pipelineCache;
  // The backend asserts MinImageCount >= 2; it only uses the value for the
  // swap chains of secondary (multi-viewport) windows.
  info.minImageCount = std::max(swapchain->minImageCount, 2u);
  // The backend writes each frame's vertices into the next of this many buffer
  // sets, and grows — i.e. destroys and reallocates — a set that is too small.
  // A set may therefore only come round again once the frame that last used it
  // has finished on the GPU, and the only frames *known* to have finished are
  // the ones whose fence drawFrame() has waited on: everything older than
  // framesInFlight frames. So the ring must hold at least framesInFlight sets.
  // Sizing it by the swap-chain image count alone (ImGui's usual convention)
  // frees buffers still in use whenever framesInFlight exceeds the image
  // count (VUID-vkDestroyBuffer-buffer-00922). The image count is kept as a
  // floor only because the backend insists on ImageCount >= MinImageCount.
  info.frameBufferSets =
      std::max({static_cast<uint32_t>(swapchain->images.size()), framesInFlight,
                info.minImageCount});
  // Caps how many user textures the ImGui Vulkan backend can hold at once:
  // each ImGui_ImplVulkan_AddTexture call consumes one slot (the font atlas
  // gets its own on top). Set through ApplicationConfig::imguiTextureSlots.
  info.textureSlots = imguiTextureSlots;
  // On an sRGB swap-chain ImGui's sRGB-authored colours would wash out, so tell
  // the manager to linearise the built-in theme to match the format.
  info.linearizeStyleColors = vkutil::isSrgbFormat(swapchain->imageFormat);

  imguiManager = std::make_unique<ImGuiManager>(info);
}

void VulkanRenderer::finalizeInit() {
  // The ImGui context exists by now (createImGui() built it), but its backends
  // deliberately have not been initialised yet — see
  // ImGuiManager::finalizeInit().
  if (imguiManager) {
    imguiManager->finalizeInit();
  }
}

void VulkanRenderer::setPresentMode(PresentMode mode) {
  if (mode == preferredPresentMode) return;
  preferredPresentMode = mode;
  // Only rebuild when the swap-chain would actually come out different. A mode
  // the surface doesn't offer resolves to FIFO, so e.g. Immediate -> Vsync on
  // a surface without IMMEDIATE is the swap-chain we already have; rebuilding
  // it would cost a device-wide wait and a full recreate for nothing.
  if (swapchain->resolvePresentMode(mode) != swapchain->presentMode) {
    rebuildRequested = true;
  }
}

void VulkanRenderer::setUICallback(std::function<void()> callback) {
  uiCallback = std::move(callback);
}

void VulkanRenderer::setRenderCallback(
    std::function<void(VkCommandBuffer, VkExtent2D)> callback) {
  renderCallback = std::move(callback);
}

void VulkanRenderer::setStyleCallback(const std::function<void()> &callback) {
  imguiManager->setStyleCallback(callback);
}

void VulkanRenderer::setFontCallback(const std::function<void()> &callback) {
  imguiManager->setFontCallback(callback);
}

void VulkanRenderer::setSwapchainRecreatedCallback(
    std::function<void(const SwapchainRecreateInfo &)> callback) {
  swapchainRecreatedCallback = std::move(callback);
}

void VulkanRenderer::setClearColor(float r, float g, float b,
                                   float a) noexcept {
  clearColor = {r, g, b, a};
}

auto VulkanRenderer::getContext() const noexcept -> const VulkanContext & {
  return *context;
}

auto VulkanRenderer::getSwapchain() const noexcept -> const Swapchain & {
  return *swapchain;
}

void VulkanRenderer::drawFrame() {
  // Application::run() already gates on a 0×0 framebuffer and blocks on
  // waitEvents while minimized, so we don't re-check here.
  // A failed wait (e.g. VK_ERROR_DEVICE_LOST) must not be ignored: the fence
  // would otherwise never signal and the next UINT64_MAX wait would hang
  // instead of surfacing the error.
  vkCheck(vkWaitForFences(context->device, 1, &inFlightFences[currentFrame],
                          VK_TRUE, UINT64_MAX),
          "Failed to wait for in-flight fence");

  uint32_t imageIndex = 0;
  VkResult result = vkAcquireNextImageKHR(
      context->device, swapchain->swapChain, UINT64_MAX,
      imageAvailableSemaphores[currentFrame], VK_NULL_HANDLE, &imageIndex);

  if (result == VK_ERROR_OUT_OF_DATE_KHR) {
    // No image was acquired. The spec is explicit about the semaphore in that
    // case — "If vkAcquireNextImageKHR does not successfully acquire an image,
    // semaphore and fence are unaffected" — so it is still unsignaled with no
    // pending operation and the next acquire simply reuses it. Rebuild and let
    // the next drawFrame() start over.
    recreateSwapChain();
    return;
  }
  if (result == VK_SUBOPTIMAL_KHR) {
    // The image was still acquired and the semaphore signaled, so finish the
    // frame with the suboptimal swapchain. Force a recreate after present so
    // we don't depend on the present call also reporting suboptimal.
    rebuildRequested = true;
  } else if (result != VK_SUCCESS) {
    vkCheck(result, "Failed to acquire swap chain image");
  }

  vkCheck(vkResetCommandBuffer(commandBuffers[currentFrame], 0),
          "Failed to reset command buffer");

  VkCommandBufferBeginInfo beginInfo{};
  beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;

  vkCheck(vkBeginCommandBuffer(commandBuffers[currentFrame], &beginInfo),
          "Failed to begin recording command buffer");

  VkRenderPassBeginInfo renderPassInfo{};
  renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
  renderPassInfo.renderPass = swapchain->renderPass;
  renderPassInfo.renderArea.offset = {.x = 0, .y = 0};
  renderPassInfo.renderArea.extent = swapchain->extent;

  VkClearValue clearColorValue{};
  clearColorValue.color = {
      {clearColor[0], clearColor[1], clearColor[2], clearColor[3]}};
  VkClearValue clearDepth{};
  clearDepth.depthStencil = {.depth = 1.0f, .stencil = 0};
  std::array clearValues = {clearColorValue, clearDepth};
  renderPassInfo.clearValueCount = static_cast<uint32_t>(clearValues.size());
  renderPassInfo.pClearValues = clearValues.data();

  // For imageless framebuffers, provide image views at begin time. The depth
  // attachment is the one image shared by every frame (see Swapchain).
  std::array imagelessAttachments = {swapchain->imageViews[imageIndex],
                                     swapchain->depthImageView};
  VkRenderPassAttachmentBeginInfo attachmentBeginInfo{};
  if (context->useImagelessFramebuffer) {
    attachmentBeginInfo.sType =
        VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO;
    attachmentBeginInfo.attachmentCount =
        static_cast<uint32_t>(imagelessAttachments.size());
    attachmentBeginInfo.pAttachments = imagelessAttachments.data();
    renderPassInfo.pNext = &attachmentBeginInfo;
    renderPassInfo.framebuffer = swapchain->framebuffers[0];
  } else {
    renderPassInfo.framebuffer = swapchain->framebuffers[imageIndex];
  }

  vkCmdBeginRenderPass(commandBuffers[currentFrame], &renderPassInfo,
                       VK_SUBPASS_CONTENTS_INLINE);

  // User render callback (geometry, etc.) runs inside the render pass, before
  // ImGui — so ImGui composites on top.
  if (renderCallback) {
    renderCallback(commandBuffers[currentFrame], swapchain->extent);
  }

  // Start ImGui frame
  imguiManager->newFrame();

  // Invoke the user-provided UI callback (if any)
  if (uiCallback) {
    uiCallback();
  }

  // Record ImGui draw commands
  imguiManager->render(commandBuffers[currentFrame]);

  vkCmdEndRenderPass(commandBuffers[currentFrame]);

  vkCheck(vkEndCommandBuffer(commandBuffers[currentFrame]),
          "Failed to record command buffer");

  VkSubmitInfo submitInfo{};
  submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;

  std::array waitSemaphores = {imageAvailableSemaphores[currentFrame]};
  std::array<VkPipelineStageFlags, 1> waitStages = {
      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT};
  submitInfo.waitSemaphoreCount = 1;
  submitInfo.pWaitSemaphores = waitSemaphores.data();
  submitInfo.pWaitDstStageMask = waitStages.data();
  submitInfo.commandBufferCount = 1;
  submitInfo.pCommandBuffers = &commandBuffers[currentFrame];

  std::array signalSemaphores = {renderFinishedSemaphores[imageIndex]};
  submitInfo.signalSemaphoreCount = 1;
  submitInfo.pSignalSemaphores = signalSemaphores.data();

  // Reset the fence as late as possible — directly before submit — so the
  // window in which the fence is unsignaled is minimal. If submit fails the
  // fence stays unsignaled, but we throw on that path and the application
  // terminates without ever waiting on it again.
  // Same reasoning as the fence wait above: a failed reset would leave the
  // fence armed and the next submit's fence signal undefined.
  vkCheck(vkResetFences(context->device, 1, &inFlightFences[currentFrame]),
          "Failed to reset in-flight fence");

  // The exception propagates out of run() and the application terminates,
  // so there's no point trying to rebuild sync objects for a frame that
  // will never be retried. cleanup() handles destruction.
  vkCheck(vkQueueSubmit(context->graphicsQueue, 1, &submitInfo,
                        inFlightFences[currentFrame]),
          "Failed to submit draw command buffer");

  // Multi-viewport: spawn/update/render secondary platform windows. Each
  // viewport's swap-chain and submit/present is handled internally by the
  // ImGui Vulkan backend. No-op unless the docking branch is in use AND the
  // app opted into ImGuiConfigFlags_ViewportsEnable — off by default, see
  // ImGuiManager and ocornut/imgui#9496.
  imguiManager->renderPlatformWindows();

  VkPresentInfoKHR presentInfo{};
  presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
  presentInfo.waitSemaphoreCount = 1;
  presentInfo.pWaitSemaphores = signalSemaphores.data();

  std::array swapChains = {swapchain->swapChain};
  presentInfo.swapchainCount = 1;
  presentInfo.pSwapchains = swapChains.data();
  presentInfo.pImageIndices = &imageIndex;

  result = vkQueuePresentKHR(context->presentQueue, &presentInfo);

  // rebuildRequested is left for recreateSwapChain() to clear: it does so only
  // once it commits to rebuilding, so a rebuild it has to defer (minimized
  // window) is retried on a later frame instead of being forgotten.
  if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR ||
      rebuildRequested) {
    recreateSwapChain();
  } else if (result != VK_SUCCESS) {
    vkCheck(result, "Failed to present swap chain image");
  }

  currentFrame = (currentFrame + 1) % framesInFlight;
}

void VulkanRenderer::recreateSwapChain() {
  int width = 0;
  int height = 0;
  glfwGetFramebufferSize(window, &width, &height);

  // Defer recreation while the window is minimized (0×0 framebuffer).
  // rebuildRequested stays as it is, so a pending request (a present-mode
  // change, say) is still honoured once the window is restored; the resize
  // callback fires then as well.
  if (width == 0 || height == 0) return;

  // Committed to rebuilding: clear the request now rather than at the end, so
  // a throw mid-rebuild can't leave a stale flag behind.
  rebuildRequested = false;

  // Everything below destroys objects earlier frames may still reference, so
  // a failed wait (device lost) must stop here rather than be ignored.
  vkCheck(vkDeviceWaitIdle(context->device),
          "Failed to wait for the device before rebuilding the swap chain");

  // Destroy old per-image render-finished semaphores. The helper clears the
  // vector immediately so a throw before recreation doesn't leave dangling
  // handles for the destructor to free a second time.
  destroyRenderFinishedSemaphores();

  const Swapchain::RecreateResult res =
      swapchain->recreate(preferredPresentMode);

  // The old render pass (if the surface format changed) was handed back for us
  // to destroy. Nothing needs it alive any more: a pipeline only requires a
  // *compatible* render pass at draw time, not the one it was created with.
  if (res.oldRenderPassToDestroy != VK_NULL_HANDLE) {
    vkDestroyRenderPass(context->device, res.oldRenderPassToDestroy, nullptr);
  }

  // ImGui survives every rebuild. Its backend pins nothing about our swap
  // chain except the render pass its main pipeline was compiled against, so:
  //   * extent / image-count / present-mode changes need no ImGui work at all
  //     (the backend's "ImageCount" is only the size of its vertex-buffer
  //     ring, see createImGui);
  //   * a format change swaps that one pipeline.
  // The context, fonts, style, window layout and every texture registered
  // with ImGui_ImplVulkan_AddTexture are untouched either way.
  if (res.formatChanged) {
    imguiManager->setRenderPass(swapchain->renderPass,
                                vkutil::isSrgbFormat(swapchain->imageFormat));
  }

  // Recreate per-image render-finished semaphores for the new swap chain
  createPerImageSemaphores();

  // Notify the app last — all new swap-chain state is in place and the device
  // is still idle (vkDeviceWaitIdle above, no work submitted since), so the
  // callback can safely destroy and rebuild format-/extent-dependent pipelines
  // and resources.
  if (swapchainRecreatedCallback) {
    swapchainRecreatedCallback({.formatChanged = res.formatChanged,
                                .imageCountChanged = res.imageCountChanged,
                                .extent = swapchain->extent});
  }
}

void VulkanRenderer::cleanup() {
  waitIdle();

  imguiManager.reset();

  if (context && context->device != VK_NULL_HANDLE) {
    destroyRenderFinishedSemaphores();
    for (auto semaphore : imageAvailableSemaphores) {
      if (semaphore != VK_NULL_HANDLE) {
        vkDestroySemaphore(context->device, semaphore, nullptr);
      }
    }
    for (auto fence : inFlightFences) {
      if (fence != VK_NULL_HANDLE) {
        vkDestroyFence(context->device, fence, nullptr);
      }
    }

    if (commandPool != VK_NULL_HANDLE) {
      vkDestroyCommandPool(context->device, commandPool, nullptr);
      commandPool = VK_NULL_HANDLE;
    }
  }

  // Swapchain destructor handles its own resources (swap-chain, image views,
  // depth, render pass, framebuffers).
  swapchain.reset();

  // VulkanContext destructor handles allocator/device/surface/instance/etc.
  context.reset();
}
