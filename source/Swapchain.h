#pragma once

#include <vulkan/vulkan.h>

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include <cstdint>
#include <vector>

// Forward declaration for VMA opaque handle type.
struct VmaAllocation_T;
using VmaAllocation = VmaAllocation_T *;

class VulkanContext;
enum class PresentMode;
enum class SurfaceFormatPreference;

/// Owns the swap-chain and everything keyed to it: image views, render pass,
/// depth attachment, and framebuffers. Construction picks surface format /
/// present mode / extent and builds dependents in order.
///
/// Resize handling: call `recreate()` with the (possibly unchanged) preferred
/// present mode. The returned struct flags whether the format or image count
/// changed; the caller uses those to decide whether to rebuild downstream
/// state (anything built against the render pass, per-image resources).
class Swapchain {
 public:
  struct RecreateResult {
    bool formatChanged{false};
    bool imageCountChanged{false};
    /// When `formatChanged` is true, the old render-pass handle is preserved
    /// here so the caller can tear down anything that pinned it (e.g. the
    /// ImGui Vulkan backend's pipeline) before destroying it. The caller MUST
    /// call vkDestroyRenderPass on this handle, then it's done. VK_NULL_HANDLE
    /// when no rebuild was needed.
    VkRenderPass oldRenderPassToDestroy{VK_NULL_HANDLE};
  };

  Swapchain(VulkanContext &ctx, GLFWwindow *window, PresentMode preferred,
            SurfaceFormatPreference formatPreference);
  ~Swapchain();

  Swapchain(const Swapchain &) = delete;
  auto operator=(const Swapchain &) -> Swapchain & = delete;
  Swapchain(Swapchain &&) = delete;
  auto operator=(Swapchain &&) -> Swapchain & = delete;

  /// Tear down and rebuild against the surface's current state. The window
  /// being 0×0 is the caller's problem — Swapchain assumes a non-zero
  /// framebuffer and will throw on a bad extent. Pre-flight that yourself.
  auto recreate(PresentMode preferred) -> RecreateResult;

  /// The Vulkan present mode `preferred` would resolve to against the surface
  /// right now (FIFO when the preferred mode isn't offered). Compare with
  /// `presentMode` to tell whether a rebuild would actually change anything.
  [[nodiscard]] auto resolvePresentMode(PresentMode preferred) const
      -> VkPresentModeKHR;

  VkSwapchainKHR swapChain{VK_NULL_HANDLE};
  std::vector<VkImage> images;
  std::vector<VkImageView> imageViews;
  std::vector<VkFramebuffer> framebuffers;
  uint32_t minImageCount{0};
  VkFormat imageFormat{};
  VkExtent2D extent{};
  /// The present mode the swap-chain was actually created with. May differ
  /// from the preference handed to the constructor / recreate() when that mode
  /// isn't supported by the surface (the fallback is FIFO).
  VkPresentModeKHR presentMode{VK_PRESENT_MODE_FIFO_KHR};

  VkRenderPass renderPass{VK_NULL_HANDLE};

  // Depth attachment owned by the swap-chain (resolution must match). A single
  // image shared by every frame: the render pass's EXTERNAL -> 0 dependency
  // (see createRenderPass) orders each frame's depth clear after the previous
  // frame's depth writes, so overlapping in-flight frames cannot race on it —
  // and there is no need to pay for one depth image per swap-chain image.
  VkImage depthImage{VK_NULL_HANDLE};
  VmaAllocation depthAllocation{VK_NULL_HANDLE};
  VkImageView depthImageView{VK_NULL_HANDLE};
  VkFormat depthFormat{VK_FORMAT_UNDEFINED};

 private:
  void createSwapchain(PresentMode preferred);
  void createImageViews();
  void createDepthResources();
  void createRenderPass();
  void createFramebuffers();
  // Destroy the swap-chain-keyed resources (framebuffers, image views, depth
  // image/view) shared by recreate() and cleanup(). Leaves the render pass
  // and swap-chain handle untouched.
  void destroyImageResources();
  void cleanup();

  [[nodiscard]] auto findDepthFormat() const -> VkFormat;
  [[nodiscard]] auto findSupportedFormat(
      const std::vector<VkFormat> &candidates, VkImageTiling tiling,
      VkFormatFeatureFlags features) const -> VkFormat;

  VulkanContext &ctx;
  GLFWwindow *window;
  // Surface-format encoding preference (UNORM vs sRGB). Fixed at construction
  // and reused on every recreate() so the format choice is stable across
  // resizes.
  SurfaceFormatPreference formatPreference;
  // One bit per PresentMode value whose fallback to FIFO has already been
  // reported, so the warning appears once per requested mode rather than on
  // every resize.
  uint32_t reportedPresentFallbacks{0};
};
