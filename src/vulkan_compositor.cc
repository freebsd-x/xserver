#include "xserver/peer_identity.h"
#include "shared/app_data.h"
#include "xserver/vulkan_compositor.h"
#include "xserver/aside.h"
#include "xserver/window_decorator.h"
#include "xserver/window_stack.h"
#include "xserver/notification_service.h"
#include "shared/protocol.h"
#include "shared/logger.h"
#include "xrender/font_atlas.h"
#include "xrender/text_shaper.h"
#include "xrender/font_manager.h"
#include "xrender/image_decoder.h"
#include <fontconfig/fontconfig.h>
#include <iostream>
#include <vector>
#include <fstream>
#include <cstring>
#include <cstdio>
#include <cmath>
#include <sys/mman.h>
#include <unistd.h>
#include <fcntl.h>
#include <libdrm/drm_fourcc.h>
#include <algorithm>
#include <chrono>

namespace fbx::xserver {

VulkanCompositor::VulkanCompositor(VulkanCompositor&& other) noexcept
    : instance_(std::exchange(other.instance_, VK_NULL_HANDLE)),
      physical_device_(std::exchange(other.physical_device_, VK_NULL_HANDLE)),
      device_(std::exchange(other.device_, VK_NULL_HANDLE)),
      graphics_queue_(std::exchange(other.graphics_queue_, VK_NULL_HANDLE)),
      graphics_queue_family_index_(std::exchange(other.graphics_queue_family_index_, 0)),
      render_pass_(std::exchange(other.render_pass_, VK_NULL_HANDLE)),
      render_pass_load_(std::exchange(other.render_pass_load_, VK_NULL_HANDLE)),
      descriptor_set_layout_(std::exchange(other.descriptor_set_layout_, VK_NULL_HANDLE)),
      pipeline_layout_(std::exchange(other.pipeline_layout_, VK_NULL_HANDLE)),
      pipeline_layout_flat_(std::exchange(other.pipeline_layout_flat_, VK_NULL_HANDLE)),
      graphics_pipeline_(std::exchange(other.graphics_pipeline_, VK_NULL_HANDLE)),
      exact_pipeline_(std::exchange(other.exact_pipeline_, VK_NULL_HANDLE)),
      plain_pipeline_(std::exchange(other.plain_pipeline_, VK_NULL_HANDLE)),
      path_pipeline_(std::exchange(other.path_pipeline_, VK_NULL_HANDLE)),
      solid_pipeline_(std::exchange(other.solid_pipeline_, VK_NULL_HANDLE)),
      rounded_pipeline_(std::exchange(other.rounded_pipeline_, VK_NULL_HANDLE)),
      blur_h_pipeline_(std::exchange(other.blur_h_pipeline_, VK_NULL_HANDLE)),
      blur_v_pipeline_(std::exchange(other.blur_v_pipeline_, VK_NULL_HANDLE)),
      sampler_(std::exchange(other.sampler_, VK_NULL_HANDLE)),
      nearest_sampler_(std::exchange(other.nearest_sampler_, VK_NULL_HANDLE)),
      descriptor_pool_(std::exchange(other.descriptor_pool_, VK_NULL_HANDLE)),
      output_targets_(std::move(other.output_targets_)),
      command_pool_(std::exchange(other.command_pool_, VK_NULL_HANDLE)),
      vertex_buffer_(std::exchange(other.vertex_buffer_, VK_NULL_HANDLE)),
      vertex_memory_(std::exchange(other.vertex_memory_, VK_NULL_HANDLE)),
      vertex_mapped_(std::exchange(other.vertex_mapped_, nullptr)),
      cursor_pipeline_(std::exchange(other.cursor_pipeline_, VK_NULL_HANDLE)),
      cursor_state_(std::move(other.cursor_state_)) {}

VulkanCompositor& VulkanCompositor::operator=(VulkanCompositor&& other) noexcept {
    if (this != &other) {
        this->~VulkanCompositor();
        instance_ = std::exchange(other.instance_, VK_NULL_HANDLE);
        physical_device_ = std::exchange(other.physical_device_, VK_NULL_HANDLE);
        device_ = std::exchange(other.device_, VK_NULL_HANDLE);
        graphics_queue_ = std::exchange(other.graphics_queue_, VK_NULL_HANDLE);
        graphics_queue_family_index_ = std::exchange(other.graphics_queue_family_index_, 0);
        render_pass_ = std::exchange(other.render_pass_, VK_NULL_HANDLE);
        render_pass_load_ = std::exchange(other.render_pass_load_, VK_NULL_HANDLE);
        descriptor_set_layout_ = std::exchange(other.descriptor_set_layout_, VK_NULL_HANDLE);
        pipeline_layout_ = std::exchange(other.pipeline_layout_, VK_NULL_HANDLE);
        pipeline_layout_flat_ = std::exchange(other.pipeline_layout_flat_, VK_NULL_HANDLE);
        graphics_pipeline_ = std::exchange(other.graphics_pipeline_, VK_NULL_HANDLE);
        exact_pipeline_ = std::exchange(other.exact_pipeline_, VK_NULL_HANDLE);
        plain_pipeline_ = std::exchange(other.plain_pipeline_, VK_NULL_HANDLE);
        path_pipeline_ = std::exchange(other.path_pipeline_, VK_NULL_HANDLE);
        solid_pipeline_ = std::exchange(other.solid_pipeline_, VK_NULL_HANDLE);
        rounded_pipeline_ = std::exchange(other.rounded_pipeline_, VK_NULL_HANDLE);
        blur_h_pipeline_ = std::exchange(other.blur_h_pipeline_, VK_NULL_HANDLE);
        blur_v_pipeline_ = std::exchange(other.blur_v_pipeline_, VK_NULL_HANDLE);
        descriptor_pool_ = std::exchange(other.descriptor_pool_, VK_NULL_HANDLE);
        sampler_ = std::exchange(other.sampler_, VK_NULL_HANDLE);
        nearest_sampler_ = std::exchange(other.nearest_sampler_, VK_NULL_HANDLE);
        output_targets_ = std::move(other.output_targets_);
        command_pool_ = std::exchange(other.command_pool_, VK_NULL_HANDLE);
        vertex_buffer_ = std::exchange(other.vertex_buffer_, VK_NULL_HANDLE);
        vertex_memory_ = std::exchange(other.vertex_memory_, VK_NULL_HANDLE);
        vertex_mapped_ = std::exchange(other.vertex_mapped_, nullptr);
        cursor_pipeline_ = std::exchange(other.cursor_pipeline_, VK_NULL_HANDLE);
        cursor_state_ = std::move(other.cursor_state_);
    }
    return *this;
}

void VulkanCompositor::destroyOutputTarget(PerOutputTarget& ot) noexcept {
    if (!device_) return;
    for (int i = 0; i < 2; ++i) {
        if (i < (int)ot.target_framebuffer.size() && ot.target_framebuffer[i])
            vkDestroyFramebuffer(device_, ot.target_framebuffer[i], nullptr);
        if (i < (int)ot.target_view.size() && ot.target_view[i])
            vkDestroyImageView(device_, ot.target_view[i], nullptr);
        if (i < (int)ot.target_image.size() && ot.target_image[i])
            vkDestroyImage(device_, ot.target_image[i], nullptr);
        if (i < (int)ot.target_memory.size() && ot.target_memory[i])
            vkFreeMemory(device_, ot.target_memory[i], nullptr);
        if (i < (int)ot.render_view.size() && ot.render_view[i])
            vkDestroyImageView(device_, ot.render_view[i], nullptr);
        if (i < (int)ot.render_image.size() && ot.render_image[i])
            vkDestroyImage(device_, ot.render_image[i], nullptr);
        if (i < (int)ot.render_memory.size() && ot.render_memory[i])
            vkFreeMemory(device_, ot.render_memory[i], nullptr);
    }
}

VulkanCompositor::~VulkanCompositor() noexcept {
    if (device_) {
        vkDeviceWaitIdle(device_);
        endGrabs(kForRecording);
        endGrabs(kForScreenshot);
        frame_waiter_.reset();
        if (frame_fence_) vkDestroyFence(device_, frame_fence_, nullptr);

        // Persist pipeline cache before destroying it.
        savePipelineCache();
        if (pipeline_cache_) vkDestroyPipelineCache(device_, pipeline_cache_, nullptr);

        for (auto& pair : descriptor_sets_) {
            vkDestroyImageView(device_, pair.second.view_, nullptr);
            vkFreeMemory(device_, pair.second.memory_, nullptr);
            vkDestroyImage(device_, pair.first, nullptr);
            // Descriptor sets are freed implicitly when the pool is destroyed below.
        }
        // Drain the reuse free-list (also freed by pool destruction, but clear to be tidy).
        ds_free_list_.clear();
        if (descriptor_pool_) vkDestroyDescriptorPool(device_, descriptor_pool_, nullptr);
        if (sampler_) vkDestroySampler(device_, sampler_, nullptr);
        if (nearest_sampler_) vkDestroySampler(device_, nearest_sampler_, nullptr);
        if (vertex_mapped_) vkUnmapMemory(device_, vertex_memory_);
        if (vertex_buffer_) vkDestroyBuffer(device_, vertex_buffer_, nullptr);
        if (vertex_memory_) vkFreeMemory(device_, vertex_memory_, nullptr);
        if (graphics_pipeline_) vkDestroyPipeline(device_, graphics_pipeline_, nullptr);
        freeCoverageBuffer();
        if (exact_pipeline_) vkDestroyPipeline(device_, exact_pipeline_, nullptr);
        if (plain_pipeline_) vkDestroyPipeline(device_, plain_pipeline_, nullptr);
        if (path_pipeline_) vkDestroyPipeline(device_, path_pipeline_, nullptr);
        if (solid_pipeline_) vkDestroyPipeline(device_, solid_pipeline_, nullptr);
        if (rounded_pipeline_) vkDestroyPipeline(device_, rounded_pipeline_, nullptr);
        if (blur_h_pipeline_) vkDestroyPipeline(device_, blur_h_pipeline_, nullptr);
        if (blur_v_pipeline_) vkDestroyPipeline(device_, blur_v_pipeline_, nullptr);
        if (cursor_pipeline_) vkDestroyPipeline(device_, cursor_pipeline_, nullptr);
        if (pipeline_layout_) vkDestroyPipelineLayout(device_, pipeline_layout_, nullptr);
        if (pipeline_layout_flat_) vkDestroyPipelineLayout(device_, pipeline_layout_flat_, nullptr);
        if (descriptor_set_layout_) vkDestroyDescriptorSetLayout(device_, descriptor_set_layout_, nullptr);
        if (render_pass_) vkDestroyRenderPass(device_, render_pass_, nullptr);
        if (render_pass_load_) vkDestroyRenderPass(device_, render_pass_load_, nullptr);

        for (auto& ot : output_targets_) destroyOutputTarget(ot);

        // Destroy GpuProfiler objects before vkDestroyDevice: each profiler
        // holds a VkQueryPool that must be freed while the device is still valid.
        // Member destructors run after the destructor body, which would be too late.
        gpu_profilers_.clear();

        if (title_pipeline_) vkDestroyPipeline(device_, title_pipeline_, nullptr);
        if (title_pipeline_layout_) vkDestroyPipelineLayout(device_, title_pipeline_layout_, nullptr);
        if (title_desc_set_layout_) vkDestroyDescriptorSetLayout(device_, title_desc_set_layout_, nullptr);
        if (title_desc_pool_) vkDestroyDescriptorPool(device_, title_desc_pool_, nullptr);
        if (title_sampler_) vkDestroySampler(device_, title_sampler_, nullptr);
        for (const GlyphPage& p : glyph_pages_) {
            vkDestroyImageView(device_, p.view, nullptr);
            vkDestroyImage(device_, p.image, nullptr);
            vkFreeMemory(device_, p.memory, nullptr);
        }
        if (command_pool_) vkDestroyCommandPool(device_, command_pool_, nullptr);
        vkDestroyDevice(device_, nullptr);
    }
    if (instance_) vkDestroyInstance(instance_, nullptr);
}

std::expected<std::unique_ptr<VulkanCompositor>, VulkanError> VulkanCompositor::create() noexcept {
    auto comp = std::unique_ptr<VulkanCompositor>(new VulkanCompositor());
    if (auto res = comp->init(); !res) return std::unexpected(res.error());
    return comp;
}

std::expected<void, VulkanError> VulkanCompositor::init() noexcept {
    VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO,0,"freebsdx",1,"freebsdx-engine",1,VK_API_VERSION_1_3};

    // Probe for VK_EXT_debug_utils (optional — benefits GPU profilers like RenderDoc).
    bool has_debug_utils = false;
    {
        uint32_t ec = 0;
        vkEnumerateInstanceExtensionProperties(nullptr, &ec, nullptr);
        std::vector<VkExtensionProperties> avail(ec);
        vkEnumerateInstanceExtensionProperties(nullptr, &ec, avail.data());
        for (const auto& e : avail)
            if (std::strcmp(e.extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0)
                { has_debug_utils = true; break; }
    }

    std::vector<const char*> inst_exts = {
        VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME,
        VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME,
    };
    if (has_debug_utils) inst_exts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);

    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,0,0,&ai,0,0,
        static_cast<uint32_t>(inst_exts.size()), inst_exts.data()};
    if (vkCreateInstance(&ici, 0, &instance_) != VK_SUCCESS) return std::unexpected(VulkanError::InstanceCreationFailed);

    // Load VK_EXT_debug_utils function pointers if the extension was enabled.
    if (has_debug_utils) {
        pfn_begin_label_ = reinterpret_cast<PFN_vkCmdBeginDebugUtilsLabelEXT>(
            vkGetInstanceProcAddr(instance_, "vkCmdBeginDebugUtilsLabelEXT"));
        pfn_end_label_ = reinterpret_cast<PFN_vkCmdEndDebugUtilsLabelEXT>(
            vkGetInstanceProcAddr(instance_, "vkCmdEndDebugUtilsLabelEXT"));
        if (pfn_begin_label_)
            std::cout << "[VulkanCompositor] VK_EXT_debug_utils enabled — render-pass labels active\n";
    }

    uint32_t dc = 0; vkEnumeratePhysicalDevices(instance_, &dc, nullptr);
    std::vector<VkPhysicalDevice> devices(dc); vkEnumeratePhysicalDevices(instance_, &dc, devices.data());
    if (devices.empty()) return std::unexpected(VulkanError::PhysicalDeviceNotFound);
    // The first GPU; a software renderer (Mesa's lavapipe) only if there is none.
    physical_device_ = devices[0];
    software_ = true;
    for (VkPhysicalDevice d : devices) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(d, &props);
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) continue;
        physical_device_ = d;
        software_ = false;
        break;
    }
    if (software_) std::cout << "[VulkanCompositor] No GPU: rendering in software\n";
    {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(physical_device_, &props);
        device_name_ = props.deviceName;
    }
    {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(physical_device_, &props);
        max_viewport_ = static_cast<float>(std::min(props.limits.maxViewportDimensions[0],
                                                    props.limits.maxViewportDimensions[1]));
    }

    uint32_t qfc = 0; vkGetPhysicalDeviceQueueFamilyProperties(physical_device_, &qfc, nullptr);
    std::vector<VkQueueFamilyProperties> qf(qfc); vkGetPhysicalDeviceQueueFamilyProperties(physical_device_, &qfc, qf.data());
    int qfi = -1; for(int i=0; i<(int)qfc; ++i) if(qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { qfi = i; break; }
    graphics_queue_family_index_ = qfi;

    float qp = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,0,0,graphics_queue_family_index_,1,&qp};
    std::vector<const char*> dext = { VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME, "VK_KHR_external_memory_fd" };
    // Frames in a layout the screen takes too (tiles), handed over as dma-bufs.
    // (FBX_SCANOUT_TILES=0: drawn apart and copied into linear buffers, as before.)
    const char* tiles = std::getenv("FBX_SCANOUT_TILES");
    if (!software_ && !(tiles && std::strcmp(tiles, "0") == 0)) {
        uint32_t n = 0;
        vkEnumerateDeviceExtensionProperties(physical_device_, nullptr, &n, nullptr);
        std::vector<VkExtensionProperties> have(n);
        vkEnumerateDeviceExtensionProperties(physical_device_, nullptr, &n, have.data());
        int found = 0;
        for (const auto& e : have)
            found += std::strcmp(e.extensionName, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME) == 0 ||
                     std::strcmp(e.extensionName, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME) == 0;
        if (found == 2) {
            dext.push_back(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
            dext.push_back(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
            has_modifiers_ = true;
            for (const auto& e : have)
                if (std::strcmp(e.extensionName, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME) == 0) {
                    dext.push_back(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
                    foreign_family_ = VK_QUEUE_FAMILY_FOREIGN_EXT;
                }
        }
    }
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,0,0,1,&qci,0,0,
        static_cast<uint32_t>(dext.size()),dext.data(),0};
    if (vkCreateDevice(physical_device_, &dci, 0, &device_) != VK_SUCCESS) return std::unexpected(VulkanError::LogicalDeviceCreationFailed);
    vkGetDeviceQueue(device_, graphics_queue_family_index_, 0, &graphics_queue_);

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,0,VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,graphics_queue_family_index_};
    vkCreateCommandPool(device_, &pci, 0, &command_pool_);

    // ── Sampler created first so setupPipeline() can bake it as immutable ────
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,0,0,VK_FILTER_LINEAR,VK_FILTER_LINEAR,VK_SAMPLER_MIPMAP_MODE_LINEAR,VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,0,0,0,0,VK_COMPARE_OP_NEVER,0,0,VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK,0};
    vkCreateSampler(device_, &si, 0, &sampler_);
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    vkCreateSampler(device_, &si, 0, &nearest_sampler_);

    // ── Pipeline cache: load persisted data from disk ─────────────────────────
    loadPipelineCache();

    if (auto res = setupPipeline(); !res) return res;

    // ── Descriptor pool — FREE_DESCRIPTOR_SET_BIT enables per-set freeing ────
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 * 1024};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, 0,
        VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, 1024, 1, &ps};
    vkCreateDescriptorPool(device_, &dpci, 0, &descriptor_pool_);

    // ── Pre-warm descriptor-set reuse pool (64 sets) ──────────────────────────
    // Subsequent surface imports draw from this list before calling
    // vkAllocateDescriptorSets, keeping the hot path allocation-free.
    ds_free_list_.reserve(64);
    for (int i = 0; i < 64; ++i) {
        VkDescriptorSetAllocateInfo pw_dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            nullptr, descriptor_pool_, 1, &descriptor_set_layout_};
        VkDescriptorSet s = VK_NULL_HANDLE;
        if (vkAllocateDescriptorSets(device_, &pw_dsai, &s) == VK_SUCCESS)
            ds_free_list_.push_back(s);
    }
    std::cout << "[VulkanCompositor] Descriptor-set pool pre-warmed with "
              << ds_free_list_.size() << " sets\n";

    VkBufferCreateInfo vbi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,0,0,1024*1024,VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,VK_SHARING_MODE_EXCLUSIVE,0,0};
    vkCreateBuffer(device_, &vbi, 0, &vertex_buffer_);
    VkMemoryRequirements vmr; vkGetBufferMemoryRequirements(device_, vertex_buffer_, &vmr);
    VkMemoryAllocateInfo vai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,0,vmr.size,findMemoryType(vmr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    vkAllocateMemory(device_, &vai, 0, &vertex_memory_);
    vkBindBufferMemory(device_, vertex_buffer_, vertex_memory_, 0);
    vkMapMemory(device_, vertex_memory_, 0, 1024*1024, 0, &vertex_mapped_);

    // Initialize GPU cursor spring state to screen center
    cursor_state_.sx.pos = cursor_state_.sx.target = 960.f;
    cursor_state_.sy.pos = cursor_state_.sy.target = 540.f;
    cursor_state_.sw.pos = cursor_state_.sw.target = 11.f;  // default: 22px diameter
    cursor_state_.sh.pos = cursor_state_.sh.target = 11.f;
    cursor_state_.sr.pos = cursor_state_.sr.target = 11.f;  // full circle
    cursor_state_.salpha.pos = cursor_state_.salpha.target = 0.72f;
    cursor_last_frame_ = std::chrono::steady_clock::now();

    // Create primary output target (output 0) at default resolution
    if (auto res = createTarget(0, 1920, 1080); !res) return res;

    decorator_ = std::make_unique<WindowDecorator>(
        device_, render_pass_, solid_pipeline_, pipeline_layout_flat_);
    decorator_->setRoundedPipeline(rounded_pipeline_);

    initTitleTextPipeline();

    return {};
}

