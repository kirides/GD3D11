//--------------------------------------------------------------------------------------
// Visibility-buffer pick (D3D12VisPick.cpp): reads one pixel of the visibility buffer and the depth buffer, then
// the command that drew it, and writes what the CPU needs to name the object into a 48-byte record:
//   [0]  vis.x (draw key), vis.y (primitive / instance), asuint(depth), kind
//   [16] world position from the depth (xyz), 1 when it is valid
//   [32] world kinds: the triangle's three wrapped-world vertex indices; VOB kinds: StartIndexLocation,
//        InstanceBase, VisualIndex, StartInstanceLocation of the command
// The skeletal, attachment and grass kinds need nothing from the GPU: the CPU recorded their commands.
//--------------------------------------------------------------------------------------
#define MOTIONCB_REGISTER b1
#include "include/MotionVectors.hlsl"
#include "include/VisTriangle.hlsl"

cbuffer PickCB : register( b0 )
{
    uint VisIndex;       // SRV heap slot of the visibility buffer
    uint DepthIndex;     // SRV heap slot of the depth buffer (R32_FLOAT)
    uint PixelX;
    uint PixelY;
    uint Width;
    uint Height;
    uint _pad;
    uint Flags;          // VIS_SRC_* (include/VisTriangle.hlsl)
};

RWByteAddressBuffer Result : register( u0 );

template<typename Buf1>
uint4 VobCommand( Buf1 args, uint index )
{
    const uint at = index * kVisVobStride;
    return uint4( args.Load( at + 44u ), args.Load( at + 32u ), args.Load( at + 56u ), args.Load( at + 52u ) );
}

[numthreads( 1, 1, 1 )]
void CSPick()
{
    Texture2D<uint2> vis = GD_HEAP( VisIndex );
    Texture2D<float> depthTex = GD_HEAP( DepthIndex );
    const uint2 px = min( uint2( PixelX, PixelY ), uint2( Width - 1u, Height - 1u ) );
    const uint2 v = vis.Load( int3( px, 0 ) );
    const float depth = depthTex.Load( int3( px, 0 ) );
    const uint kind = VisKind( v );
    const uint index = VisDraw( v );

    float4 position = float4( 0, 0, 0, 0 );
    if ( depth > 0.0 )   // reversed Z: 0 is the far plane
    {
        const float2 uv = ( float2( px ) + 0.5 ) / float2( Width, Height );
        const float2 ndc = float2( uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0 );
        const float4 world = mul( float4( ndc, depth, 1.0 ), InvUnjitteredViewProj );
        if ( world.w != 0.0 ) position = float4( world.xyz / world.w, 1.0 );
    }

    uint4 extra = uint4( 0, 0, 0, 0 );
    if ( kind == kVisKindWorld )
        extra.xyz = VisWorldTriangle( VisWorldArgs, VisWorldIb, index, v.y );
    else if ( kind == kVisKindWorldGpu && ( Flags & VIS_SRC_EARLY ) )
        extra.xyz = VisWorldTriangle( VisEarlyArgs, VisEarlyIb, index, v.y );
    else if ( kind == kVisKindWorldGpuLate && ( Flags & VIS_SRC_LATE ) )
        extra.xyz = VisWorldTriangle( VisLateArgs, VisLateIb, index, v.y );
    else if ( kind == kVisKindVob && ( Flags & VIS_SRC_VOBS ) )
        extra = VobCommand( VisVobArgs, index );
    else if ( kind == kVisKindVobScene && ( Flags & VIS_SRC_SCENE ) )
        extra = VobCommand( VisSceneArgs, index );

    Result.Store4( 0, uint4( v.x, v.y, asuint( depth ), kind ) );
    Result.Store4( 16, asuint( position ) );
    Result.Store4( 32, extra );
}
