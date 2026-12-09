#version 450

// Downsampling by 2 with the 13-tap filter of Jimenez 2014: a weighted sum of 5 overlapping 4x4 boxes
// (bilinear taps), smoother than a single 2x2 box, which would make small bright spots flicker
// as they move between texels.

layout(set = 0, binding = 0) uniform sampler2D source;
layout(push_constant) uniform PushConstants {
    vec2 outputSize;
} pc;

layout(location = 0) out vec4 outColor;

void main() {
    vec2 uv = gl_FragCoord.xy / pc.outputSize;
    vec2 t = 1.0 / vec2(textureSize(source, 0));

    vec3 a = texture(source, uv + t * vec2(-2.0, -2.0)).rgb;
    vec3 b = texture(source, uv + t * vec2( 0.0, -2.0)).rgb;
    vec3 c = texture(source, uv + t * vec2( 2.0, -2.0)).rgb;
    vec3 d = texture(source, uv + t * vec2(-2.0,  0.0)).rgb;
    vec3 e = texture(source, uv).rgb;
    vec3 f = texture(source, uv + t * vec2( 2.0,  0.0)).rgb;
    vec3 g = texture(source, uv + t * vec2(-2.0,  2.0)).rgb;
    vec3 h = texture(source, uv + t * vec2( 0.0,  2.0)).rgb;
    vec3 i = texture(source, uv + t * vec2( 2.0,  2.0)).rgb;
    vec3 j = texture(source, uv + t * vec2(-1.0, -1.0)).rgb;
    vec3 k = texture(source, uv + t * vec2( 1.0, -1.0)).rgb;
    vec3 l = texture(source, uv + t * vec2(-1.0,  1.0)).rgb;
    vec3 m = texture(source, uv + t * vec2( 1.0,  1.0)).rgb;

    // Weights sum to 1: energy is preserved
    vec3 result = e * 0.125
        + (a + c + g + i) * 0.03125
        + (b + d + f + h) * 0.0625
        + (j + k + l + m) * 0.125;

    outColor = vec4(result, 1.0);
}