std::expected<void, VulkanError> VulkanCompositor::setupPipeline() noexcept {
    VkAttachmentDescription ca{0, VK_FORMAT_B8G8R8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL};
    VkAttachmentReference cr{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, 0, 1, &cr, 0, 0, 0, 0};
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,0,0,1,&ca,1,&sub,0,0};
    vkCreateRenderPass(device_, &rpi, 0, &render_pass_);

    VkAttachmentDescription ca_load = ca; ca_load.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; ca_load.initialLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkRenderPassCreateInfo rpi_load{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,0,0,1,&ca_load,1,&sub,0,0};
    vkCreateRenderPass(device_, &rpi_load, 0, &render_pass_load_);

    // Immutable samplers baked into the layout: vkUpdateDescriptorSets for surface
    // descriptors only needs to write the image-view portion, not the sampler.
    // (Filtered, and as it is: blit.frag reads one of them.)
    // sampler_ is valid here because it is created before setupPipeline() in init().
    const VkDescriptorSetLayoutBinding b[] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, &sampler_},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, &nearest_sampler_}};
    VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,0,0,2,b};
    vkCreateDescriptorSetLayout(device_, &lci, 0, &descriptor_set_layout_);
    VkPushConstantRange pcr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 40};
    VkPushConstantRange pcr_flat{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48};

    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,0,0,1,&descriptor_set_layout_,1,&pcr};
    vkCreatePipelineLayout(device_, &pli, 0, &pipeline_layout_);

    VkPipelineLayoutCreateInfo pli_flat{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,0,0,0,nullptr,1,&pcr_flat};
    vkCreatePipelineLayout(device_, &pli_flat, 0, &pipeline_layout_flat_);

    auto createPipe = [&](const char* v, const char* f, VkPrimitiveTopology t, bool vi, VkPipelineLayout l,
                          const VkSpecializationInfo* constants = nullptr) -> VkPipeline {
        auto vm = createShaderModule(v); auto fm = createShaderModule(f);
        if (!vm || !fm) return VK_NULL_HANDLE;
        VkPipelineShaderStageCreateInfo ss[] = { {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,0,0,VK_SHADER_STAGE_VERTEX_BIT,vm.value(),"main",0}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,0,0,VK_SHADER_STAGE_FRAGMENT_BIT,fm.value(),"main",constants} };
        VkVertexInputBindingDescription bind{0, 8, VK_VERTEX_INPUT_RATE_VERTEX};
        VkVertexInputAttributeDescription attr{0, 0, VK_FORMAT_R32G32_SFLOAT, 0};
        VkPipelineVertexInputStateCreateInfo vis{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,0,0,0,0,0,0};
        if (vi) { vis.vertexBindingDescriptionCount = 1; vis.pVertexBindingDescriptions = &bind; vis.vertexAttributeDescriptionCount = 1; vis.pVertexAttributeDescriptions = &attr; }
        VkPipelineInputAssemblyStateCreateInfo ias{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,0,0,t,0};
        VkViewport vp{0,0,1920,1080,0,1}; VkRect2D sc{{0,0},{1920,1080}};
        VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,0,0,1,&vp,1,&sc};
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,0,0,0,0,VK_POLYGON_MODE_FILL,VK_CULL_MODE_NONE,VK_FRONT_FACE_CLOCKWISE,0,0,0,0,1};
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,0,0,VK_SAMPLE_COUNT_1_BIT,0,1,0,0,0};
        VkPipelineColorBlendAttachmentState ba{1, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD, 0xf};
        VkPipelineColorBlendStateCreateInfo bs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,0,0,0,VK_LOGIC_OP_COPY,1,&ba,{0,0,0,0}};
        VkDynamicState ds[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR }; VkPipelineDynamicStateCreateInfo dsi{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,0,0,2,ds};
        VkGraphicsPipelineCreateInfo pi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,0,0,2,ss,&vis,&ias,0,&vps,&rs,&ms,0,&bs,&dsi,l,render_pass_,0,0,0};
        VkPipeline p; vkCreateGraphicsPipelines(device_, pipeline_cache_, 1, &pi, 0, &p);
        vkDestroyShaderModule(device_, vm.value(), 0); vkDestroyShaderModule(device_, fm.value(), 0);
        return p;
    };

    graphics_pipeline_ = createPipe("freebsdx.p/blit.vert.spv", "freebsdx.p/blit.frag.spv", VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, false, pipeline_layout_);
    if (software_) {
        const VkBool32 exact = VK_TRUE;   // blit.frag's kExact
        const VkSpecializationMapEntry entry{0, 0, sizeof(exact)};
        const VkSpecializationInfo constants{1, &entry, sizeof(exact), &exact};
        exact_pipeline_ = createPipe("freebsdx.p/blit.vert.spv", "freebsdx.p/blit.frag.spv",
                                     VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, false, pipeline_layout_, &constants);
        plain_pipeline_ = createPipe("freebsdx.p/blit.vert.spv", "freebsdx.p/blit_plain.frag.spv",
                                     VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, false, pipeline_layout_);
    }
    path_pipeline_ = createPipe("freebsdx.p/path.vert.spv", "freebsdx.p/path.frag.spv", VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, true, pipeline_layout_flat_);
    solid_pipeline_ = createPipe("freebsdx.p/solid.vert.spv", "freebsdx.p/solid.frag.spv", VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, false, pipeline_layout_flat_);
    rounded_pipeline_ = createPipe("freebsdx.p/rounded.vert.spv", "freebsdx.p/rounded.frag.spv", VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, false, pipeline_layout_flat_);
    cursor_pipeline_ = createPipe("freebsdx.p/cursor.vert.spv", "freebsdx.p/cursor.frag.spv",
                                  VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, false, pipeline_layout_flat_);
    return {};
}

std::expected<void, VulkanError> VulkanCompositor::createTarget(size_t output_idx, uint32_t w, uint32_t h, bool hdr) noexcept {
    // Extend vector if needed
    if (output_idx >= output_targets_.size()) {
        output_targets_.resize(output_idx + 1);
    }
    auto& ot = output_targets_[output_idx];

    // Destroy any existing resources for this slot
    settleFrame();
    frame_void_ = true;
    destroyOutputTarget(ot);
    ot = PerOutputTarget{};
    ot.width = w; ot.height = h;

    // Store HDR mode for this output (used by getDrmFormat()).
    if (output_idx >= output_hdr_mode_.size())
        output_hdr_mode_.resize(output_idx + 1, false);
    output_hdr_mode_[output_idx] = hdr;

    // render_fmt: always 8-bit BGRA for render pass compatibility.
    // target_fmt: 10-bit A2R10G10B10 for HDR scanout, 8-bit BGRA for SDR.
    const VkFormat render_fmt = VK_FORMAT_B8G8R8A8_UNORM;
    const VkFormat target_fmt = hdr ? VK_FORMAT_A2R10G10B10_UNORM_PACK32
                                    : VK_FORMAT_B8G8R8A8_UNORM;

    VkImageCreateInfo ri{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,0,0,VK_IMAGE_TYPE_2D,render_fmt,{w,h,1},1,1,VK_SAMPLE_COUNT_1_BIT,VK_IMAGE_TILING_OPTIMAL,VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT,VK_SHARING_MODE_EXCLUSIVE,0,0,VK_IMAGE_LAYOUT_UNDEFINED};
    VkExternalMemoryImageCreateInfo ei{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,0,VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,&ei,0,VK_IMAGE_TYPE_2D,target_fmt,{w,h,1},1,1,VK_SAMPLE_COUNT_1_BIT,VK_IMAGE_TILING_LINEAR,VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_SAMPLED_BIT,VK_SHARING_MODE_EXCLUSIVE,0,0,VK_IMAGE_LAYOUT_UNDEFINED};
    VkExportMemoryAllocateInfo ex{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,0,VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,&ex,0,0};
    VkComponentMapping ident = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};

    XASSERT(device_ != VK_NULL_HANDLE, "VulkanCompositor::createTarget called before init()");
    XASSERT(render_pass_ != VK_NULL_HANDLE, "render_pass_ must exist before createTarget()");

    // Straight into what the screen shows, if it takes a layout the GPU draws in.
    if (has_modifiers_ && !hdr && output_idx < scanout_modifiers_.size() &&
        !scanout_modifiers_[output_idx].empty()) {
        if (!createDirectTarget(ot, scanout_modifiers_[output_idx])) {
            destroyOutputTarget(ot);
            ot = PerOutputTarget{};
            ot.width = w; ot.height = h;
        }
    }

    for (int i = 0; i < 2 && !ot.direct; ++i) {
        // Optimal Render Target (always 8-bit for render pass compatibility)
        if (vkCreateImage(device_, &ri, 0, &ot.render_image[i]) != VK_SUCCESS) {
            std::cerr << "[VulkanCompositor] createTarget: vkCreateImage (render[" << i << "]) failed\n";
            destroyOutputTarget(ot); return std::unexpected(VulkanError::MemoryAllocationFailed);
        }
        VkMemoryRequirements rmr; vkGetImageMemoryRequirements(device_, ot.render_image[i], &rmr);
        VkMemoryAllocateInfo rai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,0,rmr.size,findMemoryType(rmr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
        if (vkAllocateMemory(device_, &rai, 0, &ot.render_memory[i]) != VK_SUCCESS) {
            std::cerr << "[VulkanCompositor] createTarget: vkAllocateMemory (render[" << i << "]) failed\n";
            destroyOutputTarget(ot); return std::unexpected(VulkanError::MemoryAllocationFailed);
        }
        vkBindImageMemory(device_, ot.render_image[i], ot.render_memory[i], 0);
        VkImageViewCreateInfo rvi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,0,0,ot.render_image[i],VK_IMAGE_VIEW_TYPE_2D,render_fmt,ident,{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}};
        if (vkCreateImageView(device_, &rvi, 0, &ot.render_view[i]) != VK_SUCCESS) {
            std::cerr << "[VulkanCompositor] createTarget: vkCreateImageView (render[" << i << "]) failed\n";
            destroyOutputTarget(ot); return std::unexpected(VulkanError::MemoryAllocationFailed);
        }

        // Linear Scanout Target (10-bit for HDR, 8-bit for SDR)
        if (vkCreateImage(device_, &ii, 0, &ot.target_image[i]) != VK_SUCCESS) {
            std::cerr << "[VulkanCompositor] createTarget: vkCreateImage (target[" << i << "]) failed\n";
            destroyOutputTarget(ot); return std::unexpected(VulkanError::MemoryAllocationFailed);
        }
        VkMemoryRequirements tmr; vkGetImageMemoryRequirements(device_, ot.target_image[i], &tmr);
        ai.allocationSize = tmr.size; ai.memoryTypeIndex = findMemoryType(tmr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
            (software_ ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT : 0));
        if (vkAllocateMemory(device_, &ai, 0, &ot.target_memory[i]) != VK_SUCCESS) {
            std::cerr << "[VulkanCompositor] createTarget: vkAllocateMemory (target[" << i << "]) failed\n";
            destroyOutputTarget(ot); return std::unexpected(VulkanError::MemoryAllocationFailed);
        }
        vkBindImageMemory(device_, ot.target_image[i], ot.target_memory[i], 0);
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,0,0,ot.target_image[i],VK_IMAGE_VIEW_TYPE_2D,target_fmt,ident,{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}};
        if (vkCreateImageView(device_, &vi, 0, &ot.target_view[i]) != VK_SUCCESS) {
            std::cerr << "[VulkanCompositor] createTarget: vkCreateImageView (target[" << i << "]) failed\n";
            destroyOutputTarget(ot); return std::unexpected(VulkanError::MemoryAllocationFailed);
        }

        // Framebuffer — render into the optimal image
        VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,0,0,render_pass_,1,&ot.render_view[i],w,h,1};
        if (vkCreateFramebuffer(device_, &fi, 0, &ot.target_framebuffer[i]) != VK_SUCCESS) {
            std::cerr << "[VulkanCompositor] createTarget: vkCreateFramebuffer[" << i << "] failed\n";
            destroyOutputTarget(ot); return std::unexpected(VulkanError::MemoryAllocationFailed);
        }
    }

    // Query stride from the linear scanout image (createDirectTarget() has its own)
    if (!ot.direct) {
        VkImageSubresource subresource{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
        VkSubresourceLayout layout;
        vkGetImageSubresourceLayout(device_, ot.target_image[0], &subresource, &layout);
        ot.stride = static_cast<uint32_t>(layout.rowPitch);
    }

    // Transition all images to VK_IMAGE_LAYOUT_GENERAL
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,0,command_pool_,VK_COMMAND_BUFFER_LEVEL_PRIMARY,1};
    VkCommandBuffer cmd; vkAllocateCommandBuffers(device_, &cai, &cmd);
    VkCommandBufferBeginInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,0,VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,0};
    vkBeginCommandBuffer(cmd, &cbi);

    std::vector<VkImageMemoryBarrier> barriers;
    for (VkImage img : {ot.render_image[0], ot.target_image[0], ot.render_image[1], ot.target_image[1]})
        if (img != VK_NULL_HANDLE)   // (no render images when drawn straight into the target)
            barriers.push_back({VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,0,0,0,VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_GENERAL,VK_QUEUE_FAMILY_IGNORED,VK_QUEUE_FAMILY_IGNORED,img,{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}});
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, 0, 0, 0,
                         static_cast<uint32_t>(barriers.size()), barriers.data());

    vkEndCommandBuffer(cmd);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO,0,0,0,0,1,&cmd,0,0};
    vkQueueSubmit(graphics_queue_, 1, &si, 0); vkQueueWaitIdle(graphics_queue_);
    vkFreeCommandBuffers(device_, command_pool_, 1, &cmd);

    std::cout << "[xserver] Output " << output_idx << " target created: "
              << w << "x" << h << " stride=" << ot.stride;
    if (ot.direct) std::cout << ", drawn straight into it (layout 0x" << std::hex << ot.modifier << std::dec << ")";
    std::cout << "\n";

    // Create / replace the per-output GPU profiler.
    if (output_idx >= gpu_profilers_.size())
        gpu_profilers_.resize(output_idx + 1);
    gpu_profilers_[output_idx] = std::make_unique<GpuProfiler>();
    if (!gpu_profilers_[output_idx]->init(device_, physical_device_)) {
        // Non-fatal: profiler simply won't record if init fails.
        gpu_profilers_[output_idx].reset();
    }

    return {};
}

