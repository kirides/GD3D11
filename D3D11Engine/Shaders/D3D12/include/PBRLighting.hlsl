#pragma once
#include "SurfaceGrad.hlsl"

// IGPU_TUNING (global macro from D3D12ShaderBackend::AppendGlobalMacros): 1 on GPUs that share system memory,
// where registers and bandwidth, not ALU, limit the lit shaders. Defaults the cheaper permutations below.
#ifndef IGPU_TUNING
#define IGPU_TUNING 0
#endif
// Feature specialisation, set to 0 while the matching setting is off (see
// D3D12ShaderBackend::AppendGlobalMacros): the code is compiled out so it stops costing registers.
#ifndef FEAT_RT_SHADOWS
#define FEAT_RT_SHADOWS 1       // ray-traced sun/point shadow mask decode
#endif
#ifndef FEAT_OPAQUE_SSR
#define FEAT_OPAQUE_SSR 1       // temporal screen-space reflections on opaque surfaces
#endif
#ifndef FEAT_DDGI
#define FEAT_DDGI 1             // probe-volume GI and its fog glow
#endif

// Shared Forward+ lighting math for World.hlsl / Vob.hlsl / Skeletal.hlsl — previously triplicated verbatim
// across all three; now a single source of truth. Ported from the D3D11 feat/pbr branch (Shaders/include/
// PointLightShadows.h): Cook-Torrance GGX PBR, CSM sun shadow, point-light shadow cubes, and the tiled
// point-light accumulator.
//
// #include this AFTER the including shader has already declared (with its own, per-shader register slots):
//   #include "include/ForwardPlusTypes.hlsl"   (GPULight, LightGrid, TILE_SIZE, MAX_ACTIVE_LIGHTS, NUM_Z_SLICES,
//                                                NUM_CSM_CASCADES)
//   cbuffer FogCB    { ...; float3 CamPosWS; ...; }
//   cbuffer LightCB  { uint LightCount; uint NumTilesX; uint LimitLightIntensity; ...;
//                      float ProjA; float ProjB; float NearZ; float FarZ; }   -- the last 4 feed ComputeZSlice
//                      (ProjA/ProjB = reversed-Z depth->viewZ terms, matches LightCull.hlsl's CullCB;
//                      NearZ/FarZ = the log-distributed cluster Z range, also matching CullCB)
//   cbuffer ShadowCB { float4x4 CascadeViewProj[NUM_CSM_CASCADES]; float3 SunDirWS; float ShadowMapSize;
//                      float3 SunColor; float SunIntensity; float3 CascadeTexelWorld; float AmbientStrength;
//                      float ShadowAOStrength; float WorldAOStrength; ...; }
//   StructuredBuffer<GPULight> Lights; StructuredBuffer<uint> LightGridBuf;
//   Texture2DArray ShadowMap; SamplerComparisonState shadowCmp; Texture2DArray PointShadowCubes;
// PointShadowCubes is the STATIC (core) cube array. The DYNAMIC overlay array is not a declared binding: it
// is fetched bindlessly (SM6.6 ResourceDescriptorHeap) from LightCB's PointShadowDynIndex, so the second tier
// cost no root signature changes — LightCB already had a spare root constant in every one of these shaders.
// (HLSL globals are visible by name across the whole translation unit regardless of #include position, but
// they must be DECLARED — i.e. appear earlier in the file — before this header's functions reference them.)
//
// EvaluateOpaqueSSR (below) additionally needs: `uint SsrPrevColorIndex; uint SsrPrevDepthIndex;
// float4x4 SsrPrevViewProj;` in ShadowCB's screen-space-AO block (see World.hlsl's cbuffer for the exact
// layout) and `SamplerState smpAoClamp` declared before this include — the same sampler
// include/ScreenSpaceAO.hlsl already requires, reused rather than adding a second clamp sampler.

// Rain wet surface and water-film lobes (WetSurface, WetCoatSpecular), shared with the D3D11 deferred passes.
#include "../../include/RainWetnessSample.h"
#include "RtShadowMask.hlsl"

// This pixel's ray-traced shadow mask; 0 (nothing traced) when the pass doesn't read one. Only passes whose surface
// is the depth prepass' surface may call this: the mask belongs to that surface.
uint2 LoadRtShadowMask( float2 svposXY )
{
#if !FEAT_RT_SHADOWS
    return uint2( 0, 0 );
#else
    [branch] if ( RtShadowMaskIndex == 0u ) return uint2( 0, 0 );
    Texture2D<uint2> mask = GD_HEAP( RtShadowMaskIndex - 1u );
    return mask.Load( int3( svposXY, 0 ) );
#endif
}

// De-lights diffuse textures by lifting baked shadows and softening baked highlights
float3 DelightDiffuse( float3 linearAlbedo )
{
    float luminance = dot( linearAlbedo, float3( 0.2126, 0.7152, 0.0722 ) );
    // Normalize luminance variations caused by baked directional light
    float delightFactor = 1.0 / max( sqrt( luminance + 1e-4 ), 0.2 );
    return saturate( linearAlbedo * lerp( 1.0, delightFactor, 0.5 ) );
}

// Point-light shadow: returns 1 = lit, 0 = occluded. The cube stores the NATURAL hyperbolic z of the caster's
// 90-deg PerspectiveFovLH(near 15, far range*2). Reconstruct the same z from the fragment: the depth on a cube
// face is driven by the DOMINANT-AXIS distance (the face's view-space z), so zView = max(|dx|,|dy|,|dz|), then
// apply the LH projection z-map. Most acne bias is the PSO's hardware slope bias; add a small normal offset +
// constant. Rotated-disk PCF softens the edges; a camera-distance fade is applied at the call site.
//
// `encodedIndex` is GPULight::ShadowCubeIndex, HI-LO: LO 16 bits = STATIC (core) slot + 1, HI 16 bits =
// DYNAMIC (overlay) slot + 1, so 0 in a half means "no cube in that tier". The static cube is the declared
// t-register PointShadowCubes; the overlay is fetched bindlessly via LightCB's PointShadowDynIndex, and min()
// of the two is "occluded by either". `lightPos`/`range` are the CUBE's origin and far-plane basis
// (GPULight::ShadowOrigin/ShadowRange), NOT the light's own - co-located statics share one clustered cube.
//
// The static tier is half the overlay's resolution per axis, so its bias and PCF disk are scaled to match or
// it acnes on the flat walls it exists to occlude.
#ifndef POINT_SHADOW_LITE
#define POINT_SHADOW_LITE IGPU_TUNING   // 2 cube taps per tier instead of 4 (see SamplePointShadow)
#endif
#ifndef GPU_EXP_POINT_SHADOW
#define GPU_EXP_POINT_SHADOW 0   // -GPUEXPPOINTSHADOW:n timing experiment (GpuDebug::ExpPointShadow)
#endif
// Snow as geometry (World.hlsl PSSnowField): looks the cubes up this far below the surface, at the ground they hold
static float g_PointShadowSink = 0.0;

// A direction from a cube's centre to its texel in the tier's atlas (GPULightShared.h): page uv in xy, page in z.
// Faces follow the D3D cube convention, which D3D12PointShadows' kFaceDir/kFaceUp render. The face texel is kept
// half a texel inside its tile, so the comparison sampler's 2x2 footprint never reads a neighbouring tile.
float3 PointShadowAtlasUv( float3 dir, uint slot, uint faceSize )
{
    const float3 a = abs( dir );
    uint face;
    float ma;
    float2 st;
    if ( a.x >= a.y && a.x >= a.z ) {
        face = dir.x >= 0.0 ? 0u : 1u;
        ma = a.x;
        st = float2( dir.x >= 0.0 ? -dir.z : dir.z, -dir.y );
    } else if ( a.y >= a.z ) {
        face = dir.y >= 0.0 ? 2u : 3u;
        ma = a.y;
        st = float2( dir.x, dir.y >= 0.0 ? dir.z : -dir.z );
    } else {
        face = dir.z >= 0.0 ? 4u : 5u;
        ma = a.z;
        st = float2( dir.z >= 0.0 ? dir.x : -dir.x, -dir.y );
    }
    const float fs = (float)faceSize;
    const float2 texel = clamp( ( st / ma * 0.5 + 0.5 ) * fs, 0.5, fs - 0.5 );
    const uint perRow = (uint)kPointShadowPageSize / faceSize;
    const uint cubesPerPage = perRow * perRow / 6u;
    const uint tile = ( slot % cubesPerPage ) * 6u + face;
    const float2 px = float2( tile % perRow, tile / perRow ) * fs + texel;
    return float3( px * ( 1.0 / kPointShadowPageSize ), (float)( slot / cubesPerPage ) );
}

// The casters' constant depth bias (100 steps of the D16 atlas), applied here: the unit of a pipeline DepthBias is up
// to the driver on Vulkan (AMD's is twice D3D12's). The casters keep only the slope-scaled part (CreatePointShadow).
static const float kPointShadowCasterBias = 100.0 / 65535.0;

