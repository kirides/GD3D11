// ZenGin's per-material stages (MaterialFx.h): texAniMap scroll, vertex waves, env overlay and detail texture. A
// diffuse index's top 16 bits name an entry of the table behind heap slot kMaterialFxTableSlot; 0 = none.
#ifndef D3D12_MATERIALFX_HLSL
#define D3D12_MATERIALFX_HLSL

#include "../../include/WaterVertexWaves.hlsl"
#include "SurfaceGrad.hlsl"

static const uint kMaterialFxTableSlot = 65535;
static const uint kMaterialFxSlotShift = 16;
static const uint kDiffuseSlotMask = 0x0000FFFFu;

struct MaterialFxEntry
{
    float2 Scroll;
    float  EnvStrength;   // < 0: additive
    float  DetailScale;   // 0 = no detail texture
    uint   DetailSlot;
    uint   EnvCubeSlot;   // entry 0: the reflection cube, 0xFFFFFFFF = env mapping off
    float  EnvGlobal;     // entry 0: sky-fog luma * user strength
    float  WaveTimeMs;    // entry 0: this frame's wave clock
    float4 Wave;          // { amplitude (0 = none), grid, time scale, wall }; entry 0: .x = last frame's clock
};

/** The SRV heap slot of a packed diffuse index. */
uint DiffuseSlot( uint packedDiffuse )
{
    return packedDiffuse & kDiffuseSlotMask;
}

/** The material's entry; all zero (no stage) when it has none. */
MaterialFxEntry LoadMaterialFx( uint packedDiffuse )
{
    MaterialFxEntry e = (MaterialFxEntry)0;
    const uint slot = packedDiffuse >> kMaterialFxSlotShift;
    [branch]
    if ( slot != 0 )
    {
        StructuredBuffer<MaterialFxEntry> table = GD_HEAP( kMaterialFxTableSlot );
        e = table[slot];
    }
    return e;
}

/** World-space offset of a waving material's vertex (zCPolygon::ApplyMorphing); `previous` = last frame's. */
float3 MaterialWaveOffset( float3 positionWorld, uint packedDiffuse, bool previous )
{
    float3 offset = float3( 0.0, 0.0, 0.0 );
    const uint slot = packedDiffuse >> kMaterialFxSlotShift;
    [branch]
    if ( slot != 0 )
    {
        StructuredBuffer<MaterialFxEntry> table = GD_HEAP( kMaterialFxTableSlot );
        const float4 wave = table[slot].Wave;
        [branch]
        if ( wave.x > 0.0 )
        {
            const MaterialFxEntry frame = table[0];
            offset = ZenGinMaterialWaveOffset( positionWorld, wave, previous ? frame.Wave.x : frame.WaveTimeMs );
        }
    }
    return offset;
}

// World mesh: ZenGin moves a shared zCVertex once, with the waving material that reaches it first, so a non-waving
// material's vertices on the border to a waving one move too (zCPolygon::ApplyMorphing). Such a material's entry has
// Wave.x = -1; the waving material's slot for each wrapped world vertex (0 = none) sits behind this heap slot, two
// 16-bit slots per element (MaterialFx::GetWorldWaveSources).
static const uint kWorldWaveSourceSlot = 65530;   // D3D12GraphicsEngine::kWorldWaveSourceSlot

/** The MaterialFx slot whose wave moves world vertex `vid`; 0 = none. */
uint WorldWaveSource( uint vid )
{
    StructuredBuffer<uint> buf = GD_HEAP( kWorldWaveSourceSlot );
    uint count, stride;
    buf.GetDimensions( count, stride );
    const uint i = vid >> 1;
    return ( count > 1u && i < count ) ? ( buf[i] >> ( ( vid & 1u ) * 16u ) ) & 0xFFFFu : 0u;
}

/** The world vertex's wave source when its material borders a waving one, else 0 (its own material decides). */
uint WorldWaveBorderSource( uint vid, uint packedDiffuse )
{
    uint src = 0;
    const uint slot = packedDiffuse >> kMaterialFxSlotShift;
    [branch]
    if ( slot != 0 )
    {
        StructuredBuffer<MaterialFxEntry> table = GD_HEAP( kMaterialFxTableSlot );
        [branch]
        if ( table[slot].Wave.x < 0.0 ) src = WorldWaveSource( vid );
    }
    return src;
}

