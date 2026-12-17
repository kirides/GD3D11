// Root constants declared once for both D3D12 and Vulkan (include/RootLayout_*.hlsli use this file).
//
// A root signature's root constants are cbuffers on D3D12. On Vulkan each one is either a push-constant block or a
// uniform buffer, decided per block by how often it changes (measured with -VKLOWERLOG):
//  - push: per-draw blocks (ExecuteIndirect tokens), blocks set per draw or dispatch, and small blocks of signatures
//    with many draws, which cost less pushed than as a descriptor;
//  - uniform buffer: blocks set once per frame or pass (ViewProj, fog, a post pass's constants). The Vulkan RHI
//    uploads each distinct value once per command list and rebinds it only when it changes.
// A layout header fixes every block's kind and push offset (in dwords, not 16-byte aligned) in one place that the C++
// root signature includes too. A SPIR-V module has one push-constant block; the pushed blocks become members of it.
//
// A layout header holds, per block (slot), a tuple ( register, dwords, push offset in dwords or GD_UBO, stages ):
//     #define WORLD_SLOT_VIEWPROJ ( 0, 16, GD_UBO, UBO )
//     #define WORLD_SLOT_MATERIAL ( 6, 5, 0, VSPS )
// the list of its slots, and the push struct:
//     #define WORLD_SLOTS( X ) X( WORLD, VIEWPROJ ) X( WORLD, MATERIAL )
//     GD_PUSH_LAYOUT( World, WORLD_SLOTS )    // struct GdPush_World: "GdPush_" + the root signature's debug name
// Stages are the ones the block's push range reaches in the Vulkan pipeline layout (VulkanRhiPipeline.cpp,
// CreateRootSignature): VS, PS, VSPS, GFX (every graphics stage), ALL (graphics + compute), CS, or UBO.
// A block's fields are an X-macro list <PREFIX>_FIELDS_<SLOT>( F, S ) of F( S, type, name ), an array field as
// GD_ARRAY( F, S, type, name, count ) (read it as GD_REF( PREFIX, SLOT, name )[i]: an array gets no alias). A shader
// declares a block with GD_SLOT_CBUFFER( PREFIX, SLOT, name ) where the hand-written cbuffer was:
//  - D3D12, Vulkan with GD_PUSH_LAYOUT_OFF, a UBO slot, or a stage the push range doesn't reach: the same cbuffer as
//    before, token for token (DXIL stays byte-identical);
//  - else nothing: the block is a member of the push struct, each field a static const alias of its member, so the
//    shader code reads them unchanged. Members keep cbuffer packing (-fvk-use-dx-layout).
// A SPIR-V module has one push-constant block, so a file whose entry points belong to different root signatures (or
// read different blocks at one register) compiles each entry point with a selector define and switches the other
// layouts off: #define GD_INACTIVE_<PREFIX> GD_PROBE. An inactive layout's blocks are plain cbuffers (unread there).
// This file is C++-safe outside the HLSL part.
#ifndef GD_PUSH_LAYOUT_HLSLI
#define GD_PUSH_LAYOUT_HLSLI

// The push offset of a block kept a uniform buffer; = Rhi::kUboPushOffset.
#define GD_UBO 0xFFFFFFFE

// Tuple accessors.
#define GD_SLOT_REG_( reg, dwords, offset, stages ) reg
#define GD_SLOT_DWORDS_( reg, dwords, offset, stages ) dwords
#define GD_SLOT_OFFSET_( reg, dwords, offset, stages ) offset
#define GD_SLOT_STAGES_( reg, dwords, offset, stages ) stages
#define GD_SLOT_REG( t ) GD_SLOT_REG_ t
#define GD_SLOT_DWORDS( t ) GD_SLOT_DWORDS_ t
#define GD_SLOT_OFFSET( t ) GD_SLOT_OFFSET_ t
#define GD_SLOT_STAGES( t ) GD_SLOT_STAGES_ t
#define GD_PUSH_CAT_( a, b ) a##b
#define GD_PUSH_CAT( a, b ) GD_PUSH_CAT_( a, b )
#define GD_SLOT( prefix, slot ) GD_PUSH_CAT( prefix##_SLOT_, slot )

