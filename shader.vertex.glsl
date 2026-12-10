#version 450

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec3 inColor;
layout(location = 3) in vec2 inUV;

layout(location = 0) out vec3 fragPosition;
layout(location = 1) out vec3 fragNormal;
layout(location = 2) out vec3 fragColor;
layout(location = 3) out vec2 fragUV;
layout(location = 4) out vec3 cameraPos;
layout(location = 5) out vec4 clipPosition;
// Attributes divided by the clip w and 1/w itself, interpolated linearly in screen space (noperspective):
// the fragment shader takes their exact derivatives to differentiate the perspective-correct attributes
layout(location = 6) noperspective out vec4 normalOverW; // xyz = normal / w, w = 1 / w
layout(location = 7) noperspective out vec3 positionOverW;
layout(location = 8) noperspective out vec2 uvOverW;
layout(location = 9) noperspective out float invW;

layout(set = 0, binding = 0) uniform ViewProjection {
    mat4 view;
    mat4 projection;
};

layout(set = 2, binding = 0) uniform ModelTransform {
    mat4 model;
};

void main() {
    fragPosition = vec3(model * vec4(inPosition, 1.0));
    fragNormal = mat3(transpose(inverse(model))) * inNormal;
    fragColor = inColor;
    fragUV = inUV;
    cameraPos = vec3(inverse(view) * vec4(0, 0, 0, 1));

    gl_Position = projection * view * vec4(fragPosition, 1.0); // Clip space position
    clipPosition = gl_Position;

    invW = 1.0 / gl_Position.w;
    normalOverW = vec4(fragNormal * invW, invW);
    positionOverW = fragPosition * invW;
    uvOverW = fragUV * invW;
}
