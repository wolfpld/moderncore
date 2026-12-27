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
    int orientation;
    int pad;
} vs;

vec2 orientUv( vec2 p, int o )
{
    vec2 q = o >= 5 ? p.yx : p;
    if( o == 2 || o == 3 || o == 7 || o == 8 ) q.x = 1.0 - q.x;
    if( o == 3 || o == 4 || o == 6 || o == 7 ) q.y = 1.0 - q.y;
    return q;
}

void main()
{
    vec2 screen = mix( vs.screenX0Y0, vs.screenX1Y1, inPosition );
    gl_Position = vec4( screen.x / vs.screenSize.x * 2.0 - 1.0, screen.y / vs.screenSize.y * 2.0 - 1.0, 0.0, 1.0 );
    outTexCoord = mix( vs.uv0, vs.uv1, orientUv( inPosition, vs.orientation ) );
}