float SamplePointShadow( int encodedIndex, float3 wpos, float3 N, float3 lightPos, float range )
{
    wpos.y -= g_PointShadowSink;
#if GPU_EXP_POINT_SHADOW == 1
    return 1.0;
#endif
    int staticSlot = ( encodedIndex & kShadowSlotMask ) - 1;
    int dynSlot    = ( ( encodedIndex >> kShadowSlotShift ) & kShadowSlotMask ) - 1;
#if GPU_EXP_POINT_SHADOW == 2
    dynSlot = -1;
#endif
    if ( staticSlot < 0 )
        return 1.0;

    const float coarse = 2.0;   // static-tier texel footprint relative to the overlay's

    float3 d  = ( wpos + N * ( range * 0.01 * coarse ) ) - lightPos;   // normal-offset bias (world-space, uniform)
    float3 ad = abs( d );
    float  zView = max( ad.x, max( ad.y, ad.z ) );            // dominant cube-axis depth = the face's view-space z
    const float n = 15.0;
    float  f = range * 2.0;
    float  baseDepth = ( f / ( f - n ) ) * ( 1.0 - n / zView );        // same LH hyperbolic z the caster wrote
    float  compareDepth    = baseDepth - kPointShadowCasterBias - 0.001 * coarse;
    float  compareDepthDyn = baseDepth - kPointShadowCasterBias - 0.001;
    float3 L = normalize( d );

    // 4-tap rotated-disk PCF on a basis perpendicular to L; the offset grows with distance so the world-space
    // penumbra stays roughly constant across the range.
    float3 up = abs( L.y ) < 0.99 ? float3( 0, 1, 0 ) : float3( 1, 0, 0 );
    float3 t  = normalize( cross( up, L ) );
    float3 bt = cross( L, t );
    float  r  = ( 0.006 + 0.010 * saturate( zView / f ) ) * coarse;
    // The disk's two diagonals; the four taps are +a, -b, +b, -a
    const float3 diagA = ( t + bt ) * ( 0.7 * r ), diagB = ( t - bt ) * ( 0.7 * r );

    const bool hasDyn = dynSlot >= 0;
    float sh = 0.0;
    // POINT_SHADOW_LITE (iGPU, or low PointlightShadowQuality): the two ends of one diagonal only. Each comparison tap
    // already filters 2x2 texels, so the penumbra stays soft; these lookups dominate the lit resolves indoors.
#if GPU_EXP_POINT_SHADOW == 3
    const int kTaps = 2;
    const bool lite = true;
#elif GPU_EXP_POINT_SHADOW == 4
    const int kTaps = 1;
    const bool lite = true;
#else
    const int kTaps = POINT_SHADOW_LITE ? 2 : 4;
    const bool lite = POINT_SHADOW_LITE;
#endif
    [loop]
    for ( int k = 0; k < kTaps; ++k )
    {
        const int s = lite ? k * 3 : k;
        float3 off = ( s == 0 || s == 3 ) ? diagA : diagB;
        if ( s & 1 ) off = -off;
        const float3 o = L + off;   // not normalized: the atlas lookup only takes ratios
        float v = PointShadowCubes.SampleCmpLevelZero( shadowCmp, PointShadowAtlasUv( o, (uint)staticSlot, kPointShadowStaticFace ), compareDepth );
        [branch]
        // Not `&& v > 0.0`: skipping the overlay under an occluded static tap is exact, but the divergent branch cost
        // the torch-lit Xardas' tower +0.05 ms world resolve on the 7900 XTX (2bca5d0 vs 912d0ca, reproducible).
        if ( hasDyn )
        {
            // The overlay's texels are finer, so it takes the un-scaled bias and a proportionally tighter disk.
            Texture2DArray dynCubes = GD_HEAP( PointShadowDynIndex );
            const float3 od = L + off * ( 1.0 / coarse );
            v = min( v, dynCubes.SampleCmpLevelZero( shadowCmp, PointShadowAtlasUv( od, (uint)dynSlot, kPointShadowDynFace ), compareDepthDyn ) );
        }
        sh += v;
    }
    return sh / (float)kTaps;
}

// PCF footprint, expressed as a WORLD radius rather than a texel count. The kernel used to step
// texel * (1 + c*1.5), i.e. the filtered area grew ~4x per cascade split (~1.8 -> 12 -> 94 world units at a
// 2048^2 map with the default splits). On sub-texel, densely self-occluding geometry — grass above all — the
// far cascades then averaged a footprint that is essentially 100% blade-covered and collapsed into a solid,
// shapeless "everything is shadowed" mask, with a razor-sharp step at every split. Targeting a fixed world
// radius keeps the blur physically comparable across cascades; the clamp keeps every tap at least one texel
// apart (no sparse, aliasing kernel in the near cascade) and at most two (near shadows stay crisp).
static const float kPcfWorldRadius = 12.0;   // world units, half-width of the 5x5 kernel
static const float kPcfMinTexels   = 1.0;
static const float kPcfMaxTexels   = 2.0;

// Fraction of a cascade's footprint (per edge) used to cross-fade into the next cascade. Without it the
// cascade switch is a hard discontinuity — invisible on large flat surfaces, glaring on grass, where the two
// cascades disagree about how self-shadowed a blade is. D3D11 blends the same way (ShadowSampling.h's
// GetCascadeUVAndBounds blendFactor -> `shadow = lerp(shadow, shadowNext, blendFactor)`).
static const float kCascadeBlendBand = 0.12;

#ifndef SHADOW_PCF_LITE
#define SHADOW_PCF_LITE IGPU_TUNING   // cheaper penumbra kernel (see SampleCascadePCF)
#endif

// `texelWorld` = CascadeTexelWorld[c], passed in so a per-pixel cascade index never indexes the cbuffer array.
float SampleCascadePCF( float c, float texelWorld, float2 uv, float depth )
{
    const float texel = 1.0 / ShadowMapSize;
    // World extent this cascade covers = texels * world-units-per-texel. The kernel reaches 2 taps out per
    // axis, so the step that yields a kPcfWorldRadius half-width is radius / (2 * cascadeWorld) in UV.
    float cascadeWorld = max( texelWorld * ShadowMapSize, 1e-4 );
    float pcfStep = clamp( kPcfWorldRadius / ( 2.0 * cascadeWorld ),
                           kPcfMinTexels * texel, kPcfMaxTexels * texel );

    // Uniformity pre-test before committing to the full 5x5. Sample the kernel's centre and its four
    // corners; when all five agree the footprint is entirely lit or entirely occluded, the remaining 20
    // taps cannot return anything else, so bail with that value. Open sun and deep shade are the large
    // majority of shaded pixels, so the common case becomes 5 taps instead of 25 and only transition
    // pixels pay 30. shadowCmp is a COMPARISON_MIN_MAG_LINEAR sampler, so a tap that straddles a shadow
    // edge comes back fractional and fails both tests — the predicate errs towards the full kernel.
    //
    // The pre-taps sit at the kernel's full extent, so fooling it needs an occluder that fits entirely
    // between a corner and the centre, i.e. sub-2-texel detail. Dense sub-texel casters (grass — see the
    // kPcfWorldRadius note above) are the one case that can read "solid" for a footprint the full kernel
    // would have averaged to a partial value; that is the first thing to check if far-cascade vegetation
    // shadows go back to looking like a flat black mask.
    const float2 kPre[5] = { float2( 0, 0 ), float2( -2, -2 ), float2( 2, -2 ), float2( -2, 2 ), float2( 2, 2 ) };
    float pre = 0.0;
    [unroll] for ( int p = 0; p < 5; ++p )
        pre += ShadowMap.SampleCmpLevelZero( shadowCmp, float3( uv + kPre[p] * pcfStep, c ), depth );
    if ( pre == 0.0 ) return 0.0;
    if ( pre == 5.0 ) return 1.0;

    float sh = 0.0;
#if SHADOW_PCF_LITE
    // Penumbra pixels: 3x3 taps at 1.5 steps (each comparison tap already filters 2x2 texels, so this covers
    // ~75% of the 5x5's footprint) = 14 fetches in total with the pre-test instead of 30.
    const float liteStep = pcfStep * 1.5;
    [unroll] for ( int y = -1; y <= 1; ++y )
    [unroll] for ( int x = -1; x <= 1; ++x )
        sh += ShadowMap.SampleCmpLevelZero( shadowCmp, float3( uv + float2( x, y ) * liteStep, c ), depth );
    return sh / 9.0;
#else
    [unroll] for ( int y = -2; y <= 2; ++y )
    [unroll] for ( int x = -2; x <= 2; ++x )
        sh += ShadowMap.SampleCmpLevelZero( shadowCmp, float3( uv + float2( x, y ) * pcfStep, c ), depth );
    return sh / 25.0;
#endif
}

// Returns 1.0 = fully lit, 0.0 = fully occluded. Picks the first cascade whose footprint contains the point
// (0 tightest), applies a per-cascade world-space normal bias, and does a PCF tap. Mirrors the D3D11
// ComputeCascadedShadowValueSoft selection/bounds (GetCascadeUVAndBounds) minus the blue-noise/PCSS machinery.
//
// `N` is the BIAS normal and does not have to be the shading normal: what it is for is pushing the lookup off
// the caster, so it must describe the real surface. Vegetation.hlsl deliberately passes the card's geometric
// normal here while shading with an up-bent one — feeding the faked world-up normal in would drive slopeScale
// (and therefore the whole bias) to ~0 on near-edge-on blades, which is what made grass self-shadow itself
// into a flat black mask.
//
// Bias matches D3D11's scheme (Shaders/ShadowSampling.h ComputeCascadedShadowValueSoft + its PS_Diffuse/
// PS_FP_ShadowMask/PS_DS_AtmosphericScattering call sites): the real bias is the world-space normal offset,
// SLOPE-SCALED so it's ~0 for a surface facing the sun and only grows at grazing angles — a flat offset (as
// this used to be) over-biases front-facing ground/wall contacts and detaches the shadow from its caster
// (peter-panning). The NDC-depth compare bias is a tiny constant (D3D11: 0.000003) only meant to fight
// self-shadow z-fighting at zero slope — NOT a general-purpose bias. This cascade's ortho depth range
// (orthoFar-orthoNear, see ComputeCascadeMatrices) commonly spans several thousand world units, so the old
// 0.0015 constant here was ~500x too large — worth 10+ world units of erroneous depth offset on its own.
//
// `vertLighting` is Gothic's baked static vertex light, and it is what this returns when NO cascade claims the
// point — exactly D3D11's scheme, where `float shadow = vertLighting;` is the initialiser of both PS_Diffuse's
// shadow and ComputeCascadedShadowValueSoft's (ShadowSampling.h), surviving whenever the cascade search
// fails. Returning a flat 1.0 here (as this used to) hands full sun to any interior past the CSM range.
float ComputeSunShadow( float3 wpos, float3 N, float vertLighting )
{
    [branch] if ( SunIntensity <= 0.0 ) return 0.0;   // no sun or moon: every use of the result is scaled by SunIntensity
    const float margin = 1.5 / ShadowMapSize;   // (the kernel step now lives in SampleCascadePCF)
    const float constantDepthBias = 0.000003;

    float rawNoL = dot( N, SunDirWS );
    float shadowNoL = saturate( rawNoL );
    float slopeScale = sqrt( saturate( 1.0 - shadowNoL * shadowNoL ) );

    // Project into every cascade first (cheap ALU), then run the PCF kernel at most twice: one copy of it in the
    // shader instead of one per cascade and per blend target.
    int sel = -1, nxt = -1;
    int lastCascade = 0;   // NumShadowCascades may leave the far slots unused: their texel size is 0
    float3 selUvz = 0.0, nxtUvz = 0.0;
    float selTexel = 0.0, nxtTexel = 0.0;
    [unroll]
    for ( int c = 0; c < NUM_CSM_CASCADES; ++c )
    {
        if ( CascadeTexelWorld[c] > 0.0 ) lastCascade = c;
        float3 biased = wpos + N * ( slopeScale * CascadeTexelWorld[c] );   // normal bias, slope- and texel-scaled
        float3 sp = mul( float4( biased, 1.0 ), CascadeViewProj[c] ).xyz;
        float2 uv = sp.xy * float2( 0.5, -0.5 ) + 0.5;
        bool inside = uv.x > margin && uv.x < 1.0 - margin && uv.y > margin && uv.y < 1.0 - margin &&
                      sp.z >= 0.0 && sp.z <= 1.0;
        if ( sel >= 0 && nxt < 0 && c == sel + 1 && inside ) { nxt = c; nxtUvz = float3( uv, sp.z ); nxtTexel = CascadeTexelWorld[c]; }
        if ( sel < 0 && inside ) { sel = c; selUvz = float3( uv, sp.z ); selTexel = CascadeTexelWorld[c]; }
    }
    [branch] if ( sel < 0 )
        return vertLighting;   // outside all cascades → fall back to baked light (see the header note)

    // Cross-fade across the footprint's outer band into the next (coarser) cascade when it covers the point;
    // past the last one into the baked vertLighting, so the shadow range does not end on a ring.
    float2 toBorder = min( selUvz.xy, 1.0 - selUvz.xy );
    float  blend = saturate( 1.0 - min( toBorder.x, toBorder.y ) / kCascadeBlendBand );
    const bool last = sel == lastCascade;
    const bool useNext = blend > 0.0 && nxt >= 0;

    float sh = 0.0;
    [loop]
    for ( int k = 0; k < 2; ++k )
    {
        const bool second = k == 1;
        if ( second && !useNext ) break;
        float3 uvz = second ? nxtUvz : selUvz;
        float s = SampleCascadePCF( (float)( second ? nxt : sel ), second ? nxtTexel : selTexel, uvz.xy, uvz.z - constantDepthBias );
        if ( ( second ? nxt : sel ) == lastCascade ) s = lerp( s, vertLighting, FarCascadeFade );
        sh = second ? lerp( sh, s, blend ) : s;
    }
    return ( last && blend > 0.0 ) ? lerp( sh, vertLighting, blend ) : sh;
}

