// GPU gate for the opaque scene snapshot (D3D12Ssr.cpp CaptureSsrOpaqueHistory). The lit and resolve shaders set
// a flag when any pixel would run the opaque-SSR march (PBRLighting.hlsl EvaluateOpaqueSSR); the snapshot is then
// copied only on frames that had such a pixel. The march of the NEXT frame reads it, and skips itself when the
// previous frame took no snapshot, so a reflection can start one frame late after a frame without reflective pixels.
//
// Gate buffer (RWByteAddressBuffer, bindless):
//   [0]  this frame has a pixel that wants SSR (cleared by CSBegin, set by the lit shaders)
//   [4]  the snapshot the lit shaders read this frame is valid (CSBegin copies [20] of the previous frame)
//   [8]  { x, y, z } dispatch arguments of CSCopy (CSArgs)
//   [20] this frame took the snapshot (CSArgs)
//   [24] { taken, 1, 1 } dispatch arguments of the water sky average, which reads the snapshot (CSArgs)
//   [36] lowest visible water row + 1, 0 = no water (Water.hlsl PSVisible, cleared by CSBegin)
//   [64] six dispatches of the water's planar mirror (D3D12Sspr.cpp): half res, full res, mips 1..4; zero without visible water
//
// Visible water alone (no opaque-SSR pixel) needs the snapshot only where the water reads it: refraction a little
// around its own pixels, its reflection march upward from them. With SG_Mode bit 4 (the CPU allows it: the camera
// does not look steeply down, where reflected rays can run down the screen) the copy then covers rows 0 .. that row
// plus a margin (SG_Mode >> 8 rows) instead of the whole screen; the rows below keep an older snapshot nobody reads.
// A distant pond near the horizon then costs a fraction of the 0.5 ms full-screen copy (680M, 1080p).
cbuffer SsrGateCB : register( b0 )
{
    uint  SG_GateIndex;       // gate UAV slot
    uint  SG_Mode;            // CSBegin: 1 = history invalid (resize). CSArgs: bits 0-1 = 0 skip, 1 copied by the CPU path,
                              // 2 gated; bit 4 = water-only frames may copy rows only; bits 8+ = row margin
    uint  SG_SceneIndex;      // scene color SRV
    uint  SG_DepthIndex;      // scene depth SRV (R32_FLOAT)
    uint  SG_ColorOutIndex;   // m_SsrPrevColor UAV
    uint  SG_DepthOutIndex;   // m_SsrPrevDepth UAV
    uint2 SG_Size;
};

[numthreads( 1, 1, 1 )]
void CSBegin()
{
    RWByteAddressBuffer gate = GD_HEAP( SG_GateIndex );
    gate.Store( 4, ( SG_Mode & 1u ) ? 0u : gate.Load( 20 ) );
    gate.Store( 0, 0u );
    gate.Store( 36, 0u );
}

[numthreads( 1, 1, 1 )]
void CSArgs()
{
    RWByteAddressBuffer gate = GD_HEAP( SG_GateIndex );
    const uint mode = SG_Mode & 3u;
    const bool full = gate.Load( 0 ) != 0u;
    const uint waterRows = gate.Load( 36 );
    const bool run = mode == 1u || ( mode == 2u && ( full || waterRows != 0u ) );
    uint rows = SG_Size.y;
    if ( !full && ( SG_Mode & 16u ) )
        rows = min( SG_Size.y, waterRows + ( SG_Mode >> 8 ) );
    gate.Store3( 8, run && mode == 2u ? uint3( ( SG_Size.x + 7u ) / 8u, ( rows + 7u ) / 8u, 1u ) : uint3( 0u, 1u, 1u ) );
    // Next frame's opaque march trusts only a whole-screen snapshot; this frame's water reads the partial one.
    gate.Store( 20, run && rows >= SG_Size.y ? 1u : 0u );
    gate.Store3( 24, uint3( run ? 1u : 0u, 1u, 1u ) );
    const uint2 halfSize = max( SG_Size / 2u, 1u );
    [unroll] for ( uint k = 0; k < 6u; ++k )
    {
        const uint2 dims = k == 0u ? halfSize : k == 1u ? SG_Size : max( halfSize >> ( k - 1u ), 1u );
        gate.Store3( 64u + k * 12u, waterRows != 0u ? uint3( ( dims + 7u ) / 8u, 1u ) : uint3( 0u, 1u, 1u ) );
    }
}

[numthreads( 8, 8, 1 )]
void CSCopy( uint3 id : SV_DispatchThreadID )
{
    if ( any( id.xy >= SG_Size ) ) return;
    Texture2D<float4> scene = GD_HEAP( SG_SceneIndex );
    Texture2D<float> depth = GD_HEAP( SG_DepthIndex );
    RWTexture2D<float4> colorOut = GD_HEAP( SG_ColorOutIndex );
    RWTexture2D<float> depthOut = GD_HEAP( SG_DepthOutIndex );
    colorOut[id.xy] = scene.Load( int3( id.xy, 0 ) );
    depthOut[id.xy] = depth.Load( int3( id.xy, 0 ) );
}