// Backward-compat wrapper
std::expected<void, VulkanError> VulkanCompositor::createTarget(uint32_t w, uint32_t h) noexcept {
    return createTarget(0, w, h, false);
}

bool VulkanCompositor::createDirectTarget(PerOutputTarget& ot, const std::vector<uint64_t>& offered) noexcept {
    const VkFormat fmt = VK_FORMAT_B8G8R8A8_UNORM;
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    // What the GPU can draw in, of those, in one plane (no compression planes) and
    // passed on as a dma-buf; Mesa picks the best of them.
    VkDrmFormatModifierPropertiesListEXT ml{VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
    VkFormatProperties2 fp{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &ml};
    vkGetPhysicalDeviceFormatProperties2(physical_device_, fmt, &fp);
    std::vector<VkDrmFormatModifierPropertiesEXT> mp(ml.drmFormatModifierCount);
    ml.pDrmFormatModifierProperties = mp.data();
    vkGetPhysicalDeviceFormatProperties2(physical_device_, fmt, &fp);
    std::vector<uint64_t> mods;
    for (const auto& m : mp) {
        if (m.drmFormatModifier == 0 || m.drmFormatModifierPlaneCount != 1 ||
            !(m.drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) ||
            std::find(offered.begin(), offered.end(), m.drmFormatModifier) == offered.end())
            continue;
        VkPhysicalDeviceExternalImageFormatInfo xi{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
            nullptr, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
        VkPhysicalDeviceImageDrmFormatModifierInfoEXT mi{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
            &xi, m.drmFormatModifier, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
        VkPhysicalDeviceImageFormatInfo2 ifi{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &mi, fmt,
            VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, usage, 0};
        VkExternalImageFormatProperties xp{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
        VkImageFormatProperties2 ip{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &xp};
        if (vkGetPhysicalDeviceImageFormatProperties2(physical_device_, &ifi, &ip) != VK_SUCCESS ||
            ip.imageFormatProperties.maxExtent.width < ot.width ||
            ip.imageFormatProperties.maxExtent.height < ot.height ||
            !(xp.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT))
            continue;
        mods.push_back(m.drmFormatModifier);
    }
    if (mods.empty()) return false;
    auto getMod = reinterpret_cast<PFN_vkGetImageDrmFormatModifierPropertiesEXT>(
        vkGetDeviceProcAddr(device_, "vkGetImageDrmFormatModifierPropertiesEXT"));
    if (!getMod) return false;
    const VkComponentMapping ident{VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                   VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
    for (int i = 0; i < 2; ++i) {
        VkImageDrmFormatModifierListCreateInfoEXT li{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT,
            nullptr, static_cast<uint32_t>(mods.size()), mods.data()};
        VkExternalMemoryImageCreateInfo ei{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, &li,
            VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,&ei,0,VK_IMAGE_TYPE_2D,fmt,{ot.width,ot.height,1},1,1,
            VK_SAMPLE_COUNT_1_BIT,VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,usage,VK_SHARING_MODE_EXCLUSIVE,0,0,
            VK_IMAGE_LAYOUT_UNDEFINED};
        if (vkCreateImage(device_, &ii, nullptr, &ot.target_image[i]) != VK_SUCCESS) return false;
        VkImageDrmFormatModifierPropertiesEXT ip{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT};
        if (getMod(device_, ot.target_image[i], &ip) != VK_SUCCESS) return false;
        if (i == 1 && ip.drmFormatModifier != ot.modifier) return false;   // both alike
        ot.modifier = ip.drmFormatModifier;
        const VkImageSubresource sub{VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0};
        VkSubresourceLayout l;
        vkGetImageSubresourceLayout(device_, ot.target_image[i], &sub, &l);
        if (l.offset != 0 || l.rowPitch > UINT32_MAX) return false;
        ot.stride = static_cast<uint32_t>(l.rowPitch);
        VkMemoryRequirements mr;
        vkGetImageMemoryRequirements(device_, ot.target_image[i], &mr);
        VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, nullptr, ot.target_image[i],
                                          VK_NULL_HANDLE};
        VkExportMemoryAllocateInfo ex{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, &ded,
                                      VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &ex, mr.size,
                                findMemoryType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                    (mappable_targets_ ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT : 0))};
        if (vkAllocateMemory(device_, &ai, nullptr, &ot.target_memory[i]) != VK_SUCCESS ||
            vkBindImageMemory(device_, ot.target_image[i], ot.target_memory[i], 0) != VK_SUCCESS)
            return false;
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,0,0,ot.target_image[i],VK_IMAGE_VIEW_TYPE_2D,
                                 fmt,ident,{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}};
        if (vkCreateImageView(device_, &vi, nullptr, &ot.target_view[i]) != VK_SUCCESS) return false;
        VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,0,0,render_pass_,1,&ot.target_view[i],
                                   ot.width,ot.height,1};
        if (vkCreateFramebuffer(device_, &fi, nullptr, &ot.target_framebuffer[i]) != VK_SUCCESS) return false;
    }
    ot.direct = true;
    return true;
}

void VulkanCompositor::handOver(VkCommandBuffer cmd, PerOutputTarget& ot, uint32_t idx, bool away) noexcept {
    if (!ot.direct || ot.handed_over[idx] == away) return;
    // A queue family transfer: on release Mesa leaves the picture as the layout
    // says (resolving its own compression); on taking it back, it knows that.
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr,
        away ? VkAccessFlags(VK_ACCESS_MEMORY_WRITE_BIT) : VkAccessFlags(0),
        away ? VkAccessFlags(0) : VkAccessFlags(VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT),
        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
        away ? graphics_queue_family_index_ : foreign_family_,
        away ? foreign_family_ : graphics_queue_family_index_,
        ot.target_image[idx], {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         away ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &b);
    ot.handed_over[idx] = away;
}

void VulkanCompositor::setScanoutModifiers(size_t output_idx, std::vector<uint64_t> modifiers) noexcept {
    if (output_idx >= scanout_modifiers_.size()) scanout_modifiers_.resize(output_idx + 1);
    scanout_modifiers_[output_idx] = std::move(modifiers);
}

uint64_t VulkanCompositor::getModifier(size_t output_idx) const noexcept {
    return output_idx < output_targets_.size() ? output_targets_[output_idx].modifier : 0;
}

uint32_t VulkanCompositor::getDrmFormat(size_t output_idx) const noexcept {
    if (output_idx < output_hdr_mode_.size() && output_hdr_mode_[output_idx])
        return DRM_FORMAT_XRGB2101010; // 10-bit HDR
    return DRM_FORMAT_XRGB8888;        // 8-bit SDR
}

std::expected<VkImage, VulkanError> VulkanCompositor::importExternalBuffer(int fd, uint32_t w, uint32_t h) noexcept {
    // (Made just as xkit's VulkanEngine::createTarget makes it, or a GPU may lay it out
    // differently here.)
    VkExternalMemoryImageCreateInfo ei{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,0,VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,&ei,0,VK_IMAGE_TYPE_2D,VK_FORMAT_B8G8R8A8_UNORM,{w,h,1},1,1,VK_SAMPLE_COUNT_1_BIT,VK_IMAGE_TILING_OPTIMAL,VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT,VK_SHARING_MODE_EXCLUSIVE,0,0,VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img; if (vkCreateImage(device_, &ii, 0, &img) != VK_SUCCESS) return std::unexpected(VulkanError::ImportFailed);
    VkMemoryRequirements imr; vkGetImageMemoryRequirements(device_, img, &imr);
    VkImportMemoryFdInfoKHR im{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,0,VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,fd};
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,&im,imr.size,findMemoryType(imr.memoryTypeBits,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VkDeviceMemory mem; if (vkAllocateMemory(device_, &ai, 0, &mem) != VK_SUCCESS) { vkDestroyImage(device_, img, 0); return std::unexpected(VulkanError::MemoryAllocationFailed); }
    vkBindImageMemory(device_, img, mem, 0);
    VkComponentMapping ident = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,0,0,img,VK_IMAGE_VIEW_TYPE_2D,VK_FORMAT_B8G8R8A8_UNORM,ident,{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}};
    VkImageView view; vkCreateImageView(device_, &vi, 0, &view);

    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,0,command_pool_,VK_COMMAND_BUFFER_LEVEL_PRIMARY,1};
    VkCommandBuffer cmd; vkAllocateCommandBuffers(device_, &cai, &cmd);
    VkCommandBufferBeginInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,0,VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,0};
    vkBeginCommandBuffer(cmd, &cbi);
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,0,0,VK_ACCESS_SHADER_READ_BIT,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_GENERAL,VK_QUEUE_FAMILY_IGNORED,VK_QUEUE_FAMILY_IGNORED,img,{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, 0, 0, 0, 1, &barrier);
    vkEndCommandBuffer(cmd);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO,0,0,0,0,1,&cmd,0,0};
    vkQueueSubmit(graphics_queue_, 1, &si, 0); vkQueueWaitIdle(graphics_queue_);
    vkFreeCommandBuffers(device_, command_pool_, 1, &cmd);

    // Reuse a descriptor set from the pool; sampler is immutable — only write image view.
    VkDescriptorSet set = describeSurface(view);
    descriptor_sets_[img] = {set, view, mem, true}; return img;
}