// ComputeSunShadow with the ray-traced sun where the mask has it, cross-faded into the CSM at its edge
float ComputeSunShadow( uint2 rtMask, float3 wpos, float3 N, float vertLighting )
{
    float weight = ( rtMask.x & kRtMaskTraced ) != 0u ? RtMaskSunWeight( rtMask ) : 0.0;
    [branch] if ( weight >= 1.0 ) return RtMaskSunVisibility( rtMask );
    float csm = ComputeSunShadow( wpos, N, vertLighting );
    return weight > 0.0 ? lerp( csm, RtMaskSunVisibility( rtMask ), weight ) : csm;
}

// The bindless ORM SRV index (MatOrmIndex, b6) packs the FxMap's channel layout into its top 2 bits — see
// D3D12GraphicsEngine.cpp's EncodeOrmSlot (mirrors MyDirectDrawSurface7::AvailableMaterials). This lets one
// bound texture stand in for whatever _ORM/_OR/_R map the material actually shipped, instead of every material
// paying for a full 3-channel _ORM.DDS. Keep the two in sync.
static const uint ORM_INDEX_MASK  = 0x0FFFFFFFu;   // bits 28-29: backlit class, 30-31: FxMap layout
static const uint ORM_FORMAT_SHIFT = 30;

// Returns {AO, Roughness, Metallic}, decoded per the packed format:
//   0 = ORM       (_ORM.DDS, or the 1x1 default when the material has no FxMap): r=AO g=Roughness b=Metallic
//   1 = AoRoughness (_OR.DDS): r=AO g=Roughness, Metallic defaults to 0
//   2 = Roughness   (_R.DDS):  r=Roughness only, AO defaults to 1, Metallic to 0
// DecodeOrm is the decode alone, for a texel fetched elsewhere (include/MaterialFetch.hlsl).
float3 DecodeOrm( uint packedOrmIndex, float4 s )
{
    uint fmt = packedOrmIndex >> ORM_FORMAT_SHIFT;
    if ( fmt == 1 ) return float3( s.r, s.g, 0.0 );
    if ( fmt == 2 ) return float3( 1.0, s.r, 0.0 );
    return s.rgb;
}
float3 SampleOrm( uint packedOrmIndex, float2 uv, SurfGrad g )
{
    Texture2D ormTex = GD_HEAP_MAT( packedOrmIndex & ORM_INDEX_MASK );
    return DecodeOrm( packedOrmIndex, ormTex.SampleGrad( smp, uv, g.uvDx, g.uvDy ) );
}

// --- Cook-Torrance GGX PBR (ported verbatim from the D3D11 feat/pbr branch: Shaders/include/PointLightShadows.h) ---
static const float PBR_PI = 3.14159265;

float3 SrgbToLinear( float3 c )   // accurate sRGB EOTF — linearize gamma-encoded albedo so lighting is done in linear space
{
    return select( c <= 0.04045, c / 12.92, pow( ( c + 0.055 ) / 1.055, 2.4 ) );
}

// Half precision for the light loop's bounded [0,1] quantities only. Positions must stay fp32 (Gothic
// world coordinates reach ~+-60,000, past fp16's usable range), as must the GGX D/G terms and accumulators.
#ifndef USE_FP16_LIGHTING
#define USE_FP16_LIGHTING 1
#endif
#if USE_FP16_LIGHTING
typedef float16_t  lf_t;
typedef float16_t3 lf_t3;
#else
typedef float  lf_t;
typedef float3 lf_t3;
#endif

float  PBR_SafeRoughness( float r ) { return max( saturate( r ), 0.045 ); }
float  PBR_DistributionGGX( float NdotH, float roughness )
{
    float a = roughness * roughness;
    float a2 = a * a;
    // denom >= a2 for any NdotH in [0,1], so the guard only has to keep it off zero. It used to clamp the whole
    // PI*denom^2 at 1e-4, which bit below roughness ~0.27: the peak D = 1/(PI*a2) collapsed to a2/1e-4
    // (roughness 0.2: 16 instead of 199; 0.045: 0.04 instead of 77,600), so the glossiest surfaces lost their
    // highlight. The caller's kMaxSpecularBrdf caps the real peak.
    float denom = max( NdotH * NdotH * ( a2 - 1.0 ) + 1.0, 1e-7 );
    return a2 / ( PBR_PI * denom * denom );
}
float  PBR_GeometrySchlickGGX( float NdotX, float roughness )
{
    float r = roughness + 1.0;
    float k = ( r * r ) / 8.0;
    return NdotX / max( NdotX * ( 1.0 - k ) + k, 1e-4 );
}
float  PBR_GeometrySmith( float NdotV, float NdotL, float roughness )
{
    return PBR_GeometrySchlickGGX( NdotV, roughness ) * PBR_GeometrySchlickGGX( NdotL, roughness );
}
lf_t  PBR_Pow5( lf_t x ) { lf_t x2 = x * x; return x2 * x2 * x; }
lf_t3 PBR_FresnelSchlick( lf_t cosTheta, lf_t3 F0 ) { return F0 + ( lf_t( 1.0 ) - F0 ) * PBR_Pow5( saturate( lf_t( 1.0 ) - cosTheta ) ); }
#if USE_FP16_LIGHTING
// Full-precision overload for callers outside the light loop, chiefly the opaque-SSR weight in PSMain —
// without it those call sites silently narrow. See EvaluateOpaqueSSR on why that weight is sensitive.
float  PBR_Pow5( float x ) { float x2 = x * x; return x2 * x2 * x; }
float3 PBR_FresnelSchlick( float cosTheta, float3 F0 ) { return F0 + ( 1.0 - F0 ) * PBR_Pow5( saturate( 1.0 - cosTheta ) ); }
#endif

// Full Cook-Torrance (energy-conserving diffuse + specular). attenuation folds in falloff/shadow; NdotL applied here.
// specularScale scales ONLY the specular lobe (diffuse is untouched): 0 turns the light into a pure area-brightener.
// Mirrors D3D11's `spec = PLS_CalcBlinnPhongLighting(...) * light.Color.w` in ForwardPlusLighting.hlsl /
// CS_TiledShading.hlsl / PS_DS_PointLight*.hlsl — see ApplyTiledLight for who passes 0.
float3 PBR_DirectLighting( float3 baseColor, float3 lightColor, float3 N, float3 V, float3 L,
                           float roughness, float metallic, float attenuation, float specularScale )
{
    float NdotL = saturate( dot( N, L ) );
    // NdotV must not gate anything: normal-mapped N faces away from V on grazing-viewed slopes.
    if ( NdotL <= 0.0 || attenuation <= 0.0 ) return 0.0;
    // abs (Frostbite): a back-facing facet mirrors; saturate cut spec to 0 next to its 1/k peak (crescent holes).
    float NdotV = abs( dot( N, V ) ) + 1e-5;
    // V == -L (light straight behind the surface point as seen from the camera) makes V + L zero, and
    // normalize(0) is NaN. Guarded so it can't poison the HDR target (bloom spreads one NaN into a box).
    float3 VL = V + L;
    float3 H = VL * rsqrt( max( dot( VL, VL ), 1e-8 ) );
    float NdotH = saturate( dot( N, H ) );
    float VdotH = saturate( dot( V, H ) );
    // PBR_DistributionGGX/PBR_GeometrySchlickGGX both take PERCEPTUAL roughness and do their own internal
    // a=roughness*roughness conversion (matching the standard Karis/Epic GGX helper shape they're written
    // as) — do NOT square here first. This used to read `PBR_SafeRoughness(roughness*roughness)`, which fed
    // an already-squared alpha into functions that square it AGAIN, producing an effective a2==roughness^8
    // instead of roughness^4. That over-tightened the NDF so severely that any roughness below ~0.8 or so
    // collapsed the specular lobe to a near-invisible pinpoint (surface reads as flat diffuse, since only
    // the roughness-independent diffuse term remains visible), while roughness near 1.0 stayed wide enough
    // to actually show up — i.e. RAISING roughness looked GLOSSIER and lowering it looked MORE diffuse,
    // backwards from every other roughness convention in this file (EvaluateSkyIBL, EnvBRDFApprox,
    // ComputeSpecularOcclusion all correctly take perceptual roughness untouched). Reported 2026-08-28 by
    // the maintainer testing the DefaultMaterialRoughness debug slider.
    float  cr = PBR_SafeRoughness( roughness );
    lf_t   cm = lf_t( saturate( metallic ) );
    lf_t3  albedo16 = lf_t3( baseColor );
    lf_t3  F0 = lerp( lf_t3( 0.04, 0.04, 0.04 ), albedo16, cm );
    float  D = PBR_DistributionGGX( NdotH, cr );
    float  G = PBR_GeometrySmith( NdotV, NdotL, cr );
    lf_t3  F = PBR_FresnelSchlick( lf_t( VdotH ), F0 );
    // The specular BRDF term is unbounded: at the minimum roughness D alone peaks at 1/(pi*a2) ~ 77,600, and
    // a grazing V/L pair multiplies that by ~13 more. Narrowed to fp16 (max 65,504) it became +Inf, then
    // Inf * a zero light-colour channel = NaN, written into the HDR target for a frame and spread by bloom
    // into flickering black boxes (indoors, many lights). So it stays fp32 and is capped well below what an
    // fp16 render target can hold even after a few lights add up; on screen the cap is still pure white.
    static const float kMaxSpecularBrdf = 2048.0;
    float  specBrdf = min( ( D * G ) / max( 4.0 * NdotV * NdotL, 1e-4 ) * specularScale, kMaxSpecularBrdf );
    lf_t3  kD = ( lf_t( 1.0 ) - F ) * ( lf_t( 1.0 ) - cm );
    lf_t3  diffuse = kD * albedo16 * lf_t( 1.0 / PBR_PI );
    return ( float3( diffuse ) + float3( F ) * specBrdf ) * lightColor * ( NdotL * attenuation );
}

