#include <bit>
#include <filesystem>
#include <fstream>
#include <vector>
#include <format>
#include <fkYAML.hpp>
#include "FileFunctions.h"
#include "CubemapFunctions.h"
#include "SunExtraction.h"
#include "BRDF.h"

void saveSunDataToFile(ExtractedSunData const& sunData, const char* fileName) {
    std::ofstream ofs(fileName);
    ofs << std::fixed << std::setprecision(6);

    ofs << "dir: [";
    ofs << sunData.dir.x << ", ";
    ofs << sunData.dir.y << ", ";
    ofs << sunData.dir.z << "]";
    ofs << std::endl;

    ofs << "radiance: [";
    ofs << sunData.radiance.r << ", ";
    ofs << sunData.radiance.g << ", ";
    ofs << sunData.radiance.b << "]";
    ofs << std::endl;

    ofs << "solidAngle: " << std::scientific << sunData.solidAngle;
}

int processEnvmap(const std::filesystem::path& assetPath, fkyaml::node const& yaml, const std::string& outDir) {
    bool extractSun = yaml.contains("extractSun") ? yaml["extractSun"].as_bool() : false;
    int specularSampleCount = yaml.contains("specularSampleCount") ? yaml["specularSampleCount"].as_int() : 256;
    int specularLayerCount = yaml.contains("specularLayerCount") ? yaml["specularLayerCount"].as_int() : 8;
    int specularFaceSize = yaml.contains("specularFaceSize") ? yaml["specularFaceSize"].as_int() : 256;
    const std::filesystem::path inputFileName = assetPath.string().substr(0, assetPath.string().size() - std::string(".asset.yaml").size());
    ImageData imageData = loadImage(inputFileName);

    // An equirectangular panorama has width / 4 pixels per 90 degrees (one cube face) at the equator
    int faceSize = yaml.contains("faceSize")
        ? yaml["faceSize"].as_int()
        : static_cast<int>(std::bit_floor(static_cast<uint32_t>(imageData.width / 4)));
    if (!std::has_single_bit(static_cast<uint32_t>(faceSize)) || !std::has_single_bit(static_cast<uint32_t>(specularFaceSize))) {
        std::cout << "Face sizes must be powers of two: faceSize " << faceSize << ", specularFaceSize " << specularFaceSize << std::endl;
        return -1;
    }

    if (extractSun) {
        // Angular radius of the Sun seen from the Earth, degrees
        float sunRadius = yaml.contains("sunRadius") ? yaml["sunRadius"].as_float() : 0.267f;
        // Radius around the sun cut out of the panorama, degrees: the disk of the sun blurred by the camera
        float sunExtractionRadius = yaml.contains("sunExtractionRadius") ? yaml["sunExtractionRadius"].as_float() : 0.5f;
        float sunSolidAngle = 2 * M_PI * (1 - std::cos(glm::radians(sunRadius)));
        ExtractedSunData sunData = extractSunFromEquirectangularPanorama(imageData, sunSolidAngle, glm::radians(sunExtractionRadius));
        if (sunData.error) {
            std::cout << "Failed to extract sun: " << sunData.error << std::endl;
            return -1;
        }
        std::string sunDataFileName = std::string(outDir / inputFileName.stem()) + ".sun.yaml";
        saveSunDataToFile(sunData, sunDataFileName.c_str());
    }

    std::string outputFileName = std::string(outDir / inputFileName.stem()) + ".ktx2";
    CubemapMips env = createEnvironmentCubemap(imageData, faceSize);
    if (saveEnvironmentCubemap(env, outputFileName.c_str()) != 0) {
        return -1;
    }

    std::string specularFileName = std::string(outDir / inputFileName.stem()) + ".specular.ktx2";
    if (prefilterSpecularCubemapArray(env, specularFileName.c_str(), specularFaceSize, specularLayerCount, specularSampleCount) != 0) {
        return -1;
    }

    std::string diffuseShFileName = std::string(outDir / inputFileName.stem()) + ".sh.txt";
    if (calculateDiffuseSphericalHarmonics(imageData, diffuseShFileName.c_str()) != 0) {
        return -1;
    }

    return 0;
}

int processDfgLut(
    [[maybe_unused]] const std::filesystem::path& assetPath,
    fkyaml::node const& yaml,
    const std::string& outDir
) {
    uint32_t size = yaml["size"].as_int();
    uint32_t numSamples = yaml["numSamples"].as_int();
    std::vector<float> lutData = generateDFGLookupTable(size, numSamples);
    return generate2DLookupTableToFile(lutData, size, (outDir + "/dfg.ktx2").c_str());
}

int processAsset(const std::filesystem::path& assetPath, const std::string& outDir) {
    auto assetYaml = loadYaml(assetPath.c_str());
    std::string assetType = assetYaml["type"].as_str();

    if (assetType == "envmap") return processEnvmap(assetPath, assetYaml, outDir);
    if (assetType == "dfgLut") return processDfgLut(assetPath, assetYaml, outDir);

    std::cout << "Unknown asset type: " << assetType << std::endl;
    return -1;
}

int main() {
    std::string assetsDir = "assets";
    std::string outDir = "build";
    int failureCount = 0;

    for (auto const& dirEntry : std::filesystem::recursive_directory_iterator(assetsDir)) {
        std::filesystem::path filePath = dirEntry.path();
        if (filePath.string().ends_with(".asset.yaml")) {
            std::cout << filePath.string() << std::endl;
            if (processAsset(filePath, outDir) != 0) {
                failureCount++;
                std::cout << " FAILED" << std::endl;
            }
        }
    }
    if (failureCount) {
        std::cerr << "Failures: " << failureCount << std::endl;
    } else {
        std::cout << "No failures" << std::endl;
    }
    return failureCount == 0 ? 0 : 1;
}
