#include <iostream>
#include <fstream>
#include <map>
#include <chrono>
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <vulkan/vulkan.h>

#include <glm/glm.hpp>
#include <glm/ext.hpp>
#define GLM_ENABLE_EXPERIMENTAL
#include <glm/gtx/string_cast.hpp>

#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_vulkan.h>

#include <ktxvulkan.h>

#include "Pipeline.h"
#include "CubemapBackgroundPipeline.h"
#include "Vertex.h"
#include "VulkanContext.h"
#include "VulkanFunctions.h"
#include "Model.h"
#include "Camera.h"
#include "ObjFile.h"
#include "MeshObject.h"
#include "MeshFunctions.h"
#include "OrbitCameraController.h"
#include "FlyingCameraController.h"
#include "RenderSurface.h"
#include "RenderingConfig.h"
#include "Profiler.h"
#include "TextureLoader.h"
#include "ColorTemperature.h"
#include "CubemapFunctions.h"
#include "Environment.h"
#include "FileFunctions.h"


VkDescriptorSet transferMaterialToGpu(
    Material const& material,
    Pipeline& pipeline,
    VkImageView baseColorImageView,
    VkSampler baseColorSampler,
    VkImageView roughnessImageView,
    VkSampler roughnessSampler
) {
    Pipeline::MaterialProps materialProps{
        .baseColorFactor = material.baseColorFactor,
        .emitFactor = material.emitFactor,
        .roughnessFactor = material.roughnessFactor,
        .metallicFactor = material.metallicFactor,
    };
    return pipeline.createMaterial(baseColorImageView, baseColorSampler, roughnessImageView, roughnessSampler, materialProps);
}

ImageData loadTextureOrDefault(std::string const& fileName, glm::vec4 defaultValue) {
    ImageData imageData;
    if (fileName.empty()) {
        uint8_t * whitePixelData = (uint8_t*) malloc(4);
        whitePixelData[0] = 255 * defaultValue[0];
        whitePixelData[1] = 255 * defaultValue[1];
        whitePixelData[2] = 255 * defaultValue[2];
        whitePixelData[3] = 255 * defaultValue[3];
        imageData.data.reset((void*) whitePixelData);
        imageData.imageFormat = VK_FORMAT_R8G8B8A8_UNORM;
        imageData.dataSize = 4;
        imageData.width = 1;
        imageData.height = 1;
    }
    else {
        imageData = loadImage(fileName);
    }
    return imageData;
}

MeshObject transferModelToGpu(VulkanContext vulkanContext, float maxAnisotropy, Pipeline& pipeline, const Model& model) {
    MeshObject object{};
    object.vertexBuffer = createVertexBuffer(vulkanContext.physicalDevice, vulkanContext.device, model.vertices);
    object.vertexCount = model.vertices.size();

    ImageData baseColorImageData = loadTextureOrDefault(model.material.baseColorTexture, glm::vec4 {1.0f});
    object.baseColorMipLevels = static_cast<uint32_t>(std::floor(std::log2(std::max(baseColorImageData.width, baseColorImageData.height)))) + 1;
    object.baseColorImage = createTextureImage(vulkanContext.physicalDevice, vulkanContext.device, vulkanContext.commandPool, vulkanContext.graphicsQueue, baseColorImageData, object.baseColorMipLevels);
    object.baseColorImageView = createImageView(vulkanContext.device, object.baseColorImage, baseColorImageData.imageFormat, object.baseColorMipLevels);
    object.baseColorSampler = createTextureSampler(vulkanContext.device, maxAnisotropy, object.baseColorMipLevels);

    ImageData roughnessImageData = loadTextureOrDefault(model.material.roughnessTexture, glm::vec4 {1.0f});
    object.roughnessMipLevels = static_cast<uint32_t>(std::floor(std::log2(std::max(roughnessImageData.width, roughnessImageData.height)))) + 1;
    object.roughnessImage = createTextureImage(vulkanContext.physicalDevice, vulkanContext.device, vulkanContext.commandPool, vulkanContext.graphicsQueue, roughnessImageData, object.roughnessMipLevels);
    object.roughnessImageView = createImageView(vulkanContext.device, object.roughnessImage, roughnessImageData.imageFormat, object.roughnessMipLevels);
    object.roughnessSampler = createTextureSampler(vulkanContext.device, maxAnisotropy, object.roughnessMipLevels);
    
    object.material = model.material;
    object.materialDescriptorSet = transferMaterialToGpu(
        model.material,
        pipeline,
        object.baseColorImageView,
        object.baseColorSampler,
        object.roughnessImageView,
        object.roughnessSampler
    );
    return object;
}

