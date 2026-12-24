//--------------------------------------------------------------------------------------
// AMD FidelityFX Super Resolution 1 on the tonemapped LDR image (D3D12 + Vulkan).
//
//   PSEasu : edge-adaptive upsampling, render res -> display res
//   PSRcas : contrast-adaptive sharpening of EASU's result (display res, 1:1)
//
// Pixel shaders, not the FFX library's compute passes: a D3D12 swapchain buffer cannot be a UAV, so only a draw can
// write the backbuffer directly. AMD's own MIT-licensed filter code (Shaders/FidelityFX/fsr1), shared with D3D11.
// EASU runs in its 16-bit version where the GPU has 16-bit shader math: on RDNA about 30% fewer vector instructions and
// half the registers. RCAS stays 32-bit: it hardly packs, so its 16-bit version is about 25% longer.
//--------------------------------------------------------------------------------------

cbuffer Fsr1CB : register( b0 )
{
    // FsrEasuCon output, or FsrRcasCon output in Const0 (both computed on the CPU).
    uint4 Const0;
    uint4 Const1;
    uint4 Const2;
    uint4 Const3;
    uint  SrcIndex;     // SRV heap slot of the input image
};

SamplerState smpLinearClamp : register( s0 );

// 0 from the engine (with no -enable-16bit-types) when the GPU has no 16-bit shader math; see D3D12ShaderBackend.
#ifndef USE_FP16_LIGHTING
#define USE_FP16_LIGHTING 1
#endif

#define A_GPU 1
#define A_HLSL 1
#if USE_FP16_LIGHTING
#define A_HALF 1
#define A_HLSL_6_2 1
#endif
#include "../FidelityFX/fsr1/ffx_a.h"

#if USE_FP16_LIGHTING
#define FSR_EASU_H 1
AH4 FsrEasuRH( AF2 p ) { Texture2D<float4> src = GD_HEAP( SrcIndex ); return AH4( src.GatherRed( smpLinearClamp, p ) ); }
AH4 FsrEasuGH( AF2 p ) { Texture2D<float4> src = GD_HEAP( SrcIndex ); return AH4( src.GatherGreen( smpLinearClamp, p ) ); }
AH4 FsrEasuBH( AF2 p ) { Texture2D<float4> src = GD_HEAP( SrcIndex ); return AH4( src.GatherBlue( smpLinearClamp, p ) ); }
#else
#define FSR_EASU_F 1
AF4 FsrEasuRF( AF2 p ) { Texture2D<float4> src = GD_HEAP( SrcIndex ); return src.GatherRed( smpLinearClamp, p ); }
AF4 FsrEasuGF( AF2 p ) { Texture2D<float4> src = GD_HEAP( SrcIndex ); return src.GatherGreen( smpLinearClamp, p ); }
AF4 FsrEasuBF( AF2 p ) { Texture2D<float4> src = GD_HEAP( SrcIndex ); return src.GatherBlue( smpLinearClamp, p ); }
#endif

#define FSR_RCAS_F 1
AF4 FsrRcasLoadF( ASU2 p ) { Texture2D<float4> src = GD_HEAP( SrcIndex ); return src.Load( int3( p, 0 ) ); }
void FsrRcasInputF( inout AF1 r, inout AF1 g, inout AF1 b ) {}

#include "../FidelityFX/fsr1/ffx_fsr1.h"

struct VS_OUT { float4 pos : SV_POSITION; };

VS_OUT VSFullscreen( uint vid : SV_VertexID )
{
    VS_OUT o;
    const float2 uv = float2( ( vid << 1 ) & 2, vid & 2 );
    o.pos = float4( uv * float2( 2, -2 ) + float2( -1, 1 ), 0, 1 );
    return o;
}

float4 PSEasu( VS_OUT i ) : SV_TARGET
{
#if USE_FP16_LIGHTING
    AH3 color;
    FsrEasuH( color, AU2( i.pos.xy ), Const0, Const1, Const2, Const3 );
#else
    AF3 color;
    FsrEasuF( color, AU2( i.pos.xy ), Const0, Const1, Const2, Const3 );
#endif
    return float4( color, 1.0f );
}

float4 PSRcas( VS_OUT i ) : SV_TARGET
{
    AF3 color;
    FsrRcasF( color.r, color.g, color.b, AU2( i.pos.xy ), Const0 );
    return float4( color, 1.0f );
}
