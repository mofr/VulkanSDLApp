#pragma once

#include <vector>
#include <chrono>
#include <thread>
#include <vulkan/vulkan.h>
#include <vulkan/vk_enum_string_helper.h>

#include "Swapchain.h"
#include "VulkanFunctions.h"
#include "Tonemapper.h"
#include "Bloom.h"
#include "GpuTimer.h"

/*
Manages:
- Swapchain
- Command buffers
- Frames in flight synchronization
- Render passes and framebuffers
- Presentation (including bloom and tonemapping)

Frame: the scene pass renders linear radiance (resolving MSAA), bloom reads it at other pixels,
then the present pass tonemaps it into the swapchain image and draws the UI on top.
*/
class RenderSurface {
public:
    struct CreateArgs {
        VkInstance instance;
        VkPhysicalDevice physicalDevice;
        VkDevice device;
        std::vector<VkSurfaceFormatKHR> preferredSurfaceFormats;
        VkFormat renderInFormat;
        VkQueue graphicsQueue;
        VkQueue presentQueue;
        uint32_t graphicsQueueFamilyIndex;
        SDL_Window* window;
        uint32_t framesInFlight;
        bool vsyncEnabled;
        VkSampleCountFlagBits msaaSamples;
        VkDescriptorSetLayout frameLevelDescriptorSetLayout;
    };
    struct Frame {
        VkCommandBuffer commandBuffer;
        uint32_t swapchainImageIndex;
        VkSemaphore swapchainImageAvailableSemaphore;
    };

    RenderSurface(const CreateArgs& args): 
        m_instance(args.instance),
        m_physicalDevice(args.physicalDevice),
        m_device(args.device),
        m_window(args.window),
        m_preferredSurfaceFormats(args.preferredSurfaceFormats),
        m_graphicsQueue(args.graphicsQueue),
        m_presentQueue(args.presentQueue),
        m_vsyncEnabled(args.vsyncEnabled),
        m_frameLevelDescriptorSetLayout(args.frameLevelDescriptorSetLayout),
        m_colorImageFormat(args.renderInFormat),
        m_msaaSamples(args.msaaSamples),
        m_framesInFlight(args.framesInFlight),
        m_framebuffers(args.framesInFlight),
        m_renderFinishedSemaphores(args.framesInFlight),
        m_renderFences(args.framesInFlight),
        m_commandBuffers(args.framesInFlight)
    {
        if (!SDL_Vulkan_CreateSurface(m_window, m_instance, nullptr, &m_surface)) {
            std::cerr << SDL_GetError() << std::endl;
            throw std::runtime_error("Failed to create Vulkan surface");
        }
        VkExtent2D extent = getWindowExtent();
        m_swapchain = std::make_unique<Swapchain>(args.physicalDevice, args.device, m_surface, extent, args.framesInFlight, args.vsyncEnabled, m_preferredSurfaceFormats);
        createSyncObjects();
        createCommandBuffers(args.graphicsQueueFamilyIndex);
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(m_physicalDevice, &properties);
        m_gpuTimer = std::make_unique<GpuTimer>(m_device, properties.limits.timestampPeriod, m_framesInFlight);
        createImages(getRenderExtent());
        createRenderPass();
    }

    ~RenderSurface() {
        destroyImages();
        // TODO destroy all resources
    }

    // Disable copying
    RenderSurface(const RenderSurface&) = delete;
    RenderSurface& operator=(const RenderSurface&) = delete;

