#version 450

layout(set = 1, binding = 0) uniform sampler2D radianceTexture;
layout(set = 1, binding = 1) uniform sampler2D bloomTexture; // sum of bloomLevelCount blurs, half resolution
layout(location = 0) out vec4 outColor;

layout(push_constant) uniform PushConstants {
    int tonemapOperator; // 0 = No tone mapping, 1 = Reinhard, 2 = Uncharted2, 3 = ACES, 4 = Hejl
    float exposure;
    float reinhardWhitePoint;
    float bloomFraction; // fraction of light scattered by the optics
    int bloomLevelCount;
    int bloomOnly; // debug: show only the scattered light
    float displayHeadroom; // brightest displayable value relative to SDR white, 1 for SDR output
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

void main() {
    vec3 radiance = texelFetch(radianceTexture, ivec2(gl_FragCoord.xy), 0).rgb;
    if (pc.bloomFraction > 0.0) {
        // Scattering redistributes light: energy is preserved
        vec2 uv = gl_FragCoord.xy / vec2(textureSize(radianceTexture, 0));
        vec3 scattered = texture(bloomTexture, uv).rgb / float(pc.bloomLevelCount);
        radiance = pc.bloomOnly != 0 ? pc.bloomFraction * scattered : mix(radiance, scattered, pc.bloomFraction);
    }
    radiance *= pc.exposure;

    // The operators are SDR curves T mapping [0, inf) into [0, 1]. For an HDR display with headroom H they are stretched
    // along both axes: H * T(x / H) reaches H instead of 1, and keeps the slope near black, so curves without a toe
    // (Reinhard) leave the mid-tones almost as they are when H is large.
    float H = pc.displayHeadroom;
    vec3 x = radiance / H;
    vec3 toneMapped;

    switch (pc.tonemapOperator) {
        case 1:
            toneMapped = H * TonemapReinhard(x, pc.reinhardWhitePoint);
            break;
        case 2:
            toneMapped = H * TonemapFilmicUncharted2(x);
            break;
        case 3:
            toneMapped = H * TonemapACES(x);
            break;
        case 4:
            toneMapped = H * TonemapHejl(x);
            break;
        case 0:
        default:
            toneMapped = min(radiance, vec3(H)); // No tone mapping: the display clips at its headroom
    }

    outColor = vec4(toneMapped, 1.0);
}