std::expected<VkImage, VulkanError> VulkanCompositor::createSolidColorImage(uint32_t argb) noexcept {
    uint8_t a = (argb >> 24) & 0xFF;
    uint8_t r = (argb >> 16) & 0xFF;
    uint8_t g = (argb >>  8) & 0xFF;
    uint8_t b = (argb      ) & 0xFF;

    // Device-local 1×1 image for sampling
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nullptr, 0,
        VK_IMAGE_TYPE_2D, VK_FORMAT_B8G8R8A8_UNORM, {1, 1, 1}, 1, 1,
        VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img;
    if (vkCreateImage(device_, &ii, nullptr, &img) != VK_SUCCESS)
        return std::unexpected(VulkanError::ImportFailed);

    VkMemoryRequirements imr;
    vkGetImageMemoryRequirements(device_, img, &imr);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr,
        imr.size, findMemoryType(imr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    VkDeviceMemory mem;
    if (vkAllocateMemory(device_, &mai, nullptr, &mem) != VK_SUCCESS) {
        vkDestroyImage(device_, img, nullptr);
        return std::unexpected(VulkanError::MemoryAllocationFailed);
    }
    vkBindImageMemory(device_, img, mem, 0);

    // Staging buffer: 4 bytes [B, G, R, A] for B8G8R8A8_UNORM
    uint8_t pixel[4] = {b, g, r, a};
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0,
        4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
    VkBuffer staging;
    if (vkCreateBuffer(device_, &bci, nullptr, &staging) != VK_SUCCESS) {
        vkFreeMemory(device_, mem, nullptr);
        vkDestroyImage(device_, img, nullptr);
        return std::unexpected(VulkanError::ImportFailed);
    }
    VkMemoryRequirements smr;
    vkGetBufferMemoryRequirements(device_, staging, &smr);
    VkMemoryAllocateInfo sai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr,
        smr.size, findMemoryType(smr.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VkDeviceMemory smem;
    if (vkAllocateMemory(device_, &sai, nullptr, &smem) != VK_SUCCESS) {
        vkDestroyBuffer(device_, staging, nullptr);
        vkFreeMemory(device_, mem, nullptr);
        vkDestroyImage(device_, img, nullptr);
        return std::unexpected(VulkanError::MemoryAllocationFailed);
    }
    vkBindBufferMemory(device_, staging, smem, 0);
    void* mapped;
    vkMapMemory(device_, smem, 0, 4, 0, &mapped);
    std::memcpy(mapped, pixel, 4);
    vkUnmapMemory(device_, smem);

    // Record commands: UNDEFINED → TRANSFER_DST → copy → GENERAL
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        nullptr, command_pool_, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cmd;
    vkAllocateCommandBuffers(device_, &cai, &cmd);
    VkCommandBufferBeginInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    vkBeginCommandBuffer(cmd, &cbi);

    VkImageMemoryBarrier to_dst{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr,
        0, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img,
        {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_dst);

    VkBufferImageCopy region{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {1, 1, 1}};
    vkCmdCopyBufferToImage(cmd, staging, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    VkImageMemoryBarrier to_general{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img,
        {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_general);

    vkEndCommandBuffer(cmd);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd, 0, nullptr};
    vkQueueSubmit(graphics_queue_, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(graphics_queue_);
    vkFreeCommandBuffers(device_, command_pool_, 1, &cmd);

    vkDestroyBuffer(device_, staging, nullptr);
    vkFreeMemory(device_, smem, nullptr);

    // Image view + descriptor set (same pattern as importExternalBuffer)
    VkComponentMapping ident = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
        VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0,
        img, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_B8G8R8A8_UNORM, ident,
        {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView view;
    vkCreateImageView(device_, &vi, nullptr, &view);

    // Reuse a descriptor set from the pool; sampler is immutable — only write image view.
    VkDescriptorSet set = describeSurface(view);

    descriptor_sets_[img] = {set, view, mem};
    return img;
}

// Upload a w×h RGBA8 pixel buffer as a device-local sampled texture. Mirrors
// createSolidColorImage but copies a full image. The ImageDecoder produces RGBA
// bytes, so the image is R8G8B8A8_UNORM — the sampler returns (R,G,B,A) either
// way, so no channel swizzle is needed vs the compositor's B8G8R8A8 surfaces.
std::expected<VkImage, VulkanError>
VulkanCompositor::createImageFromPixels(const uint8_t* rgba, uint32_t w, uint32_t h) noexcept {
    if (!rgba || w == 0 || h == 0) return std::unexpected(VulkanError::ImportFailed);
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(w) * h * 4;

    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nullptr, 0,
        VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {w, h, 1}, 1, 1,
        VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img;
    if (vkCreateImage(device_, &ii, nullptr, &img) != VK_SUCCESS)
        return std::unexpected(VulkanError::ImportFailed);

    VkMemoryRequirements imr;
    vkGetImageMemoryRequirements(device_, img, &imr);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr,
        imr.size, findMemoryType(imr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    VkDeviceMemory mem;
    if (vkAllocateMemory(device_, &mai, nullptr, &mem) != VK_SUCCESS) {
        vkDestroyImage(device_, img, nullptr);
        return std::unexpected(VulkanError::MemoryAllocationFailed);
    }
    vkBindImageMemory(device_, img, mem, 0);

    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0,
        bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
    VkBuffer staging;
    if (vkCreateBuffer(device_, &bci, nullptr, &staging) != VK_SUCCESS) {
        vkFreeMemory(device_, mem, nullptr);
        vkDestroyImage(device_, img, nullptr);
        return std::unexpected(VulkanError::ImportFailed);
    }
    VkMemoryRequirements smr;
    vkGetBufferMemoryRequirements(device_, staging, &smr);
    VkMemoryAllocateInfo sai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr,
        smr.size, findMemoryType(smr.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VkDeviceMemory smem;
    if (vkAllocateMemory(device_, &sai, nullptr, &smem) != VK_SUCCESS) {
        vkDestroyBuffer(device_, staging, nullptr);
        vkFreeMemory(device_, mem, nullptr);
        vkDestroyImage(device_, img, nullptr);
        return std::unexpected(VulkanError::MemoryAllocationFailed);
    }
    vkBindBufferMemory(device_, staging, smem, 0);
    void* mapped;
    vkMapMemory(device_, smem, 0, bytes, 0, &mapped);
    std::memcpy(mapped, rgba, bytes);
    vkUnmapMemory(device_, smem);

    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        nullptr, command_pool_, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cmd;
    vkAllocateCommandBuffers(device_, &cai, &cmd);
    VkCommandBufferBeginInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    vkBeginCommandBuffer(cmd, &cbi);

    VkImageMemoryBarrier to_dst{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr,
        0, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img,
        {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_dst);

    VkBufferImageCopy region{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {w, h, 1}};
    vkCmdCopyBufferToImage(cmd, staging, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    VkImageMemoryBarrier to_general{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img,
        {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_general);

    vkEndCommandBuffer(cmd);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd, 0, nullptr};
    vkQueueSubmit(graphics_queue_, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(graphics_queue_);
    vkFreeCommandBuffers(device_, command_pool_, 1, &cmd);

    vkDestroyBuffer(device_, staging, nullptr);
    vkFreeMemory(device_, smem, nullptr);

    VkComponentMapping ident = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
        VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0,
        img, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, ident,
        {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView view;
    vkCreateImageView(device_, &vi, nullptr, &view);

    VkDescriptorSet set = describeSurface(view);

    descriptor_sets_[img] = {set, view, mem};
    return img;
}

void VulkanCompositor::setWallpaper(const std::string& path, uint32_t fit_mode) noexcept {
    // A fit-only change needs no re-decode — just restamp and let composite() redraw.
    if (path == wallpaper_path_ && !path.empty()) { wallpaper_fit_ = fit_mode; return; }
    // Clear request: drop the texture, fall back to the solid clear colour.
    if (path.empty()) {
        if (wallpaper_image_ != VK_NULL_HANDLE) {
            vkDeviceWaitIdle(device_);
            releaseImage(wallpaper_image_);
            wallpaper_image_ = VK_NULL_HANDLE;
        }
        wallpaper_path_.clear();
        wallpaper_img_w_ = wallpaper_img_h_ = 0;
        return;
    }
    wallpaper_fit_ = fit_mode;

    // Decode at 1080p; the full-screen quad stretches it to the output. SVGs scale
    // cleanly; raster images are resampled by the decoder.
    auto decoded = fbx::xrender::ImageDecoder::decode(path, 1920, 1080);
    if (!decoded) {
        std::cerr << "[Wallpaper] decode failed: " << path << "\n";
        return;
    }
    auto img = createImageFromPixels(decoded->pixels_.data(),
                                     decoded->width_, decoded->height_);
    if (!img) {
        std::cerr << "[Wallpaper] GPU upload failed: " << path << "\n";
        return;
    }
    // Swap in the new texture, then release the old (GPU idled by the upload submit).
    VkImage old = wallpaper_image_;
    wallpaper_image_ = img.value();
    wallpaper_path_ = path;
    wallpaper_img_w_ = decoded->width_;
    wallpaper_img_h_ = decoded->height_;
    if (old != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(device_);
        releaseImage(old);
    }
    std::cerr << "[Wallpaper] loaded " << path << " ("
              << decoded->width_ << "x" << decoded->height_ << ")\n";
}

// The pixels a rectangle of the desktop touches, and one around (it may be drawn scaled).
static PixelRect pixelRect(float x, float y, float w, float h, float scale) noexcept {
    const auto px = [scale](float v) { return std::clamp(v * scale, -100000.0f, 100000.0f); };
    return {static_cast<int32_t>(std::floor(px(x))) - 1, static_cast<int32_t>(std::floor(px(y))) - 1,
            static_cast<int32_t>(std::ceil(px(x + w))) + 1, static_cast<int32_t>(std::ceil(px(y + h))) + 1};
}

// All that drawing a window may touch: its content, and its frame and shadow.
static PixelRect windowBounds(const Window& w, float scale, float offset) noexcept {
    const bool has_geom = w.geom_w_ > 0;
    const float x = w.position_.x_ + offset, y = w.position_.y_;
    PixelRect r = pixelRect(x - (has_geom ? static_cast<float>(w.geom_x_) : 0.0f),
                            y - (has_geom ? static_cast<float>(w.geom_y_) : 0.0f),
                            w.size_.width_, w.size_.height_, scale);
    if (w.clip_w_ > 0.0f) {   // (only that part of it is drawn)
        const PixelRect c = pixelRect(w.clip_x_, w.clip_y_, w.clip_w_, w.clip_h_, scale);
        return {std::max(r.x0, c.x0), std::max(r.y0, c.y0), std::min(r.x1, c.x1), std::min(r.y1, c.y1)};
    }
    if (w.is_shell_ || w.is_fullscreen_ || w.is_subsurface_ || w.layer_ >= 0) return r;
    // (The frame doesn't move with the scene. A narrow window's title sticks out of it.)
    const float cw = has_geom ? static_cast<float>(w.geom_w_) : w.size_.width_;
    const float ch = has_geom ? static_cast<float>(w.geom_h_) : w.size_.height_;
    const float title = 80.0f + 24.0f * static_cast<float>(w.title_.size());
    return r.united(pixelRect(w.position_.x_ - kShadowReach, y - w.barAbove() - kShadowReach,
                              std::max(cw, title) + 2 * kShadowReach,
                              ch + w.barAbove() + 2 * kShadowReach, scale));
}

static PixelRect outlineRect(const WindowStack::Landing& l, float scale) noexcept {
    return pixelRect(l.frame_.x, l.frame_.y, l.frame_.w, l.frame_.h, scale);
}

std::expected<void, VulkanError> VulkanCompositor::composite(
    size_t output_idx,
    const WindowStack& ws,
    float cx, float cy,
    float dx, float dy, float dw, float dh) noexcept
{
    (void)dx; (void)dy; (void)dw; (void)dh;
    if (output_idx >= output_targets_.size())
        return std::unexpected(VulkanError::ImportFailed);
    auto& ot = output_targets_[output_idx];
    // Lit, but none of the desktop's screens: it shows what the first one does.
    const size_t shows = output_idx < ws.outputLayout().size() ? output_idx : 0;
    // (What changed is forgotten after each frame: looked at even if none is drawn.)
    if (software_ && output_idx == 0 && !checking_damage_) lookAtShell(ws);
    // Use per-output filtered + coordinate-adjusted window list
    auto windows = ws.getWindowsForOutput(shows);
    if (software_) {
        // At whole pixels, also while they glide: copied then, not filtered (which a CPU
        // takes twice as long for, and which blurs them).
        const float to_px = ws.getOutputScale(shows);
        for (Window& w : windows) {
            w.position_.x_ = std::round(w.position_.x_ * to_px) / to_px;
            w.position_.y_ = std::round(w.position_.y_ * to_px) / to_px;
        }
    }
    auto landing = ws.landing();
    if (landing && landing->output_idx_ == shows && shows < ws.outputLayout().size()) landing->frame_.x -= ws.outputLayout()[shows].x_offset_;
    else landing.reset();
    const PixelRect whole{0, 0, static_cast<int32_t>(ot.width), static_cast<int32_t>(ot.height)};
    std::vector<PixelRect> rects{whole};
    if (!checking_damage_) {
        findDamage(ot, shows, windows, ws.getOutputScale(shows), ws.scene_offset_,
                   landing ? outlineRect(*landing, ws.getOutputScale(shows)) : PixelRect{});
        rects = ot.damage.rects();
        if (rects.empty()) return {};   // the last frame is still right
        if (!software_) {
            // This buffer shows the frame before last: what changed since.
            const uint32_t b = ot.current_frame % 2;
            DamageRegion draw = ot.missed[b];
            for (const PixelRect& r : ot.damage.rects()) {
                draw.add(r);
                ot.missed[1 - b].add(r);
            }
            ot.missed[b].clear();
            rects = draw.rects();
        }
    }
    const bool partial = rects.size() != 1 || rects[0] != whole;
    if (software_ && !checking_damage_) lookAtMoved(windows, rects, ws.getOutputScale(shows));
    makeTitleGlyphs(windows);

    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,0,command_pool_,VK_COMMAND_BUFFER_LEVEL_PRIMARY,1};
    VkCommandBuffer cmd; vkAllocateCommandBuffers(device_, &ai, &cmd);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,0,VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,0};
    vkBeginCommandBuffer(cmd, &bi);

    // GPU timestamp: frame start (top-of-pipe).
    GpuProfiler* profiler = (output_idx < gpu_profilers_.size())
                          ? gpu_profilers_[output_idx].get() : nullptr;
    if (profiler) profiler->beginFrame(cmd);

    // VK_EXT_debug_utils label: lets RenderDoc / NSight name this region.
    if (pfn_begin_label_) {
        char label_name[64];
        std::snprintf(label_name, sizeof(label_name), "Composite output[%zu]", output_idx);
        VkDebugUtilsLabelEXT lbl{VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT, nullptr,
            label_name, {0.2f, 0.6f, 1.0f, 1.0f}};
        pfn_begin_label_(cmd, &lbl);
    }

    const uint32_t buf_idx = software_ ? (checking_damage_ ? 1 : 0) : ot.current_frame % 2;
    handOver(cmd, ot, buf_idx, false);   // back from the display
    // Desktop background. The shell renders a transparent desktop and sits above
    // app windows, so this clear colour is the wallpaper shown behind every app.
    VkClearValue cv;
    // (In whole 8-bit steps, 10/26/46: cleared whole or in parts it then comes out the same.)
    cv.color.float32[0] = 10.0f / 255; cv.color.float32[1] = 26.0f / 255; cv.color.float32[2] = 46.0f / 255;
    cv.color.float32[3] = 1.0f;
    if (locked_ || blank_ || high_contrast_) cv.color.float32[0] = cv.color.float32[1] = cv.color.float32[2] = 0.0f;
    VkRenderPassBeginInfo rpb{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,0,render_pass_,ot.target_framebuffer[buf_idx],{{0,0},{ot.width,ot.height}},1,&cv};
    if (partial) {   // over the last frame
        rpb.renderPass = render_pass_load_;
        PixelRect around;
        for (const PixelRect& r : rects) around = around.united(r);
        rpb.renderArea = {{around.x0, around.y0}, {static_cast<uint32_t>(around.x1 - around.x0), static_cast<uint32_t>(around.y1 - around.y0)}};
    }
    vkCmdBeginRenderPass(cmd, &rpb, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport vp{0, 0, (float)ot.width, (float)ot.height, 0, 1};
    if (shows == 0 && magnify_ > 1.0f) {
        // Drawn `zoom` times larger with the point under the pointer fixed:
        // screen = (p - cursor) * zoom + cursor. What the pointer is over is
        // then what it's over in the scene, so clicks land where they look.
        const float zoom = std::min(magnify_, max_viewport_ / static_cast<float>(std::max(ot.width, ot.height)));
        const float px = std::clamp(cx, 0.0f, static_cast<float>(ot.width));
        const float py = std::clamp(cy, 0.0f, static_cast<float>(ot.height));
        vp = {px * (1.0f - zoom), py * (1.0f - zoom), ot.width * zoom, ot.height * zoom, 0, 1};
    }
    vkCmdSetViewport(cmd, 0, 1, &vp);

    // HiDPI: window positions are in logical pixels; convert to physical via scale.
    // Passing (physical / scale) as the NDC normalizer makes the shader compute
    //   ndc = (logical_coord * scale / physical_dim) * 2 - 1
    // which correctly maps logical coordinates to physical pixel positions.
    float scale = ws.getOutputScale(shows);
    float logical_w = static_cast<float>(ot.width)  / scale;
    float logical_h = static_cast<float>(ot.height) / scale;
    if (decorator_) decorator_->setScreenSize(logical_w, logical_h);

    for (const PixelRect& rect : rects) {
    const VkRect2D scissor = {{rect.x0, rect.y0}, {static_cast<uint32_t>(rect.x1 - rect.x0), static_cast<uint32_t>(rect.y1 - rect.y0)}};
    vkCmdSetScissor(cmd, 0, 1, &scissor);
    if (partial) {
        const VkClearAttachment clear{VK_IMAGE_ASPECT_COLOR_BIT, 0, cv};
        const VkClearRect where{scissor, 0, 1};
        vkCmdClearAttachments(cmd, 1, &clear, 1, &where);
    }

    // Desktop wallpaper: background texture drawn below every window. The quad is
    // sized per fit_mode (overflow is clipped by the scissor; letterboxed areas keep
    // the clear colour). When unset, the render-pass clear colour is the background.
    if (!locked_ && !blank_ && wallpaper_image_ != VK_NULL_HANDLE && graphics_pipeline_ != VK_NULL_HANDLE) {
        auto wit = descriptor_sets_.find(wallpaper_image_);
        if (wit != descriptor_sets_.end()) {
            // Default (Stretch): fill the whole screen, ignoring aspect.
            float draw_w = logical_w, draw_h = logical_h, off_x = 0.0f, off_y = 0.0f;
            const float iw = static_cast<float>(wallpaper_img_w_);
            const float ih = static_cast<float>(wallpaper_img_h_);
            if (iw > 0.0f && ih > 0.0f) {
                switch (wallpaper_fit_) {
                    case 0: {  // Cover: scale to fill, crop overflow (aspect preserved)
                        float s = std::max(logical_w / iw, logical_h / ih);
                        draw_w = iw * s; draw_h = ih * s;
                        break;
                    }
                    case 1: {  // Contain: scale to fit entirely, letterbox (aspect preserved)
                        float s = std::min(logical_w / iw, logical_h / ih);
                        draw_w = iw * s; draw_h = ih * s;
                        break;
                    }
                    case 3:    // Center: native size (1 image px → 1 logical px), no scale
                        draw_w = iw; draw_h = ih;
                        break;
                    case 2:    // Stretch: handled by the defaults above
                    default:
                        break;
                }
                off_x = (logical_w - draw_w) * 0.5f;
                off_y = (logical_h - draw_h) * 0.5f;
            }
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, graphics_pipeline_);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                    pipeline_layout_, 0, 1, &wit->second.set_, 0, 0);
            float wpc[10] = { off_x, off_y, draw_w, draw_h, logical_w, logical_h,
                              1.0f, 1.0f, 0.0f, high_contrast_ ? 1.0f : 0.0f };
            vkCmdPushConstants(cmd, pipeline_layout_,
                               VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                               0, 40, wpc);
            vkCmdDraw(cmd, 4, 1, 0, 0);
        }
    }

    // Where the dragged window would land: right below it.
    const auto outline = [&] {
        if (!landing || locked_ || blank_ || cursor_pipeline_ == VK_NULL_HANDLE) return;
        const PixelRect r = outlineRect(*landing, scale);
        if (partial && !r.intersects(rect)) return;
        const float pc[10] = {static_cast<float>(r.x0 + r.x1) * 0.5f, static_cast<float>(r.y0 + r.y1) * 0.5f,
                              static_cast<float>(r.x1 - r.x0) * 0.5f - 12.0f * scale, static_cast<float>(r.y1 - r.y0) * 0.5f - 12.0f * scale,
                              10.0f * scale, 1.0f, 0.0f, 0.28f, static_cast<float>(ot.width), static_cast<float>(ot.height)};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, cursor_pipeline_);
        vkCmdPushConstants(cmd, pipeline_layout_flat_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 40, pc);
        vkCmdDraw(cmd, 4, 1, 0, 0);
    };
    for (const auto& w : windows) {
        if (landing && w.surface_id_ == landing->surface_id_) outline();
        if (w.surface_image_ == VK_NULL_HANDLE) continue;
        if (partial && !windowBounds(w, scale, w.is_shell_ ? 0.0f : ws.scene_offset_).intersects(rect)) continue;
        if (blank_ || (locked_ && w.surface_id_ != shared::kLockSurfaceId)) continue;
        auto it = descriptor_sets_.find(w.surface_image_);
        if (it != descriptor_sets_.end() && graphics_pipeline_ != VK_NULL_HANDLE) {
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout_, 0, 1, &it->second.set_, 0, 0);
            // When window geometry is set the buffer is larger than the content
            // area (includes CSD shadows). Shift the render origin so the geometry
            // rect aligns with position_; shadow pixels extend outside naturally.
            const bool has_geom = (w.geom_w_ > 0);
            float render_x = w.position_.x_ - (has_geom ? static_cast<float>(w.geom_x_) : 0.0f);
            float render_y = w.position_.y_ - (has_geom ? static_cast<float>(w.geom_y_) : 0.0f);
            float pc[10] = { render_x, render_y, w.size_.width_, w.size_.height_,
                             logical_w, logical_h,
                             w.scale_, w.opacity_, (w.is_shell_?0:ws.scene_offset_),
                             // blit.frag's effects: high contrast, and round top corners (in
                             // the screen's pixels) where its content is its title bar too.
                             (high_contrast_ ? 1.0f : 0.0f) +
                             (w.own_bar_ > 0.0f && !w.is_maximized_ ? 2.0f * std::round(kCornerRadius * scale) : 0.0f) };
            // Is each of its pixels one of the screen's? (Not while it glides, say.)
            const float sx = (render_x + pc[8]) * scale, sy = render_y * scale;
            const bool exact = exact_pipeline_ != VK_NULL_HANDLE && vp.width == static_cast<float>(ot.width) &&
                sx == std::round(sx) && sy == std::round(sy) &&
                w.size_.width_ * scale == static_cast<float>(w.frame_w_) &&
                w.size_.height_ * scale == static_cast<float>(w.frame_h_);
            const bool plain = exact && plain_pipeline_ != VK_NULL_HANDLE && pc[7] == 1.0f && pc[9] == 0.0f;
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, plain ? plain_pipeline_ : exact ? exact_pipeline_ : graphics_pipeline_);
            vkCmdPushConstants(cmd, pipeline_layout_, VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT, 0, 40, pc);
            if (w.clip_w_ > 0.0f) {
                // Only a part of it (the desktop's popups, lifted over the windows): the
                // scissor, narrowed to that part, then back.
                const PixelRect c = pixelRect(w.clip_x_, w.clip_y_, w.clip_w_, w.clip_h_, scale);
                const int32_t x0 = std::max({rect.x0, c.x0 + 1, 0}), y0 = std::max({rect.y0, c.y0 + 1, 0});
                const int32_t x1 = std::min(rect.x1, c.x1 - 1), y1 = std::min(rect.y1, c.y1 - 1);
                if (x1 > x0 && y1 > y0) {
                    const VkRect2D part = {{x0, y0}, {static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0)}};
                    vkCmdSetScissor(cmd, 0, 1, &part);
                    vkCmdDraw(cmd, 4, 1, 0, 0);
                    vkCmdSetScissor(cmd, 0, 1, &scissor);
                }
                continue;
            }
            const auto covered = exact && w.is_shell_ ? coverage_.find(w.surface_id_) : coverage_.end();
            if (covered != coverage_.end() && covered->second.width() == static_cast<int32_t>(w.frame_w_) &&
                covered->second.height() == static_cast<int32_t>(w.frame_h_)) {
                // Only where it shows anything.
                const auto ox = static_cast<int32_t>(sx), oy = static_cast<int32_t>(sy);
                for (const PixelRect& r : covered->second.rects()) {
                    const PixelRect part{std::max(r.x0 + ox, rect.x0), std::max(r.y0 + oy, rect.y0),
                                         std::min(r.x1 + ox, rect.x1), std::min(r.y1 + oy, rect.y1)};
                    if (part.empty()) continue;
                    const VkRect2D only{{part.x0, part.y0}, {static_cast<uint32_t>(part.x1 - part.x0),
                                                             static_cast<uint32_t>(part.y1 - part.y0)}};
                    vkCmdSetScissor(cmd, 0, 1, &only);
                    vkCmdDraw(cmd, 4, 1, 0, 0);
                }
                vkCmdSetScissor(cmd, 0, 1, &scissor);
            } else {
                // A solid one is copied, not drawn: a CPU does that many times faster. Not its
                // top where the corners are round, nor a little of it (it stops the pass).
                const PixelRect at{static_cast<int32_t>(sx), static_cast<int32_t>(sy),
                                   static_cast<int32_t>(sx) + static_cast<int32_t>(w.frame_w_), static_cast<int32_t>(sy) + static_cast<int32_t>(w.frame_h_)};
                PixelRect body{std::max(at.x0, rect.x0), std::max(at.y0 + static_cast<int32_t>(pc[9] * 0.5f), rect.y0),
                               std::min(at.x1, rect.x1), std::min(at.y1, rect.y1)};
                const auto solid = solid_.find(w.surface_id_);
                // (The check of what was drawn draws it, to compare.)
                const bool copied = exact && !high_contrast_ && !checking_damage_ && w.opacity_ == 1.0f && body.area() >= kWorthCopying &&
                                    solid != solid_.end() && solid->second.yes && solid->second.image == w.surface_image_;
                if (!copied) {
                    vkCmdDraw(cmd, 4, 1, 0, 0);
                } else {
                    if (const PixelRect top{body.x0, std::max(at.y0, rect.y0), body.x1, body.y0}; !top.empty()) {
                        const VkRect2D only{{top.x0, top.y0}, {static_cast<uint32_t>(top.x1 - top.x0), static_cast<uint32_t>(top.y1 - top.y0)}};
                        vkCmdSetScissor(cmd, 0, 1, &only);
                        vkCmdDraw(cmd, 4, 1, 0, 0);
                        vkCmdSetScissor(cmd, 0, 1, &scissor);
                    }
                    vkCmdEndRenderPass(cmd);
                    const auto between = [&](VkPipelineStageFlags from, VkAccessFlags wrote, VkPipelineStageFlags to, VkAccessFlags uses) {
                        const VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, wrote, uses, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, ot.render_image[buf_idx], {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
                        vkCmdPipelineBarrier(cmd, from, to, 0, 0, nullptr, 0, nullptr, 1, &b);
                    };
                    between(VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
                    const VkImageCopy part{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {body.x0 - at.x0, body.y0 - at.y0, 0},
                                           {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {body.x0, body.y0, 0},
                                           {static_cast<uint32_t>(body.x1 - body.x0), static_cast<uint32_t>(body.y1 - body.y0), 1}};
                    vkCmdCopyImage(cmd, w.surface_image_, VK_IMAGE_LAYOUT_GENERAL, ot.render_image[buf_idx], VK_IMAGE_LAYOUT_GENERAL, 1, &part);
                    between(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
                    rpb.renderPass = render_pass_load_;   // on, over what's there
                    vkCmdBeginRenderPass(cmd, &rpb, VK_SUBPASS_CONTENTS_INLINE);
                }
            }
            if (!w.is_shell_ && decorator_) {
                // Decorator SSD chrome is positioned relative to the content rect,
                // not the full buffer. Use geometry dims when set.
                Window dw = w;
                if (has_geom) {
                    dw.size_ = { static_cast<float>(w.geom_w_),
                                 static_cast<float>(w.geom_h_) };
                }
                (void)decorator_->decorate(cmd, dw, it->second.set_,
                                            w.surface_id_ == focused_surface_id_,
                                            w.surface_id_ == hovered_surface_id_ ? hovered_button_ : TitleButton::None,
                                            w.own_bar_ > 0.0f ? stretchOf(w, scale) : Stretch{});
            }
        }
    }

    }   // each rect

    // ── iOS-style GPU cursor blob (touchpad/tablet mode only) ──────────────────
    if (!blank_ && gpu_cursor_enabled_ && cursor_pipeline_ != VK_NULL_HANDLE) {
        // Step spring physics: compute dt from last frame
        auto now = std::chrono::steady_clock::now();
        float dt = std::chrono::duration<float>(now - cursor_last_frame_).count();
        cursor_last_frame_ = now;
        dt = std::min(dt, 0.05f); // clamp to 50ms max

        // Update spring targets from raw cursor position
        cursor_state_.sx.setTarget(cx);
        cursor_state_.sy.setTarget(cy);
        cursor_state_.sx.step(dt);
        cursor_state_.sy.step(dt);
        cursor_state_.sw.step(dt);
        cursor_state_.sh.step(dt);
        cursor_state_.sr.step(dt);
        cursor_state_.salpha.step(dt);

        // Push constants: 10 floats = 40 bytes (fits pipeline_layout_flat_ 48-byte range)
        float cursor_pc[10] = {
            cursor_state_.sx.pos, cursor_state_.sy.pos,  // cursor_pos (vec2)
            cursor_state_.sw.pos, cursor_state_.sh.pos,  // blob_half (vec2)
            cursor_state_.sr.pos,                         // corner_radius
            6.0f,                                         // shadow_spread
            0.35f,                                        // shadow_alpha
            cursor_state_.salpha.pos,                    // fill_alpha
            static_cast<float>(ot.width),                // screen_size.x
            static_cast<float>(ot.height),               // screen_size.y
        };

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, cursor_pipeline_);
        vkCmdPushConstants(cmd, pipeline_layout_flat_,
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0, 40, cursor_pc);
        vkCmdDraw(cmd, 4, 1, 0, 0);
    }

    // Debug overlay: GPU timing HUD drawn on top of all windows (output 0 only).
    if (debug_overlay_visible_ && output_idx == 0 && !blank_ && !locked_)
        renderDebugOverlay(cmd, output_idx);

    vkCmdEndRenderPass(cmd);

    if (ot.direct) {
        // Drawn where the screen reads it: to the display, as it reads it.
        handOver(cmd, ot, buf_idx, true);
    } else {
    // Blit from optimal render target to linear scanout target
    VkImageMemoryBarrier copy_barriers[2] = {
        {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,0,VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,VK_ACCESS_TRANSFER_READ_BIT,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_GENERAL,VK_QUEUE_FAMILY_IGNORED,VK_QUEUE_FAMILY_IGNORED,ot.render_image[buf_idx],{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}},
        {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,0,0,VK_ACCESS_TRANSFER_WRITE_BIT,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_GENERAL,VK_QUEUE_FAMILY_IGNORED,VK_QUEUE_FAMILY_IGNORED,ot.target_image[buf_idx],{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}}
    };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, 0, 0, 0, 2, copy_barriers);

    std::vector<VkImageCopy> regions;
    for (const PixelRect& r : rects)
        regions.push_back({
            {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {r.x0, r.y0, 0},
            {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {r.x0, r.y0, 0},
            {static_cast<uint32_t>(r.x1 - r.x0), static_cast<uint32_t>(r.y1 - r.y0), 1}
        });
    vkCmdCopyImage(cmd, ot.render_image[buf_idx], VK_IMAGE_LAYOUT_GENERAL,
                        ot.target_image[buf_idx], VK_IMAGE_LAYOUT_GENERAL, static_cast<uint32_t>(regions.size()), regions.data());
    }

    // GPU timestamp: frame end (bottom-of-pipe), close debug label.
    if (profiler) profiler->endFrame(cmd);
    if (pfn_end_label_) pfn_end_label_(cmd);

    vkEndCommandBuffer(cmd);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO,0,0,0,0,1,&cmd,0,0};
    VkResult drawn = vkQueueSubmit(graphics_queue_, 1, &si, 0);
    const bool later = frame_waiter_ != nullptr && drawn == VK_SUCCESS;
    if (drawn == VK_SUCCESS && !later) drawn = vkQueueWaitIdle(graphics_queue_);
    if (drawn == VK_ERROR_DEVICE_LOST) return std::unexpected(VulkanError::DeviceLost);
    if (later) {
        if (!frame_busy_) frame_void_ = false;
        frame_busy_ = true;
        frame_cmds_.emplace_back(output_idx, cmd);
        ++ot.current_frame;
        return {};
    }

    // Read back timestamps after the GPU finishes.
    readFrameTime(output_idx);

    vkFreeCommandBuffers(device_, command_pool_, 1, &cmd);
    if (checking_damage_) return {};
    ++ot.current_frame;
    static const bool check = std::getenv("FBX_CHECK_DAMAGE") != nullptr;
    if (check && software_ && !gpu_cursor_enabled_) checkDamage(ot, output_idx, ws);
    return {};
}

void VulkanCompositor::readFrameTime(size_t output_idx) noexcept {
    GpuProfiler* profiler = output_idx < gpu_profilers_.size() ? gpu_profilers_[output_idx].get() : nullptr;
    if (!profiler) return;
    profiler->resolveFrame();
}

bool VulkanCompositor::deferFrames() noexcept {
    if (frame_waiter_) return true;
    const VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
    if (software_ || (!frame_fence_ && vkCreateFence(device_, &fci, nullptr, &frame_fence_) != VK_SUCCESS)) return false;
    auto waiter = std::make_unique<FrameWaiter>([this] {
        if (vkWaitForFences(device_, 1, &frame_fence_, VK_TRUE, UINT64_MAX) != VK_SUCCESS) frame_lost_ = true;
    });
    if (waiter->fd() < 0) return false;
    frame_waiter_ = std::move(waiter);
    return true;
}

std::expected<void, VulkanError> VulkanCompositor::submitFrame() noexcept {
    if (!frame_busy_) return {};
    vkResetFences(device_, 1, &frame_fence_);   // (the thread is done with it)
    if (vkQueueSubmit(graphics_queue_, 0, nullptr, frame_fence_) != VK_SUCCESS)   // after all before it
        return std::unexpected(VulkanError::DeviceLost);
    frame_waiter_->begin();
    return {};
}

std::expected<bool, VulkanError> VulkanCompositor::takeFrame() noexcept {
    if (!frame_waiter_ || !frame_waiter_->taken()) return false;
    const bool shown = !frame_void_ && !frame_lost_;
    for (const auto& [output_idx, cmd] : frame_cmds_) {
        if (shown) readFrameTime(output_idx);
        vkFreeCommandBuffers(device_, command_pool_, 1, &cmd);
    }
    frame_cmds_.clear();
    frame_busy_ = false;
    if (frame_lost_) return std::unexpected(VulkanError::DeviceLost);
    return shown;
}

void VulkanCompositor::settleFrame() noexcept {
    if (frame_busy_) vkQueueWaitIdle(graphics_queue_);
}

void VulkanCompositor::findDamage(PerOutputTarget& ot, size_t output_idx, const std::vector<Window>& windows,
                                  float scale, float scene_offset, PixelRect outline) noexcept {
    const float magnify = output_idx == 0 ? magnify_ : 1.0f;
    const PerOutputTarget::Backdrop backdrop{wallpaper_image_, wallpaper_fit_, locked_, blank_, scale,
                                             high_contrast_, magnify};
    static const bool always = std::getenv("FBX_FULL_REDRAW") != nullptr;
    // (Magnified, the whole view moves with the pointer: all of it, each frame.)
    if (always || backdrop != ot.backdrop || gpu_cursor_enabled_ || (debug_overlay_visible_ && output_idx == 0) || ot.overlay_shown ||
        magnify > 1.0f)
        ot.scene.reset();
    ot.backdrop = backdrop;
    ot.overlay_shown = gpu_cursor_enabled_ || (debug_overlay_visible_ && output_idx == 0);

    std::vector<SceneItem> items;
    items.reserve(windows.size());
    for (const Window& w : windows) {
        if (blank_ || (locked_ && w.surface_id_ != shared::kLockSurfaceId)) continue;
        const float offset = w.is_shell_ ? 0.0f : scene_offset;
        SceneItem it;
        it.id = w.surface_id_;
        it.x = w.position_.x_ - (w.geom_w_ > 0 ? static_cast<float>(w.geom_x_) : 0.0f) + offset;
        it.y = w.position_.y_ - (w.geom_w_ > 0 ? static_cast<float>(w.geom_y_) : 0.0f);
        it.w = w.size_.width_;
        it.h = w.size_.height_;
        it.opacity = w.opacity_;
        it.focused = !w.is_shell_ && w.surface_id_ == focused_surface_id_;
        it.buttons = (w.surface_id_ == hovered_surface_id_ ? static_cast<uint32_t>(hovered_button_) : 0u) |
                     (w.is_maximized_ ? 4u : 0u) | (w.bar_light_ ? 8u : 0u);
        it.drawn = w.surface_image_ != VK_NULL_HANDLE;
        it.geometry[0] = static_cast<uint32_t>(w.geom_x_);
        it.geometry[1] = static_cast<uint32_t>(w.geom_y_);
        it.geometry[2] = static_cast<uint32_t>(w.geom_w_);
        it.geometry[3] = static_cast<uint32_t>(w.geom_h_);
        it.title = w.title_;
        it.bounds = windowBounds(w, scale, offset);
        if (w.damage_full_) {
            it.content = it.bounds;
        } else if (w.damage_size_.width_ > 0 && w.frame_w_ > 0 && w.frame_h_ > 0) {
            // In its frame's pixels; its frame may be drawn at another size.
            const float sx = it.w / static_cast<float>(w.frame_w_), sy = it.h / static_cast<float>(w.frame_h_);
            it.content = pixelRect(it.x + w.damage_pos_.x_ * sx, it.y + w.damage_pos_.y_ * sy,
                                   w.damage_size_.width_ * sx, w.damage_size_.height_ * sy, scale);
            if (w.damage_areas_.size() > 1)
                for (const auto& a : w.damage_areas_) it.parts.push_back(pixelRect(it.x + a.x * sx, it.y + a.y * sy, a.w * sx, a.h * sy, scale));
        }
        items.push_back(std::move(it));
    }
    if (!outline.empty() && !locked_ && !blank_) {
        SceneItem it;
        it.id = UINT32_MAX;           // (last in the list: what order it's drawn in is the window's)
        it.bounds = outline;
        items.push_back(std::move(it));
    }
    ot.damage = ot.scene.update(std::move(items), static_cast<int32_t>(ot.width), static_cast<int32_t>(ot.height));
}

const std::vector<PixelRect>& VulkanCompositor::drawnRects(size_t output_idx) const noexcept {
    static const std::vector<PixelRect> kNone;
    return output_idx < output_targets_.size() ? output_targets_[output_idx].damage.rects() : kNone;
}

void VulkanCompositor::freeCoverageBuffer() noexcept {
    if (coverage_buffer_) vkDestroyBuffer(device_, coverage_buffer_, nullptr);
    if (coverage_memory_) vkFreeMemory(device_, coverage_memory_, nullptr);   // (unmaps it)
    coverage_buffer_ = VK_NULL_HANDLE;
    coverage_memory_ = VK_NULL_HANDLE;
    coverage_mapped_ = nullptr;
    coverage_size_ = 0;
}

bool VulkanCompositor::readSurface(VkImage image, const PixelRect& r) noexcept {
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(r.area()) * 4;
    if (bytes > coverage_size_) {
        freeCoverageBuffer();
        const VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, bytes,
                                     VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
        if (vkCreateBuffer(device_, &bci, nullptr, &coverage_buffer_) != VK_SUCCESS) {
            coverage_buffer_ = VK_NULL_HANDLE;
            return false;
        }
        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(device_, coverage_buffer_, &mr);
        const VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size,
            findMemoryType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
        if (vkAllocateMemory(device_, &mai, nullptr, &coverage_memory_) != VK_SUCCESS) {
            coverage_memory_ = VK_NULL_HANDLE;
            freeCoverageBuffer();
            return false;
        }
        if (vkBindBufferMemory(device_, coverage_buffer_, coverage_memory_, 0) != VK_SUCCESS ||
            vkMapMemory(device_, coverage_memory_, 0, VK_WHOLE_SIZE, 0, &coverage_mapped_) != VK_SUCCESS) {
            freeCoverageBuffer();
            return false;
        }
        coverage_size_ = bytes;
    }
    const VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, command_pool_,
                                         VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cmd;
    if (vkAllocateCommandBuffers(device_, &ai, &cmd) != VK_SUCCESS) return false;
    const VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                      VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    vkBeginCommandBuffer(cmd, &bi);
    const VkBufferImageCopy region{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {r.x0, r.y0, 0},
        {static_cast<uint32_t>(r.x1 - r.x0), static_cast<uint32_t>(r.y1 - r.y0), 1}};
    vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_GENERAL, coverage_buffer_, 1, &region);
    vkEndCommandBuffer(cmd);
    const VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd, 0, nullptr};
    const bool ok = vkQueueSubmit(graphics_queue_, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS &&
                    vkQueueWaitIdle(graphics_queue_) == VK_SUCCESS;
    vkFreeCommandBuffers(device_, command_pool_, 1, &cmd);
    return ok;
}

// Bring coverage_ up to date with what the shell's surfaces changed. One that can't be
// looked at has none, and is drawn whole.
void VulkanCompositor::lookAtShell(const WindowStack& ws) noexcept {
    const auto& windows = ws.getWindows();
    std::erase_if(solid_, [&](const auto& s) {
        return std::ranges::none_of(windows, [&](const Window& w) {
            return w.surface_id_ == s.first && !w.damage_full_ && w.damage_size_.width_ <= 0; }); });
    std::erase_if(coverage_, [&](const auto& c) {
        return std::ranges::none_of(windows, [&](const Window& w) { return w.surface_id_ == c.first && w.is_shell_; }); });
    for (const Window& w : windows) {
        if (!w.is_shell_ || w.surface_image_ == VK_NULL_HANDLE) continue;
        const bool known = coverage_.contains(w.surface_id_);
        if (known && !w.damage_full_ && w.damage_size_.width_ <= 0) continue;
        const auto image = descriptor_sets_.find(w.surface_image_);
        if (image == descriptor_sets_.end() || !image->second.readable_) {
            coverage_.erase(w.surface_id_);
            continue;
        }
        SurfaceCoverage& c = coverage_[w.surface_id_];
        const auto fw = static_cast<int32_t>(w.frame_w_), fh = static_cast<int32_t>(w.frame_h_);
        const bool all = !known || w.damage_full_ || c.width() != fw || c.height() != fh;
        c.resize(fw, fh);
        const PixelRect r = c.tiles(all ? PixelRect{0, 0, fw, fh}
            : pixelRect(w.damage_pos_.x_, w.damage_pos_.y_, w.damage_size_.width_, w.damage_size_.height_, 1.0f));
        if (r.empty()) continue;
        if (readSurface(w.surface_image_, r))
            c.update(r, static_cast<const uint32_t*>(coverage_mapped_), static_cast<size_t>(r.x1 - r.x0));
        else
            coverage_.erase(w.surface_id_);
    }
}

// Learn which windows are solid: only one that's drawn again much as it was (it moves, or
// something does over it), as looking at all of it costs about what drawing it does.
void VulkanCompositor::lookAtMoved(const std::vector<Window>& windows, const std::vector<PixelRect>& rects, float scale) noexcept {
    for (const Window& w : windows) {
        if (w.is_shell_ || w.surface_image_ == VK_NULL_HANDLE || w.opacity_ != 1.0f || w.damage_full_ || w.damage_size_.width_ > 0) continue;
        if (const auto s = solid_.find(w.surface_id_); s != solid_.end() && s->second.image == w.surface_image_) continue;
        const auto image = descriptor_sets_.find(w.surface_image_);
        if (image == descriptor_sets_.end() || !image->second.readable_) continue;
        const PixelRect at = pixelRect(w.position_.x_, w.position_.y_, w.size_.width_, w.size_.height_, scale);
        int64_t drawn = 0;
        for (const PixelRect& r : rects)
            drawn += PixelRect{std::max(at.x0, r.x0), std::max(at.y0, r.y0), std::min(at.x1, r.x1), std::min(at.y1, r.y1)}.area();
        if (drawn < kWorthCopying) continue;
        const PixelRect all{0, 0, static_cast<int32_t>(w.frame_w_), static_cast<int32_t>(w.frame_h_)};
        if (all.empty() || !readSurface(w.surface_image_, all)) continue;
        const auto* px = static_cast<const uint32_t*>(coverage_mapped_);
        uint32_t every = 0xff000000u;
        for (int64_t i = 0; i < all.area(); ++i) every &= px[i];
        solid_[w.surface_id_] = {w.surface_image_, every == 0xff000000u};
    }
}

void VulkanCompositor::checkDamage(PerOutputTarget& ot, size_t output_idx, const WindowStack& ws) noexcept {
    checking_damage_ = true;
    (void)composite(output_idx, ws);
    checking_damage_ = false;
    const uint8_t* at[2];
    for (int i = 0; i < 2; ++i) {
        if (!ot.target_mapped[i] &&
            vkMapMemory(device_, ot.target_memory[i], 0, VK_WHOLE_SIZE, 0, &ot.target_mapped[i]) != VK_SUCCESS) {
            ot.target_mapped[i] = nullptr;
            return;
        }
        VkImageSubresource sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
        VkSubresourceLayout layout;
        vkGetImageSubresourceLayout(device_, ot.target_image[i], &sub, &layout);
        at[i] = static_cast<const uint8_t*>(ot.target_mapped[i]) + layout.offset;
    }
    PixelRect wrong;
    uint32_t first[2]{};
    int64_t count = 0;
    for (uint32_t y = 0; y < ot.height; ++y) {
        const auto* a = reinterpret_cast<const uint32_t*>(at[0] + static_cast<size_t>(y) * ot.stride);
        const auto* b = reinterpret_cast<const uint32_t*>(at[1] + static_cast<size_t>(y) * ot.stride);
        if (std::memcmp(a, b, static_cast<size_t>(ot.width) * 4) == 0) continue;
        for (uint32_t x = 0; x < ot.width; ++x)
            if ((a[x] ^ b[x]) & 0xffffff) {   // (the display has no use for alpha)
                if (!count) { first[0] = a[x]; first[1] = b[x]; }
                ++count;
                const auto px = static_cast<int32_t>(x), py = static_cast<int32_t>(y);
                wrong = wrong.united({px, py, px + 1, py + 1});
            }
    }
    static uint64_t frames = 0, partial = 0;
    ++frames;
    partial += ot.damage.rects().size() != 1 || ot.damage.rects()[0].area() != static_cast<int64_t>(ot.width) * ot.height;
    if (count) {
        std::cout << "[damage] drawn:";
        for (const PixelRect& r : ot.damage.rects()) std::cout << " " << r.x0 << "," << r.y0 << " - " << r.x1 << "," << r.y1;
        std::cout << "; windows:";
        for (const Window& w : ws.getWindowsForOutput(output_idx < ws.outputLayout().size() ? output_idx : 0))
            std::cout << " " << w.surface_id_ << (w.damage_full_ ? " (new)" : w.damage_size_.width_ > 0 ? " (changed)" : "");
        std::cout << "\n[damage] first wrong: " << std::hex << first[0] << " not " << first[1] << std::dec << "\n";
    }
    if (count)
        std::cout << "[damage] WRONG frame " << ot.current_frame << ": " << count << " pixels in "
                  << wrong.x0 << "," << wrong.y0 << " - " << wrong.x1 << "," << wrong.y1 << "\n" << std::flush;
    if (frames % 20 == 0)
        std::cout << "[damage] " << frames << " frames checked, " << partial << " of them partial\n" << std::flush;
}

// Backward-compat wrapper
std::expected<void, VulkanError> VulkanCompositor::composite(
    const WindowStack& ws, float cx, float cy, float dx, float dy, float dw, float dh) noexcept
{
    return composite(0, ws, cx, cy, dx, dy, dw, dh);
}

std::expected<VulkanCompositor::FrameData, VulkanError> VulkanCompositor::frameData(size_t output_idx) noexcept {
    if (!software_ || output_idx >= output_targets_.size()) return std::unexpected(VulkanError::ImportFailed);
    auto& ot = output_targets_[output_idx];
    if (ot.current_frame == 0) return std::unexpected(VulkanError::ImportFailed);
    const uint32_t buf_idx = lastBuffer(ot);
    // (Unmapped by vkFreeMemory, with the target.)
    if (!ot.target_mapped[buf_idx] &&
        vkMapMemory(device_, ot.target_memory[buf_idx], 0, VK_WHOLE_SIZE, 0, &ot.target_mapped[buf_idx]) != VK_SUCCESS) {
        ot.target_mapped[buf_idx] = nullptr;
        return std::unexpected(VulkanError::MemoryAllocationFailed);
    }
    VkImageSubresource sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkSubresourceLayout layout;
    vkGetImageSubresourceLayout(device_, ot.target_image[buf_idx], &sub, &layout);
    return FrameData{static_cast<const uint8_t*>(ot.target_mapped[buf_idx]) + layout.offset,
                     static_cast<uint32_t>(layout.rowPitch)};
}

std::expected<int, VulkanError> VulkanCompositor::exportTarget(size_t output_idx) noexcept {
    if (output_idx >= output_targets_.size()) return std::unexpected(VulkanError::ImportFailed);
    auto& ot = output_targets_[output_idx];
    const uint32_t buf_idx = lastBuffer(ot);
    VkMemoryGetFdInfoKHR gi{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,0,ot.target_memory[buf_idx],
        ot.direct ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT : VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
    int fd = -1; auto fp = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(device_, "vkGetMemoryFdKHR");
    if (!fp || fp(device_, &gi, &fd) != VK_SUCCESS) return std::unexpected(VulkanError::ImportFailed);
    return fd;
}

// Backward-compat wrapper
std::expected<int, VulkanError> VulkanCompositor::exportTarget() noexcept {
    return exportTarget(0);
}

void VulkanCompositor::copyOut(VkCommandBuffer cmd, PerOutputTarget& ot, Part part, VkBuffer to) noexcept {
    const uint32_t buf_idx = lastBuffer(ot);
    const auto barrier = [&](VkAccessFlags src, VkAccessFlags dst, VkImageLayout from, VkImageLayout into,
                             VkPipelineStageFlags before, VkPipelineStageFlags after) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, src, dst, from, into,
                               VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, ot.target_image[buf_idx],
                               {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(cmd, before, after, 0, 0, nullptr, 0, nullptr, 1, &b);
    };
    const bool shown = ot.handed_over[buf_idx];
    handOver(cmd, ot, buf_idx, false);
    barrier(VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy reg{};
    reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    reg.imageOffset      = {static_cast<int32_t>(part.x), static_cast<int32_t>(part.y), 0};
    reg.imageExtent      = {part.w, part.h, 1};
    vkCmdCopyImageToBuffer(cmd, ot.target_image[buf_idx], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to, 1, &reg);
    barrier(VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    if (shown) handOver(cmd, ot, buf_idx, true);
}

bool VulkanCompositor::startGrab(size_t output_idx, Part part, GrabFor by) noexcept {
    Grab& grab_ = grabs_[by];
    if (grab_.busy || output_idx >= output_targets_.size()) return false;
    auto& ot = output_targets_[output_idx];
    if (part.w == 0 || part.h == 0 || part.x + part.w > ot.width || part.y + part.h > ot.height) return false;
    const VkDeviceSize need = static_cast<VkDeviceSize>(part.w) * part.h * 4;
    if (need > grab_.size) {
        endGrabs(by);
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, need, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
        if (vkCreateBuffer(device_, &bci, nullptr, &grab_.buffer) != VK_SUCCESS) return false;
        VkMemoryRequirements mr{};
        vkGetBufferMemoryRequirements(device_, grab_.buffer, &mr);
        // Memory the CPU reads fast, if there's any.
        VkPhysicalDeviceMemoryProperties mp{};
        vkGetPhysicalDeviceMemoryProperties(physical_device_, &mp);
        uint32_t type = UINT32_MAX;
        for (const VkMemoryPropertyFlags want : {VkMemoryPropertyFlags(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT), VkMemoryPropertyFlags(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)})
            for (uint32_t i = 0; i < mp.memoryTypeCount && type == UINT32_MAX; ++i)
                if ((mr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) type = i;
        const VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, type};
        const VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
        if (type == UINT32_MAX || vkAllocateMemory(device_, &mai, nullptr, &grab_.memory) != VK_SUCCESS ||
            vkBindBufferMemory(device_, grab_.buffer, grab_.memory, 0) != VK_SUCCESS ||
            vkMapMemory(device_, grab_.memory, 0, VK_WHOLE_SIZE, 0, &grab_.mapped) != VK_SUCCESS ||
            vkCreateFence(device_, &fci, nullptr, &grab_.fence) != VK_SUCCESS) { endGrabs(by); return false; }
        grab_.coherent = (mp.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
        grab_.size = need;
    }
    const VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, command_pool_, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    if (vkAllocateCommandBuffers(device_, &cai, &grab_.cmd) != VK_SUCCESS) { grab_.cmd = VK_NULL_HANDLE; return false; }
    const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    vkBeginCommandBuffer(grab_.cmd, &begin);
    copyOut(grab_.cmd, ot, part, grab_.buffer);
    VkBufferMemoryBarrier seen{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT,
                               VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, grab_.buffer, 0, VK_WHOLE_SIZE};
    vkCmdPipelineBarrier(grab_.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &seen, 0, nullptr);
    vkEndCommandBuffer(grab_.cmd);
    vkResetFences(device_, 1, &grab_.fence);
    const VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &grab_.cmd, 0, nullptr};
    if (vkQueueSubmit(graphics_queue_, 1, &si, grab_.fence) != VK_SUCCESS) {
        vkFreeCommandBuffers(device_, command_pool_, 1, &grab_.cmd);
        grab_.cmd = VK_NULL_HANDLE;
        return false;
    }
    grab_.w = part.w;
    grab_.h = part.h;
    grab_.busy = true;
    return true;
}

std::optional<VulkanCompositor::Grabbed> VulkanCompositor::takeGrab(GrabFor by) noexcept {
    Grab& grab_ = grabs_[by];
    if (!grab_.busy || vkGetFenceStatus(device_, grab_.fence) != VK_SUCCESS) return std::nullopt;
    vkFreeCommandBuffers(device_, command_pool_, 1, &grab_.cmd);
    grab_.cmd = VK_NULL_HANDLE;
    grab_.busy = false;
    if (!grab_.coherent) {
        const VkMappedMemoryRange all{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, grab_.memory, 0, VK_WHOLE_SIZE};
        vkInvalidateMappedMemoryRanges(device_, 1, &all);
    }
    return Grabbed{static_cast<const uint8_t*>(grab_.mapped), grab_.w, grab_.h};
}

void VulkanCompositor::endGrabs(GrabFor by) noexcept {
    Grab& grab_ = grabs_[by];
    if (grab_.busy) (void)vkWaitForFences(device_, 1, &grab_.fence, VK_TRUE, 1'000'000'000ull);
    if (grab_.cmd) vkFreeCommandBuffers(device_, command_pool_, 1, &grab_.cmd);
    if (grab_.fence) vkDestroyFence(device_, grab_.fence, nullptr);
    if (grab_.buffer) vkDestroyBuffer(device_, grab_.buffer, nullptr);
    if (grab_.memory) vkFreeMemory(device_, grab_.memory, nullptr);     // (unmapped with it)
    grab_ = {};
}

std::expected<std::pair<int, shared::ScreencopyFrameInfo>, VulkanError>
VulkanCompositor::captureToShm(size_t output_idx) noexcept {
    if (output_idx >= output_targets_.size())
        return std::unexpected(VulkanError::ImportFailed);

    auto& ot = output_targets_[output_idx];
    uint32_t w = ot.width, h = ot.height;
    uint32_t stride = w * 4; // XRGB8888 = 4 bytes/pixel
    VkDeviceSize total = static_cast<VkDeviceSize>(stride) * h;

    // 1. Host-visible staging buffer for image readback
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0,
                           total, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                           VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
    VkBuffer sbuf = VK_NULL_HANDLE;
    if (vkCreateBuffer(device_, &bci, nullptr, &sbuf) != VK_SUCCESS)
        return std::unexpected(VulkanError::ImportFailed);

    VkMemoryRequirements mr{};
    vkGetBufferMemoryRequirements(device_, sbuf, &mr);

    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr,
                             mr.size,
                             findMemoryType(mr.memoryTypeBits,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                 VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VkDeviceMemory smem = VK_NULL_HANDLE;
    if (vkAllocateMemory(device_, &mai, nullptr, &smem) != VK_SUCCESS) {
        vkDestroyBuffer(device_, sbuf, nullptr);
        return std::unexpected(VulkanError::ImportFailed);
    }
    vkBindBufferMemory(device_, sbuf, smem, 0);

    // 2. One-shot command buffer: GENERAL → TRANSFER_SRC, copy, restore
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                     nullptr, command_pool_,
                                     VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(device_, &cbai, &cmd) != VK_SUCCESS) {
        vkDestroyBuffer(device_, sbuf, nullptr); vkFreeMemory(device_, smem, nullptr);
        return std::unexpected(VulkanError::ImportFailed);
    }

    VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cmd, &cbbi);

    copyOut(cmd, ot, {0, 0, w, h}, sbuf);

    vkEndCommandBuffer(cmd);

    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr,
                    0, nullptr, nullptr, 1, &cmd, 0, nullptr};
    vkQueueSubmit(graphics_queue_, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(graphics_queue_);
    vkFreeCommandBuffers(device_, command_pool_, 1, &cmd);

    // 3. Map staging, write to anonymous shared memory
    void* mapped = nullptr;
    vkMapMemory(device_, smem, 0, total, 0, &mapped);

    int shm_fd = shm_open(SHM_ANON, O_RDWR | O_CREAT, 0600);
    if (shm_fd < 0) {
        vkUnmapMemory(device_, smem);
        vkDestroyBuffer(device_, sbuf, nullptr); vkFreeMemory(device_, smem, nullptr);
        return std::unexpected(VulkanError::ImportFailed);
    }
    ftruncate(shm_fd, static_cast<off_t>(total));

    void* shm_ptr = mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
    if (shm_ptr != MAP_FAILED) {
        std::memcpy(shm_ptr, mapped, total);
        munmap(shm_ptr, total);
    }

    vkUnmapMemory(device_, smem);
    vkDestroyBuffer(device_, sbuf, nullptr);
    vkFreeMemory(device_, smem, nullptr);

    shared::ScreencopyFrameInfo info{ w, h, stride, 2 /* WL_SHM_FORMAT_XRGB8888 */ };
    std::cout << "[vulkan] captureToShm: " << w << "x" << h << " output[" << output_idx << "]\n";
    return std::make_pair(shm_fd, info);
}

std::optional<std::vector<uint8_t>> VulkanCompositor::readSurface(VkImage image, uint32_t w, uint32_t h) noexcept {
    if (image == VK_NULL_HANDLE || w == 0 || h == 0 || w > 16384 || h > 16384) return std::nullopt;
    const VkDeviceSize total = static_cast<VkDeviceSize>(w) * h * 4;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, total, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                           VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
    VkBuffer buf = VK_NULL_HANDLE;
    if (vkCreateBuffer(device_, &bci, nullptr, &buf) != VK_SUCCESS) return std::nullopt;
    VkMemoryRequirements mr{};
    vkGetBufferMemoryRequirements(device_, buf, &mr);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size,
                             findMemoryType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (vkAllocateMemory(device_, &mai, nullptr, &mem) != VK_SUCCESS) { vkDestroyBuffer(device_, buf, nullptr); return std::nullopt; }
    vkBindBufferMemory(device_, buf, mem, 0);
    const auto done = [&] { vkDestroyBuffer(device_, buf, nullptr); vkFreeMemory(device_, mem, nullptr); };

    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, command_pool_, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(device_, &cbai, &cmd) != VK_SUCCESS) { done(); return std::nullopt; }
    VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cmd, &cbbi);
    // Surface images stay in GENERAL (importExternalBuffer): copied from as they are,
    // once what was written to them is seen.
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                           VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, image,
                           {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    VkBufferImageCopy reg{};
    reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    reg.imageExtent      = {w, h, 1};
    vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &reg);
    vkEndCommandBuffer(cmd);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd, 0, nullptr};
    const bool sent = vkQueueSubmit(graphics_queue_, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS;
    if (sent) vkQueueWaitIdle(graphics_queue_);
    vkFreeCommandBuffers(device_, command_pool_, 1, &cmd);
    if (!sent) { done(); return std::nullopt; }

    void* mapped = nullptr;
    if (vkMapMemory(device_, mem, 0, total, 0, &mapped) != VK_SUCCESS) { done(); return std::nullopt; }
    std::vector<uint8_t> out(static_cast<const uint8_t*>(mapped), static_cast<const uint8_t*>(mapped) + total);
    vkUnmapMemory(device_, mem);
    done();
    return out;
}

uint32_t VulkanCompositor::getStride(size_t output_idx) const noexcept {
    if (output_idx >= output_targets_.size()) return 0;
    return output_targets_[output_idx].stride;
}

uint32_t VulkanCompositor::getCurrentFrame(size_t output_idx) const noexcept {
    if (output_idx >= output_targets_.size()) return 0;
    return output_targets_[output_idx].current_frame;
}

std::expected<std::vector<uint32_t>, VulkanError> VulkanCompositor::readbackPixels(uint32_t w, uint32_t h) noexcept {
    if (output_targets_.empty()) return std::unexpected(VulkanError::ImportFailed);
    auto& ot = output_targets_[0];
    // Read from the buffer that held the most-recently composited frame.
    // composite() writes to target_image[(current_frame-1) % 2] and then
    // increments current_frame, so the last written slot is:
    const uint32_t last_idx = lastBuffer(ot);
    VkDeviceSize s = static_cast<VkDeviceSize>(w) * h * 4;
    VkBuffer sb; VkDeviceMemory sm;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,0,0,s,VK_BUFFER_USAGE_TRANSFER_DST_BIT,VK_SHARING_MODE_EXCLUSIVE,0,0};
    vkCreateBuffer(device_, &bci, 0, &sb);
    VkMemoryRequirements rmr; vkGetBufferMemoryRequirements(device_, sb, &rmr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,0,rmr.size,findMemoryType(rmr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    vkAllocateMemory(device_, &ai, 0, &sm); vkBindBufferMemory(device_, sb, sm, 0);
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,0,command_pool_,VK_COMMAND_BUFFER_LEVEL_PRIMARY,1};
    VkCommandBuffer cmd; vkAllocateCommandBuffers(device_, &cai, &cmd);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,0,VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,0};
    vkBeginCommandBuffer(cmd, &bi);
    const bool shown = ot.handed_over[last_idx];
    handOver(cmd, ot, last_idx, false);
    VkImageMemoryBarrier tb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,0,VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,VK_ACCESS_TRANSFER_READ_BIT,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_GENERAL,VK_QUEUE_FAMILY_IGNORED,VK_QUEUE_FAMILY_IGNORED,ot.target_image[last_idx],{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, 0, 0, 0, 1, &tb);
    VkBufferImageCopy r{0,0,0,{VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},{0,0,0},{w,h,1}};
    vkCmdCopyImageToBuffer(cmd, ot.target_image[last_idx], VK_IMAGE_LAYOUT_GENERAL, sb, 1, &r);
    if (shown) handOver(cmd, ot, last_idx, true);
    vkEndCommandBuffer(cmd);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO,0,0,0,0,1,&cmd,0,0};
    vkQueueSubmit(graphics_queue_, 1, &si, 0); vkQueueWaitIdle(graphics_queue_);
    void* d; vkMapMemory(device_, sm, 0, s, 0, &d);
    std::vector<uint32_t> p(w * h); std::memcpy(p.data(), d, static_cast<size_t>(s));
    vkUnmapMemory(device_, sm); vkDestroyBuffer(device_, sb, 0); vkFreeMemory(device_, sm, 0);
    vkFreeCommandBuffers(device_, command_pool_, 1, &cmd); return p;
}

std::expected<std::vector<uint8_t>, VulkanError> VulkanCompositor::rawTarget() noexcept {
    if (output_targets_.empty()) return std::unexpected(VulkanError::ImportFailed);
    auto& ot = output_targets_[0];
    const uint32_t idx = lastBuffer(ot);
    vkQueueWaitIdle(graphics_queue_);
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(device_, ot.target_image[idx], &mr);
    void* p = ot.target_mapped[idx];
    const bool mapped_here = p == nullptr;
    if (mapped_here && vkMapMemory(device_, ot.target_memory[idx], 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS)
        return std::unexpected(VulkanError::MemoryAllocationFailed);
    VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, ot.target_memory[idx], 0, VK_WHOLE_SIZE};
    vkInvalidateMappedMemoryRanges(device_, 1, &range);
    std::vector<uint8_t> bytes(static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + mr.size);
    if (mapped_here) vkUnmapMemory(device_, ot.target_memory[idx]);
    return bytes;
}

std::expected<std::vector<uint8_t>, VulkanError> VulkanCompositor::inspectSurfacePixels(VkImage surface_image, uint32_t w, uint32_t h) noexcept {
    (void)surface_image; (void)w; (void)h;
    return std::vector<uint8_t>();
}

uint32_t VulkanCompositor::getFrameChecksum() noexcept {
    auto p = readbackPixels(20, 20); if (!p) return 0;
    uint32_t sum = 0; for (uint32_t v : *p) sum += v; return sum;
}

std::expected<VkShaderModule, VulkanError> VulkanCompositor::createShaderModule(const std::string& f) const noexcept {
    // Resolve shaders relative to the executable, not the CWD. The paths passed
    // in are "freebsdx.p/<name>.spv", which only exist next to the binary (in
    // out/). If freebsdx is launched from anywhere other than out/ (e.g. the repo
    // root via ./out/freebsdx), a bare CWD-relative open fails — the pipeline is
    // then null and NOTHING gets composited (blank screen). Try the CWD path
    // first (dev convenience), then fall back to <exe_dir>/<path>.
    auto try_open = [](const std::string& path) -> std::ifstream {
        return std::ifstream(path, std::ios::ate | std::ios::binary);
    };
    std::ifstream file = try_open(f);
    // Next to the binary (a build folder), then where an install puts them
    // (<prefix>/bin/freebsdx → <prefix>/share/freebsdx/freebsdx.p/).
    const std::string& own = peer::ownDirectory();
    if (!file.is_open() && !own.empty()) file = try_open(own + f);
    if (!file.is_open() && !own.empty()) file = try_open(own + "../share/freebsdx/" + f);
    if (!file.is_open()) {
        std::cerr << "[compositor] shader not found (CWD or exe-relative): " << f << "\n";
        return std::unexpected(VulkanError::ImportFailed);
    }
    size_t s = (size_t)file.tellg(); std::vector<char> b(s); file.seekg(0); file.read(b.data(), s);
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,0,0,b.size(),reinterpret_cast<const uint32_t*>(b.data())};
    VkShaderModule m; if (vkCreateShaderModule(device_, &ci, 0, &m) != VK_SUCCESS) return std::unexpected(VulkanError::ImportFailed);
    return m;
}

uint32_t VulkanCompositor::findMemoryType(uint32_t f, VkMemoryPropertyFlags p) const noexcept {
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(physical_device_, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) { if ((f & (1 << i)) && (mp.memoryTypes[i].propertyFlags & p) == p) return i; }
    return 0;
}

void VulkanCompositor::trimOutputs(size_t count) noexcept {
    if (!device_ || count >= output_targets_.size()) return;
    vkDeviceWaitIdle(device_);
    frame_void_ = true;
    for (size_t i = count; i < output_targets_.size(); ++i)
        destroyOutputTarget(output_targets_[i]);
    output_targets_.resize(count);
    std::cout << "[xserver] Compositor trimmed to " << count << " output target(s).\n";
}

void VulkanCompositor::hold(const std::vector<VkImage>& images) noexcept {
    held_ = images;
    // Those that were waiting for a window to finish fading, and aren't held now.
    std::vector<VkImage> now;
    std::erase_if(waiting_, [&](VkImage img) {
        if (std::ranges::find(held_, img) != held_.end()) return false;
        now.push_back(img);
        return true;
    });
    for (VkImage img : now) releaseImage(img);
}

void VulkanCompositor::releaseImage(VkImage image) noexcept {
    if (std::ranges::find(held_, image) != held_.end()) {   // (a closed window still fading shows it)
        if (std::ranges::find(waiting_, image) == waiting_.end()) waiting_.push_back(image);
        return;
    }
    if (descriptor_sets_.contains(image)) {
        settleFrame();
        auto& res = descriptor_sets_[image];
        vkDestroyImageView(device_, res.view_, nullptr);
        vkFreeMemory(device_, res.memory_, nullptr);
        vkDestroyImage(device_, image, nullptr);
        // Return descriptor set to the reuse pool rather than abandoning it.
        freeDescriptorSet(res.set_);
        descriptor_sets_.erase(image);
    }
}

// ─── Pipeline cache ────────────────────────────────────────────────────────────

// One per renderer (vendor and device): a second desktop on another (a headless run's
// software renderer) doesn't overwrite this one's, which it would only throw away.
static std::string pipelineCachePath(VkPhysicalDevice dev) {
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(dev, &props);
    char id[32];
    std::snprintf(id, sizeof(id), "-%04x-%04x", props.vendorID, props.deviceID);
    // (Where it was, in the home folder, until 2026-12: moved, once.)
    const std::string now = fbx::shared::appdata::cache(fbx::shared::appdata::kDesktop, std::string("vk-cache") + id),
                      was = fbx::shared::appdata::home() + "/.freebsdx-vk-cache" + id;
    if (::access(now.c_str(), F_OK) != 0 && ::access(was.c_str(), F_OK) == 0) (void)std::rename(was.c_str(), now.c_str());
    return now;
}

void VulkanCompositor::loadPipelineCache() noexcept {
    std::vector<char> data;

    std::ifstream f(pipelineCachePath(physical_device_), std::ios::binary | std::ios::ate);
    if (f.is_open()) {
        std::streamsize sz = f.tellg();
        if (sz >= 32) { // minimum valid Vulkan pipeline cache header
            f.seekg(0);
            data.resize(static_cast<size_t>(sz));
            f.read(data.data(), sz);

            // Validate header against physical device to reject stale caches.
            // Header layout (spec §10.6): length(4) version(4) vendorID(4)
            // deviceID(4) pipelineCacheUUID(16) = 32 bytes total.
            VkPhysicalDeviceProperties props{};
            vkGetPhysicalDeviceProperties(physical_device_, &props);
            const uint32_t* hdr = reinterpret_cast<const uint32_t*>(data.data());
            if (hdr[0] < 32 ||                    // header length
                hdr[1] != VK_PIPELINE_CACHE_HEADER_VERSION_ONE ||
                hdr[2] != props.vendorID ||
                hdr[3] != props.deviceID ||
                std::memcmp(data.data() + 16, props.pipelineCacheUUID, VK_UUID_SIZE) != 0) {
                std::cout << "[VulkanCompositor] Pipeline cache header mismatch — ignoring stale cache\n";
                data.clear();
            }
        }
        f.close();
    }

    VkPipelineCacheCreateInfo pcci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, nullptr, 0,
        data.size(), data.empty() ? nullptr : data.data()};
    if (vkCreatePipelineCache(device_, &pcci, nullptr, &pipeline_cache_) == VK_SUCCESS) {
        std::cout << "[VulkanCompositor] Pipeline cache loaded ("
                  << data.size() << " bytes from disk)\n";
    } else {
        // Create empty cache; pipeline creation still works, just uncached.
        VkPipelineCacheCreateInfo empty{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, nullptr, 0, 0, nullptr};
        vkCreatePipelineCache(device_, &empty, nullptr, &pipeline_cache_);
        std::cerr << "[VulkanCompositor] Failed to load pipeline cache — starting fresh\n";
    }
}

void VulkanCompositor::savePipelineCache() noexcept {
    if (pipeline_cache_ == VK_NULL_HANDLE) return;
    size_t sz = 0;
    if (vkGetPipelineCacheData(device_, pipeline_cache_, &sz, nullptr) != VK_SUCCESS || sz == 0)
        return;
    std::vector<char> data(sz);
    if (vkGetPipelineCacheData(device_, pipeline_cache_, &sz, data.data()) != VK_SUCCESS)
        return;
    // Whole or not at all: written aside, then put in place (another desktop reading it,
    // or this one stopped halfway, never sees half a cache).
    const std::string path = pipelineCachePath(physical_device_);
    const std::string aside = path + "." + std::to_string(::getpid());
    {
        std::ofstream f(aside, std::ios::binary | std::ios::trunc);
        if (!f.is_open()) return;
        f.write(data.data(), static_cast<std::streamsize>(sz));
        if (!f.good()) { f.close(); (void)std::remove(aside.c_str()); return; }
    }
    if (std::rename(aside.c_str(), path.c_str()) != 0) { (void)std::remove(aside.c_str()); return; }
    std::cout << "[VulkanCompositor] Pipeline cache saved (" << sz << " bytes)\n";
}

// ─── Descriptor-set reuse pool ─────────────────────────────────────────────────

VkDescriptorSet VulkanCompositor::allocateDescriptorSet() noexcept {
    if (!ds_free_list_.empty()) {
        VkDescriptorSet s = ds_free_list_.back();
        ds_free_list_.pop_back();
        return s;
    }
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        nullptr, descriptor_pool_, 1, &descriptor_set_layout_};
    VkDescriptorSet s = VK_NULL_HANDLE;
    vkAllocateDescriptorSets(device_, &dsai, &s);
    return s;
}

VkDescriptorSet VulkanCompositor::describeSurface(VkImageView view) noexcept {
    const VkDescriptorSet set = allocateDescriptorSet();
    const VkDescriptorImageInfo dii{VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet ws[2];
    for (uint32_t i = 0; i < 2; ++i)
        ws[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0, 1,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &dii, nullptr, nullptr};
    vkUpdateDescriptorSets(device_, 2, ws, 0, nullptr);
    return set;
}

void VulkanCompositor::freeDescriptorSet(VkDescriptorSet set) noexcept {
    if (set != VK_NULL_HANDLE)
        ds_free_list_.push_back(set);
}

void VulkanCompositor::renderDebugOverlay(VkCommandBuffer cmd, size_t output_idx) noexcept {
    if (output_idx >= output_targets_.size()) return;
    auto& ot = output_targets_[output_idx];
    float sw = static_cast<float>(ot.width);
    float sh = static_cast<float>(ot.height);

    // ── Background panel (270 × 62 at top-left) ──────────────────────────────
    constexpr float px = 10.0f, py = 10.0f, pw = 270.0f, ph = 62.0f;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, solid_pipeline_);
    float bgpc[10] = { px, py, pw, ph, sw, sh, 0.04f, 0.04f, 0.06f, 0.84f };
    vkCmdPushConstants(cmd, pipeline_layout_flat_,
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 40, bgpc);
    vkCmdDraw(cmd, 4, 1, 0, 0);

    // ── Text lines ────────────────────────────────────────────────────────────
    if (!decorator_) return;

    const GpuProfiler* prof = (output_idx < gpu_profilers_.size())
                            ? gpu_profilers_[output_idx].get() : nullptr;
    float last_ms = prof ? prof->lastMs()    : 0.0f;
    float avg_ms  = prof ? prof->averageMs() : 0.0f;
    uint64_t frames = prof ? prof->frameCount() : 0;

    char line1[64], line2[64];
    std::snprintf(line1, sizeof(line1), "GPU frame: %.2f ms", last_ms);
    std::snprintf(line2, sizeof(line2), "Avg (%d): %.2f ms   #%llu",
        GpuProfiler::kHistorySize, avg_ms, static_cast<unsigned long long>(frames));

    decorator_->setScreenSize(sw, sh);
    if (title_fonts_->load() == kFontsAwaited) return;
    const auto renderLine = [&](const char* text, float x, float y) {   // green on dark, readable at a glance
        decorator_->drawLine(cmd, WindowDecorator::shapeLine(text), x, y, 12.0f, 0.20f, 1.0f, 0.45f, 1.0f);
    };

    renderLine(line1, px + 8.0f, py + 20.0f);
    renderLine(line2, px + 8.0f, py + 46.0f);
}

void VulkanCompositor::initTitleTextPipeline() noexcept {
    // The glyphs themselves come with the titles that need them (makeTitleGlyphs).
    xrender::FontManager::init();
    aside([fonts = title_fonts_] {
        (void)xrender::FontManager::getFace();
        (void)xrender::FontManager::getEmojiFace();
        fonts->store(kFontsRead);
    });
    glyphs_ = xrender::GlyphCache::create();
    if (!glyphs_) {
        std::cerr << "[compositor] Font atlas creation failed — title text disabled\n";
        return;
    }

    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, nullptr, 0,
        VK_FILTER_LINEAR, VK_FILTER_LINEAR,
        VK_SAMPLER_MIPMAP_MODE_NEAREST,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        0, VK_FALSE, 1.0f, VK_FALSE, VK_COMPARE_OP_ALWAYS, 0, 0,
        VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK, VK_FALSE};
    vkCreateSampler(device_, &sci, nullptr, &title_sampler_);

    // Descriptor set layout, and a pool with a set for each page of the atlas
    VkDescriptorSetLayoutBinding dslb{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
        VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        nullptr, 0, 1, &dslb};
    vkCreateDescriptorSetLayout(device_, &dslci, nullptr, &title_desc_set_layout_);

    VkDescriptorPoolSize dps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kMaxGlyphPages};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        nullptr, 0, kMaxGlyphPages, 1, &dps};
    vkCreateDescriptorPool(device_, &dpci, nullptr, &title_desc_pool_);

    // Pipeline layout (push constants 56 bytes)
    VkPushConstantRange pcr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 56};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0,
        1, &title_desc_set_layout_, 1, &pcr};
    vkCreatePipelineLayout(device_, &plci, nullptr, &title_pipeline_layout_);

    // Create text pipeline using ui_text shaders
    auto vm = createShaderModule("freebsdx.p/ui_text.vert.spv");
    auto fm = createShaderModule("freebsdx.p/ui_text.frag.spv");
    if (!vm || !fm) {
        std::cerr << "[compositor] Failed to load ui_text shaders — title text disabled\n";
        return;
    }
    VkPipelineShaderStageCreateInfo ss[] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
            VK_SHADER_STAGE_VERTEX_BIT,   vm.value(), "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
            VK_SHADER_STAGE_FRAGMENT_BIT, fm.value(), "main", nullptr}
    };
    VkPipelineVertexInputStateCreateInfo vis{
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0, 0, nullptr, 0, nullptr};
    VkPipelineInputAssemblyStateCreateInfo ias{
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, VK_FALSE};
    VkViewport vp{0,0,1920,1080,0,1}; VkRect2D sc{{0,0},{1920,1080}};
    VkPipelineViewportStateCreateInfo vps{
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, &vp, 1, &sc};
    VkPipelineRasterizationStateCreateInfo rs{
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, nullptr, 0, VK_FALSE, VK_FALSE,
        VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE, VK_FRONT_FACE_CLOCKWISE,
        VK_FALSE, 0, 0, 0, 1.0f};
    VkPipelineMultisampleStateCreateInfo ms{
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, nullptr, 0,
        VK_SAMPLE_COUNT_1_BIT, VK_FALSE, 1.0f, nullptr, VK_FALSE, VK_FALSE};
    VkPipelineColorBlendAttachmentState ba{VK_TRUE,
        VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD,
        VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD, 0xf};
    VkPipelineColorBlendStateCreateInfo bs{
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0,
        VK_FALSE, VK_LOGIC_OP_COPY, 1, &ba, {0,0,0,0}};
    VkDynamicState dynStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dsi{
        VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2, dynStates};
    VkGraphicsPipelineCreateInfo pi{
        VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, nullptr, 0,
        2, ss, &vis, &ias, nullptr, &vps, &rs, &ms, nullptr, &bs, &dsi,
        title_pipeline_layout_, render_pass_, 0, VK_NULL_HANDLE, 0};
    if (vkCreateGraphicsPipelines(device_, pipeline_cache_, 1, &pi, nullptr, &title_pipeline_) != VK_SUCCESS) {
        std::cerr << "[compositor] Failed to create title text pipeline\n";
        vkDestroyShaderModule(device_, vm.value(), nullptr);
        vkDestroyShaderModule(device_, fm.value(), nullptr);
        return;
    }
    vkDestroyShaderModule(device_, vm.value(), nullptr);
    vkDestroyShaderModule(device_, fm.value(), nullptr);

    decorator_->setTextPipeline(title_pipeline_, title_pipeline_layout_);

    std::cout << "[compositor] Title text pipeline ready\n";
}

