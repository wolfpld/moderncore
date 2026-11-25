#version 450

#include "Pq.frag"


layout(location = 0) in vec2 outTexCoord;
layout(location = 0) out vec4 outColor;

layout(binding = 0) uniform sampler2D baseTex;
layout(binding = 1) uniform sampler2D lowerTex[4];

layout(push_constant) uniform PushFs
{
    layout(offset = 40) float div;
    layout(offset = 44) float mixF;
    layout(offset = 48) uint mode;
    layout(offset = 56) vec2 ratioXY;
    layout(offset = 64) vec2 baseTilePx;
    layout(offset = 72) vec2 l0Px;
    layout(offset = 80) vec2 lThreshold;
} fs;

#include "TiledSample.h"

void main()
{
    vec4 color = sampleTiled( outTexCoord );

    if( color.a < 1.0 )
    {
        const float lo = pow( 0.2, 2.2 ) / 2.03;
        const float hi = pow( 0.3, 2.2 ) / 2.03;
        const vec4 darkColor = vec4( lo, lo, lo, 1.0 );
        const vec4 lightColor = vec4( hi, hi, hi, 1.0 );
        vec4 checkerboard = ( ( int( gl_FragCoord.x * fs.div ) + int( gl_FragCoord.y * fs.div ) ) & 1 ) == 0 ? darkColor : lightColor;
        outColor = vec4( Pq( mix( color, checkerboard, 1.0 - color.a ).rgb ), 1.0 );
    }
    else
    {
        outColor = vec4( Pq( color.rgb ), 1.0 );
    }
}