// --- Sky image-based lighting (indirect diffuse + specular) -----------------------------------------------
// Consumes the two cubes built by Shaders/D3D12/SkyIbl.hlsl, whose bindless indices arrive in the ShadowCB
// sky tail (SkyIrradianceIndex / SkySpecularIndex / SkySpecularMips / SkyIblIntensity — see the CB declaration
// in the including shader). Replaces the flat greyscale ambient that used to be the ENTIRE indirect term:
// that had no specular at all, so metals (where the Cook-Torrance kD is 0) went black outside direct light,
// and roughness had no influence on ambient whatsoever.

// Karis' analytic environment BRDF ("Mobile" approximation from the UE4 course notes). Stands in for the
// split-sum DFG lookup table, which saves shipping and binding a LUT texture; the error is well under the
// precision this scene needs. Returns the (scale, bias) applied to F0.
float2 EnvBRDFApprox( float NdotV, float roughness )
{
    const float4 c0 = float4( -1.0, -0.0275, -0.572, 0.022 );
    const float4 c1 = float4( 1.0, 0.0425, 1.04, -0.04 );
    float4 r = roughness * c0 + c1;
    float a004 = min( r.x * r.x, exp2( -9.28 * NdotV ) ) * r.x + r.y;
    return float2( -1.04, 1.04 ) * a004 + r.zw;
}

// Specular occlusion (Lagarde, "Moving Frostbite to PBR"). Applying the diffuse AO term directly to indirect
// specular is wrong — it over-occludes glossy surfaces, whose reflection lobe is far narrower than the
// hemisphere the AO was integrated over. This widens the effective occlusion as roughness grows.
float ComputeSpecularOcclusion( float NdotV, float ao, float roughness )
{
    return saturate( pow( abs( NdotV + ao ), exp2( -16.0 * roughness - 1.0 ) ) - 1.0 + ao );
}

// Indirect specular of the sky cube alone, before SkyIblIntensity (EvaluateSkyIBL's specular half).
// Split-sum weight of the environment radiance a surface reflects toward V (prefiltered radiance * it)
float3 SpecularEnvWeight( float3 N, float3 V, float3 albedo, float roughness, float metallic, float ao )
{
    float  NdotV = saturate( dot( N, V ) );
    float  cr = saturate( roughness );
    float3 F0 = lerp( float3( 0.04, 0.04, 0.04 ), albedo, saturate( metallic ) );
    float2 ab = EnvBRDFApprox( NdotV, cr );
    // Multiple-scattering energy compensation (Fdez-Aguera): rough metals otherwise lose up to a third.
    return ( F0 * ab.x + ab.y ) * ComputeSpecularOcclusion( NdotV, ao, cr ) * ( 1.0 + F0 * ( 1.0 / max( ab.x + ab.y, 0.05 ) - 1.0 ) );
}

float3 EvaluateSkySpecular( float3 N, float3 V, float3 albedo, float roughness, float metallic, float ao )
{
    TextureCube specTex = GD_HEAP( SkySpecularIndex );
    // Perceptual roughness maps to mip via sqrt so the sharp end of the chain gets the resolution it needs
    // (a linear map spends too many mips on the mirror-like range nothing in Gothic uses).
    float  mip = sqrt( saturate( roughness ) ) * ( SkySpecularMips - 1.0 );
    float3 prefiltered = specTex.SampleLevel( smp, reflect( -V, N ), mip ).rgb;
    return prefiltered * SpecularEnvWeight( N, V, albedo, roughness, metallic, ao );
}

// Diffuse energy left after the Fresnel and metal share, as the direct term removes it
float3 DiffuseKd( float3 albedo, float metallic )
{
    float cm = saturate( metallic );
    return ( 1.0 - lerp( float3( 0.04, 0.04, 0.04 ), albedo, cm ) ) * ( 1.0 - cm );
}

// Returns the full indirect term (diffuse + specular). `ao` is the combined diffuse occlusion
// (vertex-light AO * material AO * SSAO); the caller has already folded those together.
float3 EvaluateSkyIBL( float3 N, float3 V, float3 albedo, float roughness, float metallic, float ao )
{
    TextureCube irrTex  = GD_HEAP( SkyIrradianceIndex );
    float3 diffuse = irrTex.SampleLevel( smp, N, 0 ).rgb * albedo * DiffuseKd( albedo, metallic ) * ao;
    float3 specular = EvaluateSkySpecular( N, V, albedo, roughness, metallic, ao );

    // SkyIblIntensity is NOT the raw user knob — UploadSkyIblConstants premultiplies it with the ambient
    // strength and the radiance normalization, so this one factor is the complete ambient scale.
    return ( diffuse + specular ) * SkyIblIntensity;
}

// --- Sky visibility ----------------------------------------------------------------------------------------
// Reads the top-down rain occlusion map (RainViewProj/RainShadowIndex; its casters are back faces, so ceilings
// and roof undersides, never the ground itself). A centre tap plus 8 directions marched outward along a ~39 deg
// cone, so a room's walls count through the ceiling around them. 1 = open sky, 0 = enclosed, -1 = no map.
// The ring only takes sky away: a covered centre stays covered. Beyond a tunnel's or canal's own ceiling the map
// holds nothing (the ground above faces up and is never a caster), so ring taps there read as open sky and used
// to let 60% of the sky into every underground passage.
static const float SKYVIS_BIAS = 30.0;   // world units an occluder must clear the receiver by
static const float SKYVIS_CONE = 0.8;    // cone rise per unit of lateral distance
static const float2 kSkyVisDirs[8] = {
    float2( 1.0, 0.0 ), float2( 0.7071, 0.7071 ), float2( 0.0, 1.0 ), float2( -0.7071, 0.7071 ),
    float2( -1.0, 0.0 ), float2( -0.7071, -0.7071 ), float2( 0.0, -1.0 ), float2( 0.7071, -0.7071 )
};
#ifndef SKY_VISIBILITY_LITE
#define SKY_VISIBILITY_LITE IGPU_TUNING   // 9 taps instead of 25
#endif
#if SKY_VISIBILITY_LITE
static const uint  SKYVIS_DIR_STEP = 2;   // 4 directions
static const uint  SKYVIS_RADII_COUNT = 2;
#else
static const uint  SKYVIS_DIR_STEP = 1;
static const uint  SKYVIS_RADII_COUNT = 3;
#endif
static const float kSkyVisRadii[3] = { 150.0, 450.0, 1200.0 };

float SampleSkyVisibility( float3 wpos, float3 N )
{
    [branch]
    if ( RainShadowIndex == 0xFFFFFFFFu ) return -1.0;
    Texture2D occMap = GD_HEAP( RainShadowIndex );

    float4 clip = mul( float4( wpos + N * 20.0, 1.0 ), RainViewProj );
    float2 uv = clip.xy * float2( 0.5, -0.5 ) + 0.5;
    if ( any( uv < 0.0 ) || any( uv > 1.0 ) || clip.z < 0.0 || clip.z > 1.0 )
        return 1.0;   // outside the map: assume open sky, like the wetness lookup

    // World -> clip scale per axis (row-vector mul, so the columns of RainViewProj).
    float2 uvPerWorld = 0.5 * float2( length( float3( RainViewProj._11, RainViewProj._21, RainViewProj._31 ) ),
                                      length( float3( RainViewProj._12, RainViewProj._22, RainViewProj._32 ) ) );
    float zPerWorld = length( float3( RainViewProj._13, RainViewProj._23, RainViewProj._33 ) );

    float center = occMap.SampleCmpLevelZero( shadowCmp, uv, clip.z - SKYVIS_BIAS * zPerWorld );
    [branch] if ( center == 0.0 ) return 0.0;   // covered, whatever the ring finds
    float ring = 0.0;
    [unroll]
    for ( uint d = 0; d < 8; d += SKYVIS_DIR_STEP )
    {
        float open = 1.0;
        [unroll]
        for ( uint r = 0; r < SKYVIS_RADII_COUNT; ++r )
        {
            float rad = kSkyVisRadii[r];
            float2 tapUv = uv + kSkyVisDirs[d] * ( rad * uvPerWorld );
            float tapZ = clip.z - ( SKYVIS_BIAS + rad * SKYVIS_CONE ) * zPerWorld;
            open = min( open, occMap.SampleCmpLevelZero( shadowCmp, tapUv, tapZ ) );
        }
        ring += open;
    }
    ring *= float( SKYVIS_DIR_STEP ) / 8.0;
    return center * lerp( 1.0, ring, 0.6 );
}

// Tangent-space normal-map support (ported from feat/pbr Toolbox.h). Both conventions below are the D3D11
// path's (Shaders/Toolbox.h) verbatim — D3D12ShaderBackend injects the same two -D macros the D3D11
// ShaderRegistry's normalmappingConfigurationBuilder does, so a normal map decodes identically on both
// backends. Do not hardcode either of them here.
#ifndef NORMAL_MAP_MODE
// 1 = OpenGL (Y+)
// 2 = DirectX (Y-)
#define NORMAL_MAP_MODE 1
#endif

#ifndef NORMAL_MAP_RESTORE_Z
// NORMAL_MAP_RESTORE_Z reconstructs B from RG, which is what makes BC5 (2-channel) normal maps usable.
// 0 = sample the stored XYZ (three-channel maps only).
#define NORMAL_MAP_RESTORE_Z 1
#endif