    Frame beginFrame(VkClearColorValue clearColor = {}) {
        vkWaitForFences(m_device, 1, &m_renderFences[m_currentFrame], true, UINT64_MAX);
        m_gpuTimer->collect(m_currentFrame);
        uint32_t swapchainImageIndex;
        VkSemaphore swapchainImageAvailableSemaphore;
        while (true) {
            auto [needRecreateSwapchain, _swapchainImageIndex, _swapchainImageAvailableSemaphore] = m_swapchain->acquireNextImage();
            if (needRecreateSwapchain) {
                recreateSwapchain();
                continue;
            }
            swapchainImageIndex = _swapchainImageIndex;
            swapchainImageAvailableSemaphore = _swapchainImageAvailableSemaphore;
            break;
        }

        vkResetFences(m_device, 1, &m_renderFences[m_currentFrame]);

        VkCommandBuffer commandBuffer = m_commandBuffers[m_currentFrame];
        vkResetCommandBuffer(commandBuffer, 0);
        VkCommandBufferBeginInfo commanBufferBeginInfo{
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        };
        if (vkBeginCommandBuffer(commandBuffer, &commanBufferBeginInfo) != VK_SUCCESS) {
            throw std::runtime_error("Failed to begin recording command buffer!");
        }
        m_gpuTimer->begin(commandBuffer, m_currentFrame);

        std::array clearValues{
            VkClearValue{.depthStencil={1.0f, 0}},
            VkClearValue{.color=clearColor},
            VkClearValue{.color=clearColor},
        };
        VkRenderPassBeginInfo renderPassBeginInfo{
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = readsSamples() ? m_renderPass : m_resolveOnlyRenderPass,
            .framebuffer = m_sceneFramebuffer,
            .renderArea = {
                .offset = { 0, 0 },
                .extent = getRenderExtent(),
            },
            .clearValueCount = clearValues.size(),
            .pClearValues = clearValues.data(),
        };
        vkCmdBeginRenderPass(commandBuffer, &renderPassBeginInfo, VK_SUBPASS_CONTENTS_INLINE);

        return {commandBuffer, swapchainImageIndex, swapchainImageAvailableSemaphore};
    }

    // Ends the scene pass and begins the present pass, which is open for UI drawing until endFrame
    void postprocess(Frame frame, VkDescriptorSet frameLevelDescriptorSet) {
        vkCmdEndRenderPass(frame.commandBuffer);
        m_gpuTimer->mark(frame.commandBuffer, m_currentFrame, "scene");

        if (m_bloomFraction > 0.0f) {
            m_bloom->render(frame.commandBuffer);
        }
        m_gpuTimer->mark(frame.commandBuffer, m_currentFrame, "bloom");

        VkClearValue clearValue {.color = {}};
        VkRenderPassBeginInfo renderPassBeginInfo {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = m_presentRenderPass,
            .framebuffer = m_framebuffers[frame.swapchainImageIndex],
            .renderArea = {
                .offset = { 0, 0 },
                .extent = m_swapchain->getExtent(),
            },
            .clearValueCount = 1,
            .pClearValues = &clearValue,
        };
        vkCmdBeginRenderPass(frame.commandBuffer, &renderPassBeginInfo, VK_SUBPASS_CONTENTS_INLINE);
        m_tonemapper->tonemap(
            frame.commandBuffer,
            frameLevelDescriptorSet,
            m_tonemapOperator,
            m_exposure,
            m_reinhardWhitePoint,
            m_bloomFraction,
            m_bloomOnly,
            outputHeadroom(),
            m_resolveAfterTonemapping
        );
    }

    void endFrame(Frame frame) {
        vkCmdEndRenderPass(frame.commandBuffer);
        m_gpuTimer->mark(frame.commandBuffer, m_currentFrame, "tonemap+ui");

        if (vkEndCommandBuffer(frame.commandBuffer) != VK_SUCCESS) {
            throw std::runtime_error("Failed to record command buffer!");
        }

        // Submit the command buffer
        VkPipelineStageFlags waitStages[] = {
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT // Wait for color output stage
        };
        VkSubmitInfo submitInfo{
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &frame.swapchainImageAvailableSemaphore, // Wait for the image to be available
            .pWaitDstStageMask = waitStages,
            .commandBufferCount = 1,
            .pCommandBuffers = &frame.commandBuffer,
            .signalSemaphoreCount = 1,
            .pSignalSemaphores = &m_renderFinishedSemaphores[m_currentFrame], // Signal when rendering is finished
        };
        if (vkQueueSubmit(m_graphicsQueue, 1, &submitInfo, m_renderFences[m_currentFrame]) != VK_SUCCESS) {
            throw std::runtime_error("Failed to submit draw command buffer!");
        }

        // Present the rendered image
        VkPresentInfoKHR presentInfo {
            .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &m_renderFinishedSemaphores[m_currentFrame], // Wait for rendering to finish
            .swapchainCount = 1,
            .pSwapchains = &m_swapchain->getHandle(),
            .pImageIndices = &frame.swapchainImageIndex,
        };

        VkResult presentResult = vkQueuePresentKHR(m_presentQueue, &presentInfo);
        if (presentResult == VK_SUBOPTIMAL_KHR) {
            recreateSwapchain();
        }
        else if (presentResult != VK_SUCCESS) {
            std::cout << string_VkResult(presentResult) << std::endl;
            throw std::runtime_error("Failed to present swapchain image!");
        }

        m_currentFrame = (m_currentFrame + 1) % m_framesInFlight;
    }

