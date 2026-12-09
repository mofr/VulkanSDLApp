#pragma once

#include <atomic>
#include <filesystem>
#include <thread>
#include <tinyexr.h>
#include <iostream>
#include <ktx.h>
#include <vulkan/vulkan.h>
#include <glm/glm.hpp>
#include "ImageFunctions.h"
#include "BRDF.h"

enum CubemapFace {
    POSITIVE_X = 0,
    NEGATIVE_X = 1,
    POSITIVE_Y = 2,
    NEGATIVE_Y = 3,
    POSITIVE_Z = 4,
    NEGATIVE_Z = 5
};

// Calls body(i) for every i in [0, count) using all hardware threads
template <typename Body>
void parallelFor(int count, Body const& body) {
    unsigned threadCount = std::max(1u, std::thread::hardware_concurrency());
    std::atomic<int> next = 0;
    std::vector<std::thread> threads;
    for (unsigned t = 0; t < threadCount; ++t) {
        threads.emplace_back([&] {
            for (int i = next++; i < count; i = next++) {
                body(i);
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
}

// Convert 3D direction vector to 2D equirectangular coordinates
void directionToEquirectangular(float x, float y, float z, float& u, float& v) {
    // Calculate spherical coordinates
    // x, y, z aligned with default camera orientation so that the resulting coordinates point to a center of panorama
    float phi = atan2(x, -z); // range (-pi, pi]
    float theta = asin(-y); // range (-pi/2, pi/2)
    
    // Map to UV coordinates [0,1] where (0, 0) is the top-left corner
    u = (phi + M_PI) / (2.0f * M_PI);
    v = (theta + M_PI / 2.0f) / M_PI;
}

// uv = (-1, -1) is a top-left corner of the face looking on it from outside of the cube, u, v in [-1, 1]
// Returns direction vector in world-space
glm::vec3 faceUVToDirection(CubemapFace face, float u, float v) {
    glm::vec3 dir;

    switch (face) {
        case POSITIVE_X:
            dir.x = 1.0f;
            dir.y = -v;
            dir.z = -u;
            break;
        case NEGATIVE_X:
            dir.x = -1.0f;
            dir.y = -v;
            dir.z = u;
            break;
        case POSITIVE_Y:
            dir.x = u;
            dir.y = 1.0f;
            dir.z = v;
            break;
        case NEGATIVE_Y:
            dir.x = u;
            dir.y = -1.0f;
            dir.z = -v;
            break;
        case POSITIVE_Z:
            dir.x = u;
            dir.y = -v;
            dir.z = 1.0f;
            break;
        case NEGATIVE_Z:
            dir.x = -u;
            dir.y = -v;
            dir.z = -1.0f;
            break;
    }
    
    // Normalize the direction vector
    float len = sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
    dir.x /= len;
    dir.y /= len;
    dir.z /= len;

    return dir;
}

// Direction through the center of texel (x, y), top-left corner: (x, y) = (0, 0)
glm::vec3 facePointToDirection(CubemapFace face, int faceSize, int x, int y) {
    float u = (x + 0.5f) * 2 / faceSize - 1;
    float v = (y + 0.5f) * 2 / faceSize - 1;
    return faceUVToDirection(face, u, v);
}

// Sample image with bilinear interpolation
// u [0, 1]
// v [0, 1]
// uv = (0, 0) is the top-left corner
void sampleImage(const float* image, int width, int height, float u, float v, float* rgba) {
    // Convert to pixel coordinates
    float x = u * (width - 1);
    float y = v * (height - 1);
    
    // Get integer and fractional parts
    int x0 = static_cast<int>(floor(x));
    int y0 = static_cast<int>(floor(y));
    int x1 = (x0 + 1) % width;
    int y1 = fmin(y0 + 1, height - 1);
    
    float fx = x - x0;
    float fy = y - y0;
    
    // Read four nearest pixels
    float rgba00[4], rgba01[4], rgba10[4], rgba11[4];
    for (int i = 0; i < 4; i++) {
        rgba00[i] = image[(y0 * width + x0) * 4 + i];
        rgba01[i] = image[(y0 * width + x1) * 4 + i];
        rgba10[i] = image[(y1 * width + x0) * 4 + i];
        rgba11[i] = image[(y1 * width + x1) * 4 + i];
    }
    
    // Bilinear interpolation
    for (int i = 0; i < 4; i++) {
        float top = rgba00[i] * (1 - fx) + rgba01[i] * fx;
        float bottom = rgba10[i] * (1 - fx) + rgba11[i] * fx;
        rgba[i] = top * (1 - fy) + bottom * fy;
    }
}

glm::vec3 sampleEquirectangular(ImageData const& image, glm::vec3 dir) {
    float u, v;
    directionToEquirectangular(dir.x, dir.y, dir.z, u, v);
    float rgba[4];
    float* data = static_cast<float*>(image.data.get());
    sampleImage(data, image.width, image.height, u, v, rgba);
    return glm::vec3(rgba[0], rgba[1], rgba[2]);
}

// Every texel is the average of subsamples x subsamples points of the panorama inside it.
// A single point per texel would skip panorama pixels where the panorama is denser than the cubemap
// (towards the poles), small bright lights there would be lost or doubled depending on where texel centers fall.
std::vector<float> convertEquirectangularToCubemap(ImageData const& image, int faceSize, int subsamples = 4) {
    // Allocate memory for 6 faces * faceSize^2 * 3 channels (RGB)
    std::vector<float> cubemapData(6 * faceSize * faceSize * 3);

    // Rows of all faces are processed in parallel
    parallelFor(6 * faceSize, [&](int row) {
        CubemapFace face = static_cast<CubemapFace>(row / faceSize);
        int y = row % faceSize;
        for (int x = 0; x < faceSize; x++) {
            glm::vec3 rgb(0.0f);
            for (int sy = 0; sy < subsamples; ++sy) {
                for (int sx = 0; sx < subsamples; ++sx) {
                    float u = (x + (sx + 0.5f) / subsamples) * 2 / faceSize - 1;
                    float v = (y + (sy + 0.5f) / subsamples) * 2 / faceSize - 1;
                    rgb += sampleEquirectangular(image, faceUVToDirection(face, u, v));
                }
            }
            rgb /= static_cast<float>(subsamples * subsamples);

            int pixelIndex = (face * faceSize * faceSize + y * faceSize + x) * 3;
            cubemapData[pixelIndex + 0] = rgb.r;
            cubemapData[pixelIndex + 1] = rgb.g;
            cubemapData[pixelIndex + 2] = rgb.b;
        }
    });

    return cubemapData;
}

glm::vec3 worldDirFromSphericalCoordinates(float sinTheta, float cosTheta, float sinPhi, float cosPhi) {
    return {
        -sinTheta * sinPhi,
        cosTheta,
        sinTheta * cosPhi,
    };
}

glm::vec3 worldDirFromSphericalCoordinates(float theta, float phi) {
    return worldDirFromSphericalCoordinates(
        std::sin(theta),
        std::cos(theta),
        std::sin(phi),
        std::cos(phi)
    );
}

glm::vec3 worldDirFromEquirectangularUV(float u, float v) {
    // Both u and v should be in the range [0, 1]
    float theta = v * M_PI;
    float phi = u * 2.0f * M_PI;
    return worldDirFromSphericalCoordinates(theta, phi);
}

glm::vec3 worldDirFromEquirectangularCoordinates(int x, int y, int width, int height) {
    float u = (x + 0.5f) / float(width);
    float v = (y + 0.5f) / float(height);
    return worldDirFromEquirectangularUV(u, v);
}

// Calculate spherical harmonics from equirectangular environment map
std::vector<glm::vec3> calculateDiffuseSphericalHarmonics(ImageData const& image) {
    float* equiRgba = static_cast<float*>(image.data.get());
    int width = image.width;
    int height = image.height;

    // 9 SH coefficients (3 bands) for each of RGB
    std::vector<glm::vec3> shCoeffs(9, glm::vec3(0.0f));
    
    const float dTheta = M_PI / float(height);
    const float dPhi = 2.0f * M_PI / float(width);

    // Loop through every pixel in the equirectangular map
    for (int y = 0; y < height; ++y) {
        float v = (y + 0.5f) / float(height); // [0,1]
        float theta = v * M_PI; // [0, PI]

        float sinTheta = std::sin(theta);
        float cosTheta = std::cos(theta);

        for (int x = 0; x < width; ++x) {
            float u = (x + 0.5f) / float(width); // [0,1]
            float phi = u * 2.0f * M_PI; // [0, 2PI]

            float sinPhi = std::sin(phi);
            float cosPhi = std::cos(phi);

            glm::vec3 dir = worldDirFromSphericalCoordinates(sinTheta, cosTheta, sinPhi, cosPhi);

            // Get color from equirectangular image
            int pixelIndex = (y * width + x) * 4;
            glm::vec3 color(
                equiRgba[pixelIndex + 0],
                equiRgba[pixelIndex + 1],
                equiRgba[pixelIndex + 2]
            );

            // Differential solid angle of the texel
            // sin(θ) comes from Jacobian of spherical coordinates
            float dOmega = dTheta * dPhi * sinTheta;

            // Evaluate SH basis functions (real, normalized)
            float Y[9] = {};
            Y[0] = 0.282095f;
            Y[1] = 0.488603f * dir.y;
            Y[2] = 0.488603f * dir.z;
            Y[3] = 0.488603f * dir.x;
            Y[4] = 1.092548f * dir.x * dir.y;
            Y[5] = 1.092548f * dir.y * dir.z;
            Y[6] = 0.315392f * (3.0f * dir.z * dir.z - 1.0f);
            Y[7] = 1.092548f * dir.x * dir.z;
            Y[8] = 0.546274f * (dir.x * dir.x - dir.y * dir.y);

            // Accumulate SH coefficients
            for (int i = 0; i < 9; ++i) {
                shCoeffs[i] += color * Y[i] * dOmega;
            }
        }
    }

    // Apply analytic convolution of Lambertian BRDF (cosθ/π) with SH basis. This transforms radiance to irradiance.
    // These weights come from projecting cosine lobe onto SH basis functions.
    shCoeffs[0] *= M_PI;
    for (int i = 1; i <= 3; ++i) shCoeffs[i] *= (2.0 * M_PI) / 3.0;
    for (int i = 4; i <= 8; ++i) shCoeffs[i] *= M_PI / 4.0;

    // Convert to reflected radiance (dividing by π according to Lambertian model).
    for (auto& c : shCoeffs) c /= M_PI;

    return shCoeffs;
}

int calculateDiffuseSphericalHarmonics(ImageData const& image, const char* outputFileName) {
    auto shCoeffs = calculateDiffuseSphericalHarmonics(image);
    std::ofstream outFile(outputFileName);
    if (!outFile) {
        std::cerr << "Error: Could not open file for writing: " << outputFileName << std::endl;
        return -1;
    }
    
    outFile << shCoeffs.size() << std::endl;
    
    for (const auto& coeff : shCoeffs) {
        outFile << coeff.x << " " << coeff.y << " " << coeff.z << std::endl;
    }
    
    outFile.close();
    return 0;
}

std::vector<glm::vec3> loadSHCoeffs(const char* filename) {
    std::ifstream inFile(filename);
    if (!inFile) {
        std::cerr << "Error: Could not open file for reading: " << filename << std::endl;
        return {};
    }
    
    size_t numCoeffs;
    inFile >> numCoeffs;
    
    std::vector<glm::vec3> shCoeffs;
    shCoeffs.reserve(numCoeffs);
    
    for (size_t i = 0; i < numCoeffs; ++i) {
        float x, y, z;
        inFile >> x >> y >> z;
        shCoeffs.emplace_back(x, y, z);
    }
    
    inFile.close();
    return shCoeffs;
}

// Solid angle of the face region from the face center to the point (u, v), u, v in [-1, 1] (up to sign)
float cubemapAreaElement(float u, float v) {
    return std::atan2(u * v, std::sqrt(u * u + v * v + 1.0f));
}

// Solid angle of texel (x, y) of a face. Texels at face corners are about 5 times smaller than at the center.
float cubemapTexelSolidAngle(int faceSize, int x, int y) {
    float u0 = x * 2.0f / faceSize - 1.0f;
    float u1 = (x + 1) * 2.0f / faceSize - 1.0f;
    float v0 = y * 2.0f / faceSize - 1.0f;
    float v1 = (y + 1) * 2.0f / faceSize - 1.0f;
    return cubemapAreaElement(u1, v1) - cubemapAreaElement(u0, v1) - cubemapAreaElement(u1, v0) + cubemapAreaElement(u0, v0);
}

// Every texel of the smaller level is the average radiance over its solid angle: the 4 texels it covers
// weighted by their solid angles, so the energy of the environment is preserved at every level.
// Each texel of the smaller level covers exactly 4 texels of the same face, so nothing crosses face edges.
std::vector<float> downsampleCubemap(const std::vector<float>& src, int srcFaceSize) {
    int dstFaceSize = srcFaceSize / 2;
    std::vector<float> weights(srcFaceSize * srcFaceSize);
    for (int y = 0; y < srcFaceSize; ++y) {
        for (int x = 0; x < srcFaceSize; ++x) {
            weights[y * srcFaceSize + x] = cubemapTexelSolidAngle(srcFaceSize, x, y);
        }
    }
    std::vector<float> dst(6 * dstFaceSize * dstFaceSize * 3);
    for (int face = 0; face < 6; ++face) {
        for (int y = 0; y < dstFaceSize; ++y) {
            for (int x = 0; x < dstFaceSize; ++x) {
                glm::vec3 sum(0.0f);
                float totalWeight = 0.0f;
                for (int sy = 2 * y; sy < 2 * y + 2; ++sy) {
                    for (int sx = 2 * x; sx < 2 * x + 2; ++sx) {
                        const float* p = &src[((face * srcFaceSize + sy) * srcFaceSize + sx) * 3];
                        float w = weights[sy * srcFaceSize + sx];
                        sum += w * glm::vec3(p[0], p[1], p[2]);
                        totalWeight += w;
                    }
                }
                glm::vec3 average = sum / totalWeight;
                float* d = &dst[((face * dstFaceSize + y) * dstFaceSize + x) * 3];
                d[0] = average.r;
                d[1] = average.g;
                d[2] = average.b;
            }
        }
    }
    return dst;
}

// Full mip chain down to 1x1 faces. faceSize must be a power of two.
std::vector<std::vector<float>> buildCubemapMipChain(std::vector<float> level0, int faceSize) {
    std::vector<std::vector<float>> mips;
    mips.push_back(std::move(level0));
    for (int size = faceSize; size > 1; size /= 2) {
        mips.push_back(downsampleCubemap(mips.back(), size));
    }
    return mips;
}

// layers[layer][mipLevel] holds RGB data of 6 faces. All layers must have the same base face size and mip count.
int saveCubemapsToKtx2(const std::vector<std::vector<std::vector<float>>>& layers, const char* filename, int baseFaceSize, bool isArray) {
    ktxTexture2* texture;
    KTX_error_code result;

    ktxTextureCreateInfo createInfo = {
        .vkFormat = VK_FORMAT_R32G32B32A32_SFLOAT,
        .baseWidth = static_cast<ktx_uint32_t>(baseFaceSize),
        .baseHeight = static_cast<ktx_uint32_t>(baseFaceSize),
        .baseDepth = 1,
        .numDimensions = 2,
        .numLevels = static_cast<ktx_uint32_t>(layers[0].size()),
        .numLayers = static_cast<ktx_uint32_t>(layers.size()),
        .numFaces = 6,
        .isArray = isArray,
        .generateMipmaps = false,
    };

    result = ktxTexture2_Create(
        &createInfo,
        KTX_TEXTURE_CREATE_ALLOC_STORAGE,
        &texture
    );
    if (result != KTX_SUCCESS) {
        std::cerr << "Failed to create KTX2 texture: " << ktxErrorString(result) << std::endl;
        return -1;
    }

    for (ktx_uint32_t layer = 0; layer < layers.size(); ++layer) {
        for (ktx_uint32_t mipLevel = 0; mipLevel < layers[layer].size(); ++mipLevel) {
            const std::vector<float>& mipData = layers[layer][mipLevel];
            int faceSize = std::max(baseFaceSize >> mipLevel, 1);

            // RGB -> RGBA
            auto rgbaData = std::make_unique<float[]>(4 * faceSize * faceSize);
            for (ktx_uint32_t face = 0; face < 6; ++face) {
                int srcOffset = face * faceSize * faceSize * 3;
                for (int pixel = 0; pixel < faceSize * faceSize; ++pixel) {
                    int srcIdx = srcOffset + pixel * 3;
                    int dstIdx = pixel * 4;
                    rgbaData[dstIdx + 0] = mipData[srcIdx + 0];
                    rgbaData[dstIdx + 1] = mipData[srcIdx + 1];
                    rgbaData[dstIdx + 2] = mipData[srcIdx + 2];
                    rgbaData[dstIdx + 3] = 1.0f;
                }

                ktx_size_t faceDataSize = 4 * sizeof(float) * faceSize * faceSize;
                result = ktxTexture_SetImageFromMemory(
                    ktxTexture(texture),
                    mipLevel,
                    layer,
                    face,
                    reinterpret_cast<ktx_uint8_t*>(rgbaData.get()),
                    faceDataSize
                );
                if (result != KTX_SUCCESS) {
                    std::cerr << "Failed to set image data for layer " << layer << ", mip " << mipLevel
                              << ", face " << face << ": " << ktxErrorString(result) << std::endl;
                    ktxTexture_Destroy(ktxTexture(texture));
                    return -1;
                }
            }
        }
    }

    result = ktxTexture_WriteToNamedFile(ktxTexture(texture), filename);
    if (result != KTX_SUCCESS) {
        std::cerr << "Failed to write KTX2 file: " << ktxErrorString(result) << std::endl;
        ktxTexture_Destroy(ktxTexture(texture));
        return -1;
    }

    ktxTexture_Destroy(ktxTexture(texture));
    return 0;
}

// Original radiance as a cubemap: level 0 is the panorama resampled to faceSize, then box-filtered mips down to 1x1.
// Used for the background, as roughness 0 of specular reflections and as the source for prefiltering.
struct CubemapMips {
    int faceSize; // of level 0
    std::vector<std::vector<float>> levels; // RGB data of 6 faces per mip level
};

CubemapMips createEnvironmentCubemap(const ImageData& panorama, int faceSize) {
    return {faceSize, buildCubemapMipChain(convertEquirectangularToCubemap(panorama, faceSize), faceSize)};
}

int saveEnvironmentCubemap(const CubemapMips& env, const char* outputFileName) {
    return saveCubemapsToKtx2({env.levels}, outputFileName, env.faceSize, false);
}

// Inverse of facePointToDirection: face and face coordinates u, v in [-1, 1]
void directionToFacePoint(glm::vec3 dir, int& face, float& u, float& v) {
    glm::vec3 a = glm::abs(dir);
    if (a.x >= a.y && a.x >= a.z) {
        face = dir.x > 0 ? POSITIVE_X : NEGATIVE_X;
        u = (dir.x > 0 ? -dir.z : dir.z) / a.x;
        v = -dir.y / a.x;
    } else if (a.y >= a.z) {
        face = dir.y > 0 ? POSITIVE_Y : NEGATIVE_Y;
        u = dir.x / a.y;
        v = (dir.y > 0 ? dir.z : -dir.z) / a.y;
    } else {
        face = dir.z > 0 ? POSITIVE_Z : NEGATIVE_Z;
        u = (dir.z > 0 ? dir.x : -dir.x) / a.z;
        v = -dir.y / a.z;
    }
}

// Bilinear without seams: texels beyond the face edge are taken from the neighbouring face
glm::vec3 sampleCubemapFace(const std::vector<float>& level, int faceSize, int face, float u, float v) {
    float x = (u + 1.0f) * 0.5f * faceSize - 0.5f; // [-0.5, faceSize - 0.5]
    float y = (v + 1.0f) * 0.5f * faceSize - 0.5f;
    int x0 = static_cast<int>(std::floor(x));
    int y0 = static_cast<int>(std::floor(y));
    float fx = x - x0;
    float fy = y - y0;
    auto at = [&](int tx, int ty) {
        int texelFace = face;
        if (tx < 0 || ty < 0 || tx >= faceSize || ty >= faceSize) {
            // Direction through the center of the texel beyond the edge lands on the neighbouring face
            float tu = (tx + 0.5f) * 2.0f / faceSize - 1.0f;
            float tv = (ty + 0.5f) * 2.0f / faceSize - 1.0f;
            directionToFacePoint(faceUVToDirection(static_cast<CubemapFace>(face), tu, tv), texelFace, tu, tv);
            tx = glm::clamp(static_cast<int>((tu + 1.0f) * 0.5f * faceSize), 0, faceSize - 1);
            ty = glm::clamp(static_cast<int>((tv + 1.0f) * 0.5f * faceSize), 0, faceSize - 1);
        }
        const float* p = &level[((texelFace * faceSize + ty) * faceSize + tx) * 3];
        return glm::vec3(p[0], p[1], p[2]);
    };
    return glm::mix(glm::mix(at(x0, y0), at(x0 + 1, y0), fx), glm::mix(at(x0, y0 + 1), at(x0 + 1, y0 + 1), fx), fy);
}

// Trilinear: bilinear within a face, linear between mip levels
glm::vec3 sampleCubemapLod(const CubemapMips& env, glm::vec3 dir, float lod) {
    int face;
    float u, v;
    directionToFacePoint(dir, face, u, v);
    int maxLevel = static_cast<int>(env.levels.size()) - 1;
    lod = glm::clamp(lod, 0.0f, static_cast<float>(maxLevel));
    int level0 = static_cast<int>(lod);
    int level1 = std::min(level0 + 1, maxLevel);
    float t = lod - level0;
    glm::vec3 color0 = sampleCubemapFace(env.levels[level0], std::max(env.faceSize >> level0, 1), face, u, v);
    if (t == 0.0f) return color0;
    glm::vec3 color1 = sampleCubemapFace(env.levels[level1], std::max(env.faceSize >> level1, 1), face, u, v);
    return glm::mix(color0, color1, t);
}

// Environment radiance convolved with the GGX lobe around `normal`, assuming view = normal = reflection direction.
// Monte Carlo with importance sampling: directions L are distributed like the lobe, weighted by NdotL.
// Filtered importance sampling (Krivanek and Colbert 2008, GPU Gems 3 chapter 20): sample k stands for
// the solid angle 1 / (sampleCount * pdf(L_k)) of the sphere, so it reads the environment averaged over
// about that solid angle (a mip level) instead of a single point. Bright small lights are then spread over
// the area between neighbouring samples instead of being hit or missed by single samples.
glm::vec3 prefilterGGX(const CubemapMips& env, glm::vec3 normal, float roughness, int sampleCount) {
    glm::vec3 up = std::abs(normal.z) < 0.999f ? glm::vec3(0, 0, 1) : glm::vec3(1, 0, 0);
    glm::vec3 tangent = glm::normalize(glm::cross(up, normal));
    glm::vec3 bitangent = glm::cross(normal, tangent);

    float alpha = roughness * roughness;
    float alpha2 = alpha * alpha;
    // Average solid angle of a texel of level 0
    float texelSolidAngle = 4.0f * M_PI / (6.0f * env.faceSize * env.faceSize);

    glm::vec3 color(0.0f);
    float totalWeight = 0.0f;
    for (int i = 0; i < sampleCount; ++i) {
        // Low-discrepancy sequence: the points cover the unit square evenly, unlike random numbers which clump and leave holes
        auto [xi1, xi2] = hammersley(i, sampleCount);

        // Half vector distributed by the GGX NDF D(H) * NdotH
        float phi = 2.0f * M_PI * xi1;
        float cosTheta = std::sqrt((1.0f - xi2) / (1.0f + (alpha2 - 1.0f) * xi2));
        float sinTheta = std::sqrt(1.0f - cosTheta * cosTheta);
        glm::vec3 H = sinTheta * std::cos(phi) * tangent + sinTheta * std::sin(phi) * bitangent + cosTheta * normal;
        glm::vec3 L = glm::normalize(2.0f * glm::dot(normal, H) * H - normal);

        float NdotL = glm::dot(normal, L);
        if (NdotL <= 0.0f) continue;

        // pdf(L) = D(H) * NdotH / (4 * VdotH), and with V = N: NdotH = VdotH, so pdf(L) = D(H) / 4
        float d = cosTheta * cosTheta * (alpha2 - 1.0f) + 1.0f;
        float D = alpha2 / (M_PI * d * d);
        float sampleSolidAngle = 4.0f / (sampleCount * D);
        // A texel of mip level k covers 4^k texels of level 0.
        // Bias +1 (from the paper): footprints of neighbouring samples overlap, otherwise a fixed sample pattern
        // images a bright small light as separate copies that form rings around it
        float lod = 0.5f * std::log2(sampleSolidAngle / texelSolidAngle) + 1.0f;

        color += sampleCubemapLod(env, L, lod) * NdotL;
        totalWeight += NdotL;
    }
    return totalWeight > 0.0f ? color / totalWeight : glm::vec3(0.0f);
}

std::vector<float> filterCubemapForRoughness(const CubemapMips& env, int faceSize, float roughness, int sampleCount) {
    std::vector<float> cubemapData(6 * faceSize * faceSize * 3);
    // Rows of all faces are processed in parallel
    parallelFor(6 * faceSize, [&](int row) {
        int face = row / faceSize;
        int y = row % faceSize;
        for (int x = 0; x < faceSize; ++x) {
            glm::vec3 dir = facePointToDirection(static_cast<CubemapFace>(face), faceSize, x, y);
            glm::vec3 filteredColor = prefilterGGX(env, dir, roughness, sampleCount);
            int pixelIndex = (face * faceSize * faceSize + y * faceSize + x) * 3;
            cubemapData[pixelIndex + 0] = filteredColor.r;
            cubemapData[pixelIndex + 1] = filteredColor.g;
            cubemapData[pixelIndex + 2] = filteredColor.b;
        }
    });
    return cubemapData;
}

// Cubemap array: layer i holds the environment prefiltered with GGX for roughness (i + 1) / layerCount.
// Every layer has its own box-filtered mip chain, so mip levels stay mip levels: the hardware selects them
// by the pixel footprint and can filter anisotropically, while roughness is selected by the layer index.
int prefilterSpecularCubemapArray(const CubemapMips& env, const char* outputFileName, int faceSize, int layerCount, int sampleCount) {
    std::vector<std::vector<std::vector<float>>> layers;
    for (int layer = 0; layer < layerCount; ++layer) {
        float roughness = static_cast<float>(layer + 1) / static_cast<float>(layerCount);
        std::vector<float> filtered = filterCubemapForRoughness(env, faceSize, roughness, sampleCount);
        layers.push_back(buildCubemapMipChain(std::move(filtered), faceSize));
    }
    return saveCubemapsToKtx2(layers, outputFileName, faceSize, true);
}
