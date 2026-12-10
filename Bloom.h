#pragma once

#include <array>
#include <algorithm>
#include <stdexcept>
#include <vector>
#include <vulkan/vulkan.h>

#include "VulkanFunctions.h"

/*
Bloom: light scattered by the optics (eye or camera lens) around bright sources,
applied to linear radiance before tonemapping.

The point spread function of the scattering is approximated by a sum of Gaussians of doubling widths
(Jimenez 2014, "Next Generation Post Processing in Call of Duty: Advanced Warfare"):
the radiance is downsampled into a mip chain of half resolution, every level is a twice wider blur,
and on the way up every level is upsampled and added to the level above.
The result level then holds the sum of levelCount blurs with equal weights. Equal weights give a halo falling off
as 1 / r^2 (every octave of radii gets the same energy), and divided by levelCount the sum has the same energy
as the input, so the tonemapper can redistribute a fraction of the light: mix(radiance, scattered, fraction).

The blurs cover the same angles at any rendering resolution: firstLevel levels finer than the reference pixel
(log2 of the rendered pixels per reference pixel) only prefilter the downsampling and are not summed.
*/
class Bloom {
public:
    Bloom(VkPhysicalDevice physicalDevice, VkDevice device, VkExtent2D extent, VkFormat format, VkImageView sourceView, uint32_t firstLevel):
        m_device(device)
    {
        m_extent = {std::max(extent.width / 2, 1u), std::max(extent.height / 2, 1u)};
        m_levelCount = 1;
        while (m_levelCount < firstLevel + summedLevelCount && std::min(m_extent.width >> m_levelCount, m_extent.height >> m_levelCount) >= 2) {
            ++m_levelCount;
        }
        m_firstLevel = std::min(firstLevel, m_levelCount - 1);

        createImage(
            physicalDevice,
            device,
            m_extent.width,
            m_extent.height,
            format,
            VK_IMAGE_TILING_OPTIMAL,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            m_image,
            m_imageMemory,
            VK_SAMPLE_COUNT_1_BIT,
            m_levelCount
        );
        for (uint32_t level = 0; level < m_levelCount; ++level) {
            VkImageViewCreateInfo viewInfo {
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .image = m_image,
                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                .format = format,
                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, level, 1, 0, 1},
            };
            VkImageView view;
            if (vkCreateImageView(device, &viewInfo, nullptr, &view) != VK_SUCCESS) {
                throw std::runtime_error("Failed to create bloom image view!");
            }
            m_levelViews.push_back(view);
        }

        VkSamplerCreateInfo samplerInfo {
            .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
            .magFilter = VK_FILTER_LINEAR,
            .minFilter = VK_FILTER_LINEAR,
            .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
            .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        };
        vkCreateSampler(device, &samplerInfo, nullptr, &m_sampler);

        m_downsamplePass = createRenderPass(format, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED);
        m_upsamplePass = createRenderPass(format, VK_ATTACHMENT_LOAD_OP_LOAD, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        for (uint32_t level = 0; level < m_levelCount; ++level) {
            VkExtent2D levelExtent = getLevelExtent(level);
            VkFramebufferCreateInfo framebufferInfo {
                .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                .renderPass = m_downsamplePass, // compatible with m_upsamplePass
                .attachmentCount = 1,
                .pAttachments = &m_levelViews[level],
                .width = levelExtent.width,
                .height = levelExtent.height,
                .layers = 1,
            };
            VkFramebuffer framebuffer;
            if (vkCreateFramebuffer(device, &framebufferInfo, nullptr, &framebuffer) != VK_SUCCESS) {
                throw std::runtime_error("Failed to create bloom framebuffer!");
            }
            m_framebuffers.push_back(framebuffer);
        }

        createDescriptors(sourceView);
        VkPushConstantRange pushConstantRange {
            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
            .offset = 0,
            .size = sizeof(PushConstants),
        };
        VkPipelineLayoutCreateInfo pipelineLayoutInfo {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = 1,
            .pSetLayouts = &m_descriptorSetLayout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &pushConstantRange,
        };
        if (vkCreatePipelineLayout(device, &pipelineLayoutInfo, nullptr, &m_pipelineLayout) != VK_SUCCESS) {
            throw std::runtime_error("Failed to create bloom pipeline layout!");
        }
        m_downsamplePipeline = createPipeline(m_downsamplePass, "build/BloomDownsample.fragment.spv", false);
        m_upsamplePipeline = createPipeline(m_upsamplePass, "build/BloomUpsample.fragment.spv", true);
    }

