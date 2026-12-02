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

cbuffer PickCB : register( b0 )
{
    uint VisIndex;       // SRV heap slot of the visibility buffer
    uint DepthIndex;     // SRV heap slot of the depth buffer (R32_FLOAT)
    uint PixelX;
    uint PixelY;
    uint Width;
    uint Height;
    uint _pad;
    uint Flags;              // bit 0: t1/t6 hold the GPU world's early list, bit 1: t2/t7 its late list,
                             // bit 2: t3 holds the CPU VOB list, bit 3: t4 the GPU scene list
};

ByteAddressBuffer WorldArgs    : register( t0 );   // WorldDrawCommand (40 B), CPU-built ring of this frame
ByteAddressBuffer GpuEarlyArgs : register( t1 );   // WorldDrawCommand, D3D12GpuWorld main view
ByteAddressBuffer GpuLateArgs  : register( t2 );   // WorldDrawCommand, D3D12GpuWorld main view, late phase
ByteAddressBuffer VobArgs      : register( t3 );   // VobDrawCommand (64 B), CPU-built ring of this frame
ByteAddressBuffer SceneArgs    : register( t4 );   // VobDrawCommand, D3D12GpuScene main view
ByteAddressBuffer WorldIb      : register( t5 );   // the wrapped world index buffer (R32)
ByteAddressBuffer EarlyIb      : register( t6 );   // what the early list indexes: a compacted IB, or the world IB
ByteAddressBuffer LateIb       : register( t7 );   // the same for the late list
RWByteAddressBuffer Result     : register( u0 );

static const uint kWorldStride = 40u;   // D3D12GraphicsEngine::WorldDrawCommand
static const uint kVobStride = 64u;     // D3D12GraphicsEngine::VobDrawCommand

uint3 WorldTriangle( ByteAddressBuffer args, ByteAddressBuffer ib, uint index, uint prim )
{
    const uint at = index * kWorldStride;
    const uint startIndex = args.Load( at + 28u );
    const int baseVertex = asint( args.Load( at + 32u ) );
    const uint3 v = ib.Load3( ( startIndex + prim * 3u ) * 4u );
    return uint3( int3( v ) + baseVertex );
}

uint4 VobCommand( ByteAddressBuffer args, uint index )
{
    const uint at = index * kVobStride;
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
        extra.xyz = WorldTriangle( WorldArgs, WorldIb, index, v.y );
    else if ( kind == kVisKindWorldGpu && ( Flags & 1u ) )
        extra.xyz = WorldTriangle( GpuEarlyArgs, EarlyIb, index, v.y );
    else if ( kind == kVisKindWorldGpuLate && ( Flags & 2u ) )
        extra.xyz = WorldTriangle( GpuLateArgs, LateIb, index, v.y );
    else if ( kind == kVisKindVob && ( Flags & 4u ) )
        extra = VobCommand( VobArgs, index );
    else if ( kind == kVisKindVobScene && ( Flags & 8u ) )
        extra = VobCommand( SceneArgs, index );

    Result.Store4( 0, uint4( v.x, v.y, asuint( depth ), kind ) );
    Result.Store4( 16, asuint( position ) );
    Result.Store4( 32, extra );
}
