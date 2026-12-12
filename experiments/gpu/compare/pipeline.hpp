#pragma once
#include <vulkan/vulkan.h>

VkPipeline make_pipeline(VkDevice device, VkRenderPass pass, VkPipelineLayout layout, bool blend);
