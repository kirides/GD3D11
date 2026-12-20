#ifndef D3D12_VISBUFFER_HLSL
#define D3D12_VISBUFFER_HLSL
// Visibility buffer (R32G32_UINT, cleared to 0): x = draw key (kind << 28 | the draw's index in its command list),
// y = SV_PrimitiveID, with the instance in the high 16 bits for instanced kinds. Mirrors D3D12EngineCommon.h's EVisKind.
static const uint kVisKindNone       = 0u;
static const uint kVisKindWorld      = 1u;   // CPU-built world command list
static const uint kVisKindWorldGpu   = 2u;   // D3D12GpuWorld list (alpha-tested commands after OpaqueCapacity)
static const uint kVisKindVob        = 3u;   // CPU-built VOB command list
static const uint kVisKindVobScene   = 4u;   // D3D12GpuScene list
static const uint kVisKindSkeletal   = 5u;
static const uint kVisKindAttach     = 6u;
static const uint kVisKindGrass      = 7u;   // index of the vegetation box in this frame's prepass list
static const uint kVisKindWorldGpuLate = 8u; // D3D12GpuWorld's late-phase list of the main view
static const uint kVisKindSnow       = 9u;   // the snow sheet (D3D12SnowShell): y = the grid triangle

static const uint kVisDrawBits = 28u;
static const uint kVisInstanceShift = 16u;

uint VisKind( uint2 v ) { return v.x >> kVisDrawBits; }
uint VisDraw( uint2 v ) { return v.x & ( ( 1u << kVisDrawBits ) - 1u ); }

uint2 VisPack( uint drawKey, uint prim ) { return uint2( drawKey, prim ); }
uint2 VisPackInstanced( uint drawKey, uint prim, uint instance )
{
    return uint2( drawKey, ( prim & 0xFFFFu ) | ( min( instance, 0xFFFFu ) << kVisInstanceShift ) );
}

#endif // D3D12_VISBUFFER_HLSL
