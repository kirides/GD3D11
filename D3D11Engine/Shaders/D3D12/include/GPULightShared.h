// Per-frame GPU point light — the ONE definition, compiled both as HLSL (ForwardPlusTypes.hlsl,
// LightCull.hlsl) and as C++ (D3D12EngineCommon.h). Filled by BuildFrameLightBuffer (D3D12Scene.cpp);
// the point-shadow slot selection (D3D12PointShadows::SelectShadowedLights) reads
// Range/PositionWorld/Color.w and writes ShadowCubeIndex/ShadowOrigin/ShadowRange.
//
// float3/float4 need no translation: Types.h already gives the C++ side HLSL-named, layout-compatible
// wrappers around DirectX::XMFLOAT3/XMFLOAT4 (no extra data members, no vtable), so this single struct
// body is valid on both sides verbatim — no cpp<->hlsl type-mapping shim needed (contrast XeGTAO.h,
// which DOES need one because its fields include `uint`).
//
// This USED to be byte-identical to D3D11's 48-byte TiledPointLight; it deliberately is not any more.
// The D3D12 backend needs a light to be able to sample a shadow cube that is NOT centred on itself:
// clustered static lights (the 10-30 "atmospheric" fill lights a Gothic room is lit with) share ONE cube
// rendered from their cluster centroid, so the cube lookup origin/far-plane differ from the light's own.
// D3D11's own TiledPointLight is a separate, unaffected declaration.
#ifndef GD3D12_GPULIGHT_SHARED_H
#define GD3D12_GPULIGHT_SHARED_H

struct GPULight {
    float3 PositionView;    // 0
    float  Range;           // 12  shading falloff radius (range-clamped for unshadowed statics)
    float4 Color;           // 16  (.w = static flag 0/1)
    float3 PositionWorld;   // 32
    int    ShadowCubeIndex; // 44  0 = unshadowed, else the HI-LO slot pair below
    float3 ShadowOrigin;    // 48  cube centre — == PositionWorld unless this light is clustered
    float  ShadowRange;     // 60  cube far-plane basis (far = ShadowRange*2) — == Range unless clustered
    float  WetCoatScale;    // 64  wet-ground reflection gate (PointLightWetReflectionScale); Color.w gates material highlights
    int    RtShadowMask;    // 68  TLAS instance mask the ray-traced shadow traces with; 0 = not ray traced
    float  RtFallbackRange; // 72  Range scale while ray traced but without a visibility (no mask, past the cap)
    int    RtGroup;         // 76  index of the first light of this light's run at one position with one RtShadowMask
    int    FarFieldFade;    // 80  1 = in the static-light bake: fades out where the far field fades in
    int    BakedLight;      // 84  1 = static level light (not a PFX light): already in the baked lighting, so
                            //     screen-space GI does not bounce it (PBRLighting.hlsl GiBounceWeight)
    int    _ffPad1;         // 88
    int    _ffPad2;         // 92
};

// ShadowCubeIndex encoding, HI-LO with 0 meaning invalid in each half:
//   LO 16 bits = STATIC (core) cube slot + 1     HI 16 bits = DYNAMIC (overlay) cube slot + 1
// So 0 overall is "unshadowed", and each half is decoded by subtracting 1. Mirrors
// PointLightSlotSelector::EncodeIndex, which both backends encode with.
static const int kShadowSlotShift = 16;
static const int kShadowSlotMask = 0xFFFF;

// Point-shadow atlases (D3D12PointShadows): each tier is a Texture2DArray of square D16 pages, and a cube's six faces
// are six square tiles in it. A page holds whole cubes only (its last few tiles stay unused): slot s lives on page
// s / cubesPerPage, its face f is tile (s % cubesPerPage) * 6 + f, numbered row-major. So a cube's draws bind one page,
// and only that page leaves the sampled state. One page per array slice instead of six slices per cube: a depth
// texture pays its tiling and depth-metadata overhead per slice, which made the old cube arrays ~8x (D3D12) to ~24x
// (Vulkan) their raw size on RDNA3, and capped a cube array at 2048 / 6 = 341 cubes.
static const int kPointShadowPageSize = 2048;
static const int kPointShadowStaticFace = 64;    // static (core) tier: 1024 tiles, 170 cubes per page
static const int kPointShadowDynFace = 128;      // dynamic (overlay) tier: 256 tiles, 42 cubes per page

#endif // GD3D12_GPULIGHT_SHARED_H