Environment::Sun loadSunFromYaml(const char* yamlFileName) {
    auto sunYaml = loadYaml(yamlFileName);
    glm::vec3 dir {
        sunYaml["dir"][0].as_float(),
        sunYaml["dir"][1].as_float(),
        sunYaml["dir"][2].as_float(),
    };
    glm::vec3 radiance {
        sunYaml["radiance"][0].as_float(),
        sunYaml["radiance"][1].as_float(),
        sunYaml["radiance"][2].as_float(),
    };
    float solidAngle = sunYaml["solidAngle"].as_float();
    return {dir, radiance, solidAngle};
}

class FrameLevelResources {
public:
    struct Light {
        glm::vec3 pos;
        float _padding1;
        glm::vec3 diffuseFactor;
        float _padding2;
    };

    struct SunUBO {
        glm::vec3 dir;
        float _padding1;
        glm::vec3 radiance;
        float _padding2;
        float solidAngle;
        glm::vec3 _padding3;
    };

    struct SphericalHarmonics {
        std::array<glm::vec4, 9> lambertianSphericalHamonics;
    };

    FrameLevelResources(
        VkPhysicalDevice physicalDevice,
        VkDevice device,
        uint32_t framesInFlight,
        VkImageView dfgLut,
        VkSampler dfgLutSampler
    ):
        m_device(device),
        m_viewProjection(physicalDevice, device, framesInFlight),
        m_lightBlock(physicalDevice, device, framesInFlight),
        m_diffuseSphericalHarmonics(physicalDevice, device, framesInFlight),
        m_sunBuffer(physicalDevice, device, framesInFlight)
    {
        m_descriptorPool = createDescriptorPool(device, framesInFlight);
        m_descriptorSetLayout = createDescriptorSetLayout(device);
        m_descriptorSets = createDescriptorSets(framesInFlight, dfgLut, dfgLutSampler);
    }

    VkDescriptorSetLayout descriptorSetLayout() const {return m_descriptorSetLayout;}
    VkDescriptorSet descriptorSet(int frameIndex) const {return m_descriptorSets[frameIndex];}

    void setViewProjection(int frameIndex, glm::mat4 const& view, glm::mat4 const& projection) {
        m_viewProjection.data()[frameIndex] = {view, projection};
    }

    void setLights(int frameIndex, std::vector<Light> const& lights) {
        LightBlock& lightBlock = m_lightBlock.data()[frameIndex];
        lightBlock.lightCount = (int) std::min(lightBlock.lights.size(), lights.size());
        std::copy_n(std::begin(lights), lightBlock.lightCount, std::begin(lightBlock.lights));
    }

    void setDebugView(int frameIndex, int debugView) {
        m_lightBlock.data()[frameIndex].debugView = debugView;
    }

    void setEnvironment(int frameIndex, Environment const& env, VkSampler sampler) {
        VkDescriptorImageInfo envInfo {
            .sampler = sampler,
            .imageView = env.backgroundImageView,
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        };
        VkDescriptorImageInfo envSpecularInfo {
            .sampler = sampler,
            .imageView = env.specularImageView,
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        };
        std::array writes = {
            VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = m_descriptorSets[frameIndex],
                .dstBinding = 2,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .pImageInfo = &envInfo,
            },
            VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = m_descriptorSets[frameIndex],
                .dstBinding = 6,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .pImageInfo = &envSpecularInfo,
            },
        };
        vkUpdateDescriptorSets(m_device, writes.size(), writes.data(), 0, nullptr);

        m_diffuseSphericalHarmonics.data()[frameIndex] = {};
        for (size_t i = 0; i < env.diffuseSphericalHarmonics.size(); i++) {
            auto const& coeffs = env.diffuseSphericalHarmonics[i];
            glm::vec4& dst = m_diffuseSphericalHarmonics.data()[frameIndex].lambertianSphericalHamonics[i];
            dst[0] = coeffs[0];
            dst[1] = coeffs[1];
            dst[2] = coeffs[2];
        }

        m_sunBuffer.data()[frameIndex] = {
            .dir=env.sun.dir,
            .radiance=env.sun.radiance,
            .solidAngle=env.sun.solidAngle,
        };
    }

