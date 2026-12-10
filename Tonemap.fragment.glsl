#version 450
#extension GL_GOOGLE_include_directive : require

#include "PreExposure.glsl"

layout(set = 1, binding = 0) uniform sampler2D radianceTexture;
layout(set = 1, binding = 1) uniform sampler2D bloomTexture; // sum of bloomLevelCount blurs, half resolution
#ifdef MULTISAMPLED
layout(set = 1, binding = 2) uniform sampler2DMS radianceSamples; // MSAA samples of the radiance
#endif
layout(location = 0) out vec4 outColor;

layout(push_constant) uniform PushConstants {
    int tonemapOperator; // 0 = No tone mapping, 1 = Reinhard, 2 = Uncharted2, 3 = ACES, 4 = Hejl, 5 = PBR Neutral, 6 = AgX
    float exposure;
    float reinhardWhitePoint;
    float bloomFraction; // fraction of light scattered by the optics
    int bloomLevelCount;
    int bloomOnly; // debug: show only the scattered light
    float displayHeadroom; // brightest displayable value relative to SDR white, 1 for SDR output
    int resolveAfterTonemapping; // with MSAA or supersampling
    float renderScale; // rendered pixels per displayed pixel along each axis: > 1 supersampling, < 1 upscaling
    float filterRadius; // pixel filter, in displayed pixels: 0 = box over the pixel, else Blackman-Harris of this radius
} pc;

vec3 TonemapReinhard(vec3 color, float whitePoint)
{
    return color / (color + vec3(whitePoint));
}

vec3 TonemapFilmicUncharted2(vec3 color)
{
    const float A = 0.15;
    const float B = 0.50;
    const float C = 0.10;
    const float D = 0.20;
    const float E = 0.02;
    const float F = 0.30;
    const float W = 11.2; // white point for normalization
    const float exposureBias = 2.0; // part of the original curve (Hable 2010)
    color *= exposureBias;

    vec3 curr = ((color * (A * color + C * B) + D * E) / 
                (color * (A * color + B) + D * F)) - E / F;

    vec3 whiteScale = ((vec3(W) * (A * vec3(W) + C * B) + D * E) / 
                      (vec3(W) * (A * vec3(W) + B) + D * F)) - E / F;

    return curr / whiteScale;
}

vec3 TonemapACES(vec3 color)
{
    const float a = 2.51;
    const float b = 0.03;
    const float c = 2.43;
    const float d = 0.59;
    const float e = 0.14;

    return clamp((color * (a * color + b)) / (color * (c * color + d) + e), 0.0, 1.0);
}

// The curve of Hejl and Burgess-Dawson includes the 1 / 2.2 display gamma: its output is decoded back to linear,
// the swapchain image is linear
vec3 TonemapHejl(vec3 color)
{
    color = max(vec3(0.0), color - 0.004);
    vec3 gammaEncoded = (color * (6.2 * color + 0.5)) / (color * (6.2 * color + 1.7) + 0.06);
    return pow(gammaEncoded, vec3(2.2));
}

// Khronos PBR Neutral (2024, github.com/KhronosGroup/ToneMapping): keeps colors as they are below the shoulder
// and compresses and desaturates only the highlights, for faithful base colors. Linear Rec.709 in and out.
// With the peak at H instead of 1: the small toe (offset) stays in SDR units, the shoulder is stretched to H.
vec3 TonemapPbrNeutral(vec3 color, float H)
{
    const float startCompression = 0.8 - 0.04;
    const float desaturation = 0.15;

    float x = min(color.r, min(color.g, color.b));
    float offset = x < 0.08 ? x - 6.25 * x * x : 0.04;
    color -= offset;

    color /= H;
    float peak = max(color.r, max(color.g, color.b));
    if (peak < startCompression) {
        return color * H;
    }
    const float d = 1.0 - startCompression;
    float newPeak = 1.0 - d * d / (peak + d - startCompression);
    color *= newPeak / peak;

    float g = 1.0 - 1.0 / (desaturation * (peak - newPeak) + 1.0);
    return mix(color, vec3(newPeak), g) * H;
}

