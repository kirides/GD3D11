// Root constants declared once for both D3D12 and Vulkan (see include/RootLayout_World.hlsli for a user).
//
// A root signature's root constants are cbuffers on D3D12. On Vulkan they are push constants, and a SPIR-V module
// has only one push-constant block. Without a layout header the Vulkan RHI rewrites each cbuffer into that block
// at pipeline creation (VulkanSpirvPatch.h). A layout header instead fixes every block's push offset (in dwords,
// not 16-byte aligned) in one place that the C++ root signature also includes, and the shaders declare the blocks
// through it:
//  - D3D12 (and Vulkan with GD_PUSH_LAYOUT_OFF): each block is the same cbuffer as before, from the same field list.
//  - Vulkan: the blocks become members of one [[vk::push_constant]] struct at their offsets, each field a static
//    const alias of its member, so the shader code reads them unchanged. Members keep cbuffer packing
//    (-fvk-use-dx-layout). Only blocks the compiled stage can see are members; the others stay cbuffers.
// A block's fields are an X-macro list, F( type, name ) per field. This file is C++-safe above the HLSL part.
#ifndef GD_PUSH_LAYOUT_HLSLI
#define GD_PUSH_LAYOUT_HLSLI

// Stages a push block reaches, as in the Vulkan pipeline layout (VulkanRhiPipeline.cpp, CreateRootSignature).
#define GD_STAGE_VS 1
#define GD_STAGE_PS 2
#define GD_STAGE_HS 4
#define GD_STAGE_DS 8
#define GD_STAGE_GS 16
#define GD_STAGE_CS 32
#define GD_STAGES_ALL 63

#ifndef __cplusplus

#if defined( __spirv__ ) && !defined( GD_PUSH_LAYOUT_OFF )
#define GD_PUSH_ON 1
#else
#define GD_PUSH_ON 0
#endif

#if !defined( __SHADER_TARGET_STAGE )
#define GD_STAGE 0
#elif __SHADER_TARGET_STAGE == __SHADER_STAGE_VERTEX
#define GD_STAGE GD_STAGE_VS
#elif __SHADER_TARGET_STAGE == __SHADER_STAGE_PIXEL
#define GD_STAGE GD_STAGE_PS
#elif __SHADER_TARGET_STAGE == __SHADER_STAGE_HULL
#define GD_STAGE GD_STAGE_HS
#elif __SHADER_TARGET_STAGE == __SHADER_STAGE_DOMAIN
#define GD_STAGE GD_STAGE_DS
#elif __SHADER_TARGET_STAGE == __SHADER_STAGE_GEOMETRY
#define GD_STAGE GD_STAGE_GS
#elif __SHADER_TARGET_STAGE == __SHADER_STAGE_COMPUTE
#define GD_STAGE GD_STAGE_CS
#else
#define GD_STAGE 0
#endif

#define GD_PUSH_CAT_( a, b ) a##b
#define GD_PUSH_CAT( a, b ) GD_PUSH_CAT_( a, b )
#define GD_FIELD( type, name ) type name;

// The cbuffer form: identical tokens to a hand-written `cbuffer name : register(bN) { type field; ... };`.
#define GD_CBUFFER( name, reg, FIELDS ) cbuffer name : register( GD_PUSH_CAT( b, reg ) ) { FIELDS( GD_FIELD ) };

// The push form of one block: its struct, checked against the root constants it gets (a block may read fewer).
#define GD_PUSH_BLOCK( slot, FIELDS, dwords ) \
    struct GdBlock_##slot { FIELDS( GD_FIELD ) }; \
    typedef int GdBlockFits_##slot[( sizeof( GdBlock_##slot ) <= ( dwords ) * 4 ) ? 1 : -1];
#define GD_PUSH_MEMBER( slot, offsetDwords ) [[vk::offset( ( offsetDwords ) * 4 )]] GdBlock_##slot blk_##slot;

#endif // !__cplusplus
#endif // GD_PUSH_LAYOUT_HLSLI