// dp1/dp2 = the screen gradients of the surface position, duv1/duv2 those of the uv. Byte-for-byte the same
// function as Toolbox.h's cotangent_frame (which takes ddx/ddy itself), and it MUST be called the same way:
// D3D11 passes -position, so the position gradients come in negated (see PerturbNormal below).
// T and B come out as the gradients of u and v times dot( N, cross( dp1, dp2 ) ), which has one fixed sign for
// front faces, so mirrored UV islands need no handedness test. With the negated gradients that sign gives
// (-grad u, -grad v); negating T leaves the OpenGL (Y+) frame (grad u, -grad v) that TangentFrameExplicit also
// builds. Change it in BOTH files at once so the backends never drift apart.
float3x3 CotangentFrame( float3 N, float3 dp1, float3 dp2, float2 duv1, float2 duv2 )
{
    float3 dp2perp = cross( dp2, N ), dp1perp = cross( N, dp1 );
    float3 T = dp2perp * duv1.x + dp1perp * duv2.x;
    float3 B = dp2perp * duv1.y + dp1perp * duv2.y;
    T = -T;
    // Collapsed UVs (duv1 = duv2 = 0) give T = B = 0, and rsqrt(0) * 0 is NaN; the floor turns that into the frame
    // (0, 0, N), so the sampled normal degrades to N instead of poisoning every lighting term.
    float invmax = rsqrt( max( max( dot( T, T ), dot( B, B ) ), 1e-30 ) );
    return float3x3( T * invmax, B * invmax, N );
}
// strength scales the unpacked XY before Z is reconstructed — 1.0 is a full-strength normalmap; a lower value
// (e.g. the wet-ground distortion fallback in World.hlsl) flattens the perturb toward the base normal N.
// Mirrors Toolbox.h's perturb_normal_restore_z / perturb_normal_rgb (strength == normalmapDepth there).
//
// The gradients are of the WORLD position here, where D3D11's equivalent parameter (confusingly named `V`) is
// the VIEW position — PS_Diffuse.hlsl passes Input.vViewPosition, not a view *direction*. The space difference
// is harmless: p_world = R*p_view + camPos, so ddx/ddy differ only by the camera rotation R, N is rotated by
// the same R, and cross products commute with a proper rotation — the frame just comes out world-space,
// which is what the callers want. The SIGN is not harmless: D3D11 calls cotangent_frame( N, -V ), and
// negating p negates dp1/dp2 and therefore BOTH T and B, which is a 180-degree spin of the tangent frame
// about N (equivalent to negating nrm.xy). NORMAL_MAP_MODE flips only y and the handedness factor flips
// only T, so no combination of those two can stand in for this — negate them, exactly like D3D11 does.
float3x3 CotangentFrame( float3 N, SurfGrad g )
{
    return CotangentFrame( N, -g.posDx, -g.posDy, g.uvDx, g.uvDy );
}

// The tangent-space normal from a normal-map texel (BC5/BC1: Z reconstructed when NORMAL_MAP_RESTORE_Z).
float3 DecodeNormalTexel( float4 texel, float strength )
{
#if NORMAL_MAP_RESTORE_Z == 1
    float2 nxy = texel.xy * 2.0 - 1.0;
  #if NORMAL_MAP_MODE == 2
    nxy.y = -nxy.y;   // flip G channel for DirectX-convention normal maps
  #endif
    nxy *= strength;
    float  nz  = sqrt( saturate( 1.0 - dot( nxy, nxy ) ) );   // reconstruct Z (BC5/BC1)
    return normalize( float3( nxy, nz ) );
#else
    float3 nrm = texel.xyz * 2.0 - 1.0;
  #if NORMAL_MAP_MODE == 2
    nrm.y = -nrm.y;
  #endif
    nrm.xy *= strength;
    return normalize( nrm );
#endif
}

// The *Texel variants take the normal-map texel fetched elsewhere (include/MaterialFetch.hlsl).
float3 PerturbNormalTexel( float3 N, SurfGrad g, float4 texel, float strength = 1.0 )
{
    return normalize( mul( DecodeNormalTexel( texel, strength ), CotangentFrame( N, g ) ) );
}

float3 PerturbNormal( float3 N, SurfGrad g, Texture2D nrmTex, float2 uv, SamplerState samp, float strength = 1.0 )
{
    return PerturbNormalTexel( N, g, nrmTex.SampleGrad( samp, uv, g.uvDx, g.uvDy ), strength );
}

// Builds a TBN from a precomputed (MikkTSpace) vertex tangent. tangent.w is the bitangent handedness sign.
// N and tangent.xyz must be in the same space (world space here). Direct port of Toolbox.h's
// tangent_frame_explicit (D3D11's view-space equivalent) — same Gram-Schmidt re-orthonormalization, same
// single place (the caller's packed handedness sign) that controls handedness.
float3x3 TangentFrameExplicit( float3 N, float3 T, float sign )
{
    T = normalize( T - N * dot( N, T ) );
    float3 B = cross( N, T ) * sign;
    return float3x3( T, B, N );
}

// perturb_normal variant that prefers a precomputed vertex tangent and falls back to the screen-space-
// derivative CotangentFrame when the tangent is absent/degenerate (e.g. quad marks, VOBs, skeletals — none
// of which carry a packed tangent) — mirrors Toolbox.h's tangent-taking perturb_normal overload exactly,
// including its dot(T,T) < 0.25 threshold for "no real tangent here".
float3 PerturbNormalTexel( float3 N, SurfGrad g, float4 vertexTangent, float4 texel, float strength = 1.0 )
{
    // The gradients come in from the caller (taken before any per-pixel branch: ddx/ddy in a branch that
    // splits a quad read inactive lanes and give garbage normals, dark dots along the threshold).
    float3x3 derivFrame = CotangentFrame( N, g );
    float3 nrm = DecodeNormalTexel( texel, strength );
    float3x3 vertexFrame = TangentFrameExplicit( normalize( N ), vertexTangent.xyz, vertexTangent.w );
    float3x3 frame = dot( vertexTangent.xyz, vertexTangent.xyz ) < 0.25 ? derivFrame : vertexFrame;
    return normalize( mul( nrm, frame ) );
}

float3 PerturbNormal( float3 N, SurfGrad g, float4 vertexTangent, Texture2D nrmTex, float2 uv, SamplerState samp, float strength = 1.0 )
{
    return PerturbNormalTexel( N, g, vertexTangent, nrmTex.SampleGrad( samp, uv, g.uvDx, g.uvDy ), strength );
}

// Backlit vegetation class packed into MatOrmIndex by D3D12Scene.cpp: 1 = leaf foliage, 2 = thin two-sided plant.
uint BacklitClassOf( uint packedOrmIndex ) { return ( packedOrmIndex >> 28 ) & 3u; }

// Steep foliage cards (tree-top cones) keep ZenGin's horizontal face normals while the flat branches around them
// face up, so a sun behind them left only ambient. Bend leafy foliage toward up, like grass (Vegetation.hlsl).
#ifndef FOLIAGE_NORMAL_BEND
#define FOLIAGE_NORMAL_BEND 0.7
#endif
// Whether BendFoliageNormal reads the texture at all (include/MaterialFetch.hlsl fetches its texel up front).
bool FoliageBends( uint backlitClass ) { return backlitClass == 1u && FOLIAGE_NORMAL_BEND > 0.0; }

// avg = the diffuse texture's last mip (its average colour), fetched elsewhere.
float3 BendFoliageNormalTexel( float3 N, uint backlitClass, float3 avg )
{
    [branch] if ( !FoliageBends( backlitClass ) ) return N;
    // Greenness of the texture's average colour (last mip), so a whole material bends alike: fences/grates stay put.
    float greenness = ( avg.g - max( avg.r, avg.b ) ) / max( avg.g, 1e-3 );
    float w = smoothstep( 0.08, 0.25, greenness ) * FOLIAGE_NORMAL_BEND;
    return normalize( lerp( N, float3( 0, 1, 0 ), w ) );
}

float3 BendFoliageNormal( float3 N, uint backlitClass, Texture2D difTex, SamplerState samp )
{
    [branch] if ( !FoliageBends( backlitClass ) ) return N;
    return BendFoliageNormalTexel( N, backlitClass, difTex.SampleLevel( samp, float2( 0.5, 0.5 ), 16.0 ).rgb );
}

// Sun or moon light through leaves (after MarcoMarwin's GD3D11): thin plants take a share of the light on
// their back faces, and green foliage glows when the viewer looks into the light through it.
float3 ApplyBacklitVegetation( float3 lit, uint backlitClass, float3 albedo, float3 lightColor, float3 N, float3 V,
                               float3 L, float shadow, float vertLighting, float worldAO )
{
    float thin = backlitClass == 2u ? 1.0 : 0.0;
    float back = saturate( dot( -N, L ) );
    float3 radiance = albedo * ( 1.0 / PBR_PI ) * lightColor * SunIntensity;   // same units as PBR_DirectLighting

    float backDirect = saturate( back * 0.55 + back * back * 0.25 ) * thin;
    lit += radiance * backDirect * shadow * worldAO;

    float3 g = pow( max( albedo, 0.0 ), 1.0 / 2.2 );   // the leaf test is tuned on gamma-space colors
    float leafMask = max( saturate( g.g * 1.25 - g.r * 0.45 - g.b * 0.25 ),
                          saturate( ( g.g - max( g.r, g.b ) ) * 1.8 + 0.10 ) ) * ( 1.0 - thin );
    float rimBase = 1.0 - saturate( abs( dot( N, V ) ) );
    float intoLight = saturate( dot( L, -V ) );
    float core = intoLight * intoLight * leafMask + back * lerp( 0.25, 0.75, rimBase * rimBase ) * thin;
    float gate = lerp( 0.55, 1.0, saturate( shadow ) ) * lerp( 0.35, 1.0, saturate( vertLighting * 1.5 ) );
    float lowSun = MoonMainLight > 0.5 ? 1.0 : saturate( ( L.y + 0.08 ) * 3.0 );
    float3 transmission = radiance * saturate( core * gate * BacklitStrength * 2.4 * lowSun );
    return thin > 0.5 ? max( lit, transmission ) : lit + transmission;
}

#include "DDGISample.hlsl"

// Distance fog's colour plus the probes' local light along the view ray (Fog Glow); f is the fog amount
float3 FogProbeLight( float3 wpos, float3 camPos, float f )
{
#if !FEAT_DDGI
    return 0.0;
#endif
    [branch] if ( f <= 0.003 || DdgiIrradianceIndex == 0u || GiFogGlow <= 0.0 ) return 0.0;
    return DdgiFogLight( DdgiVolumeFromCB(), camPos, wpos, DdgiFlatAmbient(), smp ) * ( DdgiIntensity * GiFogGlow );
}