void VulkanCompositor::makeTitleGlyphs(const std::vector<Window>& windows) noexcept {
    if (!title_pipeline_ || !glyphs_ || !decorator_) return;
    if (title_fonts_->load() == kFontsAwaited) return;   // (still being read: the next frame, then)
    auto* face = xrender::FontManager::getFace();
    if (!face) return;
    const auto make = [&] {
        if (titles_made_.empty()) {   // what most titles are made of, at once, and the overlay's text
            std::string common = "\u2026";
            for (char c = '!'; c <= '~'; ++c) common += c;
            xrender::FontManager::ensureGlyphs(common, face, *glyphs_);
        }
        for (const Window& w : windows)
            if (!w.is_shell_ && !w.is_subsurface_ && w.layer_ < 0 && !w.title_.empty() &&
                titles_made_.insert(w.title_).second)
                xrender::FontManager::ensureGlyphs(w.title_, face, *glyphs_);
    };
    make();
    // Full of what titles once had, or very many of them: again, with what's there now.
    if (glyphs_->getPageCount() > kMaxGlyphPages || titles_made_.size() > 10000)
        if (auto fresh = xrender::GlyphCache::create()) {
            glyphs_ = std::move(fresh);
            titles_made_.clear();
            make();
        }
    if (!glyphs_->isDirty()) return;
    const size_t pages = std::min<size_t>(glyphs_->getPageCount(), kMaxGlyphPages);
    std::vector<VkDescriptorSet> sets;
    for (uint32_t p = 0; p < pages && uploadGlyphPage(p); ++p) sets.push_back(glyph_pages_[p].set);
    glyphs_->clearDirty();
    decorator_->setGlyphs(glyphs_.get(), std::move(sets));
}

