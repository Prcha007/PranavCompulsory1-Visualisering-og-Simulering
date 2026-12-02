#version 450

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inColor;
layout(location = 2) in vec3 inNormal;

layout(location = 0) out vec3 fragColor;
layout(location = 1) out vec3 fragPosition;
layout(location = 2) out vec3 fragNormal;

layout(push_constant) uniform PushConstants
{
    mat4 viewProjection;
} pushConstants;

void main()
{
    gl_Position =
        pushConstants.viewProjection *
        vec4(inPosition, 1.0);

    // The project currently uses world-space vertex positions directly.
    fragPosition = inPosition;
    fragNormal = inNormal;
    fragColor = inColor;
}