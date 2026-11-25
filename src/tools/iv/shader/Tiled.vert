#version 450

layout(location = 0) in vec2 inPosition;

layout(location = 0) out vec2 outTexCoord;

layout(push_constant) uniform PushVs
{
    vec2 screenSize;
    vec2 screenX0Y0;
    vec2 screenX1Y1;
    vec2 uv0;
    vec2 uv1;
} vs;

void main()
{
    vec2 screen = mix( vs.screenX0Y0, vs.screenX1Y1, inPosition );
    gl_Position = vec4( screen.x / vs.screenSize.x * 2.0 - 1.0, screen.y / vs.screenSize.y * 2.0 - 1.0, 0.0, 1.0 );
    outTexCoord = mix( vs.uv0, vs.uv1, inPosition );
}
