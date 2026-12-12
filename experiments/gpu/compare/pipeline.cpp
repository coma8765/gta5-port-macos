#include "pipeline.hpp"
#include "readback.hpp"

#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
// The build validates these two local modules with spirv-val.
struct Shader {
    VkDevice device;
    VkShaderModule module{};

    Shader(VkDevice device, const char* path) : device(device) {
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        const std::streamoff bytes = file.tellg();
        if (bytes < 20 || bytes > 1024 * 1024 || bytes % 4)
            throw std::runtime_error(std::string("invalid_spirv_size ") + path);
        std::vector<uint32_t> words(bytes / 4);
        if (!file.seekg(0).read(reinterpret_cast<char*>(words.data()), bytes) || words[0] != 0x07230203)
            throw std::runtime_error(std::string("invalid_spirv_file ") + path);
        VkShaderModuleCreateInfo info{.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                      .codeSize = size_t(bytes), .pCode = words.data()};
        VkResult rc = vkCreateShaderModule(device, &info, nullptr, &module);
        if (rc != VK_SUCCESS)
            throw std::runtime_error("vkCreateShaderModule " + std::to_string(rc) + " " + path);
    }

    Shader(const Shader&) = delete;
    Shader& operator=(const Shader&) = delete;
    ~Shader() { vkDestroyShaderModule(device, module, nullptr); }
};
}

VkPipeline make_pipeline(VkDevice device, VkRenderPass pass, VkPipelineLayout layout, bool blend) {
    Shader vertex(device, TRIANGLE_VERT_SPV);
    Shader fragment(device, TRIANGLE_FRAG_SPV);
    constexpr auto stage = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    const VkPipelineShaderStageCreateInfo stages[]{
        {.sType = stage, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vertex.module, .pName = "main"},
        {.sType = stage, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fragment.module, .pName = "main"}
    };
    const VkPipelineVertexInputStateCreateInfo input{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    const VkPipelineInputAssemblyStateCreateInfo assembly{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    const VkViewport viewport{0, 0, readback_side, readback_side, 0, 1};
    const VkRect2D scissor{{0, 0}, {readback_side, readback_side}};
    const VkPipelineViewportStateCreateInfo view{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1, .pScissors = &scissor};
    const VkPipelineRasterizationStateCreateInfo raster{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1};
    const VkPipelineMultisampleStateCreateInfo samples{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    const VkPipelineColorBlendAttachmentState attachment{
        .blendEnable = blend,
        .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT};
    const VkPipelineColorBlendStateCreateInfo color{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &attachment};
    const VkGraphicsPipelineCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &input,
        .pInputAssemblyState = &assembly, .pViewportState = &view,
        .pRasterizationState = &raster, .pMultisampleState = &samples,
        .pColorBlendState = &color, .layout = layout, .renderPass = pass};
    VkPipeline pipeline{};
    VkResult rc = vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
    if (rc != VK_SUCCESS) {
        if (pipeline) vkDestroyPipeline(device, pipeline, nullptr);
        throw std::runtime_error("vkCreateGraphicsPipelines " + std::to_string(rc));
    }
    return pipeline;
}
