#version 450
#extension GL_GOOGLE_include_directive : require

#include "PreExposure.glsl"

// MSAA, one invocation per pixel: interpolate inside the covered part of the pixel (centroid),
// the pixel center can lie outside the triangle and extrapolate attributes.
// SSAA, one invocation per sample (SAMPLE_SHADING variant): interpolate at the sample position.
#ifdef SAMPLE_SHADING
#define INTERPOLATION sample
#else
#define INTERPOLATION centroid
#endif
layout(location = 0) INTERPOLATION in vec3 fragPosition;
layout(location = 1) INTERPOLATION in vec3 fragNormal;
layout(location = 2) in vec3 fragColor;
layout(location = 3) INTERPOLATION in vec2 fragUV;
layout(location = 4) in vec3 cameraPos;
layout(location = 5) INTERPOLATION in vec4 clipPosition; // debug only

layout(location = 0) out vec4 outColor;

struct Light {
    vec3 pos;
    float _padding1;
    vec3 diffuseFactor;
    float _padding2;
};

layout(set = 0, binding = 1) uniform LightBlock {
    Light lights[8];
    int lightCount;
    int debugView; // RenderingConfig::DebugView
};
layout(set = 0, binding = 2) uniform samplerCube env;
layout(set = 0, binding = 4) uniform Sun {
    vec3 sunDir;
    float _sunPadding1;
    vec3 sunRadiance;
    float _sunPadding2;
    float sunSolidAngle;
    vec3 _sunPadding3;
};
layout(set = 0, binding = 5) uniform sampler2D dfgLut;
layout(set = 0, binding = 6) uniform samplerCubeArray envSpecular;

layout(set = 1, binding = 0) uniform sampler2D baseColorTexture;
layout(set = 1, binding = 1) uniform sampler2D roughnessTexture;
layout(set = 1, binding = 2) uniform MaterialProps {
    vec3 baseColorFactor;
    float _padding1;
    vec3 emitFactor;
    float _padding2;
    float roughnessFactor;
    float metallicFactor;
};

layout(set = 0, binding = 3) uniform SphericalHarmonicsUBO {
    vec4 coeffs[9]; // vec4 = RGB + padding
} lambertianSH;

vec3 evaluateSH(vec3 dir, vec4 sh[9]) {
    // SH evaluation for 2nd order (L = 2) spherical harmonics

    float x = dir.x;
    float y = dir.y;
    float z = dir.z;
    float x2 = x * x;
    float y2 = y * y;
    float z2 = z * z;
    
    // Evaluate spherical harmonics basis functions
    vec3 result = vec3(0);
    result += sh[0].rgb * 0.282095;                  // L = 0, m = 0
    result += sh[1].rgb * 0.488603 * y;              // L = 1, m = -1
    result += sh[2].rgb * 0.488603 * z;              // L = 1, m = 0
    result += sh[3].rgb * 0.488603 * x;              // L = 1, m = 1
    result += sh[4].rgb * 1.092548 * (x * y);        // L = 2, m = -2
    result += sh[5].rgb * 1.092548 * (y * z);        // L = 2, m = -1
    result += sh[6].rgb * 0.315392 * (3 * z2 - 1.0); // L = 2, m = 0
    result += sh[7].rgb * 1.092548 * (x * z);        // L = 2, m = 1
    result += sh[8].rgb * 0.546274 * (x2 - y2);      // L = 2, m = 2
    
    return max(result, vec3(0.0));
}

vec3 lambertianReflectedRadiance(vec3 normal) {
    return evaluateSH(normal, lambertianSH.coeffs);
}

vec3 fresnelSchlick(float cosTheta, vec3 F0) {
    return F0 + (1.0 - F0) * pow(1.0 - cosTheta, 5.0);
}

