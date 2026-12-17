#ifndef D3D12_MATERIALLAYER_HLSL
#define D3D12_MATERIALLAYER_HLSL
#include "../../include/MaterialLayerBlend.hlsl"   // shared with D3D11
// Layered materials (MaterialLayers.h): a material named NAME with system\GD3D11\Materials\NAME.json blends a layer
// texture over its base where the layer mask is white (mask channel LayerMaskChannel; without a mask the layer's
// alpha). The layer brings its own replacement maps (_NORMAL, _ORM family). Layer and mask uv = the material uv times
// their scales. Needs MaterialFx.hlsl, PBRLighting.hlsl (DecodeOrm, ORM_INDEX_MASK) and the shader's `smp` sampler.

struct MaterialLayer
{
    float  weight;     // 0 = base only
    float3 albedo;     // gamma space, like the diffuse texel
    float4 normal;     // raw normal-map texel when hasNormal
    bool   hasNormal;
    float3 orm;        // decoded {AO, roughness, metallic} when hasOrm
    bool   hasOrm;
    SurfGrad g;        // the layer's own gradients (uv scaled), for its normal map
};

// The layer at uv; weight 0 when the material has none. `feedback`: report the layer maps' mip needs too.
MaterialLayer SampleMaterialLayer( MaterialFxEntry fx, float2 uv, SurfGrad g, bool feedback = true )
{
    MaterialLayer l = (MaterialLayer)0;
    [branch]
    if ( fx.LayerDiffuse != 0u )
    {
        const SurfGrad lg = SurfGradScaleUv( g, fx.LayerUvScale );
        const float2 luv = uv * fx.LayerUvScale;
        l.g = lg;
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
        l.weight = MaterialLayerWeight( w, fx.LayerContrast );
        l.albedo = b.rgb;
        [branch]
        if ( l.weight > 0.0 )
        {
            [branch]
            if ( fx.LayerNormal != 0xFFFFFFFFu )
            {
                Texture2D nrmTex = GD_HEAP_MAT( fx.LayerNormal );
                l.normal = nrmTex.SampleGrad( smp, luv, lg.uvDx, lg.uvDy );
                l.hasNormal = true;
            }
            [branch]
            if ( fx.LayerOrm != 0xFFFFFFFFu )
            {
                Texture2D ormTex = GD_HEAP_MAT( fx.LayerOrm & ORM_INDEX_MASK );
                l.orm = DecodeOrm( fx.LayerOrm, ormTex.SampleGrad( smp, luv, lg.uvDx, lg.uvDy ) );
                l.hasOrm = true;
            }
        }
    }
    // Mip feedback after the sampling branch: its wave ops inside it make DXC flag the caller's later derivatives
    // (ddx/ddy of the reflection vector) as following wave-dependent control flow.
    if ( feedback && fx.LayerDiffuse != 0u )
    {
        const SurfGrad lg = SurfGradScaleUv( g, fx.LayerUvScale );
        MipFeedback( fx.LayerDiffuse, lg.uvDx, lg.uvDy );
        if ( fx.LayerMask != 0xFFFFFFFFu )
        {
            const SurfGrad mg = SurfGradScaleUv( g, fx.LayerMaskUvScale );
            MipFeedback( fx.LayerMask, mg.uvDx, mg.uvDy );
        }
    }
    return l;
}

// Blends the layer over the base surface: albedo (gamma), the shading normal and ORM. `layerN` is the layer's own
// shading normal (its normal map on the geometric normal, or the geometric normal without one).
void BlendMaterialLayer( MaterialLayer l, float3 layerN, inout float3 albedoGamma, inout float3 N, inout float3 orm )
{
    BlendMaterialLayerSurface( l.weight, l.albedo, layerN, albedoGamma, N );
    if ( l.hasOrm ) orm = lerp( orm, l.orm, l.weight );
}

// The whole layer step for VOB/skeletal shading: N and orm are the base's, geomN the interpolated normal.
void ApplyMaterialLayer( MaterialFxEntry fx, float2 uv, SurfGrad g, float3 geomN, inout float3 albedoGamma, inout float3 N,
                         inout float3 orm, bool feedback = true )
{
    const MaterialLayer l = SampleMaterialLayer( fx, uv, g, feedback );
    [branch]
    if ( l.weight > 0.0 )
        BlendMaterialLayer( l, l.hasNormal ? PerturbNormalTexel( geomN, l.g, l.normal ) : geomN, albedoGamma, N, orm );
}

// The world's variant: its normal maps take the vertex tangent.
void ApplyMaterialLayer( MaterialFxEntry fx, float2 uv, SurfGrad g, float3 geomN, float4 vertexTangent, inout float3 albedoGamma,
                         inout float3 N, inout float3 orm, bool feedback = true )
{
    const MaterialLayer l = SampleMaterialLayer( fx, uv, g, feedback );
    [branch]
    if ( l.weight > 0.0 )
        BlendMaterialLayer( l, l.hasNormal ? PerturbNormalTexel( geomN, l.g, vertexTangent, l.normal ) : geomN, albedoGamma, N, orm );
}

#endif