/** World-space offset of slot `src`'s wave at a position; 0 for slot 0 or a still entry. */
float3 MaterialSlotWaveOffset( float3 positionWorld, uint src, bool previous )
{
    float3 offset = float3( 0.0, 0.0, 0.0 );
    [branch]
    if ( src != 0 )
    {
        StructuredBuffer<MaterialFxEntry> table = GD_HEAP( kMaterialFxTableSlot );
        const float4 wave = table[src].Wave;
        [branch]
        if ( wave.x > 0.0 )
        {
            const MaterialFxEntry frame = table[0];
            offset = ZenGinMaterialWaveOffset( positionWorld, wave, previous ? frame.Wave.x : frame.WaveTimeMs );
        }
    }
    return offset;
}

/** MaterialWaveOffset for world vertex `vid`: a wave-border material's vertex moves with its wave source. */
float3 WorldWaveOffset( float3 positionWorld, uint vid, uint packedDiffuse, bool previous )
{
    float3 offset = float3( 0.0, 0.0, 0.0 );
    const uint slot = packedDiffuse >> kMaterialFxSlotShift;
    [branch]
    if ( slot != 0 )
    {
        StructuredBuffer<MaterialFxEntry> table = GD_HEAP( kMaterialFxTableSlot );
        const float wx = table[slot].Wave.x;
        [branch]
        if ( wx > 0.0 ) offset = MaterialSlotWaveOffset( positionWorld, slot, previous );
        else if ( wx < 0.0 ) offset = MaterialSlotWaveOffset( positionWorld, WorldWaveSource( vid ), previous );
    }
    return offset;
}

/** Tessellated world: WorldWaveOffset at a domain point. A wave-border patch blends its corners' sources by `bary`,
    so an edge between two moving corners follows their wave exactly and a still corner stays put. */
float3 WorldTessWaveOffset( float3 positionWorld, uint3 cornerSrc, float3 bary, uint packedDiffuse, bool previous )
{
    [branch]
    if ( any( cornerSrc != 0u ) )
    {
        return bary.x * MaterialSlotWaveOffset( positionWorld, cornerSrc.x, previous )
            + bary.y * MaterialSlotWaveOffset( positionWorld, cornerSrc.y, previous )
            + bary.z * MaterialSlotWaveOffset( positionWorld, cornerSrc.z, previous );
    }
    return MaterialWaveOffset( positionWorld, packedDiffuse, previous );
}

/** `uv` shifted by the material's scroll offset this frame. */
float2 TexAniUv( float2 uv, uint packedDiffuse )
{
    return uv + LoadMaterialFx( packedDiffuse ).Scroll;
}

/** ZenGin's MUL2 detail stage, folded into the gamma-space albedo (exact for diffuse light). */
float3 ApplyDetailTexture( float3 albedoGamma, float2 uv, SurfGrad g, MaterialFxEntry fx, SamplerState s )
{
    [branch]
    if ( fx.DetailScale > 0.0 )
    {
        Texture2D detail = GD_HEAP_MAT( fx.DetailSlot );
        const SurfGrad dg = SurfGradScaleUv( g, fx.DetailScale );
        albedoGamma = saturate( albedoGamma * 2.0 * detail.SampleGrad( s, uv * fx.DetailScale, dg.uvDx, dg.uvDy ).rgb );
    }
    return albedoGamma;
}

/** ZenGin's env overlay stage on the lit linear color: blended (additive for water) with alpha strength * sky-fog
    luma * the object's light, like zCProgMeshProto. Samples the reflection cube by the world reflection vector
    R = reflect( -V, N ), whose screen gradients come in as rDx/rDy. */
float3 ApplyEnvMap( float3 rgb, float3 N, float3 V, float3 rDx, float3 rDy, MaterialFxEntry fx, float objectLight, SamplerState s )
{
    [branch]
    if ( fx.EnvStrength != 0.0 )
    {
        StructuredBuffer<MaterialFxEntry> table = GD_HEAP( kMaterialFxTableSlot );
        const MaterialFxEntry frame = table[0];
        [branch]
        if ( frame.EnvCubeSlot != 0xFFFFFFFFu )
        {
            TextureCube cube = GD_HEAP( frame.EnvCubeSlot );
            const float3 c = cube.SampleGrad( s, reflect( -V, N ), rDx, rDy ).rgb;
            const float3 env = select( c <= 0.04045, c / 12.92, pow( ( c + 0.055 ) / 1.055, 2.4 ) );
            const float alpha = saturate( abs( fx.EnvStrength ) * frame.EnvGlobal * objectLight );
            rgb = fx.EnvStrength < 0.0 ? rgb + env * alpha : lerp( rgb, env, alpha );
        }
    }
    return rgb;
}

#endif // D3D12_MATERIALFX_HLSL