bool VulkanCompositor::uploadGlyphPage(uint32_t page) noexcept {
    constexpr uint32_t side = xrender::GlyphCache::kPageSize;
    constexpr VkDeviceSize bytes = static_cast<VkDeviceSize>(side) * side;
    const bool is_new = page >= glyph_pages_.size();
    if (is_new) {
        GlyphPage p;
        const VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nullptr, 0,
            VK_IMAGE_TYPE_2D, VK_FORMAT_R8_UNORM, {side, side, 1},
            1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_IMAGE_LAYOUT_UNDEFINED};
        bool ok = vkCreateImage(device_, &ii, nullptr, &p.image) == VK_SUCCESS;
        if (ok) {
            VkMemoryRequirements mr;
            vkGetImageMemoryRequirements(device_, p.image, &mr);
            const VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr,
                mr.size, findMemoryType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
            ok = vkAllocateMemory(device_, &mai, nullptr, &p.memory) == VK_SUCCESS &&
                 vkBindImageMemory(device_, p.image, p.memory, 0) == VK_SUCCESS;
        }
        if (ok) {
            const VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, p.image,
                VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8_UNORM, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            const VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr,
                title_desc_pool_, 1, &title_desc_set_layout_};
            ok = vkCreateImageView(device_, &vi, nullptr, &p.view) == VK_SUCCESS &&
                 vkAllocateDescriptorSets(device_, &dsai, &p.set) == VK_SUCCESS;
        }
        if (!ok) {
            vkDestroyImageView(device_, p.view, nullptr);
            vkDestroyImage(device_, p.image, nullptr);
            vkFreeMemory(device_, p.memory, nullptr);
            std::cerr << "[compositor] No memory for title text\n";
            return false;
        }
        const VkDescriptorImageInfo dii{title_sampler_, p.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkWriteDescriptorSet wds{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, p.set, 0, 0, 1,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &dii, nullptr, nullptr};
        vkUpdateDescriptorSets(device_, 1, &wds, 0, nullptr);
        glyph_pages_.push_back(p);
    }

    const VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, bytes,
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
    bool ok = vkCreateBuffer(device_, &bci, nullptr, &staging) == VK_SUCCESS;
    if (ok) {
        VkMemoryRequirements br;
        vkGetBufferMemoryRequirements(device_, staging, &br);
        const VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, br.size,
            findMemoryType(br.memoryTypeBits,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
        ok = vkAllocateMemory(device_, &mai, nullptr, &memory) == VK_SUCCESS &&
             vkBindBufferMemory(device_, staging, memory, 0) == VK_SUCCESS &&
             vkMapMemory(device_, memory, 0, bytes, 0, &mapped) == VK_SUCCESS;
    }
    if (ok) {
        std::memcpy(mapped, glyphs_->getPageBitmap(page).data(), static_cast<size_t>(bytes));
        vkUnmapMemory(device_, memory);

        VkCommandBuffer cmd;
        const VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr,
            command_pool_, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        ok = vkAllocateCommandBuffers(device_, &cbai, &cmd) == VK_SUCCESS;
        if (ok) {
            const VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
            vkBeginCommandBuffer(cmd, &cbbi);
            // (After the frames that read it: the whole page is written again.)
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr,
                0, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, glyph_pages_[page].image,
                {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                0, 0, nullptr, 0, nullptr, 1, &b);
            const VkBufferImageCopy region{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {side, side, 1}};
            vkCmdCopyBufferToImage(cmd, staging, glyph_pages_[page].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                0, 0, nullptr, 0, nullptr, 1, &b);
            vkEndCommandBuffer(cmd);
            const VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd, 0, nullptr};
            ok = vkQueueSubmit(graphics_queue_, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS &&
                 vkQueueWaitIdle(graphics_queue_) == VK_SUCCESS;
            vkFreeCommandBuffers(device_, command_pool_, 1, &cmd);
        }
    }
    vkDestroyBuffer(device_, staging, nullptr);
    vkFreeMemory(device_, memory, nullptr);
    return ok;
}

