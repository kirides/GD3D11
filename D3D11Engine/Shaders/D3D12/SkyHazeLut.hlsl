// Sky-coupled haze table: the dome's luma (AC_ScatterSkyDirection x 2, as Sky.hlsl draws it) for every
// upper-hemisphere direction, baked once a frame so SkyCoupledHaze (include/AtmosphericScattering.hlsl) reads one
// bilinear lookup instead of marching the sky shell per pixel. Hemi-octahedral layout (SkyHazeLutUV / SkyHazeLutDir).
#define ATMOSPHERE_BINDLESS 1
#include "include/AtmosphericScattering.hlsl"

cbuffer SkyHazeLutCB : register( b0 )
{
    uint  SHL_OutputIndex;       // RWTexture2D<float> SKY_HAZE_LUT_SIZE^2 (UAV)
    uint  SHL_AtmosphereIndex;   // this frame's atmosphere CBV (the fog CB's second block)
    float SHL_MieG;              // HF_SkyHaze.y
    uint  SHL_Pad;
};

[numthreads( 8, 8, 1 )]
void CSBake( uint3 id : SV_DispatchThreadID )
{
    if ( any( id.xy >= SKY_HAZE_LUT_SIZE ) )
        return;
    GD_HEAP_CB( AtmosphereData, atmo, SHL_AtmosphereIndex );
    float3 dir = normalize( SkyHazeDir( SkyHazeLutDir( ( id.xy + 0.5 ) / SKY_HAZE_LUT_SIZE ) ) );
    RWTexture2D<float> lut = GD_HEAP( SHL_OutputIndex );
    lut[id.xy] = dot( AC_ScatterSkyDirection( atmo, dir, SHL_MieG ) * 2.0, float3( 0.2126, 0.7152, 0.0722 ) );
}
