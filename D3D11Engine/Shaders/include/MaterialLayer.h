#ifndef MATERIAL_LAYER_H
#define MATERIAL_LAYER_H
// Layered materials on D3D11 (MaterialLayers.h): a material named NAME with system\GD3D11\Materials\NAME.json blends
// a layer texture over its base where the layer mask is white (mask channel MaterialLayerParams.w; without a mask the
// layer's alpha). The layer's own normal map (its _NORMAL replacement) comes along. Layer and mask uv = the material
// uv times their scales. D3D11GraphicsEngine::BindMaterialFx binds t24..t26 and fills MaterialLayer* in MaterialFx.h.
// The blend is include/MaterialLayerBlend.hlsl, shared with the D3D12 shaders; D3D11 has no ORM maps.
// Needs MaterialFx.h, Toolbox.h (perturb_normal) and the shader's SS_Linear.

#include <include/MaterialLayerBlend.hlsl>

Texture2D TX_LayerTexture : register( t24 );
Texture2D TX_LayerMask : register( t25 );
Texture2D TX_LayerNormal : register( t26 );

// albedo: gamma space, like the diffuse texel. nrm: the base shading normal (view space), N/V/tangent the interpolated
// ones for the layer's normal map. The branches follow cbuffer values only, so the samples keep their derivatives.
void ApplyMaterialLayer( float2 uv, float3 N, float3 V, float4 vertexTangent, inout float3 albedo, inout float3 nrm )
{
	[branch]
	if ( MaterialLayerFlags.x != 0u )
	{
		const float2 luv = uv * MaterialLayerParams.x;
		const float4 b = TX_LayerTexture.Sample( SS_Linear, luv );
		float w = b.a;
		[branch]
		if ( MaterialLayerFlags.y != 0u )
			w = TX_LayerMask.Sample( SS_Linear, uv * MaterialLayerParams.y )[(uint)MaterialLayerParams.w & 3u];
		w = MaterialLayerWeight( w, MaterialLayerParams.z );

		float3 layerN = normalize( N );
		[branch]
		if ( MaterialLayerFlags.z != 0u )
			layerN = perturb_normal( N, V, vertexTangent, TX_LayerNormal, luv, SS_Linear, 1.0f );

		BlendMaterialLayerSurface( w, b.rgb, layerN, albedo, nrm );
	}
}

#endif