// AgX (Troy Sobotka, default view transform of Blender since 4.0): log encoding and a sigmoid applied in a gamut
// "inset" towards white, so that very bright saturated colors go to white without skewing their hue.
// Minimal implementation with a polynomial fit of the sigmoid by Benjamin Wrensch. Linear Rec.709 in and out.
vec3 agxDefaultContrastApprox(vec3 x)
{
    vec3 x2 = x * x;
    vec3 x4 = x2 * x2;
    return 15.5 * x4 * x2
        - 40.14 * x4 * x
        + 31.96 * x4
        - 6.868 * x2 * x
        + 0.4298 * x2
        + 0.1191 * x
        - 0.00232;
}

vec3 TonemapAgX(vec3 color)
{
    const mat3 inset = mat3(
        0.842479062253094, 0.0423282422610123, 0.0423756549057051,
        0.0784335999999992, 0.878468636469772, 0.0784336,
        0.0792237451477643, 0.0791661274605434, 0.879142973793104);
    const mat3 outset = mat3(
        1.19687900512017, -0.0528968517574562, -0.0529716355144438,
        -0.0980208811401368, 1.15190312990417, -0.0980434501171241,
        -0.0990297440797205, -0.0989611768448433, 1.15107367264116);
    const float minEv = -12.47393;
    const float maxEv = 4.026069;

    color = inset * color;
    color = clamp(log2(max(color, vec3(1e-10))), minEv, maxEv);
    color = (color - minEv) / (maxEv - minEv);
    color = agxDefaultContrastApprox(color);
    color = outset * color;
    // The sigmoid outputs display encoded values (gamma 2.2), the swapchain image is linear
    return pow(max(color, vec3(0.0)), vec3(2.2));
}

// Radiance as the display shows it: scattered light added, exposed, tonemapped into the headroom of the display
vec3 displayValue(vec3 radiance, vec3 scattered) {
    if (pc.bloomFraction > 0.0) {
        // Scattering redistributes light: energy is preserved
        radiance = pc.bloomOnly != 0 ? pc.bloomFraction * scattered : mix(radiance, scattered, pc.bloomFraction);
    }
    radiance *= pc.exposure / preExposure; // the images store radiance times preExposure

    // The operators are SDR curves T mapping [0, inf) into [0, 1]. For an HDR display with headroom H they are stretched
    // along both axes: H * T(x / H) reaches H instead of 1, and keeps the slope near black, so curves without a toe
    // (Reinhard) leave the mid-tones almost as they are when H is large.
    float H = pc.displayHeadroom;
    vec3 x = radiance / H;
    switch (pc.tonemapOperator) {
        case 1: return H * TonemapReinhard(x, pc.reinhardWhitePoint);
        case 2: return H * TonemapFilmicUncharted2(x);
        case 3: return H * TonemapACES(x);
        case 4: return H * TonemapHejl(x);
        case 5: return TonemapPbrNeutral(radiance, H);
        case 6: return H * TonemapAgX(x);
        default: return min(radiance, vec3(H)); // No tone mapping: the display clips at its headroom
    }
}

// Position of a sample inside its pixel: the standard sample locations of Vulkan (standardSampleLocations)
vec2 samplePosition(int index, int count) {
    if (count == 2) {
        const vec2 positions[2] = vec2[](vec2(0.75, 0.75), vec2(0.25, 0.25));
        return positions[index];
    }
    if (count == 4) {
        const vec2 positions[4] = vec2[](vec2(0.375, 0.125), vec2(0.875, 0.375), vec2(0.125, 0.625), vec2(0.625, 0.875));
        return positions[index];
    }
    if (count == 8) {
        const vec2 positions[8] = vec2[](
            vec2(0.5625, 0.3125), vec2(0.4375, 0.6875), vec2(0.8125, 0.5625), vec2(0.3125, 0.1875),
            vec2(0.1875, 0.8125), vec2(0.0625, 0.4375), vec2(0.6875, 0.9375), vec2(0.9375, 0.0625));
        return positions[index];
    }
    return vec2(0.5);
}

// Blackman-Harris window over [-radius, radius]
float blackmanHarris(float x, float radius) {
    if (abs(x) >= radius) return 0.0;
    float t = 6.28318531 * (x + radius) / (2.0 * radius);
    return 0.35875 - 0.48829 * cos(t) + 0.14128 * cos(2.0 * t) - 0.01168 * cos(3.0 * t);
}

