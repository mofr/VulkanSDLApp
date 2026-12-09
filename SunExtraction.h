#pragma once

#include <glm/glm.hpp>
#include "CubemapFunctions.h"
#include "CircleRange.h"

struct ExtractedSunData {
    glm::vec3 dir = {};  // Direction of the sun, not direction to the sun
    glm::vec3 radiance = {};
    float solidAngle = 0;
    const char* error = nullptr;
};

// Moves the sun from an HDR panorama into an analytic light.
// In the panorama the sun is a tiny disk of very high radiance, blurred around by the camera (and the atmosphere).
// Texels within extractionAngularRadius around the brightest texel are replaced by the darkest of them (the surroundings
// at the boundary), and the removed energy is given to a disk of sunSolidAngle.
// The extraction radius should catch the blurred edge of the sun, but no more: the remaining glow outside continues
// smoothly into the fill only if the fill is about as bright as the glow at the boundary.
ExtractedSunData extractSunFromEquirectangularPanorama(ImageData& image, float sunSolidAngle, float extractionAngularRadius) {
    float* equiRgba = static_cast<float*>(image.data.get());
    float maxRadiance = 0;
    int maxRadianceX = 0;
    int maxRadianceY = 0;
    for (int y = 0; y < image.height; y++) {
        for (int x = 0; x < image.width; x++) {
            float* texel = equiRgba + (y * image.width + x) * 4;
            float radiance = texel[0] + texel[1] + texel[2];
            if (radiance > maxRadiance) {
                maxRadiance = radiance;
                maxRadianceX = x;
                maxRadianceY = y;
            }
        }
    }
    if (maxRadiance == 0) {
        return {.error="The input image is completely black"};
    }

    // Texels of the disk, wrapping around the seam of the panorama
    std::vector<std::pair<int, int>> disk;
    for (auto [x, y] : equirectangularCircle(maxRadianceX, maxRadianceY, image.width, image.height, extractionAngularRadius)) {
        if (y >= 0 && y < image.height) {
            disk.emplace_back((x % image.width + image.width) % image.width, y);
        }
    }

    float minRadiance = maxRadiance;
    glm::vec3 minRadianceTexel;
    for (auto [x, y] : disk) {
        float* texel = equiRgba + (y * image.width + x) * 4;
        float radiance = texel[0] + texel[1] + texel[2];
        if (radiance < minRadiance) {
            minRadiance = radiance;
            minRadianceTexel = {texel[0], texel[1], texel[2]};
        }
    }

    // Irradiance from the sun at normal incidence: sum of radiance times texel solid angle
    glm::vec3 extractedIrradiance {};
    for (auto [x, y] : disk) {
        float* texel = equiRgba + (y * image.width + x) * 4;
        float latitude = ((y + 0.5f) / image.height - 0.5f) * M_PI;
        float texelSolidAngle = (2 * M_PI / image.width) * (M_PI / image.height) * std::cos(latitude);
        extractedIrradiance += (glm::vec3{texel[0], texel[1], texel[2]} - minRadianceTexel) * texelSolidAngle;
        texel[0] = minRadianceTexel.r;
        texel[1] = minRadianceTexel.g;
        texel[2] = minRadianceTexel.b;
    }
    ExtractedSunData sunData;
    sunData.dir = worldDirFromEquirectangularCoordinates(maxRadianceX, maxRadianceY, image.width, image.height);
    sunData.dir = -sunData.dir; // Make it direction of the sun
    sunData.radiance = extractedIrradiance / sunSolidAngle;
    sunData.solidAngle = sunSolidAngle;
    return sunData;
}
