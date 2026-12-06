// Ghost/transparency fade (D3D12PipelineState::CreateGhost): a per-vob fade alpha multiplied onto the
// unlit diffuse sample, no alpha-clip (a fading ghost should smoothly disappear, not pop). Shared by
// Preview.hlsl and Skeletal.hlsl's PSGhost. Register differs per shader — #define GHOSTCB_REGISTER
// before including this file.
#ifndef D3D12_GHOSTCB_HLSL
#define D3D12_GHOSTCB_HLSL

#ifndef GHOSTCB_REGISTER
#define GHOSTCB_REGISTER b2
#endif

// One float, like the one root constant both root signatures give it (no padding to 16 bytes: on Vulkan this block
// is pushed, and a padded member would reach past the push range). A layout header may declare it (GHOSTCB_DECL).
#ifdef GHOSTCB_DECL
GHOSTCB_DECL
#else
cbuffer GhostCB : register(GHOSTCB_REGISTER) { float GhostAlpha; };
#endif

#endif // D3D12_GHOSTCB_HLSL
