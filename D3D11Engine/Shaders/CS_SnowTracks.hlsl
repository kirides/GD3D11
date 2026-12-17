// Footprint map and actor-weather probes for D3D11 (D3D11SnowTracks.cpp): the shared passes of
// include/SnowTracksCore.hlsl (also D3D12's Shaders/D3D12/SnowTracks.hlsl) on bound slots. One file, four entry points
// picked by define: CS_SNOW_CLEAR, CS_SNOW_REBASE, CS_SNOW_STAMP, CS_SNOW_PROBE (ShaderRegistry.cpp).

#include <include/SnowTracksCore.hlsl>

cbuffer SnowTracksCB : register( b0 )
{
	int2  stRect0;        // clear: first world texel
	int2  stRectSize;     // clear: size in texels
	int2  stOrigin;       // the window's minimum world texel
	uint  stCount;
	uint  stFirst;        // probe: the first item (probes follow the stamps)
	float stFill;         // stamp: fill clock relative to the map's base
	float stRebase;       // rebase: subtracted from every texel
	float2 stPad;
	float4x4 stRainViewProj;   // probe: the rain map's camera
};

RWTexture2D<uint> StMap : register( u0 );
RWStructuredBuffer<float> StOut : register( u1 );
StructuredBuffer<float4> StItems : register( t0 );
Texture2D<float> StRainMap : register( t1 );

#if CS_SNOW_CLEAR
[numthreads( 8, 8, 1 )]
void CSMain( uint3 id : SV_DispatchThreadID )
{
	if ( all( id.xy < uint2( stRectSize ) ) )
		StMap[StAddress( stRect0 + int2( id.xy ) )] = SNOW_PRINT_EMPTY;
}
#elif CS_SNOW_REBASE
[numthreads( 8, 8, 1 )]
void CSMain( uint3 id : SV_DispatchThreadID )
{
	StMap[id.xy] = StRebaseTexel( StMap[id.xy], stRebase );
}
#elif CS_SNOW_STAMP
[numthreads( 8, 8, 1 )]
void CSMain( uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID )
{
	const uint s = group.z;
	if ( s < stCount )
	{
		const float4 a = StItems[s * 3u];
		const float4 b = StItems[s * 3u + 1u];
		const float4 k = StItems[s * 3u + 2u];
		const int2 t = StStampTexel( a, group.xy, local.xy );
		const float shape = StInWindow( t, stOrigin ) ? StStampDepth( a, b, k, t ) : 0.0f;
		if ( shape >= 0.02f )
		{
			const uint2 at = StAddress( t );
			uint value;
			if ( StStampTexelValue( StMap[at], shape, stFill, a.z, value ) )
				StMap[at] = value;
		}
	}
}
#elif CS_SNOW_PROBE
[numthreads( 64, 1, 1 )]
void CSMain( uint3 id : SV_DispatchThreadID )
{
	if ( id.x < stCount )
		StOut[id.x] = StProbeExposure( StRainMap, stRainViewProj, StItems[stFirst + id.x] );
}
#endif
