#pragma once

#include <array>
#include <cmath>
#include <cstring>
#include <numbers>
#include <vector>
#include <vulkan/vulkan.h>

#include "VulkanFunctions.h"

class Tonemapper {
public:
    Tonemapper(
        VkPhysicalDevice physicalDevice,
        VkDevice device,
        VkRenderPass renderPass,
        uint32_t subpass,
        VkExtent2D extent,
        VkDescriptorSetLayout frameLevelDescriptorSetLayout,
        VkImageView radianceView,
        VkImageView bloomView,
        uint32_t bloomLevelCount,
        VkImageView multisampledRadianceView, // VK_NULL_HANDLE without MSAA
        uint32_t sampleCount,
        uint32_t renderScale, // rendered pixels per displayed pixel along each axis
        bool readSamples, // see setResolve
        float filterRadius
    ):
        m_physicalDevice(physicalDevice),
        m_device(device),
        m_bloomLevelCount(bloomLevelCount),
        m_multisampled(multisampledRadianceView != VK_NULL_HANDLE),
        m_sampleCount(sampleCount),
        m_renderScale(renderScale)
    {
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
        m_descriptorSetLayout = createDescriptorSetLayout(device, m_multisampled);
        m_descriptorPool = createDescriptorPool(device);
        m_descriptorSet = createDescriptorSet(radianceView, bloomView, multisampledRadianceView);
        setResolve(readSamples, filterRadius);
        m_pipelineLayout = createPipelineLayout(device, {frameLevelDescriptorSetLayout, m_descriptorSetLayout});
        m_resolvedPipeline = createPipeline(
            device, extent, renderPass, subpass, m_pipelineLayout,
            "build/FullscreenTriangle.vertex.spv", "build/Tonemap.fragment.spv"
        );
        if (m_multisampled) {
            m_samplesPipeline = createPipeline(
                device, extent, renderPass, subpass, m_pipelineLayout,
                "build/FullscreenTriangle.vertex.spv", "build/Tonemap.fragment.multisampled.spv"
            );
        }
    }

    ~Tonemapper() {
        destroyTapBuffer();
        vkDestroyPipeline(m_device, m_resolvedPipeline, nullptr);
        if (m_samplesPipeline != VK_NULL_HANDLE) {
            vkDestroyPipeline(m_device, m_samplesPipeline, nullptr);
        }
        vkDestroyPipelineLayout(m_device, m_pipelineLayout, nullptr);
        vkDestroyDescriptorPool(m_device, m_descriptorPool, nullptr);
        vkDestroyDescriptorSetLayout(m_device, m_descriptorSetLayout, nullptr);
        vkDestroySampler(m_device, m_sampler, nullptr);
    }

    enum class Operator {
        NoTonemapping = 0,
        Reinhard = 1,
        Uncharted2 = 2,
        ACES = 3,
        Hejl = 4,
        PbrNeutral = 5,
        AgX = 6,
    };

    void tonemap(
        VkCommandBuffer commandBuffer,
        VkDescriptorSet frameLevelDescriptorSet,
        Operator tonemapOperator,
        float exposure = 1.0f,
        float reinhardWhitePoint = 1.0f,
        float bloomFraction = 0.0f,
        bool bloomOnly = false,
        float displayHeadroom = 1.0f,
        bool resolveAfterTonemapping = false // with MSAA or supersampling: average the tonemapped samples instead of the radiance
    ) {
        vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, m_readSamples ? m_samplesPipeline : m_resolvedPipeline);
        std::array descriptorSets = {frameLevelDescriptorSet, m_descriptorSet};
        vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, 0, descriptorSets.size(), descriptorSets.data(), 0, nullptr);

        PushConstants pushConstants = {static_cast<int>(tonemapOperator), exposure, reinhardWhitePoint, bloomFraction, static_cast<int>(m_bloomLevelCount), bloomOnly, displayHeadroom, resolveAfterTonemapping, static_cast<int>(m_renderScale), static_cast<int>(m_tapCount)};
        vkCmdPushConstants(commandBuffer, m_pipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pushConstants), &pushConstants);

        vkCmdDraw(commandBuffer, 3, 1, 0, 0);
    }

    // readSamples: filter the MSAA samples, else the image resolved by the render pass.
    // Pixel filter radius in displayed pixels: 0 = box over the pixel, else Blackman-Harris.
    // The GPU must not be using the tonemapper.
    void setResolve(bool readSamples, float radius) {
        m_readSamples = readSamples && m_multisampled;
        std::vector<FilterTap> taps = pixelFilterTaps(m_renderScale, m_readSamples ? m_sampleCount : 1, radius);
        destroyTapBuffer();
        VkDeviceSize size = sizeof(FilterTap) * taps.size();
        m_tapBuffer = createBuffer(m_device, m_physicalDevice, size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &m_tapMemory);
        void* data;
        vkMapMemory(m_device, m_tapMemory, 0, size, 0, &data);
        std::memcpy(data, taps.data(), size);
        vkUnmapMemory(m_device, m_tapMemory);
        m_tapCount = static_cast<uint32_t>(taps.size());

        VkDescriptorBufferInfo bufferInfo {
            .buffer = m_tapBuffer,
            .offset = 0,
            .range = size,
        };
        VkWriteDescriptorSet write {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = m_descriptorSet,
            .dstBinding = 3,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = &bufferInfo,
        };
        vkUpdateDescriptorSets(m_device, 1, &write, 0, nullptr);
    }