private:
    struct ViewProjection {
        glm::mat4 view;
        glm::mat4 projection;
    };

    struct LightBlock {
        std::array<Light, 8> lights;
        int lightCount;
        int debugView;
        int _pad2;
        int _pad3;
    };

    static VkDescriptorSetLayout createDescriptorSetLayout(VkDevice device) {
        std::array bindings = {
            VkDescriptorSetLayoutBinding {
                .binding = 0,
                .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                .descriptorCount = 1,
                .stageFlags = VK_SHADER_STAGE_VERTEX_BIT,
            },
            VkDescriptorSetLayoutBinding {
                .binding = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                .descriptorCount = 1,
                .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
            },
            VkDescriptorSetLayoutBinding {
                .binding = 2,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .descriptorCount = 1,
                .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
            },
            VkDescriptorSetLayoutBinding {
                .binding = 3,
                .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                .descriptorCount = 1,
                .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
            },
            VkDescriptorSetLayoutBinding {
                .binding = 4,
                .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                .descriptorCount = 1,
                .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
            },
            VkDescriptorSetLayoutBinding {
                .binding = 5,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .descriptorCount = 1,
                .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
            },
            VkDescriptorSetLayoutBinding {
                .binding = 6,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .descriptorCount = 1,
                .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
            },
        };
        VkDescriptorSetLayoutCreateInfo layoutInfo{
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = bindings.size(),
            .pBindings = bindings.data(),
        };
        
        VkDescriptorSetLayout descriptorSetLayout;
        vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &descriptorSetLayout);
        return descriptorSetLayout;
    }

    static VkDescriptorPool createDescriptorPool(VkDevice device, uint32_t framesInFlight) {
        std::array poolSizes = {
            VkDescriptorPoolSize{.type=VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .descriptorCount=4 * framesInFlight},
            VkDescriptorPoolSize{.type=VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount=3 * framesInFlight},
        };
        VkDescriptorPoolCreateInfo poolInfo {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .maxSets = framesInFlight,
            .poolSizeCount = poolSizes.size(),
            .pPoolSizes = poolSizes.data(),
        };

        VkDescriptorPool descriptorPool;
        vkCreateDescriptorPool(device, &poolInfo, nullptr, &descriptorPool);
        return descriptorPool;
    }

    std::vector<VkDescriptorSet> createDescriptorSets(
        uint32_t framesInFlight,
        VkImageView dfgLut,
        VkSampler dfgLutSampler
    ) {
        VkDescriptorImageInfo dfgLutInfo {
            .sampler = dfgLutSampler,
            .imageView = dfgLut,
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        };

        std::vector<VkDescriptorSetLayout> layouts(framesInFlight, m_descriptorSetLayout);
        VkDescriptorSetAllocateInfo allocInfo {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = m_descriptorPool,
            .descriptorSetCount = framesInFlight,
            .pSetLayouts = layouts.data(),
        };
        std::vector<VkDescriptorSet> descriptorSets(framesInFlight);
        vkAllocateDescriptorSets(m_device, &allocInfo, descriptorSets.data());
        for (uint32_t i = 0; i < framesInFlight; i++) {
            VkDescriptorBufferInfo viewProjectionBufferInfo = m_viewProjection.descriptorBufferInfo(i);
            VkDescriptorBufferInfo lightBlockBufferInfo = m_lightBlock.descriptorBufferInfo(i);
            VkDescriptorBufferInfo diffuseHarmonicsBufferInfo = m_diffuseSphericalHarmonics.descriptorBufferInfo(i);
            VkDescriptorBufferInfo sunBufferInfo = m_sunBuffer.descriptorBufferInfo(i);
            std::array writes = {
                VkWriteDescriptorSet{
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = descriptorSets[i],
                    .dstBinding = 0,
                    .dstArrayElement = 0,
                    .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                    .pBufferInfo = &viewProjectionBufferInfo,
                },
                VkWriteDescriptorSet{
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = descriptorSets[i],
                    .dstBinding = 1,
                    .dstArrayElement = 0,
                    .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                    .pBufferInfo = &lightBlockBufferInfo,
                },
                VkWriteDescriptorSet{
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = descriptorSets[i],
                    .dstBinding = 3,
                    .dstArrayElement = 0,
                    .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                    .pBufferInfo = &diffuseHarmonicsBufferInfo,
                },
                VkWriteDescriptorSet{
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = descriptorSets[i],
                    .dstBinding = 4,
                    .dstArrayElement = 0,
                    .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                    .pBufferInfo = &sunBufferInfo,
                },
                VkWriteDescriptorSet{
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = descriptorSets[i],
                    .dstBinding = 5,
                    .dstArrayElement = 0,
                    .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                    .pImageInfo = &dfgLutInfo,
                },
            };
            vkUpdateDescriptorSets(m_device, writes.size(), writes.data(), 0, nullptr);
        }
        return descriptorSets;
    }

    VkDevice m_device;
    VkDescriptorSetLayout m_descriptorSetLayout;
    VkDescriptorPool m_descriptorPool;
    std::vector<VkDescriptorSet> m_descriptorSets;
    UniformBuffer<ViewProjection[]> m_viewProjection;
    UniformBuffer<LightBlock[]> m_lightBlock;
    UniformBuffer<SphericalHarmonics[]> m_diffuseSphericalHarmonics;
    UniformBuffer<SunUBO[]> m_sunBuffer;
};