#ifdef __cplusplus
// C++: GdLayout_<name>::<SLOT> = { register, dwords, push offset } per slot, and a check that the pushed ones fit
// the 256 push-constant bytes without overlapping.
struct GdPushSlot { unsigned Reg, Dwords, Offset; };
#define GD_CPP_SLOT_( reg, dwords, offset, stages ) { reg, dwords, offset }
// GD_CPP_APPLY: a conforming preprocessor (clang, MSVC /Zc:preprocessor) only invokes GD_CPP_SLOT_ when its argument
// list is already expanded where the name is rescanned; "GD_CPP_SLOT_ GD_SLOT( ... )" worked only with MSVC's old one.
#define GD_CPP_APPLY( m, args ) m args
#define GD_CPP_SLOT( prefix, slot ) static constexpr GdPushSlot slot = GD_CPP_APPLY( GD_CPP_SLOT_, GD_SLOT( prefix, slot ) );
#define GD_CPP_ENTRY( prefix, slot ) GD_CPP_APPLY( GD_CPP_SLOT_, GD_SLOT( prefix, slot ) ),
constexpr bool GdPushSlotsFit( const GdPushSlot* s, unsigned n ) {
    for ( unsigned i = 0; i < n; ++i ) {
        if ( s[i].Offset == GD_UBO ) continue;
        if ( s[i].Offset + s[i].Dwords > 64 ) return false;
        for ( unsigned j = i + 1; j < n; ++j )
            if ( s[j].Offset != GD_UBO && s[i].Offset < s[j].Offset + s[j].Dwords && s[j].Offset < s[i].Offset + s[i].Dwords ) return false;
    }
    return true;
}
#define GD_PUSH_LAYOUT( name, SLOTS ) \
    struct GdLayout_##name { \
        SLOTS( GD_CPP_SLOT ) \
        static constexpr GdPushSlot kAll[] = { SLOTS( GD_CPP_ENTRY ) }; \
    }; \
    static_assert( GdPushSlotsFit( GdLayout_##name::kAll, sizeof( GdLayout_##name::kAll ) / sizeof( GdPushSlot ) ), \
        "GdLayout_" #name ": push blocks overlap or exceed 256 bytes" );
#else

#if defined( __spirv__ ) && !defined( GD_PUSH_LAYOUT_OFF )
#define GD_PUSH_ON 1
#else
#define GD_PUSH_ON 0
#endif

// The compiled stage's name; NONE when nothing is pushed.
#if !GD_PUSH_ON || !defined( __SHADER_TARGET_STAGE )
#define GD_STAGE_NAME NONE
#elif __SHADER_TARGET_STAGE == __SHADER_STAGE_VERTEX
#define GD_STAGE_NAME VS
#elif __SHADER_TARGET_STAGE == __SHADER_STAGE_PIXEL
#define GD_STAGE_NAME PS
#elif __SHADER_TARGET_STAGE == __SHADER_STAGE_HULL
#define GD_STAGE_NAME HS
#elif __SHADER_TARGET_STAGE == __SHADER_STAGE_DOMAIN
#define GD_STAGE_NAME DS
#elif __SHADER_TARGET_STAGE == __SHADER_STAGE_GEOMETRY
#define GD_STAGE_NAME GS
#elif __SHADER_TARGET_STAGE == __SHADER_STAGE_COMPUTE
#define GD_STAGE_NAME CS
#else
#define GD_STAGE_NAME NONE
#endif

// GD_REACHES( stages ): 1 if a block with those stages is pushed to the compiled stage, else 0. Only the pairs that
// reach are defined (as GD_PROBE); any other pair is an unknown identifier, which GD_IS_PROBE turns into 0.
#define GD_PROBE ~, 1
#define GD_SECOND_( a, b, ... ) b
#define GD_SECOND( ... ) GD_SECOND_( __VA_ARGS__ )
#define GD_IS_PROBE( x ) GD_SECOND( x, 0, ~ )
#define GD_REACH_VS_VS GD_PROBE
#define GD_REACH_PS_PS GD_PROBE
#define GD_REACH_CS_CS GD_PROBE
#define GD_REACH_VSPS_VS GD_PROBE
#define GD_REACH_VSPS_PS GD_PROBE
#define GD_REACH_GFX_VS GD_PROBE
#define GD_REACH_GFX_PS GD_PROBE
#define GD_REACH_GFX_HS GD_PROBE
#define GD_REACH_GFX_DS GD_PROBE
#define GD_REACH_GFX_GS GD_PROBE
#define GD_REACH_ALL_VS GD_PROBE
#define GD_REACH_ALL_PS GD_PROBE
#define GD_REACH_ALL_HS GD_PROBE
#define GD_REACH_ALL_DS GD_PROBE
#define GD_REACH_ALL_GS GD_PROBE
#define GD_REACH_ALL_CS GD_PROBE
#define GD_REACHES_( stages, stage ) GD_IS_PROBE( GD_REACH_##stages##_##stage )
#define GD_REACHES_X( stages, stage ) GD_REACHES_( stages, stage )
#define GD_REACHES( stages ) GD_REACHES_X( stages, GD_STAGE_NAME )
// (GD_INACTIVE_<PREFIX> pasted inside GD_IS_PROBE's argument: expanded before, its comma would split the argument.)
#define GD_ACTIVE( prefix ) GD_IF( GD_IS_PROBE( GD_INACTIVE_##prefix ) )( 0, 1 )
#define GD_AND( a, b ) GD_IF( a )( b, 0 )
#define GD_SLOT_PUSHED( prefix, slot ) GD_AND( GD_ACTIVE( prefix ), GD_REACHES( GD_SLOT_STAGES( GD_SLOT( prefix, slot ) ) ) )

// GD_IF( c )( then, else ) for c = 0 / 1.
#define GD_IF_1( a, ... ) a
#define GD_IF_0( a, ... ) __VA_ARGS__
#define GD_IF( c ) GD_PUSH_CAT( GD_IF_, c )

#define GD_FIELD( slot, type, name ) type name;
#define GD_ALIAS( slot, type, name ) static const type name = g_GdPush.blk_##slot.name;
#define GD_FIELD_ARRAY( slot, type, name, count ) type name[count];
#define GD_ALIAS_ARRAY( slot, type, name, count )
#define GD_ARRAY( F, S, type, name, count ) F##_ARRAY( S, type, name, count )
// A field read through the push struct when its block is pushed (for arrays, which get no alias).
#define GD_REF( prefix, slot, name ) GD_IF( GD_SLOT_PUSHED( prefix, slot ) )( g_GdPush.blk_##slot.name, name )
#define GD_FIELDS( prefix, slot ) GD_PUSH_CAT( prefix##_FIELDS_, slot )

// The cbuffer form: identical tokens to a hand-written `cbuffer name : register(bN) { type field; ... };`.
#define GD_CBUFFER_( prefix, slot, name, reg ) \
    cbuffer name : register( GD_PUSH_CAT( b, reg ) ) { GD_FIELDS( prefix, slot )( GD_FIELD, slot ) };
#define GD_SLOT_CBUFFER( prefix, slot, name ) \
    GD_IF( GD_SLOT_PUSHED( prefix, slot ) )( , GD_CBUFFER_( prefix, slot, name, GD_SLOT_REG( GD_SLOT( prefix, slot ) ) ) )

// The push form: per pushed slot a block struct (checked against the root constants it gets; a block may read
// fewer), a member at its offset, and the field aliases.
#define GD_BLOCK_( prefix, slot, dwords ) \
    struct GdBlock_##slot { GD_FIELDS( prefix, slot )( GD_FIELD, slot ) }; \
    typedef int GdBlockFits_##slot[( sizeof( GdBlock_##slot ) <= ( dwords ) * 4 ) ? 1 : -1];
#define GD_DECL_BLOCK( prefix, slot ) \
    GD_IF( GD_SLOT_PUSHED( prefix, slot ) )( GD_BLOCK_( prefix, slot, GD_SLOT_DWORDS( GD_SLOT( prefix, slot ) ) ), )
#define GD_MEMBER_( slot, dwordOffset ) [[vk::offset( ( dwordOffset ) * 4 )]] GdBlock_##slot blk_##slot;
#define GD_DECL_MEMBER( prefix, slot ) \
    GD_IF( GD_SLOT_PUSHED( prefix, slot ) )( GD_MEMBER_( slot, GD_SLOT_OFFSET( GD_SLOT( prefix, slot ) ) ), )
#define GD_DECL_ALIASES( prefix, slot ) GD_IF( GD_SLOT_PUSHED( prefix, slot ) )( GD_FIELDS( prefix, slot )( GD_ALIAS, slot ), )
#define GD_COUNT_PUSHED( prefix, slot ) +GD_SLOT_PUSHED( prefix, slot )

// The stage's push struct, named for the root signature: "GdPush_" + its debug name, which the Vulkan RHI checks.
// Only when the stage gets at least one block (GD_PUSH_ANY, for #if).
#define GD_PUSH_ANY( SLOTS ) ( 0 SLOTS( GD_COUNT_PUSHED ) )
#define GD_PUSH_STRUCT( name, SLOTS ) \
    SLOTS( GD_DECL_BLOCK ) \
    struct GdPush_##name { SLOTS( GD_DECL_MEMBER ) }; \
    [[vk::push_constant]] GdPush_##name g_GdPush; \
    SLOTS( GD_DECL_ALIASES )

#endif // __cplusplus
#endif // GD_PUSH_LAYOUT_HLSLI