// Pixel filter: every sample of the neighbourhood weighted by its distance to the center of the displayed pixel.
// The box over the pixel lets through the detail finer than a pixel (its spectrum, sinc, has side lobes of -13 dB),
// which then aliases: a thin bright detail jumps from pixel to pixel as it moves. Blackman-Harris falls to zero
// smoothly and has almost no side lobes: of radius 1 it is as sharp as the box below the Nyquist frequency
// and lets through far less above it
vec3 filteredDisplayValue(vec3 scattered) {
    vec2 center = gl_FragCoord.xy; // displayed pixels
    float radius = pc.filterRadius;
    ivec2 renderSize = textureSize(radianceTexture, 0);
    ivec2 first = max(ivec2(floor((center - radius) * pc.renderScale)), ivec2(0));
    ivec2 last = min(ivec2(ceil((center + radius) * pc.renderScale)), renderSize); // exclusive
#ifdef MULTISAMPLED
    int sampleCount = textureSamples(radianceSamples);
#else
    int sampleCount = 1;
#endif
    vec3 sum = vec3(0.0);
    float weightSum = 0.0;
    for (int y = first.y; y < last.y; ++y) {
        for (int x = first.x; x < last.x; ++x) {
            for (int i = 0; i < sampleCount; ++i) {
                vec2 position = (vec2(x, y) + samplePosition(i, sampleCount)) / pc.renderScale;
                vec2 d = position - center;
                float weight = blackmanHarris(d.x, radius) * blackmanHarris(d.y, radius);
                if (weight <= 0.0) continue;
#ifdef MULTISAMPLED
                vec3 radiance = texelFetch(radianceSamples, ivec2(x, y), i).rgb;
#else
                vec3 radiance = texelFetch(radianceTexture, ivec2(x, y), 0).rgb;
#endif
                sum += weight * (pc.resolveAfterTonemapping != 0 ? displayValue(radiance, scattered) : radiance);
                weightSum += weight;
            }
        }
    }
    sum /= max(weightSum, 1e-8);
    return pc.resolveAfterTonemapping != 0 ? sum : displayValue(sum, scattered);
}

void main() {
    vec3 scattered = vec3(0.0);
    if (pc.bloomFraction > 0.0) {
        vec2 uv = gl_FragCoord.xy * pc.renderScale / vec2(textureSize(radianceTexture, 0));
        scattered = texture(bloomTexture, uv).rgb / float(pc.bloomLevelCount);
    }

    if (pc.filterRadius > 0.0) {
        outColor = vec4(filteredDisplayValue(scattered), 1.0);
        return;
    }

    // Box filter. Rendered pixels under this displayed pixel: a block of renderScale x renderScale when supersampling,
    // the one rendered pixel it lies in when rendering at a lower resolution
    vec2 pixel = floor(gl_FragCoord.xy);
    ivec2 first = ivec2(floor(pixel * pc.renderScale));
    ivec2 last = max(ivec2(ceil((pixel + 1.0) * pc.renderScale)), first + 1); // exclusive

    // Antialiasing averages what the display shows over the pixel, so the samples are resolved after the nonlinear
    // tonemapping curve and the clipping of the display. In a linear average one very bright sample at an edge
    // saturates the whole pixel.
    vec3 sum = vec3(0.0);
    float count = 0.0;
    if (pc.resolveAfterTonemapping != 0) {
        for (int y = first.y; y < last.y; ++y) {
            for (int x = first.x; x < last.x; ++x) {
#ifdef MULTISAMPLED
                int sampleCount = textureSamples(radianceSamples);
                for (int i = 0; i < sampleCount; ++i) {
                    sum += displayValue(texelFetch(radianceSamples, ivec2(x, y), i).rgb, scattered);
                }
                count += float(sampleCount);
#else
                sum += displayValue(texelFetch(radianceTexture, ivec2(x, y), 0).rgb, scattered);
                count += 1.0;
#endif
            }
        }
        outColor = vec4(sum / count, 1.0);
        return;
    }

    // Resolved linearly (average of the samples, what bloom uses), tonemapped once
    for (int y = first.y; y < last.y; ++y) {
        for (int x = first.x; x < last.x; ++x) {
            sum += texelFetch(radianceTexture, ivec2(x, y), 0).rgb;
            count += 1.0;
        }
    }
    outColor = vec4(displayValue(sum / count, scattered), 1.0);
}