    ~Bloom() {
        vkDestroyPipeline(m_device, m_downsamplePipeline, nullptr);
        vkDestroyPipeline(m_device, m_upsamplePipeline, nullptr);
        vkDestroyPipelineLayout(m_device, m_pipelineLayout, nullptr);
        vkDestroyDescriptorPool(m_device, m_descriptorPool, nullptr);
        vkDestroyDescriptorSetLayout(m_device, m_descriptorSetLayout, nullptr);
        for (auto framebuffer : m_framebuffers) vkDestroyFramebuffer(m_device, framebuffer, nullptr);
        vkDestroyRenderPass(m_device, m_downsamplePass, nullptr);
        vkDestroyRenderPass(m_device, m_upsamplePass, nullptr);
        vkDestroySampler(m_device, m_sampler, nullptr);
        for (auto view : m_levelViews) vkDestroyImageView(m_device, view, nullptr);
        vkDestroyImage(m_device, m_image, nullptr);
        vkFreeMemory(m_device, m_imageMemory, nullptr);
    }

    Bloom(const Bloom&) = delete;
    Bloom& operator=(const Bloom&) = delete;

    // The source view must be in VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL.
    // Leaves the result (level 0) in VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL.
    void render(VkCommandBuffer commandBuffer) {
        // Down: level 0 from the source, level i from level i - 1
        for (uint32_t level = 0; level < m_levelCount; ++level) {
            VkDescriptorSet source = level == 0 ? m_sourceDescriptorSet : m_levelDescriptorSets[level - 1];
            draw(commandBuffer, m_downsamplePass, m_downsamplePipeline, level, source);
        }
        // Up: every level is upsampled and added to the level above, down to the first summed level
        for (uint32_t level = m_levelCount - 1; level > m_firstLevel; --level) {
            draw(commandBuffer, m_upsamplePass, m_upsamplePipeline, level - 1, m_levelDescriptorSets[level]);
        }
    }

    // Sum of levelCount() blurs
    VkImageView resultView() const { return m_levelViews[m_firstLevel]; }
    uint32_t levelCount() const { return m_levelCount - m_firstLevel; }

private:
    static constexpr uint32_t summedLevelCount = 8;

    struct PushConstants {
        float outputWidth;
        float outputHeight;
    };

    VkExtent2D getLevelExtent(uint32_t level) const {
        return {std::max(m_extent.width >> level, 1u), std::max(m_extent.height >> level, 1u)};
    }

