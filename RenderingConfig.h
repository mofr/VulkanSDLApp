#pragma once

#include <array>
#include <string>
#include <vulkan/vulkan.h>
#include <imgui.h>

struct RenderingConfig {
    // Values are passed to the fragment shader as is
    enum class DebugView : int {
        Off = 0,
        ShadingRate = 1,
        BackfacingNormals = 2,
        InterpolationRate = 3,
        EnvironmentLod = 4,
    };

    enum class PixelFilter {
        Box, // average over the pixel
        BlackmanHarris,
    };

    VkSurfaceFormatKHR surfaceFormat;
    bool vsyncEnabled = true;
    float maxAnisotropy = 0;
    VkSampleCountFlagBits msaaSamples = VK_SAMPLE_COUNT_1_BIT;
    // Run the fragment shader for every sample (supersampling) instead of once per pixel
    bool sampleShading = false;
    // Average MSAA samples after tonemapping (what the display shows) instead of the radiance
    bool resolveAfterTonemapping = true;
    // Rendered pixels per displayed pixel along each axis: above 1 supersampling
    uint32_t renderScale = 1;
    PixelFilter pixelFilter = PixelFilter::BlackmanHarris;
    // In displayed pixels. From 0.5, at which the window still covers the samples of the pixel itself
    float pixelFilterRadius = 1.0f;
    bool useMipMaps = true;
    int environmentIndex = 0;
    Tonemapper::Operator tonemapOperator = Tonemapper::Operator::PbrNeutral;
    float exposure = 1.0f;
    float reinhardWhitePoint = 1.0f;
    // Use the HDR headroom of the display, or tonemap into SDR range
    bool hdrOutput = true;
    // Light scattered by the optics around bright sources
    bool bloomEnabled = true;
    float bloomScatteredFraction = 0.03f;
    bool bloomOnly = false;
    DebugView debugView = DebugView::Off;
};

struct RenderingConfigOptions {
    VkPhysicalDeviceProperties const& physicalDeviceProperties;
    bool sampleRateShadingSupported;
    std::span<const char*> environments;
    std::span<VkSurfaceFormatKHR> surfaceFormats;
    std::span<const char*> surfaceFormatLabels;
    // Brightest value the display can show relative to SDR white, changes with the brightness of the display
    float displayHeadroom = 1.0f;
    VkExtent2D renderExtent = {};
};

bool operator == (VkSurfaceFormatKHR f1, VkSurfaceFormatKHR f2) {
    return f1.format == f2.format && f1.colorSpace == f2.colorSpace;
}

const char* getSurfaceFormatLabel(VkSurfaceFormatKHR surfaceFormat) {
    if (surfaceFormat == VkSurfaceFormatKHR{ VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_DISPLAY_P3_LINEAR_EXT })
        return "16 bit Display P3";
    if (surfaceFormat == VkSurfaceFormatKHR{ VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_BT2020_LINEAR_EXT })
        return "16 bit BT.2020";
    if (surfaceFormat == VkSurfaceFormatKHR{ VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT })
        return "16 bit Extended sRGB";
    if (surfaceFormat == VkSurfaceFormatKHR{ VK_FORMAT_A2R10G10B10_UNORM_PACK32, VK_COLOR_SPACE_DISPLAY_P3_LINEAR_EXT })
        return "10 bit Display P3";
    if (surfaceFormat == VkSurfaceFormatKHR{ VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_DISPLAY_P3_LINEAR_EXT })
        return "10 bit Display P3 (BGR)";
    if (surfaceFormat == VkSurfaceFormatKHR{ VK_FORMAT_R8G8B8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR })
        return "8 bit sRGB";
    if (surfaceFormat == VkSurfaceFormatKHR{ VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR })
        return "8 bit sRGB (BGR)";
    return "Unknown format";
}

const char* getTonemapOperatorName(Tonemapper::Operator op) {
    switch(op) {
        case Tonemapper::Operator::NoTonemapping: return "No tonemapping";
        case Tonemapper::Operator::Reinhard: return "Reinhard";
        case Tonemapper::Operator::Uncharted2: return "Uncharted2";
        case Tonemapper::Operator::ACES: return "ACES";
        case Tonemapper::Operator::Hejl: return "Hejl-Burgess-Dawson";
        case Tonemapper::Operator::PbrNeutral: return "Khronos PBR Neutral";
        case Tonemapper::Operator::AgX: return "AgX";
    }
}

