#ifndef MATERIAL_LAYER_BLEND_HLSL
#define MATERIAL_LAYER_BLEND_HLSL
// Layered materials (MaterialLayers.h): the part every renderer shares. The D3D12/Vulkan shaders
// (Shaders/D3D12/include/MaterialLayer.hlsl) and D3D11's PS_Diffuse (include/MaterialLayer.h) sample the layer, its mask
// and its normal map their own way (bindless vs bound slots) and blend through these.

// The mask value (layer alpha or the mask's channel) -> blend weight, sharpened around 0.5 by `contrast`
float MaterialLayerWeight( float mask, float contrast )
{
    return saturate( ( mask - 0.5 ) * contrast + 0.5 );
}

// Albedo (gamma space, like the diffuse texel) and the shading normal toward the layer's
void BlendMaterialLayerSurface( float weight, float3 layerAlbedo, float3 layerN, inout float3 albedoGamma, inout float3 N )
{
    albedoGamma = lerp( albedoGamma, layerAlbedo, weight );
    N = normalize( lerp( N, layerN, weight ) );
}

#endif