// PBR sun lighting (matches DX11 lighting mix and ground/vertex lighting modulation)
float3 ComputeSunLightingPBR( float3 wpos, float3 N, float3 albedo, float vertLighting, float shadow,
                              float roughness, float metallic, float ao, float ssao, float sunSpecScale = 1.0,
                              uint backlitClass = 0u )
{
    float3 V = normalize( CamPosWS - wpos );
    float3 L = SunDirWS;                            // dir toward the sun (world space)
    float3 sunCol = SrgbToLinear( SunColor );
    float  sunLum = dot( sunCol, float3( 0.3333, 0.3333, 0.3333 ) );

    // AO factors driven by Gothic's vertex/ground light
    float shadowAO = lerp( 1.0, vertLighting, ShadowAOStrength ) * ao;
    float worldAO  = lerp( 1.0, vertLighting, WorldAOStrength ) * ao;

    // Indirect (ambient) term. The flat floor is D3D11's formula (PS_DS_AtmosphericScattering.hlsl litPixel)
    // and the whole ambient when the sky IBL is off; the IBL's scale arrives premultiplied in SkyIblIntensity
    // (see UploadSkyIblConstants), so it deliberately does not apply AmbientStrength.
    // Under cover (occlusion map) the flat term takes IndoorAmbientStrength, the indoor-world level (unhalved,
    // white sun), so the warm dawn tint does not reach under a roof. Cover never brightens a spot past the open sky
    // around it (min), so after dusk a covered spot falls to the moonlit street's level. The cover level must not be
    // the night level itself: the map cannot tell a room from an eave, and walls under town eaves went black at noon.
    float geoVis = SampleSkyVisibility( wpos, N );
    float flatAmbient = AmbientStrength * sunLum;
    if ( geoVis >= 0.0 ) flatAmbient = lerp( min( IndoorAmbientStrength, flatAmbient ), flatAmbient, geoVis );
    float3 ambientSun = albedo * flatAmbient * shadowAO * ssao;
    float skyVis = 0.0;
    [branch]
    if ( SkySpecularIndex != 0xFFFFFFFFu )
    {
        // The IBL is open-sky radiance: where the sky is blocked, hand over to the flat (D3D11) ambient instead
        // of letting sky colour into caves and houses. Geometry from the occlusion map, capped by the baked
        // vertex light (NPCs, grass and decals pass vertLighting = 1, so the map is all they have).
        skyVis = lerp( 1.0, vertLighting, SkyOccStrength );
        if ( geoVis >= 0.0 ) skyVis = min( skyVis, geoVis );
        [branch]
        if ( skyVis > 0.0 )
            ambientSun = lerp( ambientSun, EvaluateSkyIBL( N, V, albedo, roughness, metallic, shadowAO * ssao ), skyVis );
    }

    // Probe-volume GI: its traced irradiance replaces the diffuse ambient (sky occlusion included); the sky
    // cube still supplies the specular. Outside the volume the ambient above stays. Where the probes come out
    // darker than the old ambient, they may only take DdgiMaxDarkening (GI Contrast) of it away: the game's
    // art is lit for that ambient, so the probes add occlusion and bounce rather than relight it.
    // Reflections: the probes know how much open sky lies toward R, so the sky only shows where it can be
    // seen; elsewhere the surface reflects the probe-lit surroundings (a torchlit room, not a blue sky).
#if FEAT_DDGI
    [branch]
    if ( DdgiIrradianceIndex != 0u )
    {
        float ddgiWeight;
        float4 towardR;
        float3 irr = DdgiSample( DdgiVolumeFromCB(), wpos, N, V, reflect( -V, N ), true, smp, ddgiWeight, towardR );
        [branch]
        if ( ddgiWeight > 0.0 )
        {
            const float3 lumW = float3( 0.2126, 0.7152, 0.0722 );
            float irrLum = dot( irr, lumW );
            irr = max( irrLum + ( irr - irrLum ) * DdgiSaturation, 0.0 );   // GI Saturation
            float rLum = dot( towardR.rgb, lumW );
            // The room reflects only what stands out of the flat ambient every probe hit gives off (torches, spells,
            // sunlit bounce): that flat grey, reflected with a dielectric's untinted Fresnel, put a cold plastic
            // sheen on stone floors and the undersides of leaves.
            float3 roomR = max( towardR.rgb - DdgiFlatAmbient(), 0.0 );
            rLum = dot( roomR, lumW );
            roomR = max( rLum + ( roomR - rLum ) * DdgiSaturation, 0.0 ) * DdgiIntensity;
            float3 indirect = irr * DdgiIntensity * albedo * DiffuseKd( albedo, metallic ) * ( shadowAO * ssao );
            // The darkening floor holds the diffuse ambient up; scaling the reflections with it brightened the sheen too
            float floorLum = dot( ambientSun, lumW ) * ( 1.0 - DdgiMaxDarkening );
            float indirectLum = dot( indirect, lumW );
            if ( indirectLum < floorLum )
                indirect = indirectLum > 1e-5 ? indirect * ( floorLum / indirectLum ) : ambientSun * ( 1.0 - DdgiMaxDarkening );
            indirect += roomR * SpecularEnvWeight( N, V, albedo, roughness, metallic, shadowAO * ssao ) * ( 1.0 - towardR.a );
            // Sky reflection no stronger than without the probes: the probes' open-sky share toward R knows nothing of
            // the cover above the surface (vertex light, occlusion map), which kept the sky off leaf undersides.
            const float skyR = min( towardR.a, skyVis );
            if ( SkySpecularIndex != 0xFFFFFFFFu && skyR > 0.0 )
                indirect += EvaluateSkySpecular( N, V, albedo, roughness, metallic, shadowAO * ssao ) * ( SkyIblIntensity * skyR );
            ambientSun = lerp( ambientSun, indirect, ddgiWeight );
        }
    }
#endif

    // Direct Sun term. PBR_DirectLighting saturates dot(N,L) and folds it in ONCE itself (see its final
    // `NdotL * attenuation`) — `attenuation` here must therefore be everything EXCEPT N.L (shadow/AO/
    // intensity only), or the cosine term gets applied twice (NdotL^2). That used to be exactly the bug:
    // `sun = NdotL * shadow` was folded into this attenuation, squaring N.L inside PBR_DirectLighting.
    // NdotL^2 vs NdotL is close to identity at grazing-to-normal incidence (NdotL~1) but crushes moderately
    // sun-facing slopes hard (e.g. NdotL 0.75 -> 0.56, a 25% cut on top of an already-dim baked-light gate) —
    // which is exactly the "sloped roofs go dark under full sun, no shadow, no normal map involved" symptom.
    float sunAtten = shadow * worldAO * SunIntensity;
    float3 directSun = PBR_DirectLighting( albedo, sunCol, N, V, L, roughness, metallic, sunAtten, SunSpecularEnabled * sunSpecScale );

    // Indirect night light (flat, like D3D11), so faces the moon misses don't sink to black
    float3 nightFill = albedo * SrgbToLinear( NightFill ) * worldAO;
    float3 lit = ambientSun + directSun + nightFill;

    [branch] if ( backlitClass != 0u && BacklitStrength > 0.0 && SunIntensity > 0.0 )
        lit = ApplyBacklitVegetation( lit, backlitClass, albedo, sunCol, N, V, L, shadow, vertLighting, worldAO );
    // _SUB fog zones take sun and sky light away; point lights (torches, spells) are added separately and stay
    return lit * FOG_SUB_LIGHT( FogSubCenterAmount, FogSubInvRadiusInner, wpos );
}

// Reconstructs THIS pixel's cluster Z slice from its own hardware depth (reversed-Z), analytically — no depth-
// buffer fetch (unlike the old per-tile scheme, which sampled a prepass depth texture in the cull compute pass).
// ProjA/ProjB invert the reversed-Z depth to a linear view-space Z (same formula as LightCull.hlsl's CullCB);
// NearZ/FarZ bound the log-distributed slice range LightCull.hlsl's CSMain used to build the cluster grid — the
// two sides MUST agree on NearZ/FarZ/NUM_Z_SLICES or a pixel picks a different cluster than the one culled for it.
uint ComputeZSlice( float hwDepth )
{
    float d = max( hwDepth, 1e-6 );   // guard: hwDepth==0 (cleared/sky) would divide-by-zero below
    float viewZ = ProjB / ( d - ProjA );
    float t = log2( max( viewZ, NearZ ) / NearZ ) / log2( FarZ / NearZ );
    return (uint)clamp( floor( t * (float)NUM_Z_SLICES ), 0.0, (float)( NUM_Z_SLICES - 1 ) );
}

// Share of a material's direct specular left under the rain water film, whose own lobes replace the rest.
float WetBaseSpecularScale( WetSurface wet )
{
    return 1.0 - wet.wetness * saturate( WetLightReflections );
}

#include "FarField.hlsl"

// What the last AccumTiledPointLights call added from static level lights (GPULight::BakedLight). Their light is
// already in Gothic's baked lighting, so screen-space GI must not bounce it again: the opaque passes write
// GiBounceWeight into the scene colour's alpha, and SSGI.hlsl scales each hit's radiance by it. The passes that
// draw the far field (a bake of the same static lights) add it here too. Alpha left at 1.0 bounces everything.
static float g_BakedPointLight = 0.0;   // luminance: all GiBounceWeight needs, and one register across the light loop

static const float3 kGiLuma = float3( 0.2126, 0.7152, 0.0722 );

// Share of the final (fogged) colour SSGI may bounce: 1 minus what the static lights put there.
float GiBounceWeight( float3 finalRgb, float fogFactor )
{
    const float baked = g_BakedPointLight * ( 1.0 - fogFactor );
    return saturate( 1.0 - baked / max( dot( finalRgb, kGiLuma ), 1e-4 ) );
}

