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
//   The flag at [0] is also set by Water.hlsl PSVisible when a water pixel survives the opaque depth.
cbuffer SsrGateCB : register( b0 )
{
    uint  SG_GateIndex;       // gate UAV slot
    uint  SG_Mode;            // CSBegin: 1 = history invalid (resize). CSArgs: 0 skip, 1 copied by the CPU path, 2 gated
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
}

[numthreads( 1, 1, 1 )]
void CSArgs()
{
    RWByteAddressBuffer gate = GD_HEAP( SG_GateIndex );
    const bool run = SG_Mode == 1u || ( SG_Mode == 2u && gate.Load( 0 ) != 0u );
    gate.Store3( 8, run && SG_Mode == 2u ? uint3( ( SG_Size.x + 7u ) / 8u, ( SG_Size.y + 7u ) / 8u, 1u ) : uint3( 0u, 1u, 1u ) );
    gate.Store( 20, run ? 1u : 0u );
    gate.Store3( 24, uint3( run ? 1u : 0u, 1u, 1u ) );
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