void VulkanCompositor::setGpuCursorEnabled(bool enabled) noexcept {
    gpu_cursor_enabled_ = enabled;
    if (enabled) {
        // Snap spring to current raw position to avoid jump on enable
        cursor_state_.sx.snap();
        cursor_state_.sy.snap();
        cursor_last_frame_ = std::chrono::steady_clock::now();
    }
}

void VulkanCompositor::updateCursorPosition(float x, float y) noexcept {
    if (!gpu_cursor_enabled_) return;
    cursor_state_.raw_x = x;
    cursor_state_.raw_y = y;
    // Target positions update — spring steps happen during composite()
    // If we have a hover target, morph to it when pointer is close enough
    if (cursor_state_.has_hover) {
        float dx = x - cursor_state_.hover_cx;
        float dy = y - cursor_state_.hover_cy;
        float dist2 = dx*dx + dy*dy;
        float max_hw = std::max(cursor_state_.hover_hw, cursor_state_.hover_hh) + 30.f;
        if (dist2 < max_hw * max_hw) {
            // Morph to button shape
            cursor_state_.sx.setTarget(cursor_state_.hover_cx);
            cursor_state_.sy.setTarget(cursor_state_.hover_cy);
            cursor_state_.sw.setTarget(cursor_state_.hover_hw);
            cursor_state_.sh.setTarget(cursor_state_.hover_hh);
            float min_dim = std::min(cursor_state_.hover_hw, cursor_state_.hover_hh);
            cursor_state_.sr.setTarget(std::min(min_dim, 8.f));
            cursor_state_.salpha.setTarget(0.55f);
            return;
        }
    }
    // Default: small circular blob following pointer
    cursor_state_.sx.setTarget(x);
    cursor_state_.sy.setTarget(y);
    cursor_state_.sw.setTarget(11.f);
    cursor_state_.sh.setTarget(11.f);
    cursor_state_.sr.setTarget(11.f);
    cursor_state_.salpha.setTarget(0.72f);
}

void VulkanCompositor::setCursorHoverTarget(float cx, float cy, float hw, float hh) noexcept {
    cursor_state_.has_hover = true;
    cursor_state_.hover_cx = cx;
    cursor_state_.hover_cy = cy;
    cursor_state_.hover_hw = hw;
    cursor_state_.hover_hh = hh;
}

void VulkanCompositor::clearCursorHoverTarget() noexcept {
    cursor_state_.has_hover = false;
}

} // namespace fbx::xserver

std::string fbx::xserver::VulkanCompositor::deviceName() const noexcept { return device_name_; }