    // Getters
    // Displayed image (swapchain)
    VkExtent2D getExtent() const { return m_swapchain->getExtent(); }
    // Scene pass: the displayed extent times the render scale
    VkExtent2D getRenderExtent() const {
        VkExtent2D extent = m_swapchain->getExtent();
        return {
            extent.width * m_renderScale,
            extent.height * m_renderScale,
        };
    }
    VkSurfaceFormatKHR getFormat() const { return m_swapchain->getFormat(); }
    VkFormat getImageFormat() const { return m_swapchain->getFormat().format; }
    VkFormat getDepthFormat() const { return m_depthFormat; }
    uint32_t getImageCount() const { return m_framesInFlight; }
    // Scene pass: linear radiance, MSAA
    VkRenderPass getRenderPass() const { return m_renderPass; }
    // Present pass: swapchain image, single sample, for the UI
    VkRenderPass getPresentRenderPass() const { return m_presentRenderPass; }
    VkSampleCountFlagBits getMsaaSamples() const { return m_msaaSamples; }
    uint32_t getFramesInFlight() const { return m_framesInFlight; }
    bool isFormatSupported(VkSurfaceFormatKHR surfaceFormat) const {
        return m_swapchain->getSupportedFormats().contains(surfaceFormat);
    }
    
    // Config changes
    void setVsync(bool enabled) {
        if (enabled == m_vsyncEnabled) return;
        m_vsyncEnabled = enabled;
        recreateSwapchain();
    }

    void setMsaaSamples(VkSampleCountFlagBits samples) {
        if (samples == m_msaaSamples) return;
        m_msaaSamples = samples;
        recreateSwapchain();
    }

    // Rendered pixels per displayed pixel along each axis: above 1 the resolve filters blocks (supersampling)
    void setRenderScale(uint32_t scale) {
        if (scale == m_renderScale) return;
        m_renderScale = scale;
        recreateSwapchain();
    }

    void setDisplayFormat(VkSurfaceFormatKHR format) {
        m_preferredSurfaceFormats.clear();
        m_preferredSurfaceFormats.push_back(format);
        recreateSwapchain();
    }

    // displayHeadroom: brightest value the display can show relative to SDR white
    void setTonemappingParameters(Tonemapper::Operator op, float exposure, float reinhardWhitePoint, float displayHeadroom) {
        m_tonemapOperator = op;
        m_exposure = exposure;
        m_reinhardWhitePoint = reinhardWhitePoint;
        m_displayHeadroom = displayHeadroom;
    }

    // With MSAA or supersampling: average the samples after tonemapping, or average the radiance.
    // filterRadius: pixel filter in displayed pixels, 0 = box over the pixel, else Blackman-Harris of this radius
    // Call outside of a frame
    void setResolveParameters(bool afterTonemapping, float filterRadius) {
        if (afterTonemapping == m_resolveAfterTonemapping && filterRadius == m_filterRadius) return;
        m_resolveAfterTonemapping = afterTonemapping;
        m_filterRadius = filterRadius;
        vkDeviceWaitIdle(m_device);
        m_tonemapper->setResolve(readsSamples(), filterRadius);
    }

