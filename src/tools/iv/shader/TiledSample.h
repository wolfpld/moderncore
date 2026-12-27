#ifndef TILEDSAMPLE_H
#define TILEDSAMPLE_H

#include "TiledGeometry.h"

const float tilePitch = float( IV_TILE_PITCH );

float jitterGate( sampler2D tex, vec2 gdx, vec2 gdy )
{
    vec2 texSize = vec2( textureSize( tex, 0 ) );
    const float span = max( length( gdx * texSize ), length( gdy * texSize ) );
    return clamp( ( span - 1.0 ) / 0.25, 0.0, 1.0 );
}

vec4 sampleLevelG( sampler2D tex, vec2 uv, vec2 gdx, vec2 gdy, float mul )
{
    if( fs.mode == 1u )
    {
        const vec2 off = vec2( 0.125, 0.375 ) * mul;

        vec4 acc = vec4( 0.0 );
        acc += textureGrad( tex, uv + gdx * off.x + gdy * off.y, gdx, gdy );
        acc += textureGrad( tex, uv - gdx * off.x - gdy * off.y, gdx, gdy );
        acc += textureGrad( tex, uv + gdx * off.y - gdy * off.x, gdx, gdy );
        acc += textureGrad( tex, uv - gdx * off.y + gdy * off.x, gdx, gdy );
        return acc * 0.25;
    }
    else if( fs.mode == 2u )
    {
        vec2 texSize = vec2( textureSize( tex, 0 ) );
        vec2 delta = max(
            vec2(
                length( vec2( gdx.x, gdy.x ) ) * texSize.x,
                length( vec2( gdx.y, gdy.y ) ) * texSize.y
            ),
            vec2( 1.0e-5 )
        );
        vec2 coord = uv * texSize + 0.5;
        vec2 i = floor( coord );
        vec2 f = fract( coord );
        coord = i + smoothstep( 0.5 - delta, 0.5 + delta, f );
        coord = ( coord - 0.5 ) / texSize;
        return textureGrad( tex, coord, gdx, gdy );
    }
    return textureGrad( tex, uv, gdx, gdy );
}

vec4 sampleLowerG( vec2 uv, vec2 gdx, vec2 gdy, float mul )
{
    vec2 bPx = uv * tilePitch - float( IV_TILE_HALO ) + fs.baseTilePx;
    vec2 lPx = bPx * fs.ratioXY;

    vec2 slot = vec2( lPx.x >= fs.lThreshold.x ? 1.0 : 0.0, lPx.y >= fs.lThreshold.y ? 1.0 : 0.0 );
    vec2 slotOrigin = fs.l0Px + slot * float( IV_TILE_SIZE );
    vec2 lUv = ( lPx - slotOrigin + float( IV_TILE_HALO ) ) / tilePitch;

    vec2 lgdx = gdx * fs.ratioXY;
    vec2 lgdy = gdy * fs.ratioXY;

    // Constant-index selection: llvmpipe (2026-11, LLVM 23.1.5) misreads
    // sampler-array subscripting when the index is non-uniform across a quad.
    int sel = int( slot.y ) * 2 + int( slot.x );
    if( sel == 0 ) return sampleLevelG( lowerTex[0], lUv, lgdx, lgdy, mul );
    if( sel == 1 ) return sampleLevelG( lowerTex[1], lUv, lgdx, lgdy, mul );
    if( sel == 2 ) return sampleLevelG( lowerTex[2], lUv, lgdx, lgdy, mul );
    return sampleLevelG( lowerTex[3], lUv, lgdx, lgdy, mul );
}

vec4 sampleTiled( vec2 uv )
{
    vec2 gdx = vec2( dFdx( uv.x ), dFdx( uv.y ) );
    vec2 gdy = vec2( dFdy( uv.x ), dFdy( uv.y ) );

    const float mul = fs.mode == 1u ? jitterGate( baseTex, gdx, gdy ) : 1.0;
    vec4 color = sampleLevelG( baseTex, uv, gdx, gdy, mul );
    if( fs.mixF > 0.0 )
    {
        color = mix( color, sampleLowerG( uv, gdx, gdy, mul ), fs.mixF );
    }
    return color;
}

#endif
