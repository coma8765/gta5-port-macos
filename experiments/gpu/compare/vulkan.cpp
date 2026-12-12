#include "vulkan.hpp"
#include "pipeline.hpp"

#include <chrono>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <vector>

using namespace ps5::gpu;

namespace {
constexpr VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
constexpr VkExtent2D extent{readback_side, readback_side};
constexpr VkImageSubresourceRange color{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
constexpr VkImageSubresourceLayers layer{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
constexpr auto stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
constexpr VkPushConstantRange constants{stages, 0, 56};

void check(VkResult result, const char* stage) {
    if (result != VK_SUCCESS)
        throw std::runtime_error(std::string(stage) + ": VkResult " + std::to_string(result));
}

struct Image {
    VkImage image{};
    VkDeviceMemory memory{};
    VkImageView view{};
};
}

struct VulkanRenderer::Resources {
    VkInstance instance{};
    VkPhysicalDevice physical{};
    VkDevice device{};
    VkQueue queue{};
    VkCommandPool pool{};
    VkCommandBuffer command{};
    VkFence fences[2]{};
    VkBuffer staging{};
    VkDeviceMemory memory{};
    void* mapped{};
    Image texture, target;
    VkSampler sampler{};
    VkDescriptorSetLayout bindings{};
    VkDescriptorPool descriptors{};
    VkDescriptorSet set{};
    VkPipelineLayout layout{};
    VkRenderPass passes[2]{};
    VkFramebuffer framebuffer{};
    VkPipeline pipelines[2]{};
    double compile_ms{};
    std::string name;
    std::array<uint8_t, 16> pixels{};
    Address address{};
    bool uploaded{};

    ~Resources() {
        if (device) {
            vkDeviceWaitIdle(device);
            for (auto pipeline : pipelines) vkDestroyPipeline(device, pipeline, nullptr);
            vkDestroyFramebuffer(device, framebuffer, nullptr);
            for (auto pass : passes) vkDestroyRenderPass(device, pass, nullptr);
            vkDestroyPipelineLayout(device, layout, nullptr);
            vkDestroyDescriptorPool(device, descriptors, nullptr);
            vkDestroyDescriptorSetLayout(device, bindings, nullptr);
            vkDestroySampler(device, sampler, nullptr);
            for (auto image : {target, texture}) {
                vkDestroyImageView(device, image.view, nullptr);
                vkDestroyImage(device, image.image, nullptr);
                vkFreeMemory(device, image.memory, nullptr);
            }
            if (mapped) vkUnmapMemory(device, memory);
            vkDestroyBuffer(device, staging, nullptr);
            vkFreeMemory(device, memory, nullptr);
            for (auto fence : fences) vkDestroyFence(device, fence, nullptr);
            vkDestroyCommandPool(device, pool, nullptr);
            vkDestroyDevice(device, nullptr);
        }
        if (instance) vkDestroyInstance(instance, nullptr);
    }

    void allocate(VkDeviceMemory& out, VkMemoryRequirements needs, VkMemoryPropertyFlags flags) {
        VkPhysicalDeviceMemoryProperties props;
        vkGetPhysicalDeviceMemoryProperties(physical, &props);
        for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
            if ((needs.memoryTypeBits & (1u << i)) && (props.memoryTypes[i].propertyFlags & flags) == flags) {
                VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, needs.size, i};
                check(vkAllocateMemory(device, &info, nullptr, &out), "allocate");
                return;
            }
        }
        throw std::runtime_error("unsupported_memory_type");
    }

