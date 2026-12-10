#version 450
#extension GL_GOOGLE_include_directive : require

#include "PreExposure.glsl"

layout(location = 0) in vec3 inTexCoord;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 2) uniform samplerCube env;

layout(set = 0, binding = 4) uniform Sun {
    vec3 sunDir; // direction of the sun light, not direction to the sun
    float _sunPadding1;
    vec3 sunRadiance;
    float _sunPadding2;
    float sunSolidAngle;
    vec3 _sunPadding3;
};

const float PI = 3.14159265359;

void main() {
    vec3 color = texture(env, inTexCoord).rgb;

    // The sun was cut out of the panorama into the analytic light (SunExtraction.h): put its disk back,
    // so that it is visible and scatters (bloom) when looking at it directly.
    // A disk of solid angle Ω = 2π(1 - cos θ) has angular radius θ: cos θ = 1 - Ω / 2π
    float cosSunRadius = 1.0 - sunSolidAngle / (2.0 * PI);
    if (dot(normalize(inTexCoord), -sunDir) > cosSunRadius) {
        color += sunRadiance;
    }

    outColor = vec4(storedRadiance(color), 1.0);
}
