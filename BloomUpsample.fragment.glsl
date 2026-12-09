#version 450

// Upsampling by 2 with a 3x3 tent filter (bilinear taps), the result is added to the target level by blending.

layout(set = 0, binding = 0) uniform sampler2D source;
layout(push_constant) uniform PushConstants {
    vec2 outputSize;
} pc;

layout(location = 0) out vec4 outColor;

void main() {
    vec2 uv = gl_FragCoord.xy / pc.outputSize;
    vec2 t = 1.0 / pc.outputSize;

    vec3 result = texture(source, uv).rgb * 4.0;
    result += texture(source, uv + t * vec2(-1.0,  0.0)).rgb * 2.0;
    result += texture(source, uv + t * vec2( 1.0,  0.0)).rgb * 2.0;
    result += texture(source, uv + t * vec2( 0.0, -1.0)).rgb * 2.0;
    result += texture(source, uv + t * vec2( 0.0,  1.0)).rgb * 2.0;
    result += texture(source, uv + t * vec2(-1.0, -1.0)).rgb;
    result += texture(source, uv + t * vec2( 1.0, -1.0)).rgb;
    result += texture(source, uv + t * vec2(-1.0,  1.0)).rgb;
    result += texture(source, uv + t * vec2( 1.0,  1.0)).rgb;

    // Weights sum to 16: energy is preserved
    outColor = vec4(result / 16.0, 1.0);
}
