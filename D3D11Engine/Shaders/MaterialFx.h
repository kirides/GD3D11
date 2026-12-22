// ZenGin's per-material stages (MaterialFx.h), bound per material by D3D11GraphicsEngine::BindMaterialFx to the
// VS and PS; a zero buffer sits in the slot otherwise. Env and detail are filled on object draws only.
cbuffer MaterialFx : register( b12 )
{
	float2 TexAniOffset;
	float  MaterialEnvAlpha;         // env overlay alpha before the object's light, < 0 additive, 0 none
	float  MaterialDetailScale;      // 0 = no detail texture (t20)
	float4 MaterialViewToWorld[3];   // view -> world rotation as dot rows, for the reflection vector
	float4 MaterialWave;             // { amplitude (0 = none), grid, time scale, wall } (MaterialFx::GetWave)
	float  MaterialWaveTimeMs;
	float  MaterialWavePrevTimeMs;
	float  MaterialEnvSphere;        // 1 / 2 = ZenGin's own env texture (t29), plain / water; 0 = the cube
	float  MaterialFxPad;
	float4 MaterialLayerParams;      // blend layer: { uv scale, mask uv scale, contrast, mask channel } (include/MaterialLayer.h)
	uint4  MaterialLayerFlags;       // { layer t24, mask t25, layer normal map t26, 0 }, 0 = absent
	float4 MaterialItemEnv;          // metal and glass items: { env alpha at strength 1, < 0 additive; light inside a room; 0; 0 }
};

#include "include/WaterVertexWaves.hlsl"

/** World-space offset of a waving material's vertex (zCPolygon::ApplyMorphing); `previous` = last frame's. */
float3 MaterialWaveOffset( float3 positionWorld, bool previous )
{
	float3 offset = float3( 0.0f, 0.0f, 0.0f );
	[branch] if ( MaterialWave.x > 0.0f )
		offset = ZenGinMaterialWaveOffset( positionWorld, MaterialWave, previous ? MaterialWavePrevTimeMs : MaterialWaveTimeMs );
	return offset;
}

// World mesh (VS_ExPacked): a non-waving material whose vertices are shared with a waving one has MaterialWave.x = -1;
// those vertices move with the waving material like ZenGin's shared zCVertex. t22 = the waving material's MaterialFx
// slot per wrapped world vertex, two 16-bit slots per element; t23 = the MaterialFx table (MaterialFx::Entry, 80 B).
// D3D11GraphicsEngine::UpdateWorldWaveSources binds both while a world has such borders.
struct MaterialFxTableEntry
{
	float4 Scroll_Env_Detail;
	float4 Slots_Global_Time;
	float4 Wave;
	uint4  Layer;         // D3D12 blend layer (D3D11 binds it through the cbuffer above)
	float4 LayerParams;   // D3D12 blend layer, unused here
};
StructuredBuffer<uint> WorldWaveSources : register( t22 );
StructuredBuffer<MaterialFxTableEntry> MaterialFxTable : register( t23 );

/** The wave that moves a world vertex (MaterialWave's layout), 0 = none. */
float4 WorldVertexWave( uint vertexId )
{
	float4 wave = MaterialWave;
	[branch] if ( MaterialWave.x < 0.0f )
	{
		uint count, stride;
		WorldWaveSources.GetDimensions( count, stride );
		const uint i = vertexId >> 1;
		const uint src = i < count ? ( WorldWaveSources[i] >> ( ( vertexId & 1u ) * 16u ) ) & 0xFFFFu : 0u;
		wave = src != 0 ? MaterialFxTable[src].Wave : float4( 0.0f, 0.0f, 0.0f, 0.0f );
	}
	return wave;
}

/** This and last frame's world-space offset of a world vertex. The wave is a 32-term inverse FFT that the compiler
    inlines at every call: one call in a loop keeps the shader small. Four copies are the suspected
    cause of garbage in vFarField on Intel GPUs under Mesa ANV + DXVK. */
void WorldWaveOffsets( float3 positionWorld, uint vertexId, out float3 current, out float3 previous )
{
	current = previous = float3( 0.0f, 0.0f, 0.0f );
	const float4 wave = WorldVertexWave( vertexId );
	[branch] if ( wave.x > 0.0f )
	{
		[loop] for ( uint frame = 0; frame < 2; frame++ )
		{
			const float3 offset = ZenGinMaterialWaveOffset( positionWorld, wave, frame == 0 ? MaterialWaveTimeMs : MaterialWavePrevTimeMs );
			if ( frame == 0 ) current = offset;
			else previous = offset;
		}
	}
}