bool renderingConfigGui(
    RenderingConfig& config,
    RenderingConfigOptions const& options,
    float dt
) {
    auto fps = static_cast<int>(ImGui::GetIO().Framerate);
    bool changed = false;

    ImGui::Begin("Config");
    std::string frameTimeString = std::to_string(dt * 1000) + " ms";
    std::string fpsString = std::to_string(fps) + " FPS";
    ImGui::Text("%s", frameTimeString.c_str());
    ImGui::Text("%s", fpsString.c_str());
    
    {
        if (ImGui::BeginCombo("Surface Format", getSurfaceFormatLabel(config.surfaceFormat))) {
            for (size_t i = 0; i < options.surfaceFormats.size(); ++i) {
                auto format = options.surfaceFormats[i];
                auto label = getSurfaceFormatLabel(format);
                bool selected = format.format == config.surfaceFormat.format && format.colorSpace == config.surfaceFormat.colorSpace;
                if (ImGui::Selectable(label, selected)) {
                    changed = true;
                    config.surfaceFormat = format;
                }
            }
            ImGui::EndCombo();
        }
    }

    changed |= ImGui::Checkbox("VSync", &config.vsyncEnabled);
    changed |= ImGui::Checkbox("Use mipmaps", &config.useMipMaps);

    {
        static const std::array labels = { "Trilinear", "2X", "4X", "8X", "16X" };
        static const std::array values = { 0.0f, 2.0f, 4.0f, 8.0f, 16.0f };
        int count = values.size();
        int elem = 0;
        for (elem = 0; elem < count; ++elem) {
            if (config.maxAnisotropy == values[elem]) break;
        }
        if (ImGui::SliderInt("Anisotropy", &elem, 0, count - 1, labels[elem])) {
            changed = true;
            config.maxAnisotropy = values[elem];
        }
    }
    {
        // MSAA: coverage per sample, fragment shader once per pixel.
        // SSAA: the same samples, but the fragment shader runs for every sample.
        struct Mode {
            std::string label;
            VkSampleCountFlagBits samples;
            bool sampleShading;
        };
        static const std::array sampleCounts = {
            VK_SAMPLE_COUNT_2_BIT,
            VK_SAMPLE_COUNT_4_BIT,
            VK_SAMPLE_COUNT_8_BIT,
            VK_SAMPLE_COUNT_16_BIT,
            VK_SAMPLE_COUNT_32_BIT,
            VK_SAMPLE_COUNT_64_BIT,
        };
        VkSampleCountFlags supportedCounts = options.physicalDeviceProperties.limits.framebufferColorSampleCounts & options.physicalDeviceProperties.limits.framebufferDepthSampleCounts;
        std::vector<Mode> modes = {{"Off", VK_SAMPLE_COUNT_1_BIT, false}};
        for (auto count : sampleCounts) {
            if (supportedCounts & count) modes.push_back({"MSAA " + std::to_string(count) + "x", count, false});
        }
        if (options.sampleRateShadingSupported) {
            for (auto count : sampleCounts) {
                if (supportedCounts & count) modes.push_back({"SSAA " + std::to_string(count) + "x", count, true});
            }
        }
        auto isCurrent = [&](Mode const& mode) {
            bool sampleShading = config.sampleShading && config.msaaSamples > VK_SAMPLE_COUNT_1_BIT;
            return mode.samples == config.msaaSamples && mode.sampleShading == sampleShading;
        };
        auto current = std::find_if(modes.begin(), modes.end(), isCurrent);
        if (ImGui::BeginCombo("Antialiasing", current != modes.end() ? current->label.c_str() : "Unknown")) {
            for (auto const& mode : modes) {
                if (ImGui::Selectable(mode.label.c_str(), isCurrent(mode))) {
                    changed = true;
                    config.msaaSamples = mode.samples;
                    config.sampleShading = mode.sampleShading;
                }
            }
            ImGui::EndCombo();
        }
    }
    {
        // Supersampling by rendering more pixels: the resolve filters a block of them per displayed pixel
        int scale = static_cast<int>(config.renderScale);
        if (ImGui::SliderInt("Render scale", &scale, 1, 4, "%dx")) {
            changed = true;
            config.renderScale = static_cast<uint32_t>(scale);
        }
        uint32_t samplesPerPixel = config.renderScale * config.renderScale * static_cast<uint32_t>(config.msaaSamples);
        ImGui::TextDisabled("rendering %ux%u, %u samples per pixel", options.renderExtent.width, options.renderExtent.height, samplesPerPixel);
    }
    if (config.msaaSamples > VK_SAMPLE_COUNT_1_BIT || config.renderScale > 1) {
        changed |= ImGui::Checkbox("Resolve after tonemapping", &config.resolveAfterTonemapping);
    }
    {
        static const std::array labels = { "Box", "Blackman-Harris" };
        int filter = static_cast<int>(config.pixelFilter);
        if (ImGui::Combo("Pixel filter", &filter, labels.data(), labels.size())) {
            changed = true;
            config.pixelFilter = static_cast<RenderingConfig::PixelFilter>(filter);
        }
        if (config.pixelFilter == RenderingConfig::PixelFilter::BlackmanHarris) {
            changed |= ImGui::SliderFloat("Filter radius", &config.pixelFilterRadius, 0.5f, 2.0f, "%.2f px", ImGuiSliderFlags_AlwaysClamp);
        }
    }
    {
        if (ImGui::BeginCombo("Environment", options.environments[config.environmentIndex])) {
            for (size_t i = 0; i < options.environments.size(); ++i) {
                if (ImGui::Selectable(options.environments[i], i == static_cast<size_t>(config.environmentIndex))) {
                    changed = true;
                    config.environmentIndex = i;
                }
            }
            ImGui::EndCombo();
        }
    }
    {
        static const std::array labels = { "Off", "Shading rate", "Backfacing normals", "Interpolation rate", "Environment LOD" };
        int index = static_cast<int>(config.debugView);
        if (ImGui::Combo("Debug view", &index, labels.data(), labels.size())) {
            changed = true;
            config.debugView = static_cast<RenderingConfig::DebugView>(index);
        }
    }
    ImGui::SeparatorText("Bloom");
    changed |= ImGui::Checkbox("Bloom", &config.bloomEnabled);
    if (config.bloomEnabled) {
        changed |= ImGui::SliderFloat("Scattered fraction", &config.bloomScatteredFraction, 0.001f, 0.5f, "%.3f", ImGuiSliderFlags_Logarithmic);
        changed |= ImGui::Checkbox("Only scattered light", &config.bloomOnly);
    }
    ImGui::SeparatorText("Tonemapping");
    {
        static std::array operators = {
            Tonemapper::Operator::NoTonemapping,
            Tonemapper::Operator::PbrNeutral,
            Tonemapper::Operator::AgX,
            Tonemapper::Operator::Reinhard,
            Tonemapper::Operator::ACES,
            Tonemapper::Operator::Uncharted2,
            Tonemapper::Operator::Hejl,
        };
        if (ImGui::BeginCombo("Operator", getTonemapOperatorName(config.tonemapOperator))) {
            for (auto op : operators) {
                if (ImGui::Selectable(getTonemapOperatorName(op), config.tonemapOperator == op)) {
                    changed = true;
                    config.tonemapOperator = op;
                }
            }
            ImGui::EndCombo();
        }
        changed |= ImGui::Checkbox("HDR output", &config.hdrOutput);
        ImGui::SameLine();
        ImGui::TextDisabled("display headroom %.2f", options.displayHeadroom);
        changed |= ImGui::DragFloat("Exposure", &config.exposure, 0.01f, 0.001f);
        if (config.tonemapOperator == Tonemapper::Operator::Reinhard) {
            changed |= ImGui::DragFloat("White Point", &config.reinhardWhitePoint, 0.01f, 0.001f);
        }
    }
    ImGui::End();

    return changed;
}