void sphericalHarmonicsGui(std::vector<glm::vec3>& shCoeffs) {
    ImGui::Begin("Spherical Harmonics");
    for (size_t i = 0; i < shCoeffs.size(); i++) {
        glm::vec3& vec = shCoeffs[i];
        ImGui::DragFloat3(std::to_string(i).c_str(), &vec[0], 0.01f);
    }
    ImGui::End();
}

int main(int argc, char** argv) {
    PROFILE_ME;
    // Measurements: --no-vsync keeps the GPU busy (at full clock), --frames N quits after N frames
    bool vsyncEnabled = true;
    long frameLimit = 0;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--no-vsync") {
            vsyncEnabled = false;
        } else if (arg == "--frames" && i + 1 < argc) {
            frameLimit = std::stol(argv[++i]);
        } else {
            std::cerr << "Unknown argument: " << arg << std::endl;
            return -1;
        }
    }

    VulkanContext vulkanContext;
    RenderingConfig config {
        .vsyncEnabled = vsyncEnabled,
        .maxAnisotropy = vulkanContext.physicalDeviceProperties.limits.maxSamplerAnisotropy,
        .msaaSamples = VK_SAMPLE_COUNT_4_BIT,
    };

    uint32_t width = 1024;
    uint32_t height = 768;
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::cerr << "Failed to initialize SDL: " << SDL_GetError() << std::endl;
        return -1;
    }
    // High pixel density: on a Retina display the swapchain has the display's pixels (2x the window size), not upscaled
    SDL_Window* window = SDL_CreateWindow("Vulkan SDL App", width, height, SDL_WINDOW_VULKAN | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!window) {
        std::cerr << "Failed to create window: " << SDL_GetError() << std::endl;
        SDL_Quit();
        return -1;
    }

    TextureLoader textureLoader(
        vulkanContext.physicalDevice,
        vulkanContext.device,
        vulkanContext.graphicsQueue,
        vulkanContext.commandPool
    );

    VkImageView dfgLut = textureLoader.loadKtx("build/dfg.ktx2");
    VkSampler dfgLutSampler = createLookupTableSampler(vulkanContext.device);

    uint32_t framesInFlight = 3;
    FrameLevelResources frameLevelResources(
        vulkanContext.physicalDevice,
        vulkanContext.device,
        framesInFlight,
        dfgLut,
        dfgLutSampler
    );

    std::vector<VkSurfaceFormatKHR> preferredSurfaceFormats = {
        // Ideal: linear color, float format (HDR)
        { VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_DISPLAY_P3_LINEAR_EXT },
        { VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_BT2020_LINEAR_EXT },
        { VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT },

        // Acceptable: 10-bit UNORM linear (less precision but linear)
        { VK_FORMAT_A2R10G10B10_UNORM_PACK32, VK_COLOR_SPACE_DISPLAY_P3_LINEAR_EXT },
        { VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_DISPLAY_P3_LINEAR_EXT },

        // Fallbacks: sRGB, with automatic gamma correction on write
        { VK_FORMAT_R8G8B8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
        { VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
    };
    RenderSurface renderSurface({
        .instance = vulkanContext.instance,
        .physicalDevice = vulkanContext.physicalDevice,
        .device = vulkanContext.device,
        .preferredSurfaceFormats = preferredSurfaceFormats,
        // Half floats hold the radiance of the sun (~84000) because it is stored pre-exposed (PreExposure.glsl)
        .renderInFormat = VK_FORMAT_R16G16B16A16_SFLOAT,
        .graphicsQueue = vulkanContext.graphicsQueue,
        .presentQueue = vulkanContext.graphicsQueue,
        .graphicsQueueFamilyIndex = vulkanContext.graphicsQueueFamilyIndex,
        .window = window,
        .framesInFlight = framesInFlight,
        .vsyncEnabled = config.vsyncEnabled,
        .msaaSamples = config.msaaSamples,
        .frameLevelDescriptorSetLayout = frameLevelResources.descriptorSetLayout(),
    });
    config.surfaceFormat = renderSurface.getFormat();

    // Cubemaps without prefiltered specular data reflect like mirrors at any roughness
    VkImageView yokohamaCubemap = textureLoader.loadKtx("assets/cubemap_yokohama_rgba.ktx");
    VkImageView debugCubemap = textureLoader.loadCubemap(
        vulkanContext.physicalDevice,
        vulkanContext.device,
        vulkanContext.commandPool,
        vulkanContext.graphicsQueue,
        {
            "assets/debug-cubemap/px.png",
            "assets/debug-cubemap/nx.png",
            "assets/debug-cubemap/py.png",
            "assets/debug-cubemap/ny.png",
            "assets/debug-cubemap/pz.png",
            "assets/debug-cubemap/nz.png",
        }
    );
    std::vector<Environment> environments = {
        {
            .backgroundImageView = textureLoader.loadKtx("build/golden_gate_hills_4k.ktx2"),
            .specularImageView = textureLoader.loadKtx("build/golden_gate_hills_4k.specular.ktx2"),
            .diffuseSphericalHarmonics = loadSHCoeffs("build/golden_gate_hills_4k.sh.txt"),
            .sun = loadSunFromYaml("build/golden_gate_hills_4k.sun.yaml"),
        },
        {
            .backgroundImageView = textureLoader.loadKtx("build/mirrored_hall_1k.ktx2"),
            .specularImageView = textureLoader.loadKtx("build/mirrored_hall_1k.specular.ktx2"),
            .diffuseSphericalHarmonics = loadSHCoeffs("build/mirrored_hall_1k.sh.txt"),
        },
        {
            .backgroundImageView = yokohamaCubemap,
            .specularImageView = textureLoader.createCubeArrayView(yokohamaCubemap),
            .diffuseSphericalHarmonics = {{0.5f, 0.5f, 1.0f}},
        },
        {
            .backgroundImageView = debugCubemap,
            .specularImageView = textureLoader.createCubeArrayView(debugCubemap),
            .sun={
                .dir={-0.432382f, -0.678913f, 0.593399f},
                .radiance={96891.0f, 98097.0f, 100099.0f},
            },
        },
    };
    std::array environmentLabels = {
        "Golden Gate Hills",
        "Mirrored Hall",
        "Yokohama",
        "Debug Cubemap",
    };
    VkSampler environmentSampler = createEnvironmentSampler(vulkanContext.device, config.maxAnisotropy, config.useMipMaps);

    std::vector<VkSurfaceFormatKHR> supportedSurfaceFormats;
    for (const auto& surfaceFormat : preferredSurfaceFormats) {
        if (renderSurface.isFormatSupported(surfaceFormat)) {
            supportedSurfaceFormats.push_back(surfaceFormat);
        }
    }

    RenderingConfigOptions renderingConfigOptions {
        .physicalDeviceProperties = vulkanContext.physicalDeviceProperties,
        .sampleRateShadingSupported = vulkanContext.sampleRateShadingSupported,
        .environments = environmentLabels,
        .surfaceFormats = supportedSurfaceFormats,
    };

    CubemapBackgroundPipeline backgroundPipeline(
        vulkanContext.device,
        renderSurface.getRenderExtent(),
        renderSurface.getRenderPass(),
        renderSurface.getMsaaSamples(),
        frameLevelResources.descriptorSetLayout()
    );

    Pipeline pipeline(
        vulkanContext.physicalDevice,
        vulkanContext.device,
        renderSurface.getRenderExtent(),
        renderSurface.getRenderPass(),
        renderSurface.getMsaaSamples(),
        config.sampleShading,
        frameLevelResources.descriptorSetLayout(),
        1024
    );
    std::vector<MeshObject> meshObjects;
    std::vector<FrameLevelResources::Light> lights;

    {
        Model woodenStoolModel = loadObj("assets/wooden_stool_02_4k.obj");
        MeshObject woodenStool = transferModelToGpu(vulkanContext, config.maxAnisotropy, pipeline, woodenStoolModel);
        meshObjects.push_back(woodenStool);
    }

    {
        glm::vec3 color = temperatureToRgb(1000);
        float intensity = 0.5f;
        Model lightModel1;
        lightModel1.vertices = createSphereMesh(2, 0.03);
        lightModel1.material.baseColorFactor = glm::vec3{0.0f};
        lightModel1.material.emitFactor = 10.0f * color;
        MeshObject lightObj1 = transferModelToGpu(vulkanContext, config.maxAnisotropy, pipeline, lightModel1);
        lightObj1.position = {-1.5f, 1.5f, 0.0f};
        meshObjects.push_back(lightObj1);
        lights.push_back(FrameLevelResources::Light{.pos=lightObj1.position, .diffuseFactor=intensity * color});
        lights.pop_back();
    }

    {
        glm::vec3 color = temperatureToRgb(25000);
        float intensity = 1.5f;
        Model lightModel2;
        lightModel2.vertices = createSphereMesh(2, 0.05);
        lightModel2.material.baseColorFactor = glm::vec3{0.0f};
        lightModel2.material.emitFactor = 10.0f * color;
        MeshObject lightObj2 = transferModelToGpu(vulkanContext, config.maxAnisotropy, pipeline, lightModel2);
        lightObj2.position = {1.5f, 1.5f, 0.0f};
        meshObjects.push_back(lightObj2);
        lights.push_back(FrameLevelResources::Light{.pos=lightObj2.position, .diffuseFactor=intensity * color});
        lights.pop_back();
    }

    {
        std::vector<Vertex> vertices;
        vertices.push_back({{-1.0f, 0, 1.0f}, {0, 1.0f, 0}, {1.0f, 1.0f, 1.0f}, {0, 0}});
        vertices.push_back({{1.0f, 0, 1.0f}, {0, 1.0f, 0}, {1.0f, 1.0f, 1.0f}, {1, 0}});
        vertices.push_back({{1.0f, 0, -1.0f}, {0, 1.0f, 0}, {1.0f, 1.0f, 1.0f}, {1, 1}});

        vertices.push_back({{1.0f, 0, -1.0f}, {0, 1.0f, 0}, {1.0f, 1.0f, 1.0f}, {1, 1}});
        vertices.push_back({{-1.0f, 0, -1.0f}, {0, 1.0f, 0}, {1.0f, 1.0f, 1.0f}, {0, 1}});
        vertices.push_back({{-1.0f, 0, 1.0f}, {0, 1.0f, 0}, {1.0f, 1.0f, 1.0f}, {0, 0}});

        Material floorMaterial{
            .baseColorFactor = {0.7f, 0.7f, 0.7f},
            .roughnessFactor=0.35,
        };
        Model model{vertices, floorMaterial};
        MeshObject floorObj = transferModelToGpu(vulkanContext, config.maxAnisotropy, pipeline, model);
        meshObjects.push_back(floorObj);
    }

    for (int x = 0; x < 6; x++) {
        for (int y = 0; y < 2; y++) {
            static std::array baseColor = {glm::vec3(0.7f), glm::vec3(0.7f)};
            static std::array roughness = {0.1f, 0.25f, 0.4f, 0.6f, 0.75f, 0.9f};
            static std::array metallic = {0.0f, 1.0f};
            Material material {
                .baseColorFactor = baseColor[y],
                .roughnessFactor = roughness[x],
                .metallicFactor = metallic[y],
            };
            Model model {createSphereMesh(4, 0.2), material};
            MeshObject meshObj = transferModelToGpu(vulkanContext, config.maxAnisotropy, pipeline, model);
            meshObj.position = (glm::vec3{0.5f * x - 1.25f, y, 0}) + glm::vec3{0, 0, -2.0f};
            meshObjects.push_back(meshObj);
        }
    }

    Camera camera;
    camera.setFOV(45.0f);
    camera.setAspectRatio(float(width) / float(height));
    camera.setPosition({0.0f, 1.0f, 2.0f});
    camera.lookAt({0, 0, 0});
    OrbitCameraController orbitCameraController(width, height, glm::vec3(0.0f, 3.0f, 5.0f));
    FlyingCameraController flyingCameraController;
    CameraController* cameraController = &flyingCameraController;
    SDL_SetWindowRelativeMouseMode(window, true);
    bool controlCamera = true;

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    ImGui_ImplSDL3_InitForVulkan(window);
    ImGui_ImplVulkan_InitInfo init_info {
        .Instance = vulkanContext.instance,
        .PhysicalDevice = vulkanContext.physicalDevice,
        .Device = vulkanContext.device,
        .QueueFamily = vulkanContext.graphicsQueueFamilyIndex,
        .Queue = vulkanContext.graphicsQueue,
        .RenderPass = renderSurface.getPresentRenderPass(),
        .MinImageCount = 3,
        .ImageCount = 3,
        .MSAASamples = VK_SAMPLE_COUNT_1_BIT,
        .Subpass = 0,
        .DescriptorPoolSize = 2,
    };
    ImGui_ImplVulkan_Init(&init_info);

    PROFILE_END;
    profiler::getInstance().print(std::cout, 60);

    typedef std::chrono::steady_clock Clock;
    auto lastUpdateTime = Clock::now();
    bool running = true;
    SDL_Event event;
    while (running) {
        static const float maxFrameTime = 1.0f / 30.0f;
        auto now = Clock::now();
        float dt = std::chrono::duration<float>(now - lastUpdateTime).count();
        dt = glm::min(dt, maxFrameTime);
        lastUpdateTime = now;

        while (SDL_PollEvent(&event)) {
            ImGui_ImplSDL3_ProcessEvent(&event);
            if (event.type == SDL_EVENT_QUIT) {
                running = false;
            }
            if (event.type == SDL_EVENT_KEY_DOWN) {
                if (event.key.key == SDLK_ESCAPE) {
                    running = false;
                }
                if (event.key.key == SDLK_1) {
                    cameraController = &flyingCameraController;
                }
                if (event.key.key == SDLK_2) {
                    cameraController = &orbitCameraController;
                }
                if (event.key.key == SDLK_RETURN) {
                    SDL_SetWindowRelativeMouseMode(window, !SDL_GetWindowRelativeMouseMode(window));
                    controlCamera = !controlCamera;
                }
            }
            if (controlCamera)
                cameraController->update(camera, event, dt);
        }
        if (controlCamera)
            cameraController->update(camera, dt);

        // Before the scene pass: whether it stores the MSAA samples depends on it
        renderSurface.setResolveParameters(
            config.resolveAfterTonemapping,
            config.pixelFilter == RenderingConfig::PixelFilter::Box ? 0.0f : config.pixelFilterRadius
        );
        RenderSurface::Frame frame = renderSurface.beginFrame();

        frameLevelResources.setViewProjection(frame.swapchainImageIndex, camera.getViewMatrix(), camera.getProjectionMatrix());
        frameLevelResources.setLights(frame.swapchainImageIndex, lights);
        frameLevelResources.setDebugView(frame.swapchainImageIndex, static_cast<int>(config.debugView));
        frameLevelResources.setEnvironment(frame.swapchainImageIndex, environments[config.environmentIndex], environmentSampler);

        backgroundPipeline.draw(
            frame.commandBuffer,
            frameLevelResources.descriptorSet(frame.swapchainImageIndex)
        );

        pipeline.draw(
            frame.commandBuffer,
            frameLevelResources.descriptorSet(frame.swapchainImageIndex),
            meshObjects
        );

        renderingConfigOptions.renderExtent = renderSurface.getRenderExtent();
        renderingConfigOptions.displayHeadroom = SDL_GetFloatProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_HDR_HEADROOM_FLOAT, 1.0f);
        renderSurface.setTonemappingParameters(config.tonemapOperator, config.exposure, config.reinhardWhitePoint, config.hdrOutput ? renderingConfigOptions.displayHeadroom : 1.0f);
        renderSurface.setBloomParameters(config.bloomEnabled, config.bloomScatteredFraction, config.bloomOnly);
        renderSurface.postprocess(frame, frameLevelResources.descriptorSet(frame.swapchainImageIndex));

        ImGui_ImplVulkan_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        RenderingConfig stagingConfig = config;
        bool configChanged = renderingConfigGui(stagingConfig, renderingConfigOptions, dt);
        sphericalHarmonicsGui(environments[config.environmentIndex].diffuseSphericalHarmonics);
        ImGui::Render();
        ImDrawData* imguiDrawData = ImGui::GetDrawData();
        ImGui_ImplVulkan_RenderDrawData(imguiDrawData, frame.commandBuffer);

        renderSurface.endFrame(frame);
        if (frameLimit > 0 && --frameLimit == 0) {
            running = false;
        }

        if (configChanged) {
            vkDeviceWaitIdle(vulkanContext.device);
            RenderingConfig oldConfig = config;
            config = stagingConfig;
            if (config.maxAnisotropy != oldConfig.maxAnisotropy || config.useMipMaps != oldConfig.useMipMaps) {
                for (auto& obj : meshObjects) {
                    obj.baseColorSampler = createTextureSampler(vulkanContext.device, config.maxAnisotropy, config.useMipMaps ? obj.baseColorMipLevels : 0);
                    obj.roughnessSampler = createTextureSampler(vulkanContext.device, config.maxAnisotropy, config.useMipMaps ? obj.roughnessMipLevels : 0);
                    obj.materialDescriptorSet = transferMaterialToGpu(
                        obj.material,
                        pipeline,
                        obj.baseColorImageView,
                        obj.baseColorSampler,
                        obj.roughnessImageView,
                        obj.roughnessSampler
                    );
                }
                // The descriptor sets take the environment sampler every frame (setEnvironment)
                vkDestroySampler(vulkanContext.device, environmentSampler, nullptr);
                environmentSampler = createEnvironmentSampler(vulkanContext.device, config.maxAnisotropy, config.useMipMaps);
            }
            if (config.vsyncEnabled != oldConfig.vsyncEnabled) {
                renderSurface.setVsync(config.vsyncEnabled);
            }
            if (config.msaaSamples != oldConfig.msaaSamples) {
                renderSurface.setMsaaSamples(config.msaaSamples);
            }
            if (config.surfaceFormat != oldConfig.surfaceFormat) {
                renderSurface.setDisplayFormat(config.surfaceFormat);
            }

            if (config.renderScale != oldConfig.renderScale) {
                renderSurface.setRenderScale(config.renderScale);
            }

            pipeline.updateRenderPass(renderSurface.getRenderPass(), renderSurface.getRenderExtent(), config.msaaSamples, config.sampleShading);
            backgroundPipeline.updateRenderPass(renderSurface.getRenderPass(), renderSurface.getRenderExtent(), config.msaaSamples);

            ImGui_ImplVulkan_Shutdown();
            ImGui_ImplVulkan_InitInfo init_info {
                .Instance = vulkanContext.instance,
                .PhysicalDevice = vulkanContext.physicalDevice,
                .Device = vulkanContext.device,
                .QueueFamily = vulkanContext.graphicsQueueFamilyIndex,
                .Queue = vulkanContext.graphicsQueue,
                .RenderPass = renderSurface.getPresentRenderPass(),
                .MinImageCount = 3,
                .ImageCount = 3,
                .MSAASamples = VK_SAMPLE_COUNT_1_BIT,
                .Subpass = 0,
                .DescriptorPoolSize = 2,
            };
            ImGui_ImplVulkan_Init(&init_info);
        }
    }

    // Cleanup
    vkDeviceWaitIdle(vulkanContext.device);
    ImGui_ImplVulkan_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    // First need to delete all child objects
    // vkDestroyInstance(instance, nullptr);
    SDL_DestroyWindow(window);
    SDL_Quit();

    return 0;
}