float distributionGGX(vec3 N, vec3 H, float roughness) {
    float a = roughness * roughness;
    float a2 = a * a;
    float NdotH = max(dot(N, H), 0.0);
    float NdotH2 = NdotH * NdotH;

    float denom = NdotH2 * (a2 - 1.0) + 1.0;
    return a2 / (3.14159 * denom * denom);
}

float geometrySchlickGGX(float NdotV, float roughness) {
    float r = roughness + 1.0;
    float k = (r * r) / 8.0;
    return NdotV / (NdotV * (1.0 - k) + k);
}

float geometrySmith(vec3 N, vec3 V, vec3 L, float roughness) {
    float NdotV = max(dot(N, V), 0.0);
    float NdotL = max(dot(N, L), 0.0);
    return geometrySchlickGGX(NdotV, roughness) * geometrySchlickGGX(NdotL, roughness);
}

// Prefiltered environment radiance reflected in direction R for the given roughness.
// Roughness axis: env is roughness 0 (original radiance), envSpecular layer i is GGX-prefiltered roughness (i + 1) / layerCount,
// neighbouring roughness levels are blended linearly.
// Pixel footprint axis: every texture has its own box-filtered mip chain, so the hardware selects the mip level
// and filters anisotropically from the derivatives of R (the footprint of the pixel in reflected directions).
vec3 sampleSpecularEnvironment(vec3 R, vec3 dRdx, vec3 dRdy, float roughness) {
    float layerCount = float(textureSize(envSpecular, 0).z);
    float level = clamp(roughness, 0.0, 1.0) * layerCount; // 0 = env, k = envSpecular layer k - 1
    float lowLevel = min(floor(level), layerCount - 1.0);
    float t = level - lowLevel;

    vec3 original = textureGrad(env, R, dRdx, dRdy).rgb;
    vec3 lowLayer = textureGrad(envSpecular, vec4(R, max(lowLevel - 1.0, 0.0)), dRdx, dRdy).rgb;
    vec3 highLayer = textureGrad(envSpecular, vec4(R, lowLevel), dRdx, dRdy).rgb;
    vec3 low = lowLevel == 0.0 ? original : lowLayer;
    return mix(low, highLayer, t);
}

