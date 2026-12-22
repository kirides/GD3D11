// ZenGin's per-material stages (MaterialFx.h): texAniMap scroll, vertex waves, env overlay and detail texture. A
// diffuse index's top 16 bits name an entry of the table behind heap slot kMaterialFxTableSlot; 0 = none.
#ifndef D3D12_MATERIALFX_HLSL
#define D3D12_MATERIALFX_HLSL

#include "../../include/WaterVertexWaves.hlsl"
#include "SurfaceGrad.hlsl"
#include "../../include/ZenGinEnvMap.hlsl"

static const uint kMaterialFxTableSlot = 65535;
static const uint kMaterialFxSlotShift = 16;
static const uint kDiffuseSlotMask = 0x0000FFFFu;

struct MaterialFxEntry
{
    float2 Scroll;
    float  EnvStrength;   // < 0: additive; entry 0: an item's light inside a room (ApplyItemEnv)
    float  DetailScale;   // 0 = no detail texture
    uint   DetailSlot;
    uint   EnvCubeSlot;   // entry 0: the reflection cube, 0xFFFFFFFF = env mapping off
    float  EnvGlobal;     // entry 0: sky-fog luma * user strength * time-of-day light; else the ApplyItemEnv factor
    float  WaveTimeMs;    // entry 0: this frame's wave clock
    float4 Wave;          // { amplitude (0 = none), grid, time scale, wall }; entry 0: .x = last frame's clock,
                          // .y = 1 when static VOBs wave too (ObjectMaterialWaves)
    // Blend layer (MaterialLayer.hlsl; MaterialLayers.h: system\GD3D11\Materials\<material name>.json)
    // Entry 0: LayerDiffuse / LayerMask = ZenGin's env texture for objects / water, 0xFFFFFFFF = the cube
    uint   LayerDiffuse;  // the blend texture's slot, 0 = no layer
    uint   LayerMask;     // the mask's slot, 0xFFFFFFFF = the blend texture's alpha
    uint   LayerNormal;   // the blend texture's normal map, 0xFFFFFFFF = none
    uint   LayerOrm;      // packed like MatOrmIndex, 0xFFFFFFFF = keep the base ORM
    float  LayerUvScale;      // layer uv = uv * this
    float  LayerMaskUvScale;  // mask uv = uv * this
    float  LayerContrast;     // mask weight sharpened around 0.5
    uint   LayerMaskChannel;  // 0..3 = r, g, b, a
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
static const uint kWorldWaveSourceSlot = 65529;   // D3D12GraphicsEngine::kWorldWaveSourceSlot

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

/** MaterialWaveOffset for a static VOB vertex. ZenGin only waves world polygons, so objects stay still unless
    ObjectMaterialWaves is on. */
float3 ObjectWaveOffset( float3 positionWorld, uint packedDiffuse, bool previous )
{
    float3 offset = float3( 0.0, 0.0, 0.0 );
    const uint slot = packedDiffuse >> kMaterialFxSlotShift;
    [branch]
    if ( slot != 0 )
    {
        StructuredBuffer<MaterialFxEntry> table = GD_HEAP( kMaterialFxTableSlot );
        [branch]
        if ( table[0].Wave.y > 0.5 ) offset = MaterialWaveOffset( positionWorld, packedDiffuse, previous );
    }
    return offset;
}

/** `uv` shifted by the material's scroll offset this frame. */
float2 TexAniUv( float2 uv, uint packedDiffuse )
{
    return uv + LoadMaterialFx( packedDiffuse ).Scroll;
}

/** ZenGin's MUL2 detail stage, folded into the gamma-space albedo (exact for diffuse light). */
// The *Texel variant takes the detail texel fetched elsewhere (include/MaterialFetch.hlsl).
float3 ApplyDetailTexel( float3 albedoGamma, MaterialFxEntry fx, float3 detail )
{
    return fx.DetailScale > 0.0 ? saturate( albedoGamma * 2.0 * detail ) : albedoGamma;
}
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

/** A reflection blended over the lit color: rgb * keep + add. Sampled before the lighting, so the light loop carries
    four values instead of the frames, gradients and material fields the lookup needs. */
struct SurfaceOverlay
{
    float3 add;
    float  keep;
    bool   gammaSpace;   // blend the gamma-encoded color, as the original frame buffer did
};

float3 ApplyOverlay( float3 rgb, SurfaceOverlay o )
{
    [branch]
    if ( o.gammaSpace )
    {
        const float3 base = max( rgb, 0.0 );
        const float3 c = select( base <= 0.0031308, base * 12.92, 1.055 * pow( base, 1.0 / 2.4 ) - 0.055 ) * o.keep + o.add;
        return select( c <= 0.04045, c / 12.92, pow( ( c + 0.055 ) / 1.055, 2.4 ) );
    }
    return rgb * o.keep + o.add;
}

/** ZenGin's env overlay stage on the lit linear color: blended (additive for water) with alpha strength * sky-fog
    luma * the object's light, like zCProgMeshProto. Samples the reflection cube by the world reflection vector
    R = reflect( -V, N ), whose screen gradients come in as rDx/rDy. With ZenGin's own env texture (entry 0) R is taken
    off the vertex normal `geomN` and the blend runs in gamma space, as in the original frame buffer. */
SurfaceOverlay SampleEnvMap( float3 N, float3 geomN, float3 V, float3 rDx, float3 rDy, float3 viewX, float3 viewY,
                             MaterialFxEntry fx, float objectLight, SamplerState s )
{
    SurfaceOverlay o;
    o.add = 0.0;
    o.keep = 1.0;
    o.gammaSpace = false;
    [branch]
    if ( fx.EnvStrength != 0.0 )
    {
        StructuredBuffer<MaterialFxEntry> table = GD_HEAP( kMaterialFxTableSlot );
        const MaterialFxEntry frame = table[0];
        const bool water = fx.EnvStrength < 0.0;
        const uint envSlot = water ? frame.LayerMask : frame.LayerDiffuse;
        [branch]
        if ( frame.EnvGlobal > 0.0 && envSlot != 0xFFFFFFFFu )
        {
            Texture2D envTex = GD_HEAP( envSlot );
            const float3 R = reflect( -V, geomN );
            const float3x3 toView = float3x3( viewX, viewY, cross( viewX, viewY ) );
            float4 env;
            if ( water ) env = envTex.SampleGrad( s, ZenGinWaterEnvUv( R ), ZenGinWaterEnvUv( rDx ), ZenGinWaterEnvUv( rDy ) );
            else env = envTex.SampleGrad( s, ZenGinEnvUv( mul( toView, R ) ), ZenGinEnvUv( mul( toView, rDx ) ), ZenGinEnvUv( mul( toView, rDy ) ) );
            const float alpha = saturate( abs( fx.EnvStrength ) * frame.EnvGlobal * objectLight ) * env.a;
            o.add = env.rgb * alpha;
            o.keep = water ? 1.0 : 1.0 - alpha;
            o.gammaSpace = true;
        }
        else if ( frame.EnvCubeSlot != 0xFFFFFFFFu )
        {
            TextureCube cube = GD_HEAP( frame.EnvCubeSlot );
            const float3 c = cube.SampleGrad( s, reflect( -V, N ), rDx, rDy ).rgb;
            const float3 env = select( c <= 0.04045, c / 12.92, pow( ( c + 0.055 ) / 1.055, 2.4 ) );
            const float alpha = saturate( abs( fx.EnvStrength ) * frame.EnvGlobal * objectLight );
            o.add = env * alpha;
            o.keep = water ? 1.0 : 1.0 - alpha;
        }
    }
    return o;
}

/** Metal and glass items (GP_Slot bits 16..18, VobInfo::ItemEnv) shine whatever their material says (oCItem::Render). */
void ApplyItemEnv( uint gpSlot, inout MaterialFxEntry fx, inout float objectLight )
{
    const uint item = ( gpSlot >> 16u ) & 7u;
    [branch]
    if ( item != 0u && fx.EnvGlobal != 0.0 )
    {
        fx.EnvStrength = fx.EnvGlobal * ( ( item & 3u ) == 2u ? ZENGIN_ITEM_ENV_METAL : ZENGIN_ITEM_ENV_GLASS );
        [branch]
        if ( item & 4u )
        {
            StructuredBuffer<MaterialFxEntry> table = GD_HEAP( kMaterialFxTableSlot );
            objectLight = table[0].EnvStrength;
        }
    }
}

// Mip feedback (D3D12MipFeedback.h): the texture size, as log2 + 1, at which one texel would cover one pixel, maxed per
// diffuse heap slot into the buffer behind kMipFeedbackSlot. The texture streamer reads it back to decide how many mips
// each texture needs. Independent of what is resident: it depends on the uv gradients only. One atomic per distinct
// slot per wave (the visibility-buffer resolves mix materials in one wave).
static const uint kMipFeedbackSlot = 65530;
void MipFeedback( uint packedDiffuse, float2 uvDx, float2 uvDy )
{
#ifdef GD_MIP_FEEDBACK
    const uint slot = DiffuseSlot( packedDiffuse );
    // The finer axis decides, as anisotropic filtering does.
    const float m = max( min( dot( uvDx, uvDx ), dot( uvDy, uvDy ) ), 1e-12 );
    const uint need = (uint)clamp( ceil( -0.5 * log2( m ) ), 0.0, 14.0 ) + 1u;
    // Helper lanes take no part in wave ops: left in the loop below they would never find their slot first.
    if ( IsHelperLane() ) return;
    [branch] if ( WaveActiveAllEqual( slot ) )   // forward passes: one material per draw
    {
        const uint mx = WaveActiveMax( need );
        if ( WaveIsFirstLane() )
        {
            RWByteAddressBuffer fb = ResourceDescriptorHeap[kMipFeedbackSlot];
            fb.InterlockedMax( slot * 4u, mx );
        }
        return;
    }
    // Bounded and with a `done` flag, not `break`: DXC moves the code before a break out of the loop and then drops the
    // loop, so a mixed wave wrote only one lane's slot (see also MaterialFetch.hlsl).
    // https://github.com/microsoft/DirectXShaderCompiler/issues/5302
    // https://github.com/microsoft/DirectXShaderCompiler/issues/6109
    bool done = false;
    [loop] for ( uint n = 0u; n < 128u && !done; ++n )
    {
        const uint first = WaveReadLaneFirst( slot );
        [branch] if ( slot == first )
        {
            const uint mx = WaveActiveMax( need );
            if ( WaveIsFirstLane() )
            {
                RWByteAddressBuffer fb = ResourceDescriptorHeap[kMipFeedbackSlot];
                fb.InterlockedMax( first * 4u, mx );
            }
            done = true;
        }
    }
#endif
}

#endif // D3D12_MATERIALFX_HLSL