    void make_image(Image& out, uint32_t side, VkImageUsageFlags usage) {
        VkImageCreateInfo info{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D, .format = format, .extent = {side, side, 1},
            .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage};
        check(vkCreateImage(device, &info, nullptr, &out.image), "image");
        VkMemoryRequirements needs;
        vkGetImageMemoryRequirements(device, out.image, &needs);
        allocate(out.memory, needs, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        check(vkBindImageMemory(device, out.image, out.memory, 0), "bind_image");
        VkImageViewCreateInfo view{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = out.image, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format, .subresourceRange = color};
        check(vkCreateImageView(device, &view, nullptr, &out.view), "image_view");
    }

    void make_pass(bool draw) {
        // Both compatible passes end with a copy to the CPU. The second loads
        // the previous attachment, including the destination for source-over.
        VkAttachmentDescription attachment{.format = format, .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = draw ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = draw ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
            .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
        VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription subpass{.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
            .colorAttachmentCount = 1, .pColorAttachments = &ref};
        constexpr auto output = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        constexpr auto transfer = VK_PIPELINE_STAGE_TRANSFER_BIT;
        constexpr auto write = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        VkSubpassDependency dependencies[]{
            {VK_SUBPASS_EXTERNAL, 0, transfer | output, output, VK_ACCESS_TRANSFER_READ_BIT | write,
             VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | write, 0},
            {0, VK_SUBPASS_EXTERNAL, output, transfer, write, VK_ACCESS_TRANSFER_READ_BIT, 0}
        };
        VkRenderPassCreateInfo info{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
            .attachmentCount = 1, .pAttachments = &attachment, .subpassCount = 1, .pSubpasses = &subpass,
            .dependencyCount = 2, .pDependencies = dependencies};
        check(vkCreateRenderPass(device, &info, nullptr, &passes[draw]), "pass");
    }

    void make_descriptors() {
        VkSamplerCreateInfo sample{.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
            .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
        check(vkCreateSampler(device, &sample, nullptr, &sampler), "sampler");
        constexpr auto kind = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        VkDescriptorSetLayoutBinding binding{0, kind, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo desc{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = 1, .pBindings = &binding};
        check(vkCreateDescriptorSetLayout(device, &desc, nullptr, &bindings), "bindings");
        VkDescriptorPoolSize size{kind, 1};
        VkDescriptorPoolCreateInfo sizes{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &size};
        check(vkCreateDescriptorPool(device, &sizes, nullptr, &descriptors), "descriptor_pool");
        VkDescriptorSetAllocateInfo sets{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr,
                                         descriptors, 1, &bindings};
        check(vkAllocateDescriptorSets(device, &sets, &set), "descriptor_set");
        VkDescriptorImageInfo image{sampler, texture.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
            .descriptorCount = 1, .descriptorType = kind, .pImageInfo = &image};
        vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
        VkPipelineLayoutCreateInfo info{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = 1, .pSetLayouts = &bindings, .pushConstantRangeCount = 1,
            .pPushConstantRanges = &constants};
        check(vkCreatePipelineLayout(device, &info, nullptr, &layout), "pipeline_layout");
    }

    bool initialize() {
        VkApplicationInfo app{.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
        VkInstanceCreateInfo info{.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
        check(vkCreateInstance(&info, nullptr, &instance), "instance");
        uint32_t count{};
        check(vkEnumeratePhysicalDevices(instance, &count, nullptr), "enumerate_devices");
        if (!count) return false;
        std::vector<VkPhysicalDevice> devices(count);
        check(vkEnumeratePhysicalDevices(instance, &count, devices.data()), "devices");
        physical = devices.front();
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(physical, &props);
        name = props.deviceName;

        vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
        uint32_t family = 0;
        while (family < count && !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++family;
        if (family == count) throw std::runtime_error("no_graphics_queue");
        float priority = 1;
        VkDeviceQueueCreateInfo queues{.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
        VkDeviceCreateInfo deviceInfo{.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            .queueCreateInfoCount = 1, .pQueueCreateInfos = &queues};
        check(vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, nullptr), "enumerate_extensions");
        std::vector<VkExtensionProperties> extensions(count);
        check(vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, extensions.data()), "extensions");
        const char* portability = "VK_KHR_portability_subset";
        for (const auto& ext : extensions) {
            if (!std::strcmp(ext.extensionName, portability)) {
                deviceInfo.enabledExtensionCount = 1;
                deviceInfo.ppEnabledExtensionNames = &portability;
            }
        }
        check(vkCreateDevice(physical, &deviceInfo, nullptr, &device), "device");
        vkGetDeviceQueue(device, family, 0, &queue);
        VkCommandPoolCreateInfo poolInfo{.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .queueFamilyIndex = family};
        check(vkCreateCommandPool(device, &poolInfo, nullptr, &pool), "command_pool");
        VkCommandBufferAllocateInfo commands{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        check(vkAllocateCommandBuffers(device, &commands, &command), "command_buffer");
        VkFenceCreateInfo fenceInfo{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        for (auto& fence : fences) check(vkCreateFence(device, &fenceInfo, nullptr, &fence), "fence");

        // Separate ranges for transfer source (texture) and destination (readback).
        VkBufferCreateInfo buffer{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = sizeof(Readback) + pixels.size(),
            .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        check(vkCreateBuffer(device, &buffer, nullptr, &staging), "buffer");
        VkMemoryRequirements needs;
        vkGetBufferMemoryRequirements(device, staging, &needs);
        allocate(memory, needs, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        check(vkBindBufferMemory(device, staging, memory, 0), "bind_buffer");
        check(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &mapped), "map");
        make_image(texture, 2, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        make_image(target, readback_side, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        make_descriptors();
        make_pass(false);
        make_pass(true);
        VkFramebufferCreateInfo fb{.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .renderPass = passes[0], .attachmentCount = 1, .pAttachments = &target.view,
            .width = extent.width, .height = extent.height, .layers = 1};
        check(vkCreateFramebuffer(device, &fb, nullptr, &framebuffer), "framebuffer");
        return true;
    }

    void upload(const Triangle& draw) {
        if (uploaded && address == draw.texture_address && pixels == draw.texture) return;
        std::memcpy(static_cast<uint8_t*>(mapped) + sizeof(Readback), draw.texture.data(), pixels.size());
        // The previous draw has completed, so the old contents may be discarded.
        VkImageMemoryBarrier barrier{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = texture.image, .subresourceRange = color};
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &barrier);
        VkBufferImageCopy copy{.bufferOffset = sizeof(Readback), .imageSubresource = layer, .imageExtent = {2, 2, 1}};
        vkCmdCopyBufferToImage(command, staging, texture.image, barrier.newLayout, 1, &copy);
        barrier.oldLayout = barrier.newLayout;
        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &barrier);
    }

    void submit(bool draw, const Triangle& state, const ShaderPair& pair, Readback& out) {
        check(vkResetCommandPool(device, pool, 0), "reset_pool");
        VkCommandBufferBeginInfo begin{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        check(vkBeginCommandBuffer(command, &begin), "begin");
        if (!draw) upload(state);
        VkClearValue clear{};
        for (unsigned i = 0; i < 4; ++i)
            clear.color.float32[i] = ((state.clear_rgba >> (8 * i)) & 255) / 255.f;
        VkRenderPassBeginInfo pass{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = passes[draw], .framebuffer = framebuffer, .renderArea = {{0, 0}, extent},
            .clearValueCount = 1, .pClearValues = &clear};
        vkCmdBeginRenderPass(command, &pass, VK_SUBPASS_CONTENTS_INLINE);
        if (draw) {
            static_assert(offsetof(ShaderPair, gain) == 48 && offsetof(ShaderPair, color_op) == 52 &&
                          sizeof(ShaderPair) == constants.size);
            vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines[state.source_over]);
            vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
            vkCmdPushConstants(command, layout, stages, 0, constants.size, &pair);
            vkCmdDraw(command, state.count, 1, 0, 0);
        }
        vkCmdEndRenderPass(command);
        VkBufferImageCopy copy{.imageSubresource = layer, .imageExtent = {extent.width, extent.height, 1}};
        vkCmdCopyImageToBuffer(command, target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging, 1, &copy);
        VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                             VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0, 1, &host, 0, nullptr, 0, nullptr);
        check(vkEndCommandBuffer(command), "end");
        VkSubmitInfo submission{.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = 1, .pCommandBuffers = &command};
        check(vkQueueSubmit(queue, 1, &submission, fences[draw]), "submit");
        check(vkWaitForFences(device, 1, &fences[draw], VK_TRUE, 5'000'000'000), "wait");
        check(vkGetFenceStatus(device, fences[0]), "clear_fence");
        if (vkGetFenceStatus(device, fences[1]) != (draw ? VK_SUCCESS : VK_NOT_READY))
            throw std::runtime_error("fence_order");
        std::memcpy(out.data(), mapped, out.size());
    }
};

VulkanRenderer::VulkanRenderer() = default;
VulkanRenderer::~VulkanRenderer() = default;
double VulkanRenderer::compile_ms() const { return resources ? resources->compile_ms : 0; }
std::string VulkanRenderer::device_name() const { return resources ? resources->name : ""; }

int VulkanRenderer::render(const Triangle& state, const ShaderPair& pair, Readback& clear, Readback& frame) {
    if (state.count != pair.vertices.size() || !state.fence) throw std::runtime_error("invalid_draw");
    if (!resources) {
        auto init = std::make_unique<Resources>();
        if (!init->initialize()) {
            std::cerr << "no_moltenvk_device\n";
            return 77;
        }
        resources = std::move(init);
    }
    auto& r = *resources;
    auto& pipeline = r.pipelines[state.source_over];
    if (!pipeline) {
        using namespace std::chrono;
        auto start = steady_clock::now();
        pipeline = make_pipeline(r.device, r.passes[1], r.layout, state.source_over);
        r.compile_ms += duration<double, std::milli>(steady_clock::now() - start).count();
    }
    check(vkResetFences(r.device, 2, r.fences), "reset_fences");
    r.submit(false, state, pair, clear);
    r.address = state.texture_address;
    r.pixels = state.texture;
    r.uploaded = true;
    r.submit(true, state, pair, frame);
    return 0;
}
