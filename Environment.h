#pragma once

#include <vector>
#include <vulkan/vulkan.h>
#include <glm/glm.hpp>
#include "TextureLoader.h"

struct Environment {
    struct Sun {
        glm::vec3 dir;
        glm::vec3 radiance;
        float solidAngle;
    };
    // Original radiance cubemap with a box-filtered mip chain: background and roughness 0 reflections
    VkImageView backgroundImageView;
    // Cubemap array of GGX-prefiltered radiance, layer i is roughness (i + 1) / layerCount
    VkImageView specularImageView;
    std::vector<glm::vec3> diffuseSphericalHarmonics;
    Sun sun = {};
};
