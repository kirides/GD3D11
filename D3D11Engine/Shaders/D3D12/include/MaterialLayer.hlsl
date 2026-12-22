#ifndef D3D12_MATERIALLAYER_HLSL
#define D3D12_MATERIALLAYER_HLSL
#include "../../include/MaterialLayerBlend.hlsl"   // shared with D3D11
// Layered materials (MaterialLayers.h): a material named NAME with system\GD3D11\Materials\NAME.json blends a layer
// texture over its base where the layer mask is white (mask channel LayerMaskChannel; without a mask the layer's
// alpha). The layer brings its own replacement maps (_NORMAL, _ORM family). Layer and mask uv = the material uv times
// their scales. Needs MaterialFx.hlsl, PBRLighting.hlsl (DecodeOrm, ORM_INDEX_MASK) and the shader's `smp` sampler.

// Mip feedback of the layer maps. Kept out of the sampling branch: its wave ops inside it make DXC flag the caller's
// later derivatives (ddx/ddy of the reflection vector) as following wave-dependent control flow.
void MaterialLayerFeedback( MaterialFxEntry fx, SurfGrad g )
{
    if ( fx.LayerDiffuse == 0u ) return;
    const SurfGrad lg = SurfGradScaleUv( g, fx.LayerUvScale );
    MipFeedback( fx.LayerDiffuse, lg.uvDx, lg.uvDy );
    if ( fx.LayerMask != 0xFFFFFFFFu )
    {
        const SurfGrad mg = SurfGradScaleUv( g, fx.LayerMaskUvScale );
        MipFeedback( fx.LayerMask, mg.uvDx, mg.uvDy );
    }
}

// Blends the material's layer, if it has one, over the base surface: albedo (gamma), the shading normal and ORM. The
// layer's normal map sits on the geometric normal geomN, in the vertex tangent's frame when useTangent (the world's).
// Sampled and blended inside one branch, so materials without a layer carry no registers for it.
void ApplyMaterialLayerImpl( MaterialFxEntry fx, float2 uv, SurfGrad g, float3 geomN, float4 vertexTangent, bool useTangent,
                             inout float3 albedoGamma, inout float3 N, inout float3 orm )
{
    [branch]
    if ( fx.LayerDiffuse != 0u )
    {
        const SurfGrad lg = SurfGradScaleUv( g, fx.LayerUvScale );
        const float2 luv = uv * fx.LayerUvScale;
        Texture2D blendTex = GD_HEAP_MAT( fx.LayerDiffuse );
        const float4 b = blendTex.SampleGrad( smp, luv, lg.uvDx, lg.uvDy );
        float w = b.a;
        [branch]
        if ( fx.LayerMask != 0xFFFFFFFFu )
        {
            const SurfGrad mg = SurfGradScaleUv( g, fx.LayerMaskUvScale );
            Texture2D maskTex = GD_HEAP_MAT( fx.LayerMask );
            w = maskTex.SampleGrad( smp, uv * fx.LayerMaskUvScale, mg.uvDx, mg.uvDy )[fx.LayerMaskChannel & 3u];
        }
        const float weight = MaterialLayerWeight( w, fx.LayerContrast );
        [branch]
        if ( weight > 0.0 )
        {
            float3 layerN = geomN;
            [branch]
            if ( fx.LayerNormal != 0xFFFFFFFFu )
            {
                Texture2D nrmTex = GD_HEAP_MAT( fx.LayerNormal );
                const float4 texel = nrmTex.SampleGrad( smp, luv, lg.uvDx, lg.uvDy );
                layerN = useTangent ? PerturbNormalTexel( geomN, lg, vertexTangent, texel ) : PerturbNormalTexel( geomN, lg, texel );
            }
            BlendMaterialLayerSurface( weight, b.rgb, layerN, albedoGamma, N );
            [branch]
            if ( fx.LayerOrm != 0xFFFFFFFFu )
            {
                Texture2D ormTex = GD_HEAP_MAT( fx.LayerOrm & ORM_INDEX_MASK );
                orm = lerp( orm, DecodeOrm( fx.LayerOrm, ormTex.SampleGrad( smp, luv, lg.uvDx, lg.uvDy ) ), weight );
            }
        }
    }
}

// VOB and skeletal shading: N and orm are the base's, geomN the interpolated normal.
void ApplyMaterialLayer( MaterialFxEntry fx, float2 uv, SurfGrad g, float3 geomN, inout float3 albedoGamma, inout float3 N,
                         inout float3 orm, bool feedback = true )
{
    ApplyMaterialLayerImpl( fx, uv, g, geomN, 0.0, false, albedoGamma, N, orm );
    if ( feedback ) MaterialLayerFeedback( fx, g );
}

// The world's variant: its normal maps take the vertex tangent.
void ApplyMaterialLayer( MaterialFxEntry fx, float2 uv, SurfGrad g, float3 geomN, float4 vertexTangent, inout float3 albedoGamma,
                         inout float3 N, inout float3 orm, bool feedback = true )
{
    ApplyMaterialLayerImpl( fx, uv, g, geomN, vertexTangent, true, albedoGamma, N, orm );
    if ( feedback ) MaterialLayerFeedback( fx, g );
}

#endif