private:
    // A sample of the rendered image and its weight in the pixel filter: FilterTap in Tonemap.fragment.glsl
    struct FilterTap {
        int32_t x; // rendered pixel, from the first one of the displayed pixel's block
        int32_t y;
        int32_t sampleIndex;
        float weight;
    };

    // Position of the samples inside a pixel: the standard sample locations of Vulkan (standardSampleLocations)
    static std::vector<std::array<float, 2>> standardSamplePositions(uint32_t sampleCount) {
        switch (sampleCount) {
            case 1: return {{0.5f, 0.5f}};
            case 2: return {{0.75f, 0.75f}, {0.25f, 0.25f}};
            case 4: return {{0.375f, 0.125f}, {0.875f, 0.375f}, {0.125f, 0.625f}, {0.625f, 0.875f}};
            case 8: return {
                {0.5625f, 0.3125f}, {0.4375f, 0.6875f}, {0.8125f, 0.5625f}, {0.3125f, 0.1875f},
                {0.1875f, 0.8125f}, {0.0625f, 0.4375f}, {0.6875f, 0.9375f}, {0.9375f, 0.0625f}};
            case 16: return {
                {0.5625f, 0.5625f}, {0.4375f, 0.3125f}, {0.3125f, 0.625f}, {0.75f, 0.4375f},
                {0.1875f, 0.375f}, {0.625f, 0.8125f}, {0.8125f, 0.6875f}, {0.6875f, 0.1875f},
                {0.375f, 0.875f}, {0.5f, 0.0625f}, {0.25f, 0.125f}, {0.125f, 0.75f},
                {0.0f, 0.5f}, {0.9375f, 0.25f}, {0.875f, 0.9375f}, {0.0625f, 0.0f}};
            default: throw std::runtime_error("No standard sample locations for this sample count");
        }
    }

    // Blackman-Harris window over [-radius, radius]
    static double blackmanHarris(double x, double radius) {
        if (std::abs(x) >= radius) return 0.0;
        double t = 2.0 * std::numbers::pi * (x + radius) / (2.0 * radius);
        return 0.35875 - 0.48829 * std::cos(t) + 0.14128 * std::cos(2.0 * t) - 0.01168 * std::cos(3.0 * t);
    }

    // Pixel filter: every sample of the neighbourhood weighted by its distance to the center of the displayed pixel.
    // The box over the pixel lets through the detail finer than a pixel (its spectrum, sinc, has side lobes of -13 dB),
    // which then aliases: a thin bright detail jumps from pixel to pixel as it moves. Blackman-Harris falls to zero
    // smoothly and has almost no side lobes: of radius 1 it is as sharp as the box below the Nyquist frequency
    // and lets through far less above it.
    // With an integer render scale every displayed pixel sees the same pattern of samples around its center,
    // so the weights are the same for all of them: only the samples of nonzero weight are listed.
    static std::vector<FilterTap> pixelFilterTaps(uint32_t renderScale, uint32_t sampleCount, float radius) {
        std::vector<std::array<float, 2>> positions = standardSamplePositions(sampleCount);
        int scale = static_cast<int>(renderScale);
        std::vector<FilterTap> taps;
        if (radius <= 0.0f) {
            float weight = 1.0f / static_cast<float>(scale * scale * positions.size());
            for (int y = 0; y < scale; ++y) {
                for (int x = 0; x < scale; ++x) {
                    for (size_t i = 0; i < positions.size(); ++i) {
                        taps.push_back({x, y, static_cast<int32_t>(i), weight});
                    }
                }
            }
            return taps;
        }
        // A sample of rendered pixel x of the block lies at (x + position) / scale displayed pixels from the block's
        // corner, the center of the displayed pixel at 0.5
        int first = static_cast<int>(std::floor(scale * (0.5f - radius))) - 1;
        int last = static_cast<int>(std::ceil(scale * (0.5f + radius)));
        std::vector<double> weights;
        double sum = 0.0;
        for (int y = first; y <= last; ++y) {
            for (int x = first; x <= last; ++x) {
                for (size_t i = 0; i < positions.size(); ++i) {
                    double dx = (x + positions[i][0]) / scale - 0.5;
                    double dy = (y + positions[i][1]) / scale - 0.5;
                    double weight = blackmanHarris(dx, radius) * blackmanHarris(dy, radius);
                    if (weight <= 0.0) continue;
                    taps.push_back({x, y, static_cast<int32_t>(i), 0.0f});
                    weights.push_back(weight);
                    sum += weight;
                }
            }
        }
        if (taps.empty()) {
            throw std::runtime_error("The pixel filter covers no sample: its radius is below 0.5");
        }
        for (size_t i = 0; i < taps.size(); ++i) {
            taps[i].weight = static_cast<float>(weights[i] / sum);
        }
        return taps;
    }

    void destroyTapBuffer() {
        if (m_tapBuffer == VK_NULL_HANDLE) return;
        vkDestroyBuffer(m_device, m_tapBuffer, nullptr);
        vkFreeMemory(m_device, m_tapMemory, nullptr);
        m_tapBuffer = VK_NULL_HANDLE;
        m_tapMemory = VK_NULL_HANDLE;
    }

    struct PushConstants {
        int tonemapOperator;
        float exposure;
        float reinhardWhitePoint;
        float bloomFraction;
        int bloomLevelCount;
        int bloomOnly;
        float displayHeadroom;
        int resolveAfterTonemapping;
        int renderScale;
        int filterTapCount;
    };

    static VkDescriptorSetLayout createDescriptorSetLayout(VkDevice device, bool multisampled) {
        std::vector bindings = {
            VkDescriptorSetLayoutBinding {
                .binding = 0,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .descriptorCount = 1,
                .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
            },
            VkDescriptorSetLayoutBinding {
                .binding = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .descriptorCount = 1,
                .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
            },
        };
        if (multisampled) {
            bindings.push_back(VkDescriptorSetLayoutBinding {
                .binding = 2,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .descriptorCount = 1,
                .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
            });
        }
        bindings.push_back(VkDescriptorSetLayoutBinding {
            .binding = 3,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
        });
        VkDescriptorSetLayoutCreateInfo layoutInfo {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = static_cast<uint32_t>(bindings.size()),
            .pBindings = bindings.data(),
        };

        VkDescriptorSetLayout descriptorSetLayout;
        vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &descriptorSetLayout);
        return descriptorSetLayout;
    }

    static VkDescriptorPool createDescriptorPool(VkDevice device) {
        std::array poolSizes = {
            VkDescriptorPoolSize{.type=VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount=3},
            VkDescriptorPoolSize{.type=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount=1},
        };
        VkDescriptorPoolCreateInfo poolInfo {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .maxSets = 1,
            .poolSizeCount = poolSizes.size(),
            .pPoolSizes = poolSizes.data(),
        };
        
        VkDescriptorPool descriptorPool;
        vkCreateDescriptorPool(device, &poolInfo, nullptr, &descriptorPool);
        return descriptorPool;
    }

    VkDescriptorSet createDescriptorSet(VkImageView radianceView, VkImageView bloomView, VkImageView multisampledRadianceView) const {
        VkDescriptorSetAllocateInfo allocInfo {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = m_descriptorPool,
            .descriptorSetCount = 1,
            .pSetLayouts = &m_descriptorSetLayout,
        };
        VkDescriptorSet descriptorSet;
        vkAllocateDescriptorSets(m_device, &allocInfo, &descriptorSet);
        VkDescriptorImageInfo radianceInfo {
            .sampler = m_sampler,
            .imageView = radianceView,
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        };
        VkDescriptorImageInfo bloomInfo {
            .sampler = m_sampler,
            .imageView = bloomView,
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        };
        // Read with texelFetch: the sampler is not used
        VkDescriptorImageInfo multisampledRadianceInfo {
            .sampler = m_sampler,
            .imageView = multisampledRadianceView,
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        };
        std::vector writes = {
            VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = descriptorSet,
                .dstBinding = 0,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .pImageInfo = &radianceInfo,
            },
            VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = descriptorSet,
                .dstBinding = 1,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .pImageInfo = &bloomInfo,
            },
        };
        if (m_multisampled) {
            writes.push_back(VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = descriptorSet,
                .dstBinding = 2,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .pImageInfo = &multisampledRadianceInfo,
            });
        }
        vkUpdateDescriptorSets(m_device, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
        return descriptorSet;
    }

    static VkPipelineLayout createPipelineLayout(VkDevice device, std::vector<VkDescriptorSetLayout> const& descriptorSetLayout) {
        VkPushConstantRange pushConstantRange {
            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
            .offset = 0,
            .size = sizeof(PushConstants),
        };
        VkPipelineLayoutCreateInfo pipelineLayoutInfo {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = static_cast<uint32_t>(descriptorSetLayout.size()),
            .pSetLayouts = descriptorSetLayout.data(),
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &pushConstantRange,
        };
        VkPipelineLayout pipelineLayout;
        if (vkCreatePipelineLayout(device, &pipelineLayoutInfo, nullptr, &pipelineLayout) != VK_SUCCESS) {
            throw std::runtime_error("failed to create pipeline layout!");
        }
        return pipelineLayout;
    }

    static VkPipeline createPipeline(
        VkDevice device,
        VkExtent2D extent,
        VkRenderPass renderPass,
        uint32_t subpass,
        VkPipelineLayout pipelineLayout,
        const char* vertexShaderFileName,
        const char* fragmentShaderFileName
    ) {
        VkShaderModule vertexShader = createShaderModule(device, loadFile(vertexShaderFileName));
        VkShaderModule fragmentShader = createShaderModule(device, loadFile(fragmentShaderFileName));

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
            }
        };

        VkPipelineVertexInputStateCreateInfo vertexInputInfo {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        };

        VkPipelineInputAssemblyStateCreateInfo inputAssembly {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
            .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
            .primitiveRestartEnable = VK_FALSE,
        };

        VkViewport viewport {
            .x = 0.0f,
            .y = 0.0f,
            .width = static_cast<float>(extent.width),
            .height = static_cast<float>(extent.height),
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };

        VkRect2D scissor {
            .offset = {0, 0},
            .extent = extent,
        };

        VkPipelineViewportStateCreateInfo viewportState {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
            .viewportCount = 1,
            .pViewports = &viewport,
            .scissorCount = 1,
            .pScissors = &scissor,
        };

        VkPipelineRasterizationStateCreateInfo rasterizer {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
            .depthClampEnable = VK_FALSE,
            .rasterizerDiscardEnable = VK_FALSE,
            .polygonMode = VK_POLYGON_MODE_FILL,
            .cullMode = VK_CULL_MODE_NONE,
            .lineWidth = 1.0f,
        };

        VkPipelineMultisampleStateCreateInfo multisampling {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
            .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
            .sampleShadingEnable = VK_FALSE,
        };

        VkPipelineColorBlendAttachmentState colorBlendAttachment {
            .blendEnable = VK_FALSE,
            .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
        };

        VkPipelineColorBlendStateCreateInfo colorBlending {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
            .logicOpEnable = VK_FALSE,
            .logicOp = VK_LOGIC_OP_COPY,
            .attachmentCount = 1,
            .pAttachments = &colorBlendAttachment,
        };

        VkPipelineDepthStencilStateCreateInfo depthStencil {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        };

        VkGraphicsPipelineCreateInfo pipelineInfo {
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
            .stageCount = shaderStages.size(),
            .pStages = shaderStages.data(),
            .pVertexInputState = &vertexInputInfo,
            .pInputAssemblyState = &inputAssembly,
            .pViewportState = &viewportState,
            .pRasterizationState = &rasterizer,
            .pMultisampleState = &multisampling,
            .pDepthStencilState = &depthStencil,
            .pColorBlendState = &colorBlending,
            .layout = pipelineLayout,
            .renderPass = renderPass,
            .subpass = subpass,
        };

        VkPipeline graphicsPipeline;
        if (vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &graphicsPipeline) != VK_SUCCESS) {
            throw std::runtime_error("failed to create graphics pipeline!");
        }

        // Cleanup shader modules after pipeline creation
        vkDestroyShaderModule(device, vertexShader, nullptr);
        vkDestroyShaderModule(device, fragmentShader, nullptr);

        return graphicsPipeline;
    }

    VkPhysicalDevice m_physicalDevice;
    VkDevice m_device;
    uint32_t m_bloomLevelCount;
    bool m_multisampled;
    uint32_t m_sampleCount;
    uint32_t m_renderScale;
    VkBuffer m_tapBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_tapMemory = VK_NULL_HANDLE;
    uint32_t m_tapCount = 0;
    VkSampler m_sampler;
    VkPipelineLayout m_pipelineLayout;
    VkPipeline m_resolvedPipeline; // reads the image resolved by the render pass
    VkPipeline m_samplesPipeline = VK_NULL_HANDLE; // reads the MSAA samples
    bool m_readSamples = false;
    VkDescriptorSetLayout m_descriptorSetLayout;
    VkDescriptorPool m_descriptorPool;
    VkDescriptorSet m_descriptorSet;
};