void main() {
    vec3 baseColor = texture(baseColorTexture, fragUV).rgb * baseColorFactor;
    float roughness = texture(roughnessTexture, fragUV).r * roughnessFactor;
    float metallic = metallicFactor;

    vec3 F0 = mix(vec3(0.04), baseColor, metallic);
    vec3 albedo = baseColor * (1.0 - metallic);

    vec3 N = normalize(fragNormal);
    vec3 V = normalize(cameraPos - fragPosition);

    // Near a silhouette the interpolated normal can face away from the viewer: the triangle is front-facing,
    // but its vertices lie behind the silhouette of the smooth surface their normals sample.
    // Then R = 2 (N.V) N - V turns behind the object and reflects what the object hides (bright dots on silhouettes).
    // Visible points of a smooth surface have N.V >= 0, and N.V = 0 on its silhouette: project the normal onto
    // the plane perpendicular to V, so R = -V continues the view ray and reflects what is seen right next to the silhouette
    float interpolatedCosNV = dot(N, V);
    if (interpolatedCosNV < 0.0) {
        N = normalize(N - interpolatedCosNV * V);
    }

    vec3 R = reflect(-V, N);
    float NdotV = clamp(dot(N, V), 0.001, 1.0);

    // Footprint of the pixel in reflected directions. Towards a silhouette the normal turns faster and faster,
    // the derivatives of R grow without bound, and a filter centered on R reaches past -V, into directions the object
    // itself hides from the viewer (bright dots and a dark line along silhouettes, from what is behind it).
    // R = (1 - 2 (N.V)^2) (-V) + 2 (N.V) N_perp lies 2 asin(N.V) away from -V, and the visible points of a smooth surface
    // (N.V >= 0) reflect on that side of -V only: the footprint is limited to this angular distance
    vec3 dRdx = dFdx(R);
    vec3 dRdy = dFdy(R);
    float silhouetteDistance = 2.0 * asin(clamp(dot(N, V), 0.0, 1.0));
    float footprint = max(length(dRdx), length(dRdy));
    float footprintScale = min(1.0, silhouetteDistance / max(footprint, 1e-8));
    dRdx *= footprintScale;
    dRdy *= footprintScale;

    vec3 result = vec3(0);

    // Direct sun light
    if (sunRadiance.r > 0) {
        vec3 L = -sunDir;
        vec3 H = normalize(L + V);
        float NdotL = max(dot(N, L), 0.0);
        float HdotV = max(dot(H, V), 0.0);

        // Cook-Torrance BRDF
        float NDF = distributionGGX(N, H, roughness);
        float G = geometrySmith(N, V, L, roughness);
        vec3 F = fresnelSchlick(HdotV, F0);

        // Specular component
        vec3 specular = NDF * G * F / (4.0 * NdotV * NdotL + 0.001);

        // Diffuse component
        vec3 kD = 1.0 - F;
        vec3 diffuse = kD * (albedo / 3.14159) * NdotL;

        // Combine with light
        vec3 sunIrradiance = sunRadiance * sunSolidAngle;
        result += (diffuse + specular) * sunIrradiance * NdotL;
    }

    // Ambient
    {
        // Split sum: the LUT integrates the lobe with Schlick's Fresnel F = F0 (1 - Fc) + Fc split into
        // A = integral of (1 - Fc) and B = integral of Fc, so the directional albedo of the lobe is F0 * A + B.
        // The Fresnel of the view angle is already inside the integral: multiplying A by it counts the grazing increase twice
        vec2 dfg = texture(dfgLut, vec2(sqrt(NdotV), roughness)).rg;
        vec3 specularAlbedo = F0 * dfg.x + dfg.y;

        // Specular component
        vec3 envColor = sampleSpecularEnvironment(R, dRdx, dRdy, roughness);
        result += envColor * specularAlbedo;

        // Diffuse component: the energy not reflected by the specular lobe enters the surface
        vec3 diffusedRadiance = lambertianReflectedRadiance(N);
        result += (1.0 - specularAlbedo) * diffusedRadiance * albedo;
    }

    result += emitFactor;

    if (debugView == 1) {
        // Where the fragment shader runs: gl_FragCoord is the pixel center when shading once per pixel (black),
        // and the sample position when shading per sample (gray after resolve)
        vec2 offset = fract(gl_FragCoord.xy) - 0.5;
        result = vec3(dot(offset, offset) * 4.0);
    } else if (debugView == 2) {
        // Interpolated normals facing away from the camera (before the correction above) are magenta
        result = interpolatedCosNV < 0.0 ? vec3(1.0, 0.0, 1.0) : vec3(0.1 + 0.4 * interpolatedCosNV);
    } else if (debugView == 3) {
        // Where inputs are interpolated: stripes finer than a pixel computed from an interpolated input.
        // Interpolated once per pixel (MSAA) they alias into moire, interpolated per sample (SSAA) they average towards gray.
        vec2 ndc = clipPosition.xy / clipPosition.w;
        result = vec3(step(0.5, fract(dot(ndc, vec2(0.8, 0.6)) * 2000.0)));
    } else if (debugView == 4) {
        // Mip level of the environment along the longer derivative of R (as trilinear filtering selects it):
        // black is the full resolution, white the coarsest level (the average of a whole cube face).
        // A cube face spans [-1, 1], so near its center one radian is half a face
        float maxLevel = float(textureQueryLevels(env) - 1);
        float texels = max(length(dRdx), length(dRdy)) * 0.5 * float(textureSize(env, 0).x);
        result = vec3(clamp(log2(max(texels, 1e-6)), 0.0, maxLevel) / maxLevel);
    }

    outColor = vec4(storedRadiance(result), 1.0);
}
