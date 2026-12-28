// Vulkan 1.3 behind the native renderer (see nhl3on3_gpu.h).
//
// The Vulkan library is loaded at run time, so the game starts without one. The renderer's HLSL
// becomes SPIR-V through glslang. Resource registers map to one descriptor set: constants b0 at
// binding 0 (vertex) and 1 (pixel), vertex buffers at 8, textures at 16, samplers at 64.

#include "nhl3on3_gpu.h"

#if defined(NHL3ON3_HAS_VULKAN)

#if defined(_WIN32)
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#if defined(_WIN32)
#include <vulkan/vulkan_win32.h>
#else
// The surface structs only need these names, not the X11 and Wayland headers.
typedef struct _XDisplay Display;
typedef unsigned long Window;
typedef unsigned long VisualID;
struct wl_display;
struct wl_surface;
#include <vulkan/vulkan_wayland.h>
#include <vulkan/vulkan_xlib.h>
#endif

#define VMA_IMPLEMENTATION
#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#endif
#include <vk_mem_alloc.h>
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#include <SPIRV/GlslangToSpv.h>
#include <StandAlone/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <map>
#include <thread>
#include <unordered_map>

#include <rex/logging/log_category.h>

namespace nhl3on3::gpu {
namespace {

#define NHL3_VK_INSTANCE(X)                                                                                         \
  X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceFeatures2) \
  X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceFormatProperties)                                  \
  X(vkGetPhysicalDeviceSurfaceSupportKHR) X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR)                                \
  X(vkGetPhysicalDeviceSurfaceFormatsKHR) X(vkGetPhysicalDeviceSurfacePresentModesKHR)                                \
  X(vkEnumerateDeviceExtensionProperties) X(vkCreateDevice) X(vkGetDeviceProcAddr) X(vkDestroySurfaceKHR)

#define NHL3_VK_DEVICE(X)                                                                                          \
  X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkDeviceWaitIdle) X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR)        \
  X(vkGetSwapchainImagesKHR) X(vkAcquireNextImageKHR) X(vkQueuePresentKHR) X(vkQueueSubmit2) X(vkCreateSemaphore)    \
  X(vkDestroySemaphore) X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences) X(vkCreateCommandPool) \
  X(vkDestroyCommandPool) X(vkResetCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer)                  \
  X(vkEndCommandBuffer) X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) X(vkCreateDescriptorPool)     \
  X(vkDestroyDescriptorPool) X(vkResetDescriptorPool) X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets)          \
  X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) X(vkCreateGraphicsPipelines) X(vkDestroyPipeline)             \
  X(vkCreateShaderModule) X(vkDestroyShaderModule) X(vkCreateImageView) X(vkDestroyImageView) X(vkCreateSampler)     \
  X(vkDestroySampler) X(vkCmdPipelineBarrier2) X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdClearAttachments)  \
  X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdBindIndexBuffer) X(vkCmdSetViewport) X(vkCmdSetScissor)     \
  X(vkCmdSetStencilReference) X(vkCmdDrawIndexed) X(vkCmdDraw) X(vkCmdCopyBufferToImage) X(vkCmdCopyImage)           \
  X(vkCmdCopyImageToBuffer) X(vkCreateQueryPool) X(vkDestroyQueryPool) X(vkCmdResetQueryPool) X(vkCmdWriteTimestamp2) \
  X(vkGetQueryPoolResults)

constexpr VkFormat kColorFormat = VK_FORMAT_R8G8B8A8_UNORM;
constexpr VkPipelineStageFlags2 kShaderStages = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
constexpr uint32_t kVertexConstantsBinding = 0, kPixelConstantsBinding = 1, kVertexBufferBinding = 8, kTextureBinding = 16,
                   kSamplerBinding = 64;
constexpr uint32_t kSetsPerPool = 1024;
constexpr uint32_t kAlphaTestId = 0;  // the specialization constant that turns a pixel shader's alpha test off

struct FormatInfo {
  VkFormat format;
  uint32_t block_bytes, block_size;
};

// Packed formats: Direct3D names the lowest bits first, Vulkan the highest.
FormatInfo HostFormat(Format format) {
  switch (format) {
    case Format::kR8: return {VK_FORMAT_R8_UNORM, 1, 1};
    case Format::kRG8: return {VK_FORMAT_R8G8_UNORM, 2, 1};
    case Format::kRGBA8: return {VK_FORMAT_R8G8B8A8_UNORM, 4, 1};
    case Format::kB5G6R5: return {VK_FORMAT_R5G6B5_UNORM_PACK16, 2, 1};
    case Format::kB5G5R5A1: return {VK_FORMAT_A1R5G5B5_UNORM_PACK16, 2, 1};
    case Format::kB4G4R4A4: return {VK_FORMAT_A4R4G4B4_UNORM_PACK16, 2, 1};
    case Format::kRGB10A2: return {VK_FORMAT_A2B10G10R10_UNORM_PACK32, 4, 1};
    case Format::kBC1: return {VK_FORMAT_BC1_RGBA_UNORM_BLOCK, 8, 4};
    case Format::kBC2: return {VK_FORMAT_BC2_UNORM_BLOCK, 16, 4};
    case Format::kBC3: return {VK_FORMAT_BC3_UNORM_BLOCK, 16, 4};
    case Format::kBC5: return {VK_FORMAT_BC5_UNORM_BLOCK, 16, 4};
    case Format::kR16F: return {VK_FORMAT_R16_SFLOAT, 2, 1};
    case Format::kRG16F: return {VK_FORMAT_R16G16_SFLOAT, 4, 1};
    case Format::kRGBA16F: return {VK_FORMAT_R16G16B16A16_SFLOAT, 8, 1};
    case Format::kR32F: return {VK_FORMAT_R32_SFLOAT, 4, 1};
    case Format::kRG32F: return {VK_FORMAT_R32G32_SFLOAT, 8, 1};
    case Format::kRGBA32F: return {VK_FORMAT_R32G32B32A32_SFLOAT, 16, 1};
    default: return {VK_FORMAT_UNDEFINED, 0, 1};
  }
}

VkBlendFactor BlendFactor(uint32_t f, bool alpha) {
  switch (f) {
    case 0: return VK_BLEND_FACTOR_ZERO;
    case 1: return VK_BLEND_FACTOR_ONE;
    case 4: return alpha ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_SRC_COLOR;
    case 5: return alpha ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 6: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 7: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 8: return alpha ? VK_BLEND_FACTOR_DST_ALPHA : VK_BLEND_FACTOR_DST_COLOR;
    case 9: return alpha ? VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 10: return VK_BLEND_FACTOR_DST_ALPHA;
    case 11: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 12: case 14: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 13: case 15: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 16: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    default: return VK_BLEND_FACTOR_ONE;
  }
}

VkBlendOp BlendOp(uint32_t op) {
  switch (op) {
    case 1: return VK_BLEND_OP_SUBTRACT;
    case 2: return VK_BLEND_OP_MIN;
    case 3: return VK_BLEND_OP_MAX;
    case 4: return VK_BLEND_OP_REVERSE_SUBTRACT;
    default: return VK_BLEND_OP_ADD;
  }
}

class VulkanDevice;

struct Image {
  VkImage image = VK_NULL_HANDLE;
  VmaAllocation memory = nullptr;
  VkImageView view = VK_NULL_HANDLE;
};

struct Buffer {
  VkBuffer buffer = VK_NULL_HANDLE;
  VmaAllocation memory = nullptr;
  uint8_t* cpu = nullptr;
};

struct VulkanTexture final : Texture {
  ~VulkanTexture() override;
  VulkanDevice* device = nullptr;
  Image image;
  VkImageView plain = VK_NULL_HANDLE;  // to draw into it: such a view cannot reorder the components
  mutable uint64_t used_in = 0;  // the last frame that drew with it
};

struct VulkanTarget final : RenderTarget {
  ~VulkanTarget() override;
  VulkanDevice* device = nullptr;
  Image color, depth;
  VkImageView depth_only = VK_NULL_HANDLE;  // to read the depth in a shader
};

struct VulkanShader final : Shader {
  ~VulkanShader() override;
  VulkanDevice* device = nullptr;
  VkShaderModule module = VK_NULL_HANDLE;
};

struct VulkanPipeline final : Pipeline {
  ~VulkanPipeline() override;
  VulkanDevice* device = nullptr;
  VkPipeline pipeline = VK_NULL_HANDLE;
};

class VulkanDevice final : public Device {
 public:
  ~VulkanDevice() override {
    if (device_) {
      vkDeviceWaitIdle(device_);
      white_.reset();
      Destroy(kept_);
      gray_cube_.reset();
      for (Frame& frame : frames_) {
        FreeRetired(frame);
        Destroy(frame.upload);
        for (VkDescriptorPool pool : frame.pools) vkDestroyDescriptorPool(device_, pool, nullptr);
        if (frame.times) vkDestroyQueryPool(device_, frame.times, nullptr);
        if (frame.commands) vkDestroyCommandPool(device_, frame.commands, nullptr);
        if (frame.fence) vkDestroyFence(device_, frame.fence, nullptr);
        if (frame.acquired) vkDestroySemaphore(device_, frame.acquired, nullptr);
      }
      DestroySwapchainViews();
      if (swapchain_) vkDestroySwapchainKHR(device_, swapchain_, nullptr);
      for (auto& [key, sampler] : samplers_) vkDestroySampler(device_, sampler, nullptr);
      if (blit_) vkDestroyPipeline(device_, blit_, nullptr);
      for (auto& pair : copy_) {
        for (VkPipeline pipeline : pair) if (pipeline) vkDestroyPipeline(device_, pipeline, nullptr);
      }
      if (layout_) vkDestroyPipelineLayout(device_, layout_, nullptr);
      if (set_layout_) vkDestroyDescriptorSetLayout(device_, set_layout_, nullptr);
      if (allocator_) vmaDestroyAllocator(allocator_);
      vkDestroyDevice(device_, nullptr);
    }
    if (instance_) {
      if (surface_) vkDestroySurfaceKHR(instance_, surface_, nullptr);
      if (messenger_) {
        if (auto destroy = Load<PFN_vkDestroyDebugUtilsMessengerEXT>("vkDestroyDebugUtilsMessengerEXT")) destroy(instance_, messenger_, nullptr);
      }
      vkDestroyInstance(instance_, nullptr);
    }
  }