// Applies one light's contribution (direct BRDF + its shadow, if any) and folds it into `total` (the sum, or with
// LimitLightIntensity the maximum) and the baked lights' share of it.
// rtVisibility >= 0 is the light's ray-traced visibility and replaces the cube lookup; rangeScale shrinks a
// ray-traced light that has none, as the CPU clamps an unshadowed one. farFieldWeight fades a baked light out.
void ApplyTiledLight( uint lightIndex, float3 wpos, float3 N, float3 V, float3 albedo, float roughness,
                       float metallic, WetSurface wet, float rtVisibility, float rangeScale, float farFieldWeight,
                       inout float3 total, inout float bakedLum, inout uint bakedWinner )
{
    // Fields are read where they are used: loading the whole light up front kept ~10 registers of colour and shadow
    // data alive through the BRDF, for lights that mostly end at the range test.
    const float realShare = Lights[lightIndex].FarFieldFade != 0 ? 1.0 - farFieldWeight : 1.0;
    if ( realShare <= 0.0 ) return;
    float3 dir = Lights[lightIndex].PositionWorld - wpos;
    float dist = length( dir );
    float range = Lights[lightIndex].Range * rangeScale;
    if ( dist >= range ) return;
    dir /= max( dist, 1e-4 );   // a light sitting exactly on the surface would divide by zero (NaN)
    float nd  = saturate( 1.0 - dist / range );
    float falloff = nd * ( nd * 0.2 + 0.8 );   // PLS_ComputeRangeFalloff
    // Color.w = PointLightSpecularScale: static "atmospheric" fill lights get no material highlight (phantom lamps).
    const float4 color = Lights[lightIndex].Color;
    float3 lit = PBR_DirectLighting( albedo, color.rgb, N, V, dir, roughness, metallic, falloff, color.w * WetBaseSpecularScale( wet ) );
    // Water-film reflection has its own gate, so real light sources still reflect in rain with highlights off.
    [branch]
    if ( wet.wetness > 0.0 && WetLightReflections > 0.0 && Lights[lightIndex].WetCoatScale > 0.0 )
        lit += color.rgb * WetCoatRolloff( WetCoatSpecular( wet.coatN, V, dir, dist, wet.roughness )
            * falloff * wet.wetness * Lights[lightIndex].WetCoatScale * WetLightReflections );
    // Back-facing or out of the lobe: nothing to shadow, so skip the visibility (up to 8 cube taps) altogether.
    // Exact - the shadow only scales `lit`, and an all-zero `lit` adds nothing to `total`.
    [branch]
    if ( !any( lit > 0.0 ) ) return;
    // LimitLightIntensity keeps the maximum: a light that cannot raise it even unshadowed needs no visibility either.
    [branch]
    if ( LimitLightIntensity != 0 && all( lit * realShare <= total ) ) return;
    [branch]
    if ( rtVisibility >= 0.0 )
    {
        float fade = saturate( ( length( Lights[lightIndex].PositionView ) - Lights[lightIndex].Range * 6.0 ) / ( Lights[lightIndex].Range * 3.0 ) );   // as the cube's
        lit *= lerp( rtVisibility, 1.0, fade );
    }
    // [branch]: guards a real cube-shadow sample, so force a branch instead of flattening.
    else [branch]
    if ( Lights[lightIndex].ShadowCubeIndex != 0 )
    {
        // ShadowOrigin/ShadowRange, not PositionWorld/Range: a clustered static light samples a cube
        // centred on its cluster, while its own position/range still drive the shading above.
        float camDist = length( Lights[lightIndex].PositionView );
        float fade    = saturate( ( camDist - Lights[lightIndex].Range * 6.0 ) / ( Lights[lightIndex].Range * 3.0 ) );
        // Faded out entirely with camera distance: the lookup would be multiplied away.
        [branch]
        if ( fade < 1.0 )
        {
            float sh = SamplePointShadow( Lights[lightIndex].ShadowCubeIndex, wpos, N, Lights[lightIndex].ShadowOrigin, Lights[lightIndex].ShadowRange );
            lit *= lerp( sh, 1.0, fade );
        }
    }
    lit *= realShare;
    if ( LimitLightIntensity != 0 )
    {
        // Limited, the baked share is whatever a baked light won: skipped lights cannot win, so it does not depend on the order
        const uint3 won = select( lit > total, uint3( 1, 2, 4 ), 0u );
        const uint wonBits = won.x | won.y | won.z;
        bakedWinner = Lights[lightIndex].BakedLight != 0 ? bakedWinner | wonBits : bakedWinner & ~wonBits;
        total = max( total, lit );
    }
    else
    {
        total += lit;
        if ( Lights[lightIndex].BakedLight != 0 ) bakedLum += dot( lit, kGiLuma );
    }
}

// Accumulate dynamic point lights at a world-space surface point using the CLUSTERED Forward+ grid: derive the
// cluster from SV_Position.xy (screen tile) and SV_Position.z (Z slice, via ComputeZSlice), read its
// MAX_ACTIVE_LIGHTS-bit membership mask, and bit-scan ONLY the lights it flags (indices into the global Lights
// buffer — bit i is light i, see MAX_ACTIVE_LIGHTS). `svpos` is the shader's SV_Position (xy = screen pixel,
// z = hardware depth). `albedo` is LINEAR (sRGB-decoded in the PS). Ports D3D11 feat/pbr
// FP_ComputePointLighting (PLS_ComputePointLightLightingPBR): range cull, falloff = nd*(nd*0.2+0.8), full
// Cook-Torrance BRDF per light, additive. Bit-scanning a fixed-width mask (rather than looping an
// {Offset,Count} index slice) can never spin away on a garbage grid entry — the loop bound is the popcount of
// the mask, not an unclamped Count. Most words are 0 for a typical cluster, so the per-word while() is cheap.
float3 AccumTiledPointLights( float3 svpos, float3 wpos, float3 N, float3 albedo, float roughness, float metallic, WetSurface wet,
                              uint2 rtMask, float farFieldWeight = 0.0 )
{
    uint2 tile = uint2( svpos.xy ) / TILE_SIZE;
    uint  tileIndex = tile.y * NumTilesX + tile.x;
    uint  slice = ComputeZSlice( svpos.z );
    const uint cluster = ( tileIndex * NUM_Z_SLICES + slice ) * LightGridStride;
    float3 V = normalize( CamPosWS - wpos );
    float3 total = 0;
    float bakedLum = 0;
    uint bakedWinner = 0;   // per channel: the maximum in `total` is a baked light's
    // Ray-traced lights find their slot by this walk's order (RtShadowMask.hlsl); another slice is another walk
    const bool rtPoints = ( rtMask.x & kRtMaskTraced ) != 0u && RtMaskSlice( rtMask ) == slice;
    int rtGroup = -1;
    int rtGroupId = -1;
    // Walk only the mask words WordOccupancy flags as non-empty (see ForwardPlusTypes.hlsl). An empty cluster —
    // the common case — is now one load instead of 32, and since the light list is sorted nearest-first the set
    // bits bunch into the low words, so even a lit cluster usually touches 1-2. The loop bound is still a
    // popcount, so a corrupt entry bounds at MASK_WORDS iterations exactly as the old fixed loop did.
    uint wm = LightGridBuf[cluster];
    while ( wm != 0 )
    {
        uint w = firstbitlow( wm );
        wm &= wm - 1;
        uint m = LightGridBuf[cluster + 1u + w];
        while ( m != 0 )
        {
            uint bit = firstbitlow( m );
            m &= m - 1;   // clear the lowest set bit
            const uint lightIndex = w * 32u + bit;
            float rtVisibility = -1.0;
            float rangeScale = 1.0;
            const uint rtLightMask = (uint)Lights[lightIndex].RtShadowMask;
            [branch] if ( rtLightMask != 0u )
            {
                const int id = Lights[lightIndex].RtGroup;
                if ( id != rtGroupId )
                {
                    ++rtGroup;
                    rtGroupId = id;
                }
                if ( rtPoints && rtGroup < (int)kRtMaxPointLights ) rtVisibility = RtMaskPointVisibility( rtMask, (uint)rtGroup );
                else rangeScale = Lights[lightIndex].RtFallbackRange;   // no mask or past the cap: keep it out of the next room
            }
            ApplyTiledLight( lightIndex, wpos, N, V, albedo, roughness, metallic, wet, rtVisibility, rangeScale, farFieldWeight, total, bakedLum, bakedWinner );
        }
    }
    // LimitLightIntensity: swap "sum of every light" for "brightest single light" (mirrors D3D11's
    // ForwardPlusLighting.hlsl / CS_TiledShading.hlsl MAX-blend mode) to avoid overexposure where many
    // point lights overlap.
    if ( LimitLightIntensity != 0 )
    {
        g_BakedPointLight = dot( select( ( bakedWinner & uint3( 1, 2, 4 ) ) != 0u, total, 0.0 ), kGiLuma );
        return total;
    }
    g_BakedPointLight = bakedLum;
    return total;
}

float3 AccumTiledPointLights( float3 svpos, float3 wpos, float3 N, float3 albedo, float roughness, float metallic, WetSurface wet )
{
    return AccumTiledPointLights( svpos, wpos, N, albedo, roughness, metallic, wet, uint2( 0, 0 ) );
}

// Dry surfaces (vegetation, decals, alpha-blended VOBs).
float3 AccumTiledPointLights( float3 svpos, float3 wpos, float3 N, float3 albedo, float roughness, float metallic, uint2 rtMask )
{
    WetSurface dry = (WetSurface)0;
    return AccumTiledPointLights( svpos, wpos, N, albedo, roughness, metallic, dry, rtMask );
}

float3 AccumTiledPointLights( float3 svpos, float3 wpos, float3 N, float3 albedo, float roughness, float metallic )
{
    return AccumTiledPointLights( svpos, wpos, N, albedo, roughness, metallic, uint2( 0, 0 ) );
}