    void draw(VkCommandBuffer commandBuffer, VkRenderPass renderPass, VkPipeline pipeline, uint32_t targetLevel, VkDescriptorSet source) {
        VkExtent2D extent = getLevelExtent(targetLevel);
        VkRenderPassBeginInfo beginInfo {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = renderPass,
            .framebuffer = m_framebuffers[targetLevel],
            .renderArea = {{0, 0}, extent},
        };
        vkCmdBeginRenderPass(commandBuffer, &beginInfo, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        VkViewport viewport {0.0f, 0.0f, static_cast<float>(extent.width), static_cast<float>(extent.height), 0.0f, 1.0f};
        VkRect2D scissor {{0, 0}, extent};
        vkCmdSetViewport(commandBuffer, 0, 1, &viewport);
        vkCmdSetScissor(commandBuffer, 0, 1, &scissor);
        vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, 0, 1, &source, 0, nullptr);
        PushConstants pushConstants {static_cast<float>(extent.width), static_cast<float>(extent.height)};
        vkCmdPushConstants(commandBuffer, m_pipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pushConstants), &pushConstants);
        vkCmdDraw(commandBuffer, 3, 1, 0, 0);
        vkCmdEndRenderPass(commandBuffer);
    }

    VkRenderPass createRenderPass(VkFormat format, VkAttachmentLoadOp loadOp, VkImageLayout initialLayout) const {
        VkAttachmentDescription attachment {
            .format = format,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = loadOp,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = initialLayout,
            .finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        };
        VkAttachmentReference colorRef {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription subpass {
            .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
            .colorAttachmentCount = 1,
            .pColorAttachments = &colorRef,
        };
        std::array dependencies = {
            // Previous passes write what this pass reads; the previous frame reads what this pass writes
            VkSubpassDependency {
                .srcSubpass = VK_SUBPASS_EXTERNAL,
                .dstSubpass = 0,
                .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            },
            VkSubpassDependency {
                .srcSubpass = 0,
                .dstSubpass = VK_SUBPASS_EXTERNAL,
                .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            },
        };
        VkRenderPassCreateInfo createInfo {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
            .attachmentCount = 1,
            .pAttachments = &attachment,
            .subpassCount = 1,
            .pSubpasses = &subpass,
            .dependencyCount = dependencies.size(),
            .pDependencies = dependencies.data(),
        };
        VkRenderPass renderPass;
        if (vkCreateRenderPass(m_device, &createInfo, nullptr, &renderPass) != VK_SUCCESS) {
            throw std::runtime_error("Failed to create bloom render pass!");
        }
        return renderPass;
    }

    void createDescriptors(VkImageView sourceView) {
        VkDescriptorSetLayoutBinding binding {
            .binding = 0,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
        };
        VkDescriptorSetLayoutCreateInfo layoutInfo {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = 1,
            .pBindings = &binding,
        };
        vkCreateDescriptorSetLayout(m_device, &layoutInfo, nullptr, &m_descriptorSetLayout);

        uint32_t setCount = m_levelCount + 1;
        VkDescriptorPoolSize poolSize {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, setCount};
        VkDescriptorPoolCreateInfo poolInfo {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .maxSets = setCount,
            .poolSizeCount = 1,
            .pPoolSizes = &poolSize,
        };
        vkCreateDescriptorPool(m_device, &poolInfo, nullptr, &m_descriptorPool);

        auto createSet = [&](VkImageView view) {
            VkDescriptorSetAllocateInfo allocInfo {
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                .descriptorPool = m_descriptorPool,
                .descriptorSetCount = 1,
                .pSetLayouts = &m_descriptorSetLayout,
            };
            VkDescriptorSet set;
            vkAllocateDescriptorSets(m_device, &allocInfo, &set);
            VkDescriptorImageInfo imageInfo {m_sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkWriteDescriptorSet write {
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = set,
                .dstBinding = 0,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .pImageInfo = &imageInfo,
            };
            vkUpdateDescriptorSets(m_device, 1, &write, 0, nullptr);
            return set;
        };
        m_sourceDescriptorSet = createSet(sourceView);
        for (auto view : m_levelViews) {
            m_levelDescriptorSets.push_back(createSet(view));
        }
    }

    VkPipeline createPipeline(VkRenderPass renderPass, const char* fragmentShaderFileName, bool additive) const {
        VkShaderModule vertexShader = createShaderModule(m_device, loadFile("build/FullscreenTriangle.vertex.spv"));
        VkShaderModule fragmentShader = createShaderModule(m_device, loadFile(fragmentShaderFileName));
        std::array shaderStages = {
            VkPipelineShaderStageCreateInfo {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_VERTEX_BIT,
                .module = vertexShader,
                .pName = "main",
            },
            VkPipelineShaderStageCreateInfo {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
                .module = fragmentShader,
                .pName = "main",
            },
        };
        VkPipelineVertexInputStateCreateInfo vertexInput {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo inputAssembly {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
            .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        };
        VkPipelineViewportStateCreateInfo viewportState {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
            .viewportCount = 1,
            .scissorCount = 1,
        };
        VkPipelineRasterizationStateCreateInfo rasterizer {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
            .polygonMode = VK_POLYGON_MODE_FILL,
            .cullMode = VK_CULL_MODE_NONE,
            .lineWidth = 1.0f,
        };
        VkPipelineMultisampleStateCreateInfo multisampling {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
            .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
        };
        // Upsampling adds to what the level already holds
        VkPipelineColorBlendAttachmentState blendAttachment {
            .blendEnable = additive,
            .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
            .dstColorBlendFactor = VK_BLEND_FACTOR_ONE,
            .colorBlendOp = VK_BLEND_OP_ADD,
            .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
            .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
            .alphaBlendOp = VK_BLEND_OP_ADD,
            .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
        };
        VkPipelineColorBlendStateCreateInfo colorBlending {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
            .attachmentCount = 1,
            .pAttachments = &blendAttachment,
        };
        std::array dynamicStates = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dynamicState {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
            .dynamicStateCount = dynamicStates.size(),
            .pDynamicStates = dynamicStates.data(),
        };
        VkGraphicsPipelineCreateInfo pipelineInfo {
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
            .stageCount = shaderStages.size(),
            .pStages = shaderStages.data(),
            .pVertexInputState = &vertexInput,
            .pInputAssemblyState = &inputAssembly,
            .pViewportState = &viewportState,
            .pRasterizationState = &rasterizer,
            .pMultisampleState = &multisampling,
            .pColorBlendState = &colorBlending,
            .pDynamicState = &dynamicState,
            .layout = m_pipelineLayout,
            .renderPass = renderPass,
            .subpass = 0,
        };
        VkPipeline pipeline;
        if (vkCreateGraphicsPipelines(m_device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipeline) != VK_SUCCESS) {
            throw std::runtime_error("Failed to create bloom pipeline!");
        }
        vkDestroyShaderModule(m_device, vertexShader, nullptr);
        vkDestroyShaderModule(m_device, fragmentShader, nullptr);
        return pipeline;
    }

    VkDevice m_device;
    VkExtent2D m_extent; // of level 0
    uint32_t m_levelCount;
    uint32_t m_firstLevel; // the result: levels from it on are summed
    VkImage m_image;
    VkDeviceMemory m_imageMemory;
    std::vector<VkImageView> m_levelViews;
    VkSampler m_sampler;
    VkRenderPass m_downsamplePass;
    VkRenderPass m_upsamplePass;
    std::vector<VkFramebuffer> m_framebuffers;
    VkDescriptorSetLayout m_descriptorSetLayout;
    VkDescriptorPool m_descriptorPool;
    VkDescriptorSet m_sourceDescriptorSet;
    std::vector<VkDescriptorSet> m_levelDescriptorSets;
    VkPipelineLayout m_pipelineLayout;
    VkPipeline m_downsamplePipeline;
    VkPipeline m_upsamplePipeline;
};