  const char* name() const override { return "Vulkan"; }
  const char* shader_extension() const override { return "2.spv"; }  // 2: with kAlphaTestId

  bool Init(const DeviceDesc& desc) {
    if (!LoadLoader() || !MakeInstance(desc) || !MakeSurface(desc.window) || !MakeDevice()) return false;
    width_ = desc.width, height_ = desc.height;
    if (!MakeAllocator() || !MakeLayouts()) return false;
    for (Frame& frame : frames_) {
      const VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, family_};
      const VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
      const VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
      if (vkCreateCommandPool(device_, &pool, nullptr, &frame.commands) || vkCreateFence(device_, &fence, nullptr, &frame.fence) ||
          vkCreateSemaphore(device_, &semaphore, nullptr, &frame.acquired)) {
        return Fail("frame objects");
      }
      VkCommandBufferAllocateInfo buffers{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
      buffers.commandPool = frame.commands;
      buffers.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
      buffers.commandBufferCount = 2;
      VkCommandBuffer both[2]{};
      if (vkAllocateCommandBuffers(device_, &buffers, both)) return Fail("command buffers");
      frame.setup = both[0], frame.main = both[1];
      frame.upload = MakeBuffer(kUploadSize,
                                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                    VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                false);
      if (!frame.upload.cpu) return Fail("upload memory");
      if (desc.timing && properties_.limits.timestampComputeAndGraphics) {
        VkQueryPoolCreateInfo times{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        times.queryType = VK_QUERY_TYPE_TIMESTAMP;
        times.queryCount = 2;
        if (vkCreateQueryPool(device_, &times, nullptr, &frame.times)) return Fail("timestamps");
      }
    }
    kept_ = MakeBuffer(kKeptSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false);  // without it everything is copied in every frame
    if (!MakePlaceholders()) return Fail("placeholder textures");
    if (!MakeCopyPipelines()) return Fail("copy pipelines");
    MakeSwapchain();
    REXLOG_INFO("[native] Vulkan renderer on {} (Vulkan {}.{}.{}, driver {:08X}, {}x{})", properties_.deviceName,
                VK_API_VERSION_MAJOR(properties_.apiVersion), VK_API_VERSION_MINOR(properties_.apiVersion),
                VK_API_VERSION_PATCH(properties_.apiVersion), properties_.driverVersion, width_, height_);
    return !lost_;
  }

  bool BeginFrame() override {
    if (open_) return true;
    if (lost_) return false;
    index_ = (index_ + 1) % kFramesInFlight;
    Frame& frame = frames_[index_];
    if (!Check(vkWaitForFences(device_, 1, &frame.fence, VK_TRUE, UINT64_MAX), "vkWaitForFences")) return false;
    if (uint64_t at[2]; frame.timed && !vkGetQueryPoolResults(device_, frame.times, 0, 2, sizeof(at), at, 8, VK_QUERY_RESULT_64_BIT)) {
      stats_.gpu_ms = double(at[1] - at[0]) * double(properties_.limits.timestampPeriod) * 1e-6;
    }
    frame.timed = false;
    stats_.passes = stats_.late_copies = 0;
    FreeRetired(frame);
    vkResetCommandPool(device_, frame.commands, 0);
    for (VkDescriptorPool pool : frame.pools) vkResetDescriptorPool(device_, pool, 0);
    frame.pool = 0;
    frame.sets = 0;
    frame.used = 0;
    frame.more = {};
    overflow_logged_ = false;
    StartCommands(frame);
    if (frame.times) {
      vkCmdResetQueryPool(frame.setup, frame.times, 0, 2);
      vkCmdWriteTimestamp2(frame.setup, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, frame.times, 0);
    }
    open_ = true;
    return true;
  }

  Upload Alloc(size_t size, size_t align) override {
    Frame& frame = frames_[index_];
    align = std::max(align, alignment_);
    const size_t at = (frame.used + align - 1) & ~(align - 1);
    if (at + size > kUploadSize) {
      if (!overflow_logged_) REXLOG_WARN("[native] upload buffer full; draws dropped this frame");
      overflow_logged_ = true;
      return {};
    }
    frame.used = at + size;
    return {frame.upload.cpu + at, at, frame.upload.buffer};
  }

  Upload Keep(size_t size) override {
    const size_t at = (kept_used_ + alignment_ - 1) & ~(alignment_ - 1);
    if (!kept_.cpu || at + size > kKeptSize) return {};
    kept_used_ = at + size;
    return {kept_.cpu + at, at, kept_.buffer};
  }
  void ReleaseKept() override { kept_used_ = 0; }

  Upload AllocTexture(size_t size) override {
    Frame& frame = frames_[index_];
    if (frame.used + size < kUploadSize / 2) return Alloc(size, 512);
    if (!frame.more.cpu || frame.more_used + size > frame.more_size) {
      frame.more_size = std::max(size, size_t(16) << 20);
      frame.more_used = 0;
      frame.more = {};
      const Buffer buffer = MakeBuffer(frame.more_size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false);
      if (!buffer.cpu) return {};
      frame.more = {buffer.cpu, 0, buffer.buffer};
      frame.buffers.push_back(buffer);
    }
    const Upload up{frame.more.cpu + frame.more_used, frame.more_used, frame.more.buffer};
    frame.more_used = (frame.more_used + size + 511) & ~size_t(511);
    return up;
  }

  std::shared_ptr<Texture> CreateTexture(const TextureDesc& desc) override {
    const VkFormat format = HostFormat(desc.format).format;
    VkFormatProperties support{};
    vkGetPhysicalDeviceFormatProperties(physical_, format, &support);
    if (!(support.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
      if (unsupported_[int(format)]++ == 0) REXLOG_WARN("[native] Vulkan: this GPU cannot sample format {}", int(format));
      return nullptr;
    }
    auto texture = std::make_shared<VulkanTexture>();
    texture->device = this;
    texture->width = desc.width, texture->height = desc.height, texture->levels = desc.levels;
    texture->cube = desc.cube, texture->format = desc.format;
    const VkImageUsageFlags usage = desc.target ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0;
    if (!MakeImage(texture->image, desc, format, usage | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT)) {
      return nullptr;
    }
    if (desc.target) {
      VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      view.image = texture->image.image;
      view.viewType = VK_IMAGE_VIEW_TYPE_2D;
      view.format = format;
      view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      if (vkCreateImageView(device_, &view, nullptr, &texture->plain)) return nullptr;
    }
    ImageBarrier(frames_[index_].setup, texture->image.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                 kShaderStages | VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    return texture;
  }

  void CopyToTexture(Texture& texture, const Upload& from, const TextureCopy* copies, size_t count) override {
    auto& t = static_cast<VulkanTexture&>(texture);
    // A texture this frame has not drawn with yet is filled before the frame's draws, which leaves
    // the render pass alone. The bone matrices are rewritten between draws and must stay in order.
    VkCommandBuffer commands = frames_[index_].setup;
    if (t.used_in == serial_) {
      stats_.late_copies += rendering_;
      EndRendering();
      commands = frames_[index_].main;
    }
    const FormatInfo format = HostFormat(texture.format);
    ImageBarrier(commands, t.image.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kShaderStages | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                 VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    regions_.clear();
    for (size_t i = 0; i < count; ++i) {
      const TextureCopy& copy = copies[i];
      VkBufferImageCopy region{};
      region.bufferOffset = from.offset + copy.offset;
      region.bufferRowLength = copy.row_pitch / format.block_bytes * format.block_size;
      region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, copy.level, copy.face, 1};
      // Small levels of a block-compressed texture end inside a block.
      region.imageExtent = {std::min(copy.width, std::max(texture.width >> copy.level, 1u)),
                            std::min(copy.height, std::max(texture.height >> copy.level, 1u)), 1};
      regions_.push_back(region);
    }
    vkCmdCopyBufferToImage(commands, static_cast<VkBuffer>(from.buffer), t.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           uint32_t(regions_.size()), regions_.data());
    ImageBarrier(commands, t.image.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                 kShaderStages, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
  }

  uint32_t SupportedSamples(uint32_t wanted) const override {
    const auto& limits = properties_.limits;
    const VkSampleCountFlags both = limits.framebufferColorSampleCounts & limits.framebufferDepthSampleCounts & limits.framebufferStencilSampleCounts &
                                    limits.sampledImageColorSampleCounts & limits.sampledImageDepthSampleCounts;
    for (uint32_t samples = wanted; samples <= 4; samples *= 2) {
      if (both & samples) return samples;  // the flags are the numbers
    }
    return 1;
  }

  std::unique_ptr<RenderTarget> CreateRenderTarget(uint32_t width, uint32_t height, uint32_t samples) override {
    auto target = std::make_unique<VulkanTarget>();
    target->device = this;
    target->width = width, target->height = height, target->samples = samples;
    const TextureDesc desc{width, height};
    if (!MakeImage(target->color, desc, kColorFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT, samples) ||
        !MakeImage(target->depth, desc, depth_format_, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                   VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, samples)) {
      return nullptr;
    }
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = target->depth.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = depth_format_;
    view.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(device_, &view, nullptr, &target->depth_only)) return nullptr;
    VkCommandBuffer commands = frames_[index_].setup;
    ImageBarrier(commands, target->color.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                 VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    ImageBarrier(commands, target->depth.image, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                 VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                 VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                 VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    return target;
  }

  void SetTarget(RenderTarget& target) override {
    if (target_ == &target) return;
    EndRendering();
    target_ = static_cast<VulkanTarget*>(&target);
  }

  void Clear(RenderTarget& target, const ClearCall& call) override {
    SetTarget(target);
    const bool whole = call.left <= 0 && call.top <= 0 && call.right >= int32_t(target.width) && call.bottom >= int32_t(target.height);
    if (whole && !rendering_) {  // becomes the load operation of the pass
      if (call.color) clear_.color = true, std::copy(call.rgba, call.rgba + 4, clear_.rgba);
      if (call.depth) clear_.depth = true, clear_.z = call.z;
      if (call.stencil) clear_.stencil = true, clear_.stencil_value = call.stencil_value;
      return;
    }
    StartRendering();
    VkClearAttachment parts[2]{};
    uint32_t count = 0;
    if (call.color) {
      parts[count].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      std::copy(call.rgba, call.rgba + 4, parts[count++].clearValue.color.float32);
    }
    if (call.depth || call.stencil) {
      parts[count].aspectMask = VkImageAspectFlags((call.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (call.stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0));
      parts[count++].clearValue.depthStencil = {call.z, call.stencil_value};
    }
    VkClearRect rect{{{call.left, call.top}, {uint32_t(call.right - call.left), uint32_t(call.bottom - call.top)}}, 0, 1};
    if (count) vkCmdClearAttachments(frames_[index_].main, count, parts, 1, &rect);
  }

  void Draw(const DrawCall& call) override {
    if (!target_ || call.width <= 0 || call.height <= 0) return;
    Frame& frame = frames_[index_];
    const VkDescriptorSet set = AllocateSet(frame);
    if (!set) return;
    VkWriteDescriptorSet writes[2 + kVertexBuffers + kTextureSlots + kSamplerSlots];
    VkDescriptorBufferInfo buffers[2 + kVertexBuffers];
    VkDescriptorImageInfo images[kTextureSlots + kSamplerSlots];
    uint32_t write_count = 0, buffer_count = 0, image_count = 0;
    auto write = [&](uint32_t binding, VkDescriptorType type) -> VkWriteDescriptorSet& {
      return writes[write_count++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, binding, 0, 1, type, nullptr, nullptr, nullptr};
    };
    auto buffer = [&](uint32_t binding, VkDescriptorType type, size_t offset, size_t size) {
      buffers[buffer_count] = {frame.upload.buffer, offset, size};
      write(binding, type).pBufferInfo = &buffers[buffer_count++];
    };
    buffer(kVertexConstantsBinding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, call.vs_constants, call.constants_size);
    buffer(kPixelConstantsBinding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, call.ps_constants, call.constants_size);
    for (uint32_t i = 0; i < call.vertex_buffers; ++i) {
      buffer(kVertexBufferBinding + i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, call.vertices[i].offset, (call.vertices[i].size + 3) & ~size_t(3));
      if (call.vertices[i].kept) buffers[buffer_count - 1].buffer = kept_.buffer;
    }
    for (uint32_t i = 0; i < kTextureSlots; ++i) {
      const auto& slot = call.textures[i];
      if (!slot.used) continue;
      const auto* texture = static_cast<const VulkanTexture*>(slot.texture ? slot.texture : slot.cube ? gray_cube_.get() : white_.get());
      texture->used_in = serial_;
      images[image_count] = {VK_NULL_HANDLE, texture->image.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      write(kTextureBinding + i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE).pImageInfo = &images[image_count++];
    }
    for (uint32_t i = 0; i < kSamplerSlots; ++i) {
      if (!call.samplers[i]) continue;
      images[image_count] = {GetSampler(call.samplers[i]), VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
      write(kSamplerBinding + i, VK_DESCRIPTOR_TYPE_SAMPLER).pImageInfo = &images[image_count++];
    }
    vkUpdateDescriptorSets(device_, write_count, writes, 0, nullptr);

    StartRendering();
    const VkPipeline pipeline = static_cast<VulkanPipeline*>(call.pipeline)->pipeline;
    if (pipeline != pipeline_) vkCmdBindPipeline(frame.main, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    pipeline_ = pipeline;
    vkCmdBindDescriptorSets(frame.main, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &set, 0, nullptr);
    SetViewport(call.x, call.y, call.width, call.height, call.min_depth, call.max_depth, target_->width, target_->height);
    if (stencil_ref_ != call.stencil_ref) vkCmdSetStencilReference(frame.main, VK_STENCIL_FACE_FRONT_AND_BACK, call.stencil_ref);
    stencil_ref_ = call.stencil_ref;
    // The whole upload buffer is the index buffer; Alloc aligns to 16 bytes, so any offset is an index.
    const VkIndexType type = call.wide_indices ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
    if (index_type_ != type) vkCmdBindIndexBuffer(frame.main, frame.upload.buffer, 0, type);
    index_type_ = type;
    vkCmdDrawIndexed(frame.main, call.index_count, 1, uint32_t(call.indices / (call.wide_indices ? 4 : 2)), 0, 0);
  }

  void CopyTarget(RenderTarget& from, Texture& to, const CopyCall& call) override {
    EndRendering();
    if (call.depth || from.samples > 1 || call.scale != 1.0f) return DrawCopy(static_cast<VulkanTarget&>(from), static_cast<VulkanTexture&>(to), call);
    VkCommandBuffer commands = frames_[index_].main;
    const VkImage source = static_cast<VulkanTarget&>(from).color.image;
    auto& dest = static_cast<VulkanTexture&>(to);
    dest.used_in = serial_;
    ColorToTransfer(source);
    ImageBarrier(commands, dest.image.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kShaderStages | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                 VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkImageCopy region{};
    region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.extent = {std::min(from.width, to.width), std::min(from.height, to.height), 1};
    vkCmdCopyImage(commands, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dest.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    ImageBarrier(commands, dest.image.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                 kShaderStages, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    TransferToColor(source);
  }

  std::vector<uint8_t> CompileShader(const std::string& hlsl, bool vertex, std::string& error) override {
    static const bool started = glslang::InitializeProcess();
    if (!started) {
      error = "glslang did not start";
      return {};
    }
    // Vertex buffers sit in the same set as the rest; varyings are matched by number, as Direct3D
    // matches them by name.
    std::string source = hlsl;
    auto replace = [&](const std::string& what, auto&& with) {
      for (size_t at = 0; (at = source.find(what, at)) != std::string::npos;) at = with(at);
    };
    replace(", space1)", [&](size_t at) { source.replace(at, 9, ")"); return at; });
    replace(" : TEXCOORD", [&](size_t at) {
      const std::string number = std::to_string(std::strtoul(source.c_str() + at + 11, nullptr, 10));
      const size_t type = source.rfind("float", at);
      const std::string location = "[[vk::location(" + number + ")]] ";
      source.insert(type, location);
      return at + location.size() + 11;
    });
    // A shader that may discard pixels keeps the GPU from settling depth early, and few draws test alpha.
    if (!vertex) {
      replace("if (!alpha_passes(", [&](size_t at) { source.replace(at, 4, "if (alpha_test_ && "); return at + 19; });
      source.insert(0, "[[vk::constant_id(" + std::to_string(kAlphaTestId) + ")]] const bool alpha_test_ = true;\n");
    }
    const EShLanguage stage = vertex ? EShLangVertex : EShLangFragment;
    const auto messages = EShMessages(EShMsgSpvRules | EShMsgVulkanRules | EShMsgReadHlsl);
    glslang::TShader shader(stage);
    const char* text = source.c_str();
    shader.setStrings(&text, 1);
    shader.setEntryPoint("main");
    shader.setSourceEntryPoint("main");
    shader.setEnvInput(glslang::EShSourceHlsl, stage, glslang::EShClientVulkan, 100);
    // The SDK's glslang declares HLSL's buffers in a way that SPIR-V after 1.3 no longer has.
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_1);
    shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
    shader.setShiftBinding(glslang::EResUbo, vertex ? kVertexConstantsBinding : kPixelConstantsBinding);
    shader.setShiftBinding(glslang::EResSsbo, kVertexBufferBinding);
    shader.setShiftBinding(glslang::EResTexture, kTextureBinding);
    shader.setShiftBinding(glslang::EResSampler, kSamplerBinding);
    if (!shader.parse(&glslang::DefaultTBuiltInResource, 100, false, messages)) {
      error = shader.getInfoLog();
      return {};
    }
    glslang::TProgram program;
    program.addShader(&shader);
    if (!program.link(messages) || !program.mapIO()) {
      error = program.getInfoLog();
      return {};
    }
    std::vector<unsigned int> words;
    glslang::GlslangToSpv(*program.getIntermediate(stage), words);
    const auto* bytes = reinterpret_cast<const uint8_t*>(words.data());
    return {bytes, bytes + words.size() * 4};
  }

  std::unique_ptr<Shader> CreateShader(const std::vector<uint8_t>& code, bool) override {
    std::vector<uint32_t> words(code.size() / 4);
    std::memcpy(words.data(), code.data(), words.size() * 4);
    auto shader = std::make_unique<VulkanShader>();
    shader->device = this;
    const VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, words.size() * 4, words.data()};
    if (words.empty() || vkCreateShaderModule(device_, &info, nullptr, &shader->module)) return nullptr;
    return shader;
  }

  std::unique_ptr<Pipeline> CreatePipeline(const PipelineDesc& in) override {
    static const VkCompareOp kFuncs[8] = {VK_COMPARE_OP_NEVER,   VK_COMPARE_OP_LESS,      VK_COMPARE_OP_EQUAL,
                                          VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_GREATER, VK_COMPARE_OP_NOT_EQUAL,
                                          VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_ALWAYS};
    static const VkStencilOp kOps[8] = {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_ZERO, VK_STENCIL_OP_REPLACE,
                                        VK_STENCIL_OP_INCREMENT_AND_CLAMP, VK_STENCIL_OP_DECREMENT_AND_CLAMP, VK_STENCIL_OP_INVERT,
                                        VK_STENCIL_OP_INCREMENT_AND_WRAP, VK_STENCIL_OP_DECREMENT_AND_WRAP};
    PipelineState state;
    state.vs = static_cast<const VulkanShader*>(in.vs)->module;
    state.ps = static_cast<const VulkanShader*>(in.ps)->module;
    state.strip = in.strip;
    state.samples = in.samples;
    state.alpha_test = in.alpha_test;
    state.alpha_to_coverage = in.alpha_to_coverage && in.samples > 1;
    const uint32_t cull = in.mode_control & 3;
    state.cull = cull == 1 ? VK_CULL_MODE_FRONT_BIT : cull == 2 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    state.front = (in.mode_control & 4) ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    const uint32_t depth = in.depth_control;
    state.depth.depthTestEnable = (depth & 2) != 0;
    state.depth.depthWriteEnable = (depth & 4) != 0;
    state.depth.depthCompareOp = kFuncs[(depth >> 4) & 7];
    if (depth & 1) {
      auto side = [&](uint32_t bits) {  // function, then the fail, pass and depth fail operations
        return VkStencilOpState{kOps[(bits >> 3) & 7], kOps[(bits >> 6) & 7], kOps[(bits >> 9) & 7], kFuncs[bits & 7],
                                in.stencil_masks >> 8 & 0xFF, in.stencil_masks >> 16 & 0xFF, 0};
      };
      state.depth.stencilTestEnable = VK_TRUE;
      state.depth.front = side(depth >> 8);
      state.depth.back = side((depth & 0x80) ? depth >> 20 : depth >> 8);
    }
    const uint32_t src = in.blend & 0x1F, op = (in.blend >> 5) & 7, dst = (in.blend >> 8) & 0x1F;
    const uint32_t asrc = (in.blend >> 16) & 0x1F, aop = (in.blend >> 21) & 7, adst = (in.blend >> 24) & 0x1F;
    state.blend = {!(src == 1 && dst == 0 && op == 0 && asrc == 1 && adst == 0 && aop == 0),
                   BlendFactor(src, false), BlendFactor(dst, false), BlendOp(op),
                   BlendFactor(asrc, true), BlendFactor(adst, true), BlendOp(aop), in.color_mask & 0xF};
    state.color = kColorFormat;
    auto pipeline = std::make_unique<VulkanPipeline>();
    pipeline->device = this;
    pipeline->pipeline = MakePipeline(state);
    return pipeline->pipeline ? std::move(pipeline) : nullptr;
  }

  void Read(const Texture* texture, Pixels done) override {
    if (!texture) {
      window_reads_.push_back(std::move(done));
      return;
    }
    EndRendering();
    const VkImage image = static_cast<const VulkanTexture*>(texture)->image.image;
    VkCommandBuffer commands = frames_[index_].main;
    ImageBarrier(commands, image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    ReadImage(image, texture->width, texture->height, false, std::move(done));
    ImageBarrier(commands, image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_NONE, kShaderStages, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
  }

  bool ReadNow(const Texture& texture, Pixels done) override {
    if (!open_ || lost_) return false;
    Frame& frame = frames_[index_];
    Read(&texture, std::move(done));
    vkEndCommandBuffer(frame.setup);
    vkEndCommandBuffer(frame.main);
    const VkCommandBufferSubmitInfo commands[2] = {{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, frame.setup, 0},
                                                   {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, frame.main, 0}};
    VkSubmitInfo2 submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    submit.commandBufferInfoCount = 2;
    submit.pCommandBufferInfos = commands;
    vkResetFences(device_, 1, &frame.fence);
    if (!Check(vkQueueSubmit2(queue_, 1, &submit, frame.fence), "vkQueueSubmit2")) return false;
    FinishReads(frame);
    vkResetCommandPool(device_, frame.commands, 0);  // the frame goes on in the same memory
    StartCommands(frame);
    return !lost_;
  }

  bool Present(const Texture* front, uint32_t window_width, uint32_t window_height, PresentMode mode) override {
    if (!open_) return !lost_;
    Frame& frame = frames_[index_];
    EndRendering();
    if (window_width != width_ || window_height != height_ || mode != mode_ || !swapchain_) {
      width_ = window_width, height_ = window_height, mode_ = mode;
      MakeSwapchain();
    }
    uint32_t image = 0;
    bool acquired = false;
    for (int attempt = 0; attempt < 2 && swapchain_ && !acquired; ++attempt) {
      const VkResult result = vkAcquireNextImageKHR(device_, swapchain_, UINT64_MAX, frame.acquired, VK_NULL_HANDLE, &image);
      if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        MakeSwapchain();
      } else if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) {
        acquired = true;
      } else if (!Check(result, "vkAcquireNextImageKHR")) {
        break;
      }
    }
    if (acquired) DrawWindow(front, image);
    window_reads_.clear();
    if (frame.times) vkCmdWriteTimestamp2(frame.main, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, frame.times, 1), frame.timed = true;
    vkEndCommandBuffer(frame.setup);
    vkEndCommandBuffer(frame.main);
    open_ = false;

    const VkCommandBufferSubmitInfo commands[2] = {{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, frame.setup, 0},
                                                   {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, frame.main, 0}};
    const VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, frame.acquired, 0,
                                     VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0};
    VkSemaphoreSubmitInfo signal = wait;
    signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    if (acquired) signal.semaphore = images_[image].drawn;
    VkSubmitInfo2 submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    submit.commandBufferInfoCount = 2;
    submit.pCommandBufferInfos = commands;
    submit.waitSemaphoreInfoCount = submit.signalSemaphoreInfoCount = acquired ? 1 : 0;
    submit.pWaitSemaphoreInfos = &wait;
    submit.pSignalSemaphoreInfos = &signal;
    vkResetFences(device_, 1, &frame.fence);
    if (!Check(vkQueueSubmit2(queue_, 1, &submit, frame.fence), "vkQueueSubmit2")) return false;
    if (acquired) {
      VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
      present.waitSemaphoreCount = 1;
      present.pWaitSemaphores = &images_[image].drawn;
      present.swapchainCount = 1;
      present.pSwapchains = &swapchain_;
      present.pImageIndices = &image;
      const VkResult result = vkQueuePresentKHR(queue_, &present);
      if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        MakeSwapchain();
      } else if (result != VK_SUBOPTIMAL_KHR) {
        Check(result, "vkQueuePresentKHR");
      }
    } else if (mode == PresentMode::kVsync && !lost_) {  // a minimized window has nothing to wait for
      std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
    FinishReads(frame);
    return !lost_;
  }

  void WaitIdle() override {
    if (device_) vkDeviceWaitIdle(device_);
  }

  bool SplitsAlphaTest() const override { return true; }
  Stats GetStats() const override { return stats_; }

  // For the objects' destructors.
  void Retire(Image& image) { frames_[index_].images.push_back(image); }
  void Destroy(VkShaderModule module) { vkDestroyShaderModule(device_, module, nullptr); }
  void Destroy(VkPipeline pipeline) { vkDestroyPipeline(device_, pipeline, nullptr); }

 private:
  struct PendingRead {
    Buffer buffer;
    uint32_t width = 0, height = 0;
    bool swap_red_blue = false;
    Pixels done;
  };
  struct Frame {
    VkCommandPool commands = VK_NULL_HANDLE;
    Upload more;  // a further buffer for textures, among `buffers`
    size_t more_used = 0, more_size = 0;
    VkCommandBuffer setup = VK_NULL_HANDLE;  // runs before `main`: new textures
    VkCommandBuffer main = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkQueryPool times = VK_NULL_HANDLE;  // when the frame's commands began and ended
    bool timed = false;
    VkSemaphore acquired = VK_NULL_HANDLE;
    Buffer upload;
    size_t used = 0;
    std::vector<VkDescriptorPool> pools;
    size_t pool = 0;
    uint32_t sets = 0;             // taken from the current pool
    std::vector<Image> images;     // released when the frame is reused
    std::vector<Buffer> buffers;
  };
  struct WindowImage {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkSemaphore drawn = VK_NULL_HANDLE;
  };
  struct PipelineState {
    VkShaderModule vs = VK_NULL_HANDLE, ps = VK_NULL_HANDLE;
    bool strip = false, alpha_to_coverage = false, alpha_test = true;
    uint32_t samples = 1;
    VkCullModeFlags cull = VK_CULL_MODE_NONE;
    VkFrontFace front = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState blend{};
    VkFormat color = VK_FORMAT_UNDEFINED;
    bool has_depth = true;
  };

  bool Fail(const char* what) {
    REXLOG_ERROR("[native] Vulkan: {} failed", what);
    return false;
  }

  bool Check(VkResult result, const char* what) {
    if (result >= 0) return true;
    REXLOG_ERROR("[native] Vulkan: {} failed ({})", what, int(result));
    lost_ = true;
    return false;
  }

  template <typename F>
  F Load(const char* name) {
    return reinterpret_cast<F>(vkGetInstanceProcAddr(instance_, name));
  }

  // Setup --------------------------------------------------------------------

  bool LoadLoader() {
#if defined(_WIN32)
    const HMODULE library = LoadLibraryW(L"vulkan-1.dll");
    if (library) vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(reinterpret_cast<void*>(GetProcAddress(library, "vkGetInstanceProcAddr")));
#else
    void* library = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (library) vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, "vkGetInstanceProcAddr"));
#endif
    if (!vkGetInstanceProcAddr) REXLOG_ERROR("[native] Vulkan: no Vulkan library on this system");
    return vkGetInstanceProcAddr != nullptr;
  }

  static VkBool32 VKAPI_PTR OnMessage(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT,
                                      const VkDebugUtilsMessengerCallbackDataEXT* data, void* self) {
    if (static_cast<VulkanDevice*>(self)->logged_[data->messageIdNumber]++ < 5) {  // per kind
      REXLOG_WARN("[native] Vulkan {} {}: {}", severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT ? "error" : "warning",
                  data->pMessageIdName ? data->pMessageIdName : "", data->pMessage);
    }
    return VK_FALSE;
  }

  bool MakeInstance(const DeviceDesc& desc) {
    const auto version = Load<PFN_vkEnumerateInstanceVersion>("vkEnumerateInstanceVersion");
    const auto create = Load<PFN_vkCreateInstance>("vkCreateInstance");
    uint32_t api = VK_API_VERSION_1_0;
    if (version) version(&api);
    if (!create || api < VK_API_VERSION_1_3) {
      REXLOG_ERROR("[native] Vulkan 1.3 is needed, this system has {}.{}", VK_API_VERSION_MAJOR(api), VK_API_VERSION_MINOR(api));
      return false;
    }
    std::vector<const char*> extensions = {VK_KHR_SURFACE_EXTENSION_NAME}, layers;
#if defined(_WIN32)
    if (desc.window.type == rex::NativeWindow::Type::kWin32) extensions.push_back(VK_KHR_WIN32_SURFACE_EXTENSION_NAME);
#else
    if (desc.window.type == rex::NativeWindow::Type::kX11) extensions.push_back(VK_KHR_XLIB_SURFACE_EXTENSION_NAME);
    if (desc.window.type == rex::NativeWindow::Type::kWayland) extensions.push_back(VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME);
#endif
    if (extensions.size() < 2) return Fail("this kind of window");
    if (desc.debug) {
      const auto list = Load<PFN_vkEnumerateInstanceLayerProperties>("vkEnumerateInstanceLayerProperties");
      uint32_t count = 0;
      list(&count, nullptr);
      std::vector<VkLayerProperties> found(count);
      list(&count, found.data());
      for (const auto& layer : found) {
        if (!std::strcmp(layer.layerName, "VK_LAYER_KHRONOS_validation")) layers.push_back("VK_LAYER_KHRONOS_validation");
      }
      if (!layers.empty()) extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
      REXLOG_INFO("[native] Vulkan validation layer {}", layers.empty() ? "unavailable" : "on");
    }
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "nhl3on3";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    info.pApplicationInfo = &app;
    info.enabledExtensionCount = uint32_t(extensions.size());
    info.ppEnabledExtensionNames = extensions.data();
    info.enabledLayerCount = uint32_t(layers.size());
    info.ppEnabledLayerNames = layers.data();
    if (create(&info, nullptr, &instance_)) return Fail("vkCreateInstance");
#define X(name) if (!(name = Load<PFN_##name>(#name))) return Fail(#name);
    NHL3_VK_INSTANCE(X)
#undef X
    if (!layers.empty()) {
      VkDebugUtilsMessengerCreateInfoEXT messenger{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
      messenger.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
      messenger.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                              VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
      messenger.pfnUserCallback = &OnMessage;
      messenger.pUserData = this;
      if (auto make = Load<PFN_vkCreateDebugUtilsMessengerEXT>("vkCreateDebugUtilsMessengerEXT")) make(instance_, &messenger, nullptr, &messenger_);
    }
    return true;
  }

  bool MakeSurface(const rex::NativeWindow& window) {
    VkResult result = VK_ERROR_EXTENSION_NOT_PRESENT;
#if defined(_WIN32)
    VkWin32SurfaceCreateInfoKHR info{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
    info.hinstance = GetModuleHandleW(nullptr);
    info.hwnd = static_cast<HWND>(window.window);
    if (auto make = Load<PFN_vkCreateWin32SurfaceKHR>("vkCreateWin32SurfaceKHR")) result = make(instance_, &info, nullptr, &surface_);
#else
    if (window.type == rex::NativeWindow::Type::kX11) {
      VkXlibSurfaceCreateInfoKHR info{VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR};
      info.dpy = static_cast<Display*>(window.display);
      info.window = reinterpret_cast<Window>(window.window);
      if (auto make = Load<PFN_vkCreateXlibSurfaceKHR>("vkCreateXlibSurfaceKHR")) result = make(instance_, &info, nullptr, &surface_);
    } else {
      VkWaylandSurfaceCreateInfoKHR info{VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR};
      info.display = static_cast<wl_display*>(window.display);
      info.surface = static_cast<wl_surface*>(window.window);
      if (auto make = Load<PFN_vkCreateWaylandSurfaceKHR>("vkCreateWaylandSurfaceKHR")) result = make(instance_, &info, nullptr, &surface_);
    }
#endif
    return result == VK_SUCCESS || Fail("creating the window surface");
  }

  // The best GPU that has Vulkan 1.3 and can show pictures in the window.
  bool MakeDevice() {
    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance_, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(instance_, &count, devices.data());
    int best = -1;
    for (VkPhysicalDevice device : devices) {
      VkPhysicalDeviceProperties properties;
      vkGetPhysicalDeviceProperties(device, &properties);
      uint32_t families = 0;
      vkGetPhysicalDeviceQueueFamilyProperties(device, &families, nullptr);
      std::vector<VkQueueFamilyProperties> queues(families);
      vkGetPhysicalDeviceQueueFamilyProperties(device, &families, queues.data());
      uint32_t family = UINT32_MAX;
      for (uint32_t i = 0; i < families && family == UINT32_MAX; ++i) {
        VkBool32 shows = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(device, i, surface_, &shows);
        if (shows && (queues[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) family = i;
      }
      uint32_t extension_count = 0;
      vkEnumerateDeviceExtensionProperties(device, nullptr, &extension_count, nullptr);
      std::vector<VkExtensionProperties> extensions(extension_count);
      vkEnumerateDeviceExtensionProperties(device, nullptr, &extension_count, extensions.data());
      const bool swaps = std::any_of(extensions.begin(), extensions.end(), [](const auto& e) {
        return !std::strcmp(e.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
      });
      const auto& limits = properties.limits;
      const bool fits = limits.maxPerStageDescriptorSampledImages >= kTextureSlots && limits.maxPerStageDescriptorSamplers >= kSamplerSlots;
      const bool usable = properties.apiVersion >= VK_API_VERSION_1_3 && family != UINT32_MAX && swaps && fits;
      REXLOG_INFO("[native] Vulkan device {}: {}", properties.deviceName, usable ? "usable" : "not usable (needs Vulkan 1.3 and this window)");
      if (!usable) continue;
      const int score = properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU     ? 3
                        : properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2
                        : properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU    ? 1 : 0;
      if (score > best) best = score, physical_ = device, family_ = family, properties_ = properties;
    }
    if (!physical_) return Fail("finding a usable GPU");

    VkPhysicalDeviceVulkan13Features has13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features has12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &has13};
    VkPhysicalDeviceFeatures2 has{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &has12};
    vkGetPhysicalDeviceFeatures2(physical_, &has);
    VkPhysicalDeviceVulkan13Features use13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    use13.dynamicRendering = use13.synchronization2 = VK_TRUE;  // 1.3 always has these
    use13.shaderDemoteToHelperInvocation = use13.shaderTerminateInvocation = VK_TRUE;
    VkPhysicalDeviceVulkan12Features use12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &use13};
    use12.samplerMirrorClampToEdge = mirror_once_ = has12.samplerMirrorClampToEdge;
    VkPhysicalDeviceFeatures2 use{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &use12};
    use.features.robustBufferAccess = VK_TRUE;  // stray vertex indices read zero or in-range data, as in Direct3D
    use.features.depthClamp = depth_clamp_ = has.features.depthClamp;
    use.features.samplerAnisotropy = has.features.samplerAnisotropy;
    use.features.shaderClipDistance = has.features.shaderClipDistance;
    max_anisotropy_ = has.features.samplerAnisotropy ? properties_.limits.maxSamplerAnisotropy : 1.0f;
    use.features.textureCompressionBC = has.features.textureCompressionBC;
    use.features.shaderImageGatherExtended = has.features.shaderImageGatherExtended;
    if (!has.features.textureCompressionBC) REXLOG_WARN("[native] Vulkan: this GPU has no BC texture formats; most textures will be white");

    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queue.queueFamilyIndex = family_;
    queue.queueCount = 1;
    queue.pQueuePriorities = &priority;
    const char* const extensions[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &use};
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &queue;
    info.enabledExtensionCount = 1;
    info.ppEnabledExtensionNames = extensions;
    if (vkCreateDevice(physical_, &info, nullptr, &device_)) {
      device_ = VK_NULL_HANDLE;
      return Fail("vkCreateDevice");
    }
    bool loaded = true;
#define X(name) loaded = (name = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(device_, #name))) != nullptr && loaded;
    NHL3_VK_DEVICE(X)
#undef X
    if (!loaded) return Fail("loading the device functions");
    vkGetDeviceQueue(device_, family_, 0, &queue_);
    alignment_ = std::max<size_t>(16, size_t(properties_.limits.minStorageBufferOffsetAlignment));
    VkFormatProperties depth{};
    vkGetPhysicalDeviceFormatProperties(physical_, VK_FORMAT_D32_SFLOAT_S8_UINT, &depth);
    depth_format_ = (depth.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) ? VK_FORMAT_D32_SFLOAT_S8_UINT
                                                                                                   : VK_FORMAT_D24_UNORM_S8_UINT;
    return true;
  }

  bool MakeAllocator() {
    VmaVulkanFunctions functions{};
    functions.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
    functions.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
    VmaAllocatorCreateInfo info{};
    info.physicalDevice = physical_;
    info.device = device_;
    info.instance = instance_;
    info.vulkanApiVersion = VK_API_VERSION_1_3;
    info.pVulkanFunctions = &functions;
    info.flags = VMA_ALLOCATOR_CREATE_EXTERNALLY_SYNCHRONIZED_BIT;
    return vmaCreateAllocator(&info, &allocator_) == VK_SUCCESS || Fail("the memory allocator");
  }

  bool MakeLayouts() {
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    auto add = [&](uint32_t first, uint32_t count, VkDescriptorType type, VkShaderStageFlags stages) {
      for (uint32_t i = 0; i < count; ++i) bindings.push_back({first + i, type, 1, stages, nullptr});
    };
    constexpr VkShaderStageFlags kBoth = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    add(kVertexConstantsBinding, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_SHADER_STAGE_VERTEX_BIT);
    add(kPixelConstantsBinding, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_SHADER_STAGE_FRAGMENT_BIT);
    add(kVertexBufferBinding, kVertexBuffers, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_SHADER_STAGE_VERTEX_BIT);
    add(kTextureBinding, kTextureSlots, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kBoth);
    add(kSamplerBinding, kSamplerSlots, VK_DESCRIPTOR_TYPE_SAMPLER, kBoth);
    VkDescriptorSetLayoutCreateInfo set{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set.bindingCount = uint32_t(bindings.size());
    set.pBindings = bindings.data();
    if (vkCreateDescriptorSetLayout(device_, &set, nullptr, &set_layout_)) return Fail("the descriptor layout");
    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.setLayoutCount = 1;
    layout.pSetLayouts = &set_layout_;
    return vkCreatePipelineLayout(device_, &layout, nullptr, &layout_) == VK_SUCCESS || Fail("the pipeline layout");
  }

  bool MakePlaceholders() {
    if (!BeginFrame()) return false;
    white_ = CreateTexture({1, 1, 1, false, Format::kRGBA8, kIdentitySwizzle});
    gray_cube_ = CreateTexture({1, 1, 1, true, Format::kRGBA8, kIdentitySwizzle});
    const Upload up = Alloc(7 * 512, 512);
    if (!white_ || !gray_cube_ || !up.cpu) return false;
    std::memset(up.cpu, 0x80, 6 * 512);
    std::memset(up.cpu + 6 * 512, 0xFF, 512);
    TextureCopy faces[6], white{0, 0, 1, 1, 6 * 512, 256};
    for (uint32_t i = 0; i < 6; ++i) faces[i] = {0, i, 1, 1, i * 512, 256};
    CopyToTexture(*gray_cube_, up, faces, 6);
    CopyToTexture(*white_, up, &white, 1);
    return true;  // the open frame becomes the renderer's first
  }

  // Memory and images ----------------------------------------------------------

  Buffer MakeBuffer(size_t size, VkBufferUsageFlags usage, bool read_back) {
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = size;
    info.usage = usage;
    VmaAllocationCreateInfo memory{};
    memory.usage = VMA_MEMORY_USAGE_AUTO;
    memory.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
                   (read_back ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);
    memory.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    Buffer out;
    VmaAllocationInfo made{};
    if (vmaCreateBuffer(allocator_, &info, &memory, &out.buffer, &out.memory, &made)) return {};
    out.cpu = static_cast<uint8_t*>(made.pMappedData);
    return out;
  }

  void Destroy(const Buffer& buffer) {
    if (buffer.buffer) vmaDestroyBuffer(allocator_, buffer.buffer, buffer.memory);
  }

  bool MakeImage(Image& out, const TextureDesc& desc, VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspect,
                 uint32_t samples = 1) {
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.flags = desc.cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {desc.width, desc.height, 1};
    info.mipLevels = desc.levels;
    info.arrayLayers = desc.cube ? 6 : 1;
    info.samples = VkSampleCountFlagBits(samples);
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = usage;
    VmaAllocationCreateInfo memory{};
    memory.usage = VMA_MEMORY_USAGE_AUTO;
    if (vmaCreateImage(allocator_, &info, &memory, &out.image, &out.memory, nullptr)) {
      out = {};
      return false;
    }
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = out.image;
    view.viewType = desc.cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
    view.format = format;
    if (usage & VK_IMAGE_USAGE_SAMPLED_BIT) {
      static const VkComponentSwizzle kPick[8] = {VK_COMPONENT_SWIZZLE_R,    VK_COMPONENT_SWIZZLE_G,   VK_COMPONENT_SWIZZLE_B,
                                                  VK_COMPONENT_SWIZZLE_A,    VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE,
                                                  VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE};
      view.components = {kPick[desc.swizzle & 7], kPick[desc.swizzle >> 3 & 7], kPick[desc.swizzle >> 6 & 7], kPick[desc.swizzle >> 9 & 7]};
    }
    view.subresourceRange = {aspect, 0, desc.levels, 0, info.arrayLayers};
    return vkCreateImageView(device_, &view, nullptr, &out.view) == VK_SUCCESS;
  }

  void FreeRetired(Frame& frame) {
    for (const Image& image : frame.images) {
      if (image.view) vkDestroyImageView(device_, image.view, nullptr);
      if (image.image) vmaDestroyImage(allocator_, image.image, image.memory);
    }
    frame.images.clear();
    for (const Buffer& buffer : frame.buffers) Destroy(buffer);
    frame.buffers.clear();
  }

  void ImageBarrier(VkCommandBuffer commands, VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to,
                    VkPipelineStageFlags2 from_stage, VkAccessFlags2 from_access, VkPipelineStageFlags2 to_stage, VkAccessFlags2 to_access) {
    VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    barrier.srcStageMask = from_stage;
    barrier.srcAccessMask = from_access;
    barrier.dstStageMask = to_stage;
    barrier.dstAccessMask = to_access;
    barrier.oldLayout = from;
    barrier.newLayout = to;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    VkDependencyInfo info{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    info.imageMemoryBarrierCount = 1;
    info.pImageMemoryBarriers = &barrier;
    vkCmdPipelineBarrier2(commands, &info);
  }

  void ColorToTransfer(VkImage image) {
    ImageBarrier(frames_[index_].main, image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                 VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
  }

  void TransferToColor(VkImage image) {
    ImageBarrier(frames_[index_].main, image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_NONE,
                 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                 VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
  }

  // Drawing --------------------------------------------------------------------

  // Opens the render pass on the current target; copies in between close it.
  void StartRendering() {
    if (rendering_ || !target_) return;
    VkCommandBuffer commands = frames_[index_].main;
    // Passes on the same target follow each other.
    constexpr VkPipelineStageFlags2 kStages = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                                              VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    barrier.srcStageMask = barrier.dstStageMask = kStages;
    barrier.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    barrier.dstAccessMask = barrier.srcAccessMask | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
    VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.memoryBarrierCount = 1;
    dependency.pMemoryBarriers = &barrier;
    vkCmdPipelineBarrier2(commands, &dependency);

    VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    color.imageView = target_->color.view;
    color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color.loadOp = clear_.color ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    std::copy(clear_.rgba, clear_.rgba + 4, color.clearValue.color.float32);
    VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    depth.imageView = target_->depth.view;
    depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    depth.loadOp = clear_.depth ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    depth.clearValue.depthStencil = {clear_.z, clear_.stencil_value};
    VkRenderingAttachmentInfo stencil = depth;
    stencil.loadOp = clear_.stencil ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    VkRenderingInfo info{VK_STRUCTURE_TYPE_RENDERING_INFO};
    info.renderArea = {{0, 0}, {target_->width, target_->height}};
    info.layerCount = 1;
    info.colorAttachmentCount = 1;
    info.pColorAttachments = &color;
    info.pDepthAttachment = &depth;
    info.pStencilAttachment = &stencil;
    vkCmdBeginRendering(commands, &info);
    ++stats_.passes;
    clear_ = {};
    rendering_ = true;
  }

  void StartCommands(Frame& frame) {
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(frame.setup, &begin);
    vkBeginCommandBuffer(frame.main, &begin);
    target_ = nullptr;
    rendering_ = false;
    clear_ = {};
    pipeline_ = VK_NULL_HANDLE;
    viewport_ = {};
    scissor_ = {};
    stencil_ref_ = kNotSet;
    index_type_ = VK_INDEX_TYPE_MAX_ENUM;
    ++serial_;
  }

  void EndRendering() {
    if (clear_.color || clear_.depth || clear_.stencil) StartRendering();  // a clear nothing was drawn over
    if (rendering_) vkCmdEndRendering(frames_[index_].main);
    rendering_ = false;
  }

  // Direct3D's y axis points up, Vulkan's down: a negative height turns the picture and keeps the
  // winding of triangles.
  void SetViewport(float x, float y, float width, float height, float min_depth, float max_depth, uint32_t bound_w, uint32_t bound_h) {
    const VkViewport viewport{x, y + height, width, -height, min_depth, max_depth};
    const VkRect2D scissor{{0, 0}, {bound_w, bound_h}};
    // Only what changes: on AMD hardware new values cost the GPU time too.
    if (std::memcmp(&viewport, &viewport_, sizeof(viewport))) vkCmdSetViewport(frames_[index_].main, 0, 1, &viewport);
    if (std::memcmp(&scissor, &scissor_, sizeof(scissor))) vkCmdSetScissor(frames_[index_].main, 0, 1, &scissor);
    viewport_ = viewport, scissor_ = scissor;
  }

  VkDescriptorSet AllocateSet(Frame& frame) {
    if (frame.sets == kSetsPerPool) ++frame.pool, frame.sets = 0;
    if (frame.pool == frame.pools.size()) {
      const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 * kSetsPerPool},
                                            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kVertexBuffers * kSetsPerPool},
                                            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kTextureSlots * kSetsPerPool},
                                            {VK_DESCRIPTOR_TYPE_SAMPLER, kSamplerSlots * kSetsPerPool}};
      const VkDescriptorPoolCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, kSetsPerPool, uint32_t(std::size(sizes)), sizes};
      VkDescriptorPool pool = VK_NULL_HANDLE;
      if (!Check(vkCreateDescriptorPool(device_, &info, nullptr, &pool), "vkCreateDescriptorPool")) return VK_NULL_HANDLE;
      frame.pools.push_back(pool);
    }
    const VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, frame.pools[frame.pool], 1, &set_layout_};
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (!Check(vkAllocateDescriptorSets(device_, &info, &set), "vkAllocateDescriptorSets")) return VK_NULL_HANDLE;
    ++frame.sets;
    return set;
  }

  VkSampler GetSampler(uint32_t key) {
    if (auto found = samplers_.find(key); found != samplers_.end()) return found->second;
    auto address = [&](int shift) {
      switch ((key >> shift) & 7) {
        case 1: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case 2: case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case 3: case 5: return mirror_once_ ? VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case 6: case 7: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
      }
    };
    VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    info.magFilter = (key >> 9 & 3) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    info.minFilter = (key >> 11 & 3) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    info.mipmapMode = (key >> 14 & 3) == 1 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    info.maxAnisotropy = std::min(float(SamplerAnisotropy(key)), max_anisotropy_);
    info.anisotropyEnable = info.maxAnisotropy > 1.0f;
    const float bias = properties_.limits.maxSamplerLodBias;
    info.mipLodBias = std::clamp(SamplerLevelBias(key), -bias, bias);
    info.addressModeU = address(0), info.addressModeV = address(3), info.addressModeW = address(6);
    info.maxLod = (key >> 14 & 3) == 2 ? 0.0f : VK_LOD_CLAMP_NONE;
    info.borderColor = (key >> 13 & 1) ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    VkSampler sampler = VK_NULL_HANDLE;
    Check(vkCreateSampler(device_, &info, nullptr, &sampler), "vkCreateSampler");
    return samplers_[key] = sampler;
  }

  VkPipeline MakePipeline(const PipelineState& state) {
    VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT, stages[0].module = state.vs;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT, stages[1].module = state.ps;
    stages[0].pName = stages[1].pName = "main";
    const VkBool32 alpha_test = state.alpha_test;
    const VkSpecializationMapEntry entry{kAlphaTestId, 0, sizeof(alpha_test)};
    const VkSpecializationInfo constants{1, &entry, sizeof(alpha_test), &alpha_test};
    stages[1].pSpecializationInfo = &constants;
    const VkPipelineVertexInputStateCreateInfo input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = state.strip ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    assembly.primitiveRestartEnable = state.strip;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.depthClampEnable = depth_clamp_;  // no clipping at the near and far planes
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = state.cull;
    raster.frontFace = state.front;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo samples{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    samples.rasterizationSamples = VkSampleCountFlagBits(state.samples);
    samples.alphaToCoverageEnable = state.alpha_to_coverage;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 1;
    blend.pAttachments = &state.blend;
    std::fill(blend.blendConstants, blend.blendConstants + 4, 1.0f);
    const VkDynamicState changing[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
    const VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, uint32_t(std::size(changing)), changing};
    VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachmentFormats = &state.color;
    if (state.has_depth) rendering.depthAttachmentFormat = rendering.stencilAttachmentFormat = depth_format_;
    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rendering};
    info.stageCount = 2;
    info.pStages = stages;
    info.pVertexInputState = &input;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &samples;
    info.pDepthStencilState = &state.depth;
    info.pColorBlendState = &blend;
    info.pDynamicState = &dynamic;
    info.layout = layout_;
    VkPipeline pipeline = VK_NULL_HANDLE;
    const VkResult result = vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
    if (result) REXLOG_WARN("[native] pipeline creation failed ({})", int(result));
    return result ? VK_NULL_HANDLE : pipeline;
  }

  // The window -------------------------------------------------------------------

  void DestroySwapchainViews() {
    for (const WindowImage& image : images_) {
      vkDestroyImageView(device_, image.view, nullptr);
      vkDestroySemaphore(device_, image.drawn, nullptr);
    }
    images_.clear();
  }

  // Leaves no swapchain while the window has no size (minimized).
  void MakeSwapchain() {
    vkDeviceWaitIdle(device_);
    DestroySwapchainViews();
    VkSurfaceCapabilitiesKHR caps{};
    if (!Check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_, surface_, &caps), "reading the window surface")) return;
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) {  // Wayland: the swapchain decides
      extent = {std::clamp(width_, caps.minImageExtent.width, caps.maxImageExtent.width),
                std::clamp(height_, caps.minImageExtent.height, caps.maxImageExtent.height)};
    }
    VkSwapchainKHR old = swapchain_;
    swapchain_ = VK_NULL_HANDLE;
    if (extent.width && extent.height) {
      uint32_t count = 0;
      vkGetPhysicalDeviceSurfaceFormatsKHR(physical_, surface_, &count, nullptr);
      std::vector<VkSurfaceFormatKHR> formats(count);
      vkGetPhysicalDeviceSurfaceFormatsKHR(physical_, surface_, &count, formats.data());
      VkSurfaceFormatKHR format = formats.empty() ? VkSurfaceFormatKHR{VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR} : formats[0];
      for (const auto& f : formats) {
        if ((f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
          format = f;
          break;
        }
      }
      VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
      if (mode_ != PresentMode::kVsync) {
        vkGetPhysicalDeviceSurfacePresentModesKHR(physical_, surface_, &count, nullptr);
        std::vector<VkPresentModeKHR> modes(count);
        vkGetPhysicalDeviceSurfacePresentModesKHR(physical_, surface_, &count, modes.data());
        // The last one there is wins; without tearing allowed, only as a last resort before waiting.
        const bool tearing = mode_ == PresentMode::kTearing;
        for (VkPresentModeKHR wanted : {tearing ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_IMMEDIATE_KHR,
                                        tearing ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_MAILBOX_KHR}) {
          if (std::find(modes.begin(), modes.end(), wanted) != modes.end()) mode = wanted;
        }
      }
      can_read_window_ = caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
      VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
      info.surface = surface_;
      info.minImageCount = std::max(caps.minImageCount, kFramesInFlight);
      if (caps.maxImageCount) info.minImageCount = std::min(info.minImageCount, caps.maxImageCount);
      info.imageFormat = format.format;
      info.imageColorSpace = format.colorSpace;
      info.imageExtent = extent;
      info.imageArrayLayers = 1;
      info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (can_read_window_ ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0);
      info.preTransform = caps.currentTransform;
      info.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                                                                                               : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
      info.presentMode = mode;
      info.clipped = VK_TRUE;
      info.oldSwapchain = old;
      if (Check(vkCreateSwapchainKHR(device_, &info, nullptr, &swapchain_), "vkCreateSwapchainKHR")) {
        window_extent_ = extent;
        if (window_format_ != format.format && blit_) {
          vkDestroyPipeline(device_, blit_, nullptr);
          blit_ = VK_NULL_HANDLE;
        }
        window_format_ = format.format;
        vkGetSwapchainImagesKHR(device_, swapchain_, &count, nullptr);
        std::vector<VkImage> images(count);
        vkGetSwapchainImagesKHR(device_, swapchain_, &count, images.data());
        for (VkImage image : images) {
          WindowImage w;
          w.image = image;
          VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
          view.image = image;
          view.viewType = VK_IMAGE_VIEW_TYPE_2D;
          view.format = format.format;
          view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
          const VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
          Check(vkCreateImageView(device_, &view, nullptr, &w.view), "the window's image view");
          Check(vkCreateSemaphore(device_, &semaphore, nullptr, &w.drawn), "the window's semaphore");
          images_.push_back(w);
        }
        REXLOG_INFO("[native] Vulkan swapchain {}x{}, {} images, format {}, present mode {}", extent.width, extent.height,
                    images_.size(), int(format.format), int(mode));
      }
    }
    if (old) vkDestroySwapchainKHR(device_, old, nullptr);
  }

  // Draws the finished picture into the window's image and makes it ready to show.
  void DrawWindow(const Texture* front, uint32_t index) {
    Frame& frame = frames_[index_];
    const WindowImage& image = images_[index];
    ImageBarrier(frame.main, image.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                 VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    color.imageView = image.view;
    color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color.clearValue.color.float32[3] = 1.0f;
    VkRenderingInfo info{VK_STRUCTURE_TYPE_RENDERING_INFO};
    info.renderArea = {{0, 0}, window_extent_};
    info.layerCount = 1;
    info.colorAttachmentCount = 1;
    info.pColorAttachments = &color;
    vkCmdBeginRendering(frame.main, &info);
    if (front && MakeBlit()) {
      if (const VkDescriptorSet set = AllocateSet(frame)) {
        const VkDescriptorImageInfo picture{VK_NULL_HANDLE, static_cast<const VulkanTexture*>(front)->image.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo sampler{GetSampler(kSamplerUsed | 1u << 9 | 1u << 11 | 2 | 2 << 3 | 2 << 6), VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
        const VkWriteDescriptorSet writes[2] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, kTextureBinding, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &picture, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, kSamplerBinding, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLER, &sampler, nullptr, nullptr}};
        vkUpdateDescriptorSets(device_, 2, writes, 0, nullptr);
        vkCmdBindPipeline(frame.main, VK_PIPELINE_BIND_POINT_GRAPHICS, blit_);
        vkCmdBindDescriptorSets(frame.main, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &set, 0, nullptr);
        const Letterbox box = FitPicture(*front, window_extent_.width, window_extent_.height);
        SetViewport(box.x, box.y, box.width, box.height, 0.0f, 1.0f, window_extent_.width, window_extent_.height);
        vkCmdSetStencilReference(frame.main, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
        vkCmdDraw(frame.main, 3, 1, 0, 0);
      }
    }
    vkCmdEndRendering(frame.main);
    if (!window_reads_.empty() && can_read_window_) {
      const bool bgr = window_format_ == VK_FORMAT_B8G8R8A8_UNORM;
      ColorToTransfer(image.image);
      for (Pixels& done : window_reads_) ReadImage(image.image, window_extent_.width, window_extent_.height, bgr, std::move(done));
      TransferToColor(image.image);
    }
    ImageBarrier(frame.main, image.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE);
  }

  // CopyTarget's pipelines, for 1, 2 and 4 samples, to color and to depth textures. Made at the
  // start, as a match needs them in its first frame.
  bool MakeCopyPipelines() {
    std::string error;
    const auto vs = CreateShader(CompileShader(std::string("#define VERTEX\n") + kBlitHlsl, true, error), true);
    for (uint32_t i = 0; i < 3; ++i) {
      if (SupportedSamples(1u << i) != 1u << i) continue;
      const auto ps = CreateShader(CompileShader("#define SAMPLES " + std::to_string(1 << i) + "\n" + kCopyHlsl, false, error), false);
      if (!vs || !ps) {
        REXLOG_ERROR("[native] Vulkan: the copy shader failed: {}", error);
        return false;
      }
      for (uint32_t depth = 0; depth < 2; ++depth) {
        PipelineState state;
        state.vs = static_cast<VulkanShader&>(*vs).module;
        state.ps = static_cast<VulkanShader&>(*ps).module;
        state.blend.colorWriteMask = 0xF;
        state.color = depth ? VK_FORMAT_R32_SFLOAT : kColorFormat;
        state.has_depth = false;
        copy_[i][depth] = MakePipeline(state);
        if (!copy_[i][depth]) return false;
      }
    }
    return true;
  }

  void DrawCopy(VulkanTarget& from, VulkanTexture& to, const CopyCall& call) {  // outside a render pass
    Frame& frame = frames_[index_];
    const Upload constants = Alloc(sizeof(CopyConstants), 256);
    const VkDescriptorSet set = constants.cpu ? AllocateSet(frame) : VK_NULL_HANDLE;
    if (!set) return;
    const CopyConstants values{int32_t(call.first_sample), int32_t(call.sample_count), call.scale, 0.0f};
    std::memcpy(constants.cpu, &values, sizeof(values));
    const VkImage source = call.depth ? from.depth.image : from.color.image;
    const VkImageAspectFlags aspect = call.depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    const VkImageLayout drawn = call.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const VkImageLayout read = call.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    const VkPipelineStageFlags2 stages = call.depth ? VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT
                                                    : VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    const VkAccessFlags2 writes_it = call.depth ? VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    const VkAccessFlags2 reads_it = call.depth ? VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT : VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT;
    ImageBarrier(frame.main, source, aspect, drawn, read, stages, writes_it, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    ImageBarrier(frame.main, to.image.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                 kShaderStages | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                 VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    to.used_in = serial_;

    const VkDescriptorImageInfo picture{VK_NULL_HANDLE, call.depth ? from.depth_only : from.color.view, read};
    const VkDescriptorBufferInfo numbers{frame.upload.buffer, constants.offset, sizeof(CopyConstants)};
    const VkWriteDescriptorSet writes[2] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, kTextureBinding, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &picture, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, kPixelConstantsBinding, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &numbers, nullptr}};
    vkUpdateDescriptorSets(device_, 2, writes, 0, nullptr);
    VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    color.imageView = to.plain;
    color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo info{VK_STRUCTURE_TYPE_RENDERING_INFO};
    info.renderArea = {{0, 0}, {to.width, to.height}};
    info.layerCount = 1;
    info.colorAttachmentCount = 1;
    info.pColorAttachments = &color;
    vkCmdBeginRendering(frame.main, &info);
    vkCmdBindPipeline(frame.main, VK_PIPELINE_BIND_POINT_GRAPHICS, copy_[from.samples / 2][to.format == Format::kR32F]);
    vkCmdBindDescriptorSets(frame.main, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &set, 0, nullptr);
    SetViewport(0, 0, float(to.width), float(to.height), 0.0f, 1.0f, to.width, to.height);
    vkCmdSetStencilReference(frame.main, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    stencil_ref_ = 0;
    vkCmdDraw(frame.main, 3, 1, 0, 0);
    vkCmdEndRendering(frame.main);
    pipeline_ = VK_NULL_HANDLE;

    ImageBarrier(frame.main, to.image.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, kShaderStages, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    ImageBarrier(frame.main, source, aspect, read, drawn, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_NONE, stages, writes_it | reads_it);
  }

  bool MakeBlit() {
    if (blit_) return true;
    std::string error;
    const auto vs = CreateShader(CompileShader(std::string("#define VERTEX\n") + kBlitHlsl, true, error), true);
    const auto ps = CreateShader(CompileShader(kBlitHlsl, false, error), false);
    if (!vs || !ps) {
      REXLOG_ERROR("[native] Vulkan: the window's shaders failed: {}", error);
      return false;
    }
    PipelineState state;
    state.vs = static_cast<VulkanShader&>(*vs).module;
    state.ps = static_cast<VulkanShader&>(*ps).module;
    state.blend.colorWriteMask = 0xF;
    state.color = window_format_;
    state.has_depth = false;
    blit_ = MakePipeline(state);
    return blit_ != VK_NULL_HANDLE;
  }

  void ReadImage(VkImage image, uint32_t width, uint32_t height, bool swap_red_blue, Pixels done) {  // in the TRANSFER_SRC layout
    PendingRead read;
    read.buffer = MakeBuffer(size_t(width) * height * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
    if (!read.buffer.cpu) return;
    read.width = width, read.height = height, read.swap_red_blue = swap_red_blue, read.done = std::move(done);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {width, height, 1};
    VkCommandBuffer commands = frames_[index_].main;
    vkCmdCopyImageToBuffer(commands, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, read.buffer.buffer, 1, &region);
    VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                             VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo info{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    info.memoryBarrierCount = 1;
    info.pMemoryBarriers = &barrier;
    vkCmdPipelineBarrier2(commands, &info);
    reads_.push_back(std::move(read));
  }

  void FinishReads(Frame& frame) {
    if (reads_.empty()) return;
    const bool done = Check(vkWaitForFences(device_, 1, &frame.fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
    for (PendingRead& read : reads_) {
      if (done) {
        std::vector<uint8_t> rgba(read.buffer.cpu, read.buffer.cpu + size_t(read.width) * read.height * 4);
        for (size_t i = 0; read.swap_red_blue && i < rgba.size(); i += 4) std::swap(rgba[i], rgba[i + 2]);
        read.done(read.width, read.height, std::move(rgba));
      }
      Destroy(read.buffer);
    }
    reads_.clear();
  }

  PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
#define X(name) PFN_##name name = nullptr;
  NHL3_VK_INSTANCE(X)
  NHL3_VK_DEVICE(X)
#undef X

  VkInstance instance_ = VK_NULL_HANDLE;
  VkDebugUtilsMessengerEXT messenger_ = VK_NULL_HANDLE;
  std::map<int32_t, int> logged_;
  VkSurfaceKHR surface_ = VK_NULL_HANDLE;
  VkPhysicalDevice physical_ = VK_NULL_HANDLE;
  VkPhysicalDeviceProperties properties_{};
  uint32_t family_ = 0;
  VkDevice device_ = VK_NULL_HANDLE;
  VkQueue queue_ = VK_NULL_HANDLE;
  VmaAllocator allocator_ = nullptr;
  VkFormat depth_format_ = VK_FORMAT_D32_SFLOAT_S8_UINT;
  size_t alignment_ = 16;
  VkBool32 mirror_once_ = VK_FALSE, depth_clamp_ = VK_FALSE;
  std::map<int, int> unsupported_;

  VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
  VkPipelineLayout layout_ = VK_NULL_HANDLE;
  std::unordered_map<uint32_t, VkSampler> samplers_;
  float max_anisotropy_ = 1.0f;

  VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
  std::vector<WindowImage> images_;
  VkExtent2D window_extent_{};
  VkFormat window_format_ = VK_FORMAT_UNDEFINED;
  VkPipeline blit_ = VK_NULL_HANDLE, copy_[3][2] = {};
  bool can_read_window_ = false;
  PresentMode mode_ = PresentMode::kVsync;
  uint32_t width_ = 1, height_ = 1;

  Frame frames_[kFramesInFlight];
  Buffer kept_;
  size_t kept_used_ = 0;
  uint32_t index_ = 0;
  uint64_t serial_ = 0;
  bool open_ = false, lost_ = false, overflow_logged_ = false;
  VulkanTarget* target_ = nullptr;
  bool rendering_ = false;
  ClearCall clear_;  // whole-target clears waiting for the pass to start
  // What the command buffer has set, so that nothing is set twice.
  static constexpr uint32_t kNotSet = UINT32_MAX;
  VkPipeline pipeline_ = VK_NULL_HANDLE;
  VkViewport viewport_{};
  VkRect2D scissor_{};
  uint32_t stencil_ref_ = kNotSet;
  VkIndexType index_type_ = VK_INDEX_TYPE_MAX_ENUM;
  Stats stats_;
  std::vector<VkBufferImageCopy> regions_;
  std::vector<PendingRead> reads_;
  std::vector<Pixels> window_reads_;
  std::shared_ptr<Texture> white_, gray_cube_;
};

VulkanTexture::~VulkanTexture() {
  if (device) device->Retire(image);
  if (plain) {
    Image view;
    view.view = plain;
    device->Retire(view);
  }
}
VulkanTarget::~VulkanTarget() {
  if (device) device->Retire(color), device->Retire(depth);
  if (depth_only) {
    Image view;
    view.view = depth_only;
    device->Retire(view);
  }
}
VulkanShader::~VulkanShader() {
  if (device && module) device->Destroy(module);
}
VulkanPipeline::~VulkanPipeline() {
  if (device && pipeline) device->Destroy(pipeline);
}

}  // namespace

std::unique_ptr<Device> CreateVulkanDevice(const DeviceDesc& desc) {
  auto device = std::make_unique<VulkanDevice>();
  if (!device->Init(desc)) return nullptr;
  return device;
}

}  // namespace nhl3on3::gpu

#else

namespace nhl3on3::gpu {
std::unique_ptr<Device> CreateVulkanDevice(const DeviceDesc&) {
  return nullptr;
}
}  // namespace nhl3on3::gpu

#endif