// --- Opaque-surface screen-space reflections (TEMPORAL) ------------------------------------------------
// Marches THIS frame's world-space reflection ray and samples the PREVIOUS frame's captured opaque scene
// (D3D12Ssr.cpp's m_SsrPrevColor/m_SsrPrevDepth, reached bindlessly via SsrPrevColorIndex/SsrPrevDepthIndex),
// reprojected through SsrPrevViewProj. See D3D12_SSR_WET_SURFACES_PLAN.md for why this is temporal rather
// than same-frame: Forward+ has no per-pixel roughness G-buffer, and same-frame opaque-reflecting-opaque is
// a chicken-and-egg problem no G-buffer addition solves cheaply.
//
// Algorithm mirrors Water.hlsl's TraceWaterSSR (uniform march + binary-search refine, front->behind
// crossing test, thickness-gated hit) with one structural difference: Water marches in VIEW space against
// an explicit View matrix; this has no previous-frame VIEW matrix available, only the combined
// SsrPrevViewProj, so it marches in WORLD space and compares LINEARIZED HARDWARE DEPTH at each sample
// instead (SsrLinearizeDepth, same reversed-Z formula ComputeZSlice above already uses).
//
// APPROXIMATION: ProjA/ProjB are THIS frame's projection terms, applied to linearize depth that was
// captured under the PREVIOUS frame's projection. Gothic's FOV/near/far do not change frame-to-frame during
// normal play (only via a settings change, which already invalidates the whole history through
// m_SsrHistoryValid), so reusing them is safe in practice — if that assumption ever breaks, the fix is a
// second uploaded ProjA/ProjB pair for the previous frame, not re-deriving one here.
//
// COMPOSITING NOTE (revisit before calling this feature finished): the call site adds this result on top of
// ComputeSunLightingPBR's output as a confidence-weighted sheen — the same additive shape Wetness.hlsl's
// `sheen` already uses — rather than precisely replacing EvaluateSkyIBL's specular term inside
// ComputeSunLightingPBR. That is a deliberate simplification for this increment (it needs no change to
// ComputeSunLightingPBR's signature) and is not perfectly energy-conserving: a very smooth, very reflective
// surface could show both the sky-IBL specular AND this term. Acceptable for first light because the
// roughness gate below (0.35) already limits it to a small slice of materials; tighten by subtracting an
// estimate of the IBL specular this replaces if double-brightening is visible on the maintainer's GPU test.
//
// CALL-SITE WEIGHT MUST BE PBR_FresnelSchlick, NOT AN AD HOC CURVE. The first GPU test (2026-08-28)
// shipped with `lerp(0.2, 1.0, pow(1-NdotV,2))` as the reflectance weight — 5-25x more energy than a real
// dielectric's ~0.04 normal-incidence reflectance — and produced white-blowout patches on roof ridges. This
// is TEMPORAL SSR: the sampled history already contains last frame's SSR contribution, so any per-generation
// gain above what the surface would really reflect compounds every frame instead of settling. Always weight
// the returned color by `PBR_FresnelSchlick(saturate(dot(N,V)), F0)` where
// `F0 = lerp(float3(0.04,0.04,0.04), albedo, metallic)` — the same F0 the direct-lighting term already
// uses — never a hand-tuned curve, however plausible it looks in isolation on one frame.
// Must match D3D12GraphicsEngine.h's kSsrIndexMask/kSsrStepsShift exactly (the CPU side packs, this unpacks).
static const uint  kSsrIndexMask = 0x00FFFFFFu;
static const uint  kSsrStepsShift = 24;
static const float kSsrOpaqueRoughnessGate = 0.35;
static const float SSR_OPAQUE_THICKNESS    = 150.0;   // world units — see Wetness.hlsl's ~100 units/metre note
static const float SSR_OPAQUE_START_BIAS   = 8.0;
// Minimum world-space travel before a crossing may be ACCEPTED as a hit (it is still tracked/refined below
// this distance, just not returned). Thin/convex geometry — roof ridges and eaves above all — puts the
// reflection ray's very first step back within its own silhouette at close range: `origin` sits only
// SSR_OPAQUE_START_BIAS off the true surface, so a ray that grazes back toward the same ridge can register a
// "hit" against itself within a few world units. Confidence there is maximal (near-zero travelled -> no
// distance fade, on-screen UV -> no edge fade) and the sampled color is the pixel's OWN recent history, which
// is a 1:1 feedback loop with no damping — exactly what produced the white-blowout patches seen on roof
// ridges in the first GPU test. Requiring real travel before a hit counts breaks that direct self-feedback.
static const float SSR_OPAQUE_MIN_HIT_DISTANCE = 60.0;
// Hard safety cap on ANY single sample fed back into next frame's history, independent of the energy model
// at the call site. Temporal SSR reads a buffer that already contains last frame's SSR contribution, so any
// per-generation gain above 1.0 compounds; this is the backstop against a future change accidentally
// reintroducing runaway brightness the way the original ad hoc (non-physical) Fresnel weight did.
static const float SSR_OPAQUE_MAX_LUMINANCE = 4.0;
// FIXED step length, deliberately NOT `SSR_OPAQUE_MAX_DISTANCE / maxSteps` the way Water.hlsl's
// TraceWaterSSR scales its water-reflection quality tiers. Water's target is a flat, distant sky/ocean
// reflection, where a coarser step at low quality is a pure fidelity tradeoff. Architectural reflections
// are close-range: at Low quality's 12 steps, `3000/12 = 250` world units per step is bigger than the
// ENTIRE near-field self-intersection guard above (60-120 units) — the ray's first step jumps straight past
// it, so the guard did nothing at Low/Medium and coarse steps could also bracket the wrong surface on thin
// geometry (a roof ridge) instead of just losing fidelity. Quality must instead control how FAR the ray
// reaches (maxSteps * this fixed length), never how coarsely it samples.
static const float SSR_OPAQUE_STEP_LENGTH = 40.0;

float SsrLinearizeDepth( float raw ) { return ProjB / max( raw - ProjA, 1e-8 ); }

bool SsrClipToPrevUV( float4 clip, out float2 uv, out float rawDepth )
{
    if ( clip.w <= 0.0 ) { uv = float2( 0.0, 0.0 ); rawDepth = 0.0; return false; }
    uv = ( clip.xy / clip.w ) * float2( 0.5, -0.5 ) + 0.5;
    rawDepth = clip.z / clip.w;
    return true;
}

// Returns the reflected color and, via `confidence` ([0,1], 0 on any miss/gate/disocclusion), how much of
// it the caller should blend in. A 0 confidence must be indistinguishable from SSR never having run.
float3 EvaluateOpaqueSSR( float3 wpos, float3 N, float3 V, float roughness, out float confidence )
{
    confidence = 0.0;
#if !FEAT_OPAQUE_SSR
    return float3( 0.0, 0.0, 0.0 );
#else
    uint maxSteps = SsrPrevColorIndex >> kSsrStepsShift;
    if ( maxSteps == 0 || roughness > kSsrOpaqueRoughnessGate ) return float3( 0.0, 0.0, 0.0 );
    // The snapshot is copied only on frames where some pixel gets here (Shaders/D3D12/SsrGate.hlsl): flag this frame,
    // and march only if the previous frame took one. Helper lanes' stores are dropped, so a real lane writes.
    [branch] if ( SsrGateIndex != 0u )
    {
        RWByteAddressBuffer gate = GD_HEAP( SsrGateIndex - 1u );
        [branch] if ( !IsHelperLane() )
        {
            if ( WaveIsFirstLane() ) gate.Store( 0, 1u );
        }
        if ( gate.Load( 4 ) == 0u ) return float3( 0.0, 0.0, 0.0 );
    }
    uint refineSteps = SsrPrevDepthIndex >> kSsrStepsShift;
    uint colorIdx = SsrPrevColorIndex & kSsrIndexMask;
    uint depthIdx = SsrPrevDepthIndex & kSsrIndexMask;
    Texture2D<float> prevDepthTex = GD_HEAP( depthIdx );

    float3 R = reflect( -V, N );
    float3 origin = wpos + N * SSR_OPAQUE_START_BIAS;
    const float stepLen = SSR_OPAQUE_STEP_LENGTH;
    // Effective reach for this quality tier — Low/Medium/High trade MAX DISTANCE, never step coarseness.
    const float maxDistance = stepLen * (float)maxSteps;

    // The ray is linear in clip space: project its origin and direction once, then step with one FMA per component
    const float4 clipOrigin = mul( float4( origin, 1.0 ), SsrPrevViewProj );
    const float4 clipDir = mul( float4( R, 0.0 ), SsrPrevViewProj );

    float2 prevUV; float rawAtOrigin;
    if ( !SsrClipToPrevUV( clipOrigin, prevUV, rawAtOrigin ) ) return float3( 0.0, 0.0, 0.0 );
    float prevLinPos = SsrLinearizeDepth( rawAtOrigin );
    float prevLinScene = SsrLinearizeDepth( prevDepthTex.SampleLevel( smpAoClamp, prevUV, 0 ) );
    float prevDelta = prevLinPos - prevLinScene;

    float t = 0.0;   // distance along R from origin
    float travelled = SSR_OPAQUE_START_BIAS;

    [loop]
    for ( uint i = 0; i < maxSteps; ++i )
    {
        t += stepLen;
        travelled += stepLen;

        float2 uv; float rawPos;
        if ( !SsrClipToPrevUV( clipOrigin + clipDir * t, uv, rawPos ) ) return float3( 0.0, 0.0, 0.0 );
        if ( any( uv < 0.0 ) || any( uv > 1.0 ) ) return float3( 0.0, 0.0, 0.0 );

        float linPos = SsrLinearizeDepth( rawPos );
        float linScene = SsrLinearizeDepth( prevDepthTex.SampleLevel( smpAoClamp, uv, 0 ) );
        float curDelta = linPos - linScene;

        // Front -> behind crossing (same guard as Water.hlsl's TraceWaterSSR): only accept it if the scene
        // surface sits at or behind where the ray was still in front, so a screen-space silhouette (the
        // player's own shadowed depth, say) cannot fake a hit by teleporting the scene depth nearer. The
        // travelled >= MIN_HIT_DISTANCE guard additionally rejects a self-intersection against the surface
        // the ray started on — see SSR_OPAQUE_MIN_HIT_DISTANCE's header comment.
        if ( prevDelta < 0.0 && curDelta >= 0.0 && linScene >= prevLinPos - SSR_OPAQUE_THICKNESS
            && travelled >= SSR_OPAQUE_MIN_HIT_DISTANCE )
        {
            float lo = t - stepLen;
            float hi = t;
            float2 hitUV = uv;
            float hitGap = curDelta;
            [loop]
            for ( uint j = 0; j < refineSteps; ++j )
            {
                float mid = ( lo + hi ) * 0.5;
                float2 midUV; float midRaw;
                if ( !SsrClipToPrevUV( clipOrigin + clipDir * mid, midUV, midRaw ) ) break;
                float midGap = SsrLinearizeDepth( midRaw ) - SsrLinearizeDepth( prevDepthTex.SampleLevel( smpAoClamp, midUV, 0 ) );
                if ( midGap >= 0.0 ) { hi = mid; hitUV = midUV; hitGap = midGap; }
                else                 { lo = mid; }
            }

            if ( hitGap < SSR_OPAQUE_THICKNESS )
            {
                float2 edge = smoothstep( 0.0, 0.02, hitUV ) * smoothstep( 0.0, 0.02, 1.0 - hitUV );
                float distFade = saturate( 1.0 - travelled / maxDistance );
                // Near-field fade in from MIN_HIT_DISTANCE rather than a hard on/off, so the guard above
                // doesn't trade a feedback blowup for a visible confidence cliff at its threshold.
                float nearFade = smoothstep( SSR_OPAQUE_MIN_HIT_DISTANCE, SSR_OPAQUE_MIN_HIT_DISTANCE * 2.0, travelled );
                Texture2D prevColorTex = GD_HEAP( colorIdx );
                float3 hitColor = prevColorTex.SampleLevel( smpAoClamp, hitUV, 0 ).rgb;
                // NaN/Inf would slip past the clamp below and loop through SsrPrevColor; treat as a miss
                if ( !all( isfinite( hitColor ) ) )
                    return float3( 0.0, 0.0, 0.0 );
                confidence = edge.x * edge.y * distFade * nearFade;
                // Safety clamp (see SSR_OPAQUE_MAX_LUMINANCE) — bounds per-generation feedback gain
                // regardless of what energy weight the call site applies.
                float hitLum = dot( hitColor, float3( 0.3333, 0.3333, 0.3333 ) );
                if ( hitLum > SSR_OPAQUE_MAX_LUMINANCE ) hitColor *= SSR_OPAQUE_MAX_LUMINANCE / hitLum;
                return hitColor;
            }
        }

        prevDelta = curDelta;
        prevLinPos = linPos;
    }
    return float3( 0.0, 0.0, 0.0 );
#endif
}