    void setBloomParameters(bool enabled, float scatteredFraction, bool bloomOnly) {
        m_bloomFraction = enabled ? scatteredFraction : 0.0f;
        m_bloomOnly = bloomOnly;
    }

private:
    // Whether the resolve reads the MSAA samples. A linear box over the pixel is what the hardware resolve does: then
    // the samples stay in the tile memory of the GPU and the resolve reads the resolved image.
    bool readsSamples() const {
        return m_msaaSamples > 1 && (m_resolveAfterTonemapping || m_filterRadius > 0.0f);
    }

    void createImages(VkExtent2D extent) {
        m_depthFormat = findDepthFormat(m_physicalDevice);
        createImage(
            m_physicalDevice,
            m_device,
            extent.width,
            extent.height,
            m_depthFormat,
            VK_IMAGE_TILING_OPTIMAL,
            VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            m_depthImage,
            m_depthImageMemory,
            m_msaaSamples
        );
        VkImageViewCreateInfo createDepthImageViewInfo {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = m_depthImage,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = m_depthFormat,
            .subresourceRange = {
                .aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        };
        if (vkCreateImageView(m_device, &createDepthImageViewInfo, nullptr, &m_depthImageView) != VK_SUCCESS) {
            throw std::runtime_error("Failed to create depth image view!");
        }

        createImage(
            m_physicalDevice,
            m_device,
            extent.width,
            extent.height,
            m_colorImageFormat,
            VK_IMAGE_TILING_OPTIMAL,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            m_colorImage,
            m_colorImageMemory
        );
        VkImageViewCreateInfo createColorImageViewInfo {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = m_colorImage,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = m_colorImageFormat,
            .subresourceRange = {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        };
        if (vkCreateImageView(m_device, &createColorImageViewInfo, nullptr, &m_colorImageView) != VK_SUCCESS) {
            throw std::runtime_error("Failed to create color image view!");
        }

        if (m_msaaSamples > 1) {
            createImage(
                m_physicalDevice,
                m_device,
                extent.width,
                extent.height,
                m_colorImageFormat,
                VK_IMAGE_TILING_OPTIMAL,
                // Sampled: tonemapping resolves the samples after the tonemapping curve
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                m_multisampledColorImage,
                m_multisampledColorImageMemory,
                m_msaaSamples
            );
            VkImageViewCreateInfo createMultisampledColorImageViewInfo {
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .image = m_multisampledColorImage,
                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                .format = m_colorImageFormat,
                .subresourceRange = {
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
            };
            if (vkCreateImageView(m_device, &createMultisampledColorImageViewInfo, nullptr, &m_multisampledColorImageView) != VK_SUCCESS) {
                throw std::runtime_error("Failed to create color image view!");
            }
        }
    }

    void destroyImages() {
        if (m_multisampledColorImageView) {
            vkDestroyImageView(m_device, m_multisampledColorImageView, nullptr);
            vkDestroyImage(m_device, m_multisampledColorImage, nullptr);
            vkFreeMemory(m_device, m_multisampledColorImageMemory, nullptr);
            m_multisampledColorImageView = nullptr;
            m_multisampledColorImage = nullptr;
            m_multisampledColorImageMemory = nullptr;
        }
        vkDestroyImageView(m_device, m_depthImageView, nullptr);
        vkDestroyImage(m_device, m_depthImage, nullptr);
        vkFreeMemory(m_device, m_depthImageMemory, nullptr);
        vkDestroyImageView(m_device, m_colorImageView, nullptr);
        vkDestroyImage(m_device, m_colorImage, nullptr);
        vkFreeMemory(m_device, m_colorImageMemory, nullptr);
    }

    void createRenderPass() {
        createScenePass();
        createPresentPass();
        // Bloom covers the same angles at any resolution: its reference pixel is the window's (logical) pixel
        VkExtent2D renderExtent = getRenderExtent();
        int windowWidth;
        int windowHeight;
        SDL_GetWindowSize(m_window, &windowWidth, &windowHeight);
        float renderedPixelsPerWindowPixel = float(renderExtent.height) / float(std::max(windowHeight, 1));
        uint32_t bloomFirstLevel = static_cast<uint32_t>(std::max(0.0f, std::round(std::log2(renderedPixelsPerWindowPixel))));
        m_bloom = std::make_unique<Bloom>(m_physicalDevice, m_device, renderExtent, m_colorImageFormat, m_colorImageView, bloomFirstLevel);
        m_tonemapper = std::make_unique<Tonemapper>(
            m_physicalDevice, m_device, m_presentRenderPass, 0, m_swapchain->getExtent(), m_frameLevelDescriptorSetLayout,
            m_colorImageView, m_bloom->resultView(), m_bloom->levelCount(),
            m_msaaSamples > 1 ? m_multisampledColorImageView : VK_NULL_HANDLE, static_cast<uint32_t>(m_msaaSamples),
            m_renderScale, readsSamples(), m_filterRadius
        );
    }

    // Renders linear radiance into m_colorImage (resolving MSAA), leaves it ready for sampling
    void createScenePass() {
        std::vector<VkAttachmentDescription> attachments;

        uint32_t depthAttachment = attachments.size();
        attachments.push_back(
            {
                .format = m_depthFormat,
                .samples = m_msaaSamples,
                .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            }
        );

        uint32_t colorAttachment = attachments.size();
        attachments.push_back(
            {
                .format = m_colorImageFormat,
                .samples = VK_SAMPLE_COUNT_1_BIT,
                .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                .finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            }
        );

        uint32_t msaaAttachment = attachments.size();
        if (m_msaaSamples > 1) {
            attachments.push_back({
                .format = m_colorImageFormat,
                .samples = m_msaaSamples,
                .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                .finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            });
        }
        VkAttachmentReference depthAttachmentRef {
            .attachment = depthAttachment,
            .layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
        };
        VkAttachmentReference colorAttachmentRef {
            .attachment = colorAttachment,
            .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        };
        VkAttachmentReference msaaAttachmentRef {
            .attachment = msaaAttachment,
            .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        };
        VkSubpassDescription subpass {
            .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
            .colorAttachmentCount = 1,
            .pColorAttachments = m_msaaSamples > 1 ? &msaaAttachmentRef : &colorAttachmentRef,
            .pResolveAttachments = m_msaaSamples > 1 ? &colorAttachmentRef : nullptr,
            .pDepthStencilAttachment = &depthAttachmentRef,
        };
        std::array dependencies = {
            // The previous frame reads the radiance in fragment shaders (bloom, tonemapping) and uses the depth buffer
            VkSubpassDependency {
                .srcSubpass = VK_SUBPASS_EXTERNAL,
                .dstSubpass = 0,
                .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
                .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
            },
            // Bloom and tonemapping read the radiance
            VkSubpassDependency {
                .srcSubpass = 0,
                .dstSubpass = VK_SUBPASS_EXTERNAL,
                .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            },
        };
        VkRenderPassCreateInfo renderPassCreateInfo {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
            .attachmentCount = static_cast<uint32_t>(attachments.size()),
            .pAttachments = attachments.data(),
            .subpassCount = 1,
            .pSubpasses = &subpass,
            .dependencyCount = dependencies.size(),
            .pDependencies = dependencies.data(),
        };
        if (vkCreateRenderPass(m_device, &renderPassCreateInfo, nullptr, &m_renderPass) != VK_SUCCESS) {
            throw std::runtime_error("Failed to create scene render pass!");
        }
        // Compatible with m_renderPass (store operations do not matter): the same framebuffer and pipelines
        if (m_msaaSamples > 1) {
            attachments[msaaAttachment].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        }
        if (vkCreateRenderPass(m_device, &renderPassCreateInfo, nullptr, &m_resolveOnlyRenderPass) != VK_SUCCESS) {
            throw std::runtime_error("Failed to create scene render pass!");
        }

        std::vector<VkImageView> framebufferAttachments = {m_depthImageView, m_colorImageView};
        if (m_msaaSamples > 1) {
            framebufferAttachments.push_back(m_multisampledColorImageView);
        }
        VkExtent2D extent = getRenderExtent();
        VkFramebufferCreateInfo framebufferInfo {
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .renderPass = m_renderPass,
            .attachmentCount = static_cast<uint32_t>(framebufferAttachments.size()),
            .pAttachments = framebufferAttachments.data(),
            .width = extent.width,
            .height = extent.height,
            .layers = 1,
        };
        if (vkCreateFramebuffer(m_device, &framebufferInfo, nullptr, &m_sceneFramebuffer) != VK_SUCCESS) {
            throw std::runtime_error("Failed to create scene framebuffer!");
        }
    }

    // Tonemapping and UI into the swapchain image
    void createPresentPass() {
        VkAttachmentDescription outputAttachment {
            .format = m_swapchain->getFormat().format,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        };
        VkAttachmentReference outputAttachmentRef {
            .attachment = 0,
            .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        };
        VkSubpassDescription subpass {
            .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
            .colorAttachmentCount = 1,
            .pColorAttachments = &outputAttachmentRef,
        };
        std::array dependencies = {
            // The swapchain image is acquired at the color attachment output stage
            VkSubpassDependency {
                .srcSubpass = VK_SUBPASS_EXTERNAL,
                .dstSubpass = 0,
                .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                .srcAccessMask = 0,
                .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            },
            VkSubpassDependency {
                .srcSubpass = 0,
                .dstSubpass = VK_SUBPASS_EXTERNAL,
                .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                .dstAccessMask = 0,
            },
        };
        VkRenderPassCreateInfo renderPassCreateInfo {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
            .attachmentCount = 1,
            .pAttachments = &outputAttachment,
            .subpassCount = 1,
            .pSubpasses = &subpass,
            .dependencyCount = dependencies.size(),
            .pDependencies = dependencies.data(),
        };
        if (vkCreateRenderPass(m_device, &renderPassCreateInfo, nullptr, &m_presentRenderPass) != VK_SUCCESS) {
            throw std::runtime_error("Failed to create present render pass!");
        }

        VkExtent2D extent = m_swapchain->getExtent();
        for (size_t i = 0; i < m_framebuffers.size(); i++) {
            VkImageView attachment = m_swapchain->getImageView(i);
            VkFramebufferCreateInfo framebufferInfo {
                .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                .renderPass = m_presentRenderPass,
                .attachmentCount = 1,
                .pAttachments = &attachment,
                .width = extent.width,
                .height = extent.height,
                .layers = 1,
            };
            if (vkCreateFramebuffer(m_device, &framebufferInfo, nullptr, &m_framebuffers[i]) != VK_SUCCESS) {
                throw std::runtime_error("Failed to create framebuffer!");
            }
        }
    }

    void recreateSwapchain() {
        vkDeviceWaitIdle(m_device);
        for (size_t i = 0; i < m_framebuffers.size(); i++) {
            vkDestroyFramebuffer(m_device, m_framebuffers[i], nullptr);
        }
        vkDestroyFramebuffer(m_device, m_sceneFramebuffer, nullptr);
        m_tonemapper.reset();
        m_bloom.reset();
        destroyImages();
        VkExtent2D extent = getWindowExtent();
        m_swapchain = std::make_unique<Swapchain>(m_physicalDevice, m_device, m_surface, extent, m_framesInFlight, m_vsyncEnabled, m_preferredSurfaceFormats, std::move(m_swapchain));
        createImages(getRenderExtent());

        vkDestroyRenderPass(m_device, m_renderPass, nullptr);
        vkDestroyRenderPass(m_device, m_resolveOnlyRenderPass, nullptr);
        vkDestroyRenderPass(m_device, m_presentRenderPass, nullptr);
        createRenderPass();
    }

    void createCommandBuffers(uint32_t graphicsQueueFamilyIndex) {
        VkCommandPoolCreateInfo poolInfo {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
            .queueFamilyIndex = graphicsQueueFamilyIndex,
        };
        if (vkCreateCommandPool(m_device, &poolInfo, nullptr, &m_commandPool) != VK_SUCCESS) {
            throw std::runtime_error("Failed to create command pool!");
        }
        
        VkCommandBufferAllocateInfo allocInfo {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = m_commandPool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = static_cast<uint32_t>(m_commandBuffers.size()),
        };
        if (vkAllocateCommandBuffers(m_device, &allocInfo, m_commandBuffers.data()) != VK_SUCCESS) {
            throw std::runtime_error("Failed to allocate command buffers!");
        }
    }

    void createSyncObjects() {
        VkSemaphoreCreateInfo semaphoreInfo{
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO
        };
        VkFenceCreateInfo fenceInfo{
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .flags = VK_FENCE_CREATE_SIGNALED_BIT,
        };
        for (size_t i = 0; i < m_framesInFlight; ++i) {
            vkCreateSemaphore(m_device, &semaphoreInfo, nullptr, &m_renderFinishedSemaphores[i]);
            vkCreateFence(m_device, &fenceInfo, nullptr, &m_renderFences[i]);
        }
    }

    VkExtent2D getWindowExtent() const {
        int width;
        int height;
        SDL_GetWindowSizeInPixels(m_window, &width, &height);
        return {(uint32_t)width, (uint32_t)height};
    }

    VkInstance m_instance;
    VkPhysicalDevice m_physicalDevice;
    VkDevice m_device;
    SDL_Window* m_window;
    VkSurfaceKHR m_surface;
    std::vector<VkSurfaceFormatKHR> m_preferredSurfaceFormats;
    VkQueue m_graphicsQueue;
    VkQueue m_presentQueue;
    VkRenderPass m_renderPass; // scene, stores the MSAA samples for the resolve
    VkRenderPass m_resolveOnlyRenderPass; // scene, the MSAA samples are only resolved
    VkFramebuffer m_sceneFramebuffer;
    VkRenderPass m_presentRenderPass;
    VkCommandPool m_commandPool;
    bool m_vsyncEnabled;
    std::unique_ptr<Swapchain> m_swapchain;
    VkDescriptorSetLayout m_frameLevelDescriptorSetLayout;
    std::unique_ptr<GpuTimer> m_gpuTimer;

    // Tone mapping
    std::unique_ptr<Tonemapper> m_tonemapper;
    Tonemapper::Operator m_tonemapOperator = Tonemapper::Operator::NoTonemapping;
    float m_exposure = 1.0f;
    float m_reinhardWhitePoint = 1.0f;
    float m_displayHeadroom = 1.0f;
    bool m_resolveAfterTonemapping = true;
    uint32_t m_renderScale = 1;
    float m_filterRadius = 0.0f;

    // Only a floating point swapchain image holds values above SDR white
    float outputHeadroom() const {
        VkFormat format = m_swapchain->getFormat().format;
        bool floatingPoint = format == VK_FORMAT_R16G16B16A16_SFLOAT || format == VK_FORMAT_R32G32B32A32_SFLOAT;
        return floatingPoint ? m_displayHeadroom : 1.0f;
    }

    // Bloom
    std::unique_ptr<Bloom> m_bloom;
    float m_bloomFraction = 0.0f;
    bool m_bloomOnly = false;

    // Image before tonemapping
    VkImage m_colorImage;
    VkDeviceMemory m_colorImageMemory;
    VkImageView m_colorImageView;
    VkFormat m_colorImageFormat;
    
    // Depth resources
    VkImage m_depthImage;
    VkDeviceMemory m_depthImageMemory;
    VkImageView m_depthImageView;
    VkFormat m_depthFormat;
    
    // MSAA resources
    VkSampleCountFlagBits m_msaaSamples;
    VkImage m_multisampledColorImage = VK_NULL_HANDLE;
    VkDeviceMemory m_multisampledColorImageMemory = VK_NULL_HANDLE;
    VkImageView m_multisampledColorImageView = VK_NULL_HANDLE;
    
    // Framebuffers
    uint32_t m_framesInFlight;
    uint32_t m_currentFrame = 0;
    std::vector<VkFramebuffer> m_framebuffers; // present pass, per swapchain image
    std::vector<VkSemaphore> m_renderFinishedSemaphores;
    std::vector<VkFence> m_renderFences;
    std::vector<VkCommandBuffer> m_commandBuffers;
};
