#ifndef D3D12_SURFACEGRAD_HLSL
#define D3D12_SURFACEGRAD_HLSL
#ifndef SURFGRAD_ANALYTIC
#define SURFGRAD_ANALYTIC 0
#endif
// A material's textures. Draw-uniform in the forward pixel shaders; the visibility-buffer resolve (MATERIALCB_STATIC)
// shades a different material in each lane, which needs NonUniformResourceIndex or a wave reads one lane's texture.
#ifndef GD_HEAP_MAT
#ifdef MATERIALCB_STATIC
#define GD_HEAP_MAT( i ) GD_HEAP_NONUNIFORM( i )
#else
#define GD_HEAP_MAT( i ) GD_HEAP( i )
#endif
#endif
// Screen-space gradients of a shaded surface point: everything the lit World/Vob/Skeletal shading needs from
// ddx/ddy, taken once up front. Texture fetches use SampleGrad with uvDx/uvDy, tangent frames are built from
// posDx/posDy, so the same shading code runs where there are no quad derivatives: the forward pixel shaders
// fill it with SurfGradFromQuad, the visibility-buffer resolve from the triangle's analytic derivatives.

struct SurfGrad
{
    float2 uvDx, uvDy;     // d(uv) per pixel step in x and y
    float3 posDx, posDy;   // d(world position) per pixel step in x and y
};

// From the pixel quad. Call in draw-uniform control flow, on the uv the shading samples at (after any scroll).
SurfGrad SurfGradFromQuad( float2 uv, float3 wpos )
{
    SurfGrad g;
    g.uvDx = ddx( uv );
    g.uvDy = ddy( uv );
    g.posDx = ddx( wpos );
    g.posDy = ddy( wpos );
    return g;
}

// The same gradients for a uv scaled by `s` (detail textures).
SurfGrad SurfGradScaleUv( SurfGrad g, float s )
{
    g.uvDx *= s;
    g.uvDy *= s;
    return g;
}

// Screen gradients of the reflection vector R = reflect( -V, N ), for the env cube. In a pixel shader they come
// from the quad, so they include the normal map's bumps. Code built with SURFGRAD_ANALYTIC (the visibility-buffer
// resolve, which has no quads) derives them from the position gradients alone, N held constant across the pixel.
void ReflectGrad( SurfGrad g, float3 wpos, float3 camPos, float3 N, out float3 rDx, out float3 rDy )
{
#if SURFGRAD_ANALYTIC
    const float3 toCam = camPos - wpos;
    const float invDist = rsqrt( max( dot( toCam, toCam ), 1e-8 ) );
    const float3 V = toCam * invDist;
    // dV = -( dp - V dot( V, dp ) ) / dist; dR = reflect( -dV, N ) = -dV + 2 dot( dV, N ) N
    const float3 dVx = -( g.posDx - V * dot( V, g.posDx ) ) * invDist;
    const float3 dVy = -( g.posDy - V * dot( V, g.posDy ) ) * invDist;
    rDx = -dVx + 2.0 * dot( dVx, N ) * N;
    rDy = -dVy + 2.0 * dot( dVy, N ) * N;
#else
    const float3 R = reflect( -normalize( camPos - wpos ), N );
    rDx = ddx( R );
    rDy = ddy( R );
#endif
}

#endif
