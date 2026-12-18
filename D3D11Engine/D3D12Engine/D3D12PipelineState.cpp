#include "../pch.h"
#include "D3D12PipelineState.h"
#include "D3D12ShaderBackend.h"
#include "D3D12EngineCommon.h"        // kSceneColorFormat — runtime-resolved, must not be duplicated
#include <wrl/client.h>
#include "../Logger.h"
#include <algorithm>
#include <thread>
#include <system_error>
#include "../GothicGraphicsState.h"   // GothicBlendStateInfo / GothicDepthBufferStateInfo (full defs for BlendKey/DepthKey)
#include "../Shaders/D3D12/include/RootLayout_World.hlsli"   // the World root constants, shared with its shaders
#include "../Shaders/D3D12/include/RootLayout_Skeletal.hlsli"   // Skeletal / GhostSkeletal pushed root constants
#include "../Shaders/D3D12/include/RootLayout_PointShadow.hlsli"
#include "../Shaders/D3D12/include/RootLayout_Passes.hlsli"   // the other signatures with pushed root constants

using Microsoft::WRL::ComPtr;

namespace {
    // kSceneColorFormat/kVelocityFormat/kGBufferNormalFormat deliberately have no copy here — the first
    // is resolved at runtime, so every TU must read the single D3D12EngineCommon.h definition.
    constexpr const char* Shadermodel_PS = "ps_6_6";
    constexpr const char* Shadermodel_VS = "vs_6_6";
    constexpr const char* Shadermodel_HS = "hs_6_6";
    constexpr const char* Shadermodel_DS = "ds_6_6";
    constexpr const char* Shadermodel_CS = "cs_6_6";

    // Packs the blend-relevant fields of a Gothic blend state into a stable key for the PSO cache.
    // Gothic's EBlendFunc/EBlendOp are "laid out for D3D11" and D3D12_BLEND/_OP share those numeric
    // values, so they slot straight into the packed key (and cast directly into the PSO below).
    uint32_t BlendKey( const GothicBlendStateInfo& b ) {
        uint32_t k = 0;
        k |= (b.BlendEnabled ? 1u : 0u);
        k |= (b.ColorWritesEnabled ? 1u : 0u) << 1;
        k |= (b.AlphaToCoverage ? 1u : 0u) << 2;
        k |= (static_cast<uint32_t>(b.SrcBlend) & 0x1F) << 3;
        k |= (static_cast<uint32_t>(b.DestBlend) & 0x1F) << 8;
        k |= (static_cast<uint32_t>(b.BlendOp) & 0x07) << 13;
        k |= (static_cast<uint32_t>(b.SrcBlendAlpha) & 0x1F) << 16;
        k |= (static_cast<uint32_t>(b.DestBlendAlpha) & 0x1F) << 21;
        k |= (static_cast<uint32_t>(b.BlendOpAlpha) & 0x07) << 26;
        return k;
    }

    // Packs the depth-relevant fields into a stable key. ECompareFunc is "laid out for D3D11" and
    // D3D12_COMPARISON_FUNC shares those numeric values, so it casts straight into the PSO below.
    uint32_t DepthKey( const GothicDepthBufferStateInfo& d ) {
        uint32_t k = 0;
        k |= (d.DepthBufferEnabled ? 1u : 0u);
        k |= (d.DepthWriteEnabled ? 1u : 0u) << 1;
        k |= (static_cast<uint32_t>(d.DepthBufferCompareFunc) & 0x0F) << 2;
        return k;
    }

    // The decal input layout is shared by the lit + every transparent PSO: slot 0 = the unit quad
    // (POSITION @0, TEXCOORD0 @12, stride 20), slot 1 = per-instance DecalInstanceInfo (world rows
    // @0/16/32/48, color @64, stride 80). Duplicated from the engine TU (internal linkage, no ODR concern).
    const D3D12_INPUT_ELEMENT_DESC kDecalInputLayout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "INSTANCE_WORLD_MATRIX", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1,  0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_WORLD_MATRIX", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 16, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_WORLD_MATRIX", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 32, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_WORLD_MATRIX", 3, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 48, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_COLOR",        0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 64, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
    };
}

bool D3D12PipelineState::Init( Rhi::Device* device, D3D12ShaderBackend* shaders ) {
    m_Device = device;
    m_Shaders = shaders;
    return m_Device != nullptr && m_Shaders != nullptr;
}

// [Debug] VertexPulling A/B: the pulled VS variants (Shaders/D3D12/include/WorldVertexPull.hlsl).
static const D3D_SHADER_MACRO kVertexPullDefines[] = { { "VERTEX_PULL", "1" }, { nullptr, nullptr } };
// Preview.hlsl's root-signature selectors (include/RootLayout_Passes.hlsli).
static const D3D_SHADER_MACRO kPreviewGhostDefines[] = { { "PREVIEW_GHOST", "1" }, { nullptr, nullptr } };
static const D3D_SHADER_MACRO kPreviewSkeletalDefines[] = { { "PREVIEW_SKELETAL", "1" }, { nullptr, nullptr } };
// World.hlsl's entry points on the WorldTransparency root signature: its push layout (include/RootLayout_World.hlsli).
static const D3D_SHADER_MACRO kWorldTransparencyDefines[] = { { "WORLD_TRANSPARENCY", "1" }, { nullptr, nullptr } };
static const D3D_SHADER_MACRO kVertexPullWorldTransparencyDefines[] = { { "VERTEX_PULL", "1" }, { "WORLD_TRANSPARENCY", "1" }, { nullptr, nullptr } };
// Skeletal.hlsl's ghost entry points, on the GhostSkeletal root signature: its push layout (include/RootLayout_Skeletal.hlsli).
static const D3D_SHADER_MACRO kSkeletalGhostDefines[] = { { "SKELETAL_GHOST", "1" }, { nullptr, nullptr } };
static const D3D_SHADER_MACRO kSkeletalGhostPullDefines[] = { { "VERTEX_PULL", "1" }, { "SKELETAL_GHOST", "1" }, { nullptr, nullptr } };

// The layout headers' blocks hold what the C++ side sets (each header checks its own push offsets).
static_assert( sizeof( XMFLOAT4X4 ) == GdLayout_World::VIEWPROJ.Dwords * 4, "World b0 is one row-major float4x4" );
static_assert( sizeof( FogConstants ) == GdLayout_World::FOG.Dwords * 4, "World b1 is FogConstants" );
static_assert( sizeof( VS_ExConstantBuffer_Wind ) == GdLayout_World::WIND.Dwords * 4, "World b4 is VS_ExConstantBuffer_Wind" );
static const D3D_SHADER_MACRO kVisBufferDefines[] = { { "VISBUFFER", "1" }, { nullptr, nullptr } };
// The G-buffer prepass vertex shaders (and the world tessellation DS) take VISBUFFER too: then they skip last frame's
// position, since D3D12VisGBuffer writes the velocity of what moved.
static const D3D_SHADER_MACRO kVisBufferPullDefines[] = { { "VISBUFFER", "1" }, { "VERTEX_PULL", "1" }, { nullptr, nullptr } };
// Grass is the one prepass draw the visibility buffer can't rebuild the motion of: it keeps writing its velocity.
// WORLD_CMD_STREAM: the world prepass/caster pipelines that take their material from the command stream.
static const D3D_SHADER_MACRO kWorldStreamDefines[] = { { "VERTEX_PULL", "1" }, { "WORLD_CMD_STREAM", "1" }, { nullptr, nullptr } };
static const D3D_SHADER_MACRO kVisBufferWorldStreamDefines[] = { { "VISBUFFER", "1" }, { "VERTEX_PULL", "1" }, { "WORLD_CMD_STREAM", "1" }, { nullptr, nullptr } };
// Their input: the WorldDrawCommand at StartInstanceLocation of vertex slot 1 (include/WorldCmdStream.hlsl).
static const D3D12_INPUT_ELEMENT_DESC kWorldCmdStreamLayout[] = {
    { "WORLDCMD", 0, DXGI_FORMAT_R32G32B32A32_UINT, 1,  0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },   // normal, orm, diffuse, strength
    { "WORLDCMD", 1, DXGI_FORMAT_R32_UINT,          1, 16, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },   // draw key
};
static const D3D_SHADER_MACRO kVobStreamDefines[] = { { "VERTEX_PULL", "1" }, { "VOB_CMD_STREAM", "1" }, { nullptr, nullptr } };
static const D3D_SHADER_MACRO kVisBufferVobStreamDefines[] = { { "VISBUFFER", "1" }, { "VERTEX_PULL", "1" }, { "VOB_CMD_STREAM", "1" }, { nullptr, nullptr } };
// VOB_CMD_STREAM: the VobDrawCommand at StartInstanceLocation of vertex slot 2, one element for the whole draw (step rate
// UINT_MAX; the Vulkan RHI turns it into a zero divisor). Layout in include/VobCmdStream.hlsl.
static const D3D12_INPUT_ELEMENT_DESC kVobCmdStreamLayout[] = {
    { "VOBCMD", 0, DXGI_FORMAT_R32G32B32A32_UINT, 2,  0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, UINT_MAX },   // normal, orm, diffuse, alpha
    { "VOBCMD", 1, DXGI_FORMAT_R32G32B32A32_UINT, 2, 16, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, UINT_MAX },   // draw key, wind min/max, VertexBase
    { "VOBCMD", 2, DXGI_FORMAT_R32_UINT,          2, 32, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, UINT_MAX },   // InstanceBase
};
// CUBE_CMD_STREAM: a point-light cube command's { DiffuseIndex, VertexBase, InstanceBase } at StartInstanceLocation of
// vertex slot 1, one element for the whole draw (its 6 instances are the cube faces). Layout in PointShadow.hlsl.
static const D3D_SHADER_MACRO kCubeStreamDefines[] = { { "VERTEX_PULL", "1" }, { "CUBE_CMD_STREAM", "1" }, { nullptr, nullptr } };
static const D3D12_INPUT_ELEMENT_DESC kCubeCmdStreamLayout[] = {
    { "CUBECMD", 0, DXGI_FORMAT_R32G32B32_UINT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, UINT_MAX },
};
static const D3D_SHADER_MACRO kSkelStreamDefines[] = { { "VERTEX_PULL", "1" }, { "SKEL_CMD_STREAM", "1" }, { nullptr, nullptr } };
static const D3D_SHADER_MACRO kVisBufferSkelStreamDefines[] = { { "VISBUFFER", "1" }, { "VERTEX_PULL", "1" }, { "SKEL_CMD_STREAM", "1" }, { nullptr, nullptr } };
// SKEL_CMD_STREAM: SkeletalDrawCommands on vertex slot 2, one element per INSTANCE (step rate 1): instance i of a draw
// reads the command at StartInstanceLocation + i. A one-instance draw reads its own command; an instanced draw
// (skinned instancing, EmitSkeletalBatches) walks a run of them. Layout in include/SkelCmdStream.hlsl. The pulled
// skeletal pipelines have no other vertex input.
static const D3D12_INPUT_ELEMENT_DESC kSkelCmdStreamLayout[] = {
    { "SKELCMD", 0, DXGI_FORMAT_R32G32B32_UINT, 2,  0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },   // instance row, VertexBase, draw key
    { "SKELCMD", 1, DXGI_FORMAT_R32G32B32_UINT, 2, 12, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },   // normal, orm, diffuse
};
static const D3D_SHADER_MACRO kVisBufferVelocityDefines[] = { { "VISBUFFER", "1" }, { "VISBUFFER_VELOCITY", "1" }, { nullptr, nullptr } };

// The prepass G-buffer targets: velocity, then the normals, or the visibility buffer when it is on (the normals
// are then rebuilt from it by D3D12VisGBuffer). With the visibility buffer only grass writes the velocity; the
// others keep it bound with its writes masked off, and D3D12VisGBuffer writes it for whatever moved.
static void SetGBufTargets( Rhi::GraphicsPipelineStateDesc& pso, bool visBuffer, DXGI_FORMAT normalFormat, bool velocity = false ) {
    pso.NumRenderTargets = 2;
    pso.RTVFormats[0] = kVelocityFormat;
    pso.RTVFormats[1] = visBuffer ? kVisBufferFormat : normalFormat;
    pso.RTVFormats[2] = DXGI_FORMAT_UNKNOWN;
    for ( UINT i = 0; i < 3; ++i )
        pso.BlendState.RenderTarget[i].RenderTargetWriteMask = i < pso.NumRenderTargets ? D3D12_COLOR_WRITE_ENABLE_ALL : 0;
    // Without IndependentBlendEnable every target takes RenderTarget[0]'s state, write mask included.
    pso.BlendState.IndependentBlendEnable = visBuffer && !velocity;
    if ( visBuffer && !velocity ) pso.BlendState.RenderTarget[0].RenderTargetWriteMask = 0;
}

void D3D12PipelineState::CreatePullTwin( Rhi::GraphicsPipelineStateDesc desc, ID3DBlob* pulledVs, Rhi::PipelineState** out, const char* what ) {
    desc.InputLayout = { nullptr, 0 };
    if ( pulledVs ) desc.VS = { pulledVs->GetBufferPointer(), pulledVs->GetBufferSize() };
    if ( !pulledVs || FAILED( m_Device->CreateGraphicsPipelineState( &desc, out ) ) ) {
        Logging::Wrn( "D3D12: vertex-pulling PSO unavailable ({}); geometry stays on the input assembler.", what );
        VertexPullFailed = true;
    }
}

bool D3D12PipelineState::CompileWorldStream( const char* entry, const char* model, bool vis, Microsoft::WRL::ComPtr<ID3DBlob>& out,
                                             D3D12_SHADER_VISIBILITY visibility, bool vob, const char* fileOverride ) {
    const char* file = fileOverride ? fileOverride : vob ? "Vob.hlsl" : "DepthPrepass.hlsl";
    const D3D_SHADER_MACRO* defines = vob ? ( vis ? kVisBufferVobStreamDefines : kVobStreamDefines )
                                          : ( vis ? kVisBufferWorldStreamDefines : kWorldStreamDefines );
    if ( !m_Shaders->CompileFromFile( file, entry, model, out.ReleaseAndGetAddressOf(), defines ) ) {
        Logging::Wrn( "D3D12: {} {} ({}) failed to compile; it keeps its per-draw constants.", file, entry, vob ? "VOB_CMD_STREAM" : "WORLD_CMD_STREAM" );
        out.Reset();
        return false;
    }
    if ( D3D12RootLayout* layout = GetLayout( "World" ) ) {
        const std::string name = std::string( file ) + ":" + entry + "[stream]";
        layout->ValidateShaders( { { out.Get(), name.c_str(), visibility } } );
    }
    return true;
}

void D3D12PipelineState::CreateWorldStreamTwin( Rhi::GraphicsPipelineStateDesc desc, ID3DBlob* vs, ID3DBlob* ps, Rhi::PipelineState** out, const char* what,
                                                bool vob ) {
    if ( !vs || ( desc.PS.pShaderBytecode && !ps ) ) return;
    desc.InputLayout = vob ? D3D12_INPUT_LAYOUT_DESC{ kVobCmdStreamLayout, _countof( kVobCmdStreamLayout ) }
                           : D3D12_INPUT_LAYOUT_DESC{ kWorldCmdStreamLayout, _countof( kWorldCmdStreamLayout ) };
    desc.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
    if ( desc.PS.pShaderBytecode ) desc.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
    if ( FAILED( m_Device->CreateGraphicsPipelineState( &desc, out ) ) ) {
        Logging::Wrn( "D3D12: world command-stream PSO unavailable ({}); it keeps its per-draw constants.", what );
        *out = nullptr;
    }
}

bool D3D12PipelineState::CompileSkelStream( const char* entry, const char* model, bool vis, Microsoft::WRL::ComPtr<ID3DBlob>& out,
                                            D3D12_SHADER_VISIBILITY visibility ) {
    if ( !m_Shaders->CompileFromFile( "Skeletal.hlsl", entry, model, out.ReleaseAndGetAddressOf(), vis ? kVisBufferSkelStreamDefines : kSkelStreamDefines ) ) {
        Logging::Wrn( "D3D12: Skeletal.hlsl {} (SKEL_CMD_STREAM) failed to compile; skeletals keep their per-draw constants.", entry );
        out.Reset();
        return false;
    }
    if ( D3D12RootLayout* layout = GetLayout( "Skeletal" ) ) {
        const std::string name = std::string( "Skeletal.hlsl:" ) + entry + "[stream]";
        layout->ValidateShaders( { { out.Get(), name.c_str(), visibility } } );
    }
    return true;
}

void D3D12PipelineState::CreateSkelStreamTwin( Rhi::GraphicsPipelineStateDesc desc, ID3DBlob* vs, ID3DBlob* ps, Rhi::PipelineState** out, const char* what ) {
    if ( !vs || ( desc.PS.pShaderBytecode && !ps ) ) return;
    desc.InputLayout = { kSkelCmdStreamLayout, _countof( kSkelCmdStreamLayout ) };
    desc.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
    if ( desc.PS.pShaderBytecode ) desc.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
    if ( FAILED( m_Device->CreateGraphicsPipelineState( &desc, out ) ) ) {
        Logging::Wrn( "D3D12: skeletal command-stream PSO unavailable ({}); it keeps its per-draw constants.", what );
        *out = nullptr;
    }
}

void D3D12PipelineState::CreateOpaqueGBufTwin( Rhi::GraphicsPipelineStateDesc desc, ID3DBlob* ps, ID3DBlob* pulledVs,
                                               Rhi::PipelineState** ia, Rhi::PipelineState** pulled, const char* what ) {
    if ( !ps ) return;
    desc.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
    if ( FAILED( m_Device->CreateGraphicsPipelineState( &desc, ia ) ) ) {
        Logging::Wrn( "D3D12: opaque G-buffer prepass PSO unavailable ({}); the clipping one draws opaque geometry too.", what );
        *ia = nullptr;
        return;
    }
    if ( !pulledVs ) return;
    desc.InputLayout = { nullptr, 0 };
    desc.VS = { pulledVs->GetBufferPointer(), pulledVs->GetBufferSize() };
    if ( FAILED( m_Device->CreateGraphicsPipelineState( &desc, pulled ) ) ) {
        Logging::Wrn( "D3D12: pulled opaque G-buffer prepass PSO unavailable ({}).", what );
        *pulled = nullptr;
    }
}

// Records the outcome of a pulled Vob.hlsl VS compile and validates it against the World root signature; a failure keeps the frame on the IA.
bool D3D12PipelineState::VobPullCompiled( bool compiled, const Microsoft::WRL::ComPtr<ID3DBlob>& blob, const char* name ) {
    if ( !compiled ) {
        VertexPullFailed = true;
        return false;
    }
    if ( D3D12RootLayout* layout = GetLayout( "World" ) )
        layout->ValidateShaders( { { blob.Get(), name, D3D12_SHADER_VISIBILITY_VERTEX } } );
    return true;
}

bool D3D12PipelineState::CreateWorldTessPso( Rhi::GraphicsPipelineStateDesc desc, ID3DBlob* ds, Rhi::PipelineState** out, const char* what ) {
    if ( !World.TessVsBlob || !World.TessHsBlob || !ds ) return false;
    desc.InputLayout = { nullptr, 0 };
    desc.VS = { World.TessVsBlob->GetBufferPointer(), World.TessVsBlob->GetBufferSize() };
    desc.HS = { World.TessHsBlob->GetBufferPointer(), World.TessHsBlob->GetBufferSize() };
    desc.DS = { ds->GetBufferPointer(), ds->GetBufferSize() };
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
    if ( FAILED( m_Device->CreateGraphicsPipelineState( &desc, out ) ) ) {
        Logging::Wrn( "D3D12: world tessellation PSO failed ({}).", what );
        return false;
    }
    return true;
}

void D3D12PipelineState::CreateWorldTessStreamPso( Rhi::GraphicsPipelineStateDesc desc, ID3DBlob* ds, Rhi::PipelineState** out, const char* what ) {
    *out = nullptr;
    if ( !World.StreamTessVsBlob || !World.StreamTessHsBlob || !ds ) return;
    desc.InputLayout = { kWorldCmdStreamLayout, _countof( kWorldCmdStreamLayout ) };
    desc.VS = { World.StreamTessVsBlob->GetBufferPointer(), World.StreamTessVsBlob->GetBufferSize() };
    desc.HS = { World.StreamTessHsBlob->GetBufferPointer(), World.StreamTessHsBlob->GetBufferSize() };
    desc.DS = { ds->GetBufferPointer(), ds->GetBufferSize() };
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
    if ( FAILED( m_Device->CreateGraphicsPipelineState( &desc, out ) ) ) {
        Logging::Wrn( "D3D12: world tessellation command-stream PSO unavailable ({}); it keeps its per-draw constants.", what );
        *out = nullptr;
    }
}

void D3D12PipelineState::FailWorldTess( const char* what ) {
    Logging::Wrn( "D3D12: world tessellation unavailable ({}); the world stays flat.", what );
    World.TessPSOStream.Reset();
    World.TessOpaquePSOStream.Reset();
    World.TessDepthPrepassPSOStream.Reset();
    World.TessDepthPrepassNoAlphaPSOStream.Reset();
    World.TessDepthPrepassGBufPSOStream.Reset();
    World.TessDepthPrepassGBufOpaquePSOStream.Reset();
    World.TessPSO.Reset();
    World.TessOpaquePSO.Reset();
    World.TessDepthPrepassPSO.Reset();
    World.TessDepthPrepassNoAlphaPSO.Reset();
    World.TessDepthPrepassGBufPSO.Reset();
    World.TessDepthPrepassGBufOpaquePSO.Reset();
    World.TessFailed = true;
}

D3D12RootLayout& D3D12PipelineState::Layout( const char* name ) {
    std::unique_lock<std::mutex> lock( *m_LayoutsMutex );
    D3D12RootLayout& layout = m_Layouts[name];
    lock.unlock();
    layout.Reset( name );
    return layout;
}

D3D12RootLayout* D3D12PipelineState::GetLayout( const char* name ) {
    std::lock_guard<std::mutex> lock( *m_LayoutsMutex );
    auto it = m_Layouts.find( name );
    return ( it == m_Layouts.end() ) ? nullptr : &it->second;
}

bool D3D12PipelineState::CreateWorld() {
    Rhi::Device* device = m_Device;

    // Root signature: b0 = ViewProj (16 root 32-bit constants, VS); t0 = diffuse SRV table (PS);
    // b1 = fog (8 root 32-bit constants, VS reads CamPosWS, PS reads color/near/far); static sampler s0.
    // Every root constant comes from include/RootLayout_World.hlsli, which fixes its Vulkan push offset for the shaders.
    D3D12RootLayout& rs = Layout( "World" );
    World.TessFailed = false;
    World.TessPSO.Reset();
    World.TessOpaquePSO.Reset();
    World.TessDepthPrepassPSO.Reset();
    World.TessDepthPrepassNoAlphaPSO.Reset();
    World.TessDepthPrepassGBufPSO.Reset();
    World.TessDepthPrepassGBufOpaquePSO.Reset();
    rs.AddConstants( GdLayout_World::VIEWPROJ, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 ViewProj (float4x4); ALL: the tessellation DS transforms
    rs.AddTable( D3D12RootLayout::SRVRange( 0 ), D3D12_SHADER_VISIBILITY_PIXEL );  // 1: t0 diffuse
    rs.AddConstants( GdLayout_World::FOG, D3D12_SHADER_VISIBILITY_ALL );   // 2: b1 fog — VS: CamPosWS; PS: color/near/far

    // 3 = point-light StructuredBuffer as a ROOT SRV at t1 (no descriptor slot consumed — a GPU VA
    // straight in the root; aligns with the CPU-offload/bindless direction). 4 = b2 LightCB. 5 = the
    // clustered Forward+ per-cluster mask root SRV at t2. Both non-SRV params MUST be bound
    // (BindFrameLights) by every draw using this root sig with a light-reading PSO (World.PSO/
    // World.VobPSO), else the count/grid are undefined root values and the shader loops away.
    // RootDataStatic on t1, the CPU-written light buffer. The grid (t2) is written by the light-culling CS
    // in this list, so it stays volatile: drivers may treat GPU-written static root data differently.
    rs.AddSRV( 1, D3D12_SHADER_VISIBILITY_PIXEL, 0, D3D12RootLayout::RootDataStatic );   // 3: t1 light StructuredBuffer
    // LightCB { LightCount, NumTilesX, LimitLightIntensity, PointShadowDynIndex, RtShadowMaskIndex,
    //           ProjA, ProjB, NearZ, FarZ } — the last 4 feed PBRLighting.hlsl's ComputeZSlice.
    // A root CBV (2 DWORDs, not 9 constants); BindFrameLights allocates it from the per-frame LightCB ring.
    rs.AddCBV( 2, D3D12_SHADER_VISIBILITY_PIXEL );  // 4: b2 LightCB
    rs.AddSRV( 2, D3D12_SHADER_VISIBILITY_PIXEL );   // 5: t2 per-cluster LightGrid (64-bit mask)
    // 6: b8 OpaqueSceneAddCB, read only by PSAlphaBlendBindless.
    rs.AddConstants( GdLayout_World::SCENEADD, D3D12_SHADER_VISIBILITY_PIXEL );

    // 7 = shadow-sampling CB (b3) as a ROOT CBV (cascade view-projs are too big for root constants).
    // 8 = the CSM shadow-map Texture2DArray SRV (t4) via a one-entry descriptor table off the shared
    // SRV heap. Both are read only by the lit world PS (PSMain); the depth-prepass/caster PSOs sharing
    // this root sig don't reference them, so those draws simply leave the slots unbound.
    // 9 = t5 point-light shadow cube array SRV (P2.10d), sampled by the tiled point-light loop.
    // RootDataStatic on b3: every writer of the shared shadow CB (D3D12ShadowMap::Prepare,
    // UploadWetnessConstants, UploadAoReprojConstants, RenderSkyIBL) runs before FinishShadowPasses, and
    // every bind site sits after it.
    rs.AddCBV( 3, D3D12_SHADER_VISIBILITY_PIXEL, 0, D3D12RootLayout::RootDataStatic );   // 7: b3 shadow CB (cascade view-projs + sun + strength)
    // RangeStatic on t4/t5: engine-owned slots, only rewritten from Create* paths that run behind a
    // WaitForGpuIdle, and their contents are final because FinishShadowPasses executes the shadow lists
    // ahead of this one.
    rs.AddTable( D3D12RootLayout::SRVRange( 4, 1, 0, D3D12RootLayout::RangeStatic ), D3D12_SHADER_VISIBILITY_PIXEL );  // 8: t4 CSM array
    rs.AddTable( D3D12RootLayout::SRVRange( 5, 1, 0, D3D12RootLayout::RangeStatic ), D3D12_SHADER_VISIBILITY_PIXEL );  // 9: t5 point-shadow cube array

    // 10 = per-material bindless indices { normalSrvIndex, ormSrvIndex } as root constants (b6). The PS
    // reads the normal/ORM maps via ResourceDescriptorHeap[...] (SM6.6 bindless) — no per-material descriptor
    // tables. normalIndex == 0xFFFFFFFF means "no normal map" (skip the TBN/perturb); ormIndex is always valid
    // (the default ORM slot when a material has no _FX map), so ORM is sampled branchlessly. The 3rd value is
    // the bindless diffuse index; the 4th the normal-perturb strength (World.hlsl's wet-ground path only —
    // Vob.hlsl/Skeletal.hlsl's own MaterialCB declarations just don't read it). The world/VOB VSs read the
    // diffuse index for the material's waves (MaterialWaveOffset).
    // The 5th is the visibility-buffer draw key (DepthPrepass.hlsl / Vob.hlsl MatDrawKey).
    rs.AddPerDrawConstants( GdLayout_World::MATERIAL, D3D12_SHADER_VISIBILITY_ALL );  // 10: b6 MaterialCB

    // 11 = wind sway CB (b4, VS only) — read by Vob.hlsl's VSMain (flags/foliage sway + hero-affects-
    // bushes push); World.hlsl/Skeletal.hlsl don't declare b4 so they simply never read it. Only
    // DrawVobsInstanced needs to bind it before its draws; other users of this root sig leave it unbound.
    rs.AddPerDrawConstants( GdLayout_World::WIND, D3D12_SHADER_VISIBILITY_VERTEX );  // 11: b4 WindCB (VS_ExConstantBuffer_Wind, 48 bytes)

    // 12 = simple-SSAO mask bindless SRV-heap index (b7 AOCB, PS only), set ONCE per frame (not per
    // draw/ExecuteIndirect command) by DrawWorldMesh/DrawVobsInstanced/DrawSkeletalColor's attachment pass —
    // World.hlsl/Vob.hlsl's PSMain(Bindless) read it via ResourceDescriptorHeap[AoMaskIndex]. Points at the
    // white texture's SRV slot when SSAO is disabled/unavailable (mask = no occlusion, matches D3D11's default).
    rs.AddConstants( GdLayout_World::AO, D3D12_SHADER_VISIBILITY_PIXEL );    // 12: b7 AOCB { AoMaskIndex }

    // 13 = motion-vector CB (b5, VS only) as a ROOT CBV: { PrevViewProj, UnjitteredViewProj }, two matrices — far
    // past the root-constant budget, hence a CBV. Read ONLY by the G-buffer prepass entry points
    // (DepthPrepass.hlsl VSWorldGBuf, Vob.hlsl VSDepthGBuf/VSDepthAttachGBuf); every other user of this root
    // signature — including the CSM cascade casters built from the non-GBuf blobs — simply leaves it unbound.
    // Appended LAST on purpose: parameter index is Add*() call order, so inserting it anywhere earlier would
    // silently renumber every existing bind site and both ExecuteIndirect command signatures anchored here.
    // RootDataStatic: UploadMotionConstants writes this once per frame, well before the G-buffer
    // prepass — the only consumer — records anything.
    rs.AddCBV( 5, D3D12_SHADER_VISIBILITY_ALL, 0, D3D12RootLayout::RootDataStatic );   // 13: b5 MotionCB (ALL: DSWorldGBuf)
    // 14 = b9 WorldPullCB { stream-table base = world VB heap index, PackedVobInfo }, set once per pass by the pulled VSs
    // (include/WorldVertexPull.hlsl). 15 = b10 { VertexBase, InstanceBase } per draw and 16 = t6 the instance buffer, for the
    // pulled VOB / attachment arena draws (include/VobVertexPull.hlsl); 15 is a command-signature argument, so it stays last of those.
    World.PullRootParam = rs.AddConstants( GdLayout_World::WORLDPULL, D3D12_SHADER_VISIBILITY_VERTEX );
    World.VobPull.Cb = World.PullRootParam;
    World.VobPull.Draw = rs.AddPerDrawConstants( GdLayout_World::VOBDRAW, D3D12_SHADER_VISIBILITY_VERTEX );
    World.VobPull.InstSrv = rs.AddSRV( 6, D3D12_SHADER_VISIBILITY_VERTEX );
    // 17 = b11 WorldTessCB root CBV (HS/DS/VS read it); appended last so no existing index moves. Total 64 of 64 DWORDs.
    World.TessRootParam = rs.AddCBV( 11, D3D12_SHADER_VISIBILITY_ALL, 0, D3D12RootLayout::RootDataStatic );

    // s0 diffuse: anisotropic per RendererSettings.AnisotropicFiltering (matches D3D11's main texture sampler).
    rs.AddStaticSampler( D3D12RootLayout::SamplerAniso( 0, D3D12_SHADER_VISIBILITY_PIXEL ) );
    // s2: PCF comparison sampler for the CSM depth. Normal-Z map (LESS_EQUAL): SampleCmp returns 1 where the
    // fragment is closer-or-equal to the light than the stored occluder (lit), 0 where behind it (shadowed).
    // BORDER address + opaque-white border → taps past a cascade's edge read as far (lit), not spurious shadow.
    rs.AddStaticSampler( D3D12RootLayout::SamplerComparison( 2, D3D12_SHADER_VISIBILITY_PIXEL ) );
    // s1: point-clamp for the simple-SSAO mask fetch (World/Vob PSMain). MUST be Sample/SampleLevel with CLAMP
    // addressing, not Load — Load() with out-of-range integer texel coords (the 1x1 white "AO disabled"
    // fallback read at full-res screen coords) returns 0 per the HLSL spec, not the texel's actual value, which
    // was silently zeroing the ambient term (darker with AO "disabled" than with it on — the opposite of what
    // should happen). CLAMP addressing sidesteps this for both the 1x1 fallback and the real full-res mask.
    rs.AddStaticSampler( D3D12RootLayout::SamplerPoint( 1, D3D12_SHADER_VISIBILITY_PIXEL ) );
    // s3: alpha test of the blended VOBs' sun ray (RtSunInline.hlsl)
    rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 3, D3D12_SHADER_VISIBILITY_PIXEL, D3D12_TEXTURE_ADDRESS_MODE_WRAP ) );
    // s4: height-map displacement in the tessellation domain shader
    rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 4, D3D12_SHADER_VISIBILITY_ALL, D3D12_TEXTURE_ADDRESS_MODE_WRAP ) );

    // CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED enables SM6.6 ResourceDescriptorHeap[...] bindless sampling of the
    // per-material normal/ORM maps out of the shared SRV heap (tier-3; present on the target AMD GPU).
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                          | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    World.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "World.hlsl", "VSMain", Shadermodel_VS, World.VsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }
    VertexPullFailed = false;
    if ( !m_Shaders->CompileFromFile( "World.hlsl", "VSMain", Shadermodel_VS, World.VsBlobPull.ReleaseAndGetAddressOf(), kVertexPullDefines ) )
        VertexPullFailed = true;
    if ( !m_Shaders->CompileFromFile( "World.hlsl", "PSMain", Shadermodel_PS, World.PsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }
    // Non-fatal: without it the opaque run keeps the clipping GREATER_EQUAL PSO.
    if ( !m_Shaders->CompileFromFile( "World.hlsl", "PSMainOpaque", Shadermodel_PS, World.OpaquePsBlob.ReleaseAndGetAddressOf() ) ) {
        Logging::Wrn( "D3D12: World.hlsl PSMainOpaque failed to compile — opaque world draws keep the alpha-test shader." );
        World.OpaquePsBlob.Reset();
    }
    // Lit quad marks (D3D12Fx.cpp). Non-fatal: DrawQuadMarks falls back to the unlit Fx pipeline if this
    // blob is missing, so a shader edit that breaks it costs the lighting, not the blood splats.
    if ( !m_Shaders->CompileFromFile( "World.hlsl", "VSQuadMark", Shadermodel_VS, World.QuadMarkVsBlob.ReleaseAndGetAddressOf() ) ) {
        Logging::Wrn( "D3D12: World.hlsl VSQuadMark failed to compile — quad marks will draw unlit." );
        World.QuadMarkVsBlob.Reset();
    }
    if ( !m_Shaders->CompileFromFile( "World.hlsl", "PSQuadMark", Shadermodel_PS, World.QuadMarkPsBlob.ReleaseAndGetAddressOf() ) ) {
        Logging::Wrn( "D3D12: World.hlsl PSQuadMark failed to compile — quad marks will draw unlit." );
        World.QuadMarkPsBlob.Reset();
    }

    rs.ValidateShaders( {
        { World.VsBlob.Get(),        "World.hlsl:VSMain",     D3D12_SHADER_VISIBILITY_VERTEX },
        { World.VsBlobPull.Get(),    "World.hlsl:VSMain[pull]", D3D12_SHADER_VISIBILITY_VERTEX },
        { World.PsBlob.Get(),        "World.hlsl:PSMain",     D3D12_SHADER_VISIBILITY_PIXEL  },
        { World.OpaquePsBlob.Get(),  "World.hlsl:PSMainOpaque", D3D12_SHADER_VISIBILITY_PIXEL },
        { World.QuadMarkVsBlob.Get(),"World.hlsl:VSQuadMark", D3D12_SHADER_VISIBILITY_VERTEX },
        { World.QuadMarkPsBlob.Get(),"World.hlsl:PSQuadMark", D3D12_SHADER_VISIBILITY_PIXEL  },
    } );

    // Bind Position/Normal/Tangent/TexCoord0/Color from the packed 36-byte ExVertexStructGPU via explicit
    // offsets; uv2 (@28) is still skipped (not read by this PS). TANGENT feeds PerturbNormal's tangent-space
    // overload (PBRLighting.hlsl) — the real, precomputed MikkTSpace basis D3D11's PS_Diffuse.hlsl uses via
    // VS_ExPacked, instead of the screen-space ddx/ddy CotangentFrame fallback, which degenerates (ill-
    // conditioned T/B, rsqrt blow-up) at grazing view angles across near-planar sun-facing ground — see
    // World.hlsl's VSMain/PSMain for the decode + call site.
    //   Position float3   @ 0
    //   Normal   i16x2    @12   (octahedral, world-space)
    //   Tangent  R10G10B10A2 @16   (xyz unit tangent, w = handedness; world-space, matches Normal)
    //   TexCoord float2   @20
    //   [TexCoord2 half2  @28]                              (skipped)
    //   Color    R8G8B8A8 @32
    const D3D12_INPUT_ELEMENT_DESC layout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT,     0,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "NORMAL",   0, DXGI_FORMAT_R16G16_SNORM,        0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },  // octahedral, world-space
        { "TANGENT",  0, DXGI_FORMAT_R10G10B10A2_UNORM,   0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,        0, 20, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "DIFFUSE",  0, DXGI_FORMAT_R8G8B8A8_UNORM,      0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };

    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = World.RootSig.Get();
    pso.VS = { World.VsBlob->GetBufferPointer(), World.VsBlob->GetBufferSize() };
    pso.PS = { World.PsBlob->GetBufferPointer(), World.PsBlob->GetBufferSize() };
    pso.InputLayout = { layout, _countof( layout ) };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = kSceneColorFormat;
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;

    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    // CULL_BACK matches D3D11's GothicRasterizerStateInfo::SetDefault() (CM_CULL_BACK), the standard cull
    // mode for opaque world/VOB/skeletal geometry there. CULL_NONE (as this used to be) draws BOTH faces of
    // every triangle; for THIN geometry (leaf cards, ice slabs, etc. — often two nearly-coincident surfaces)
    // that turns a normal single-sided draw into two near-identical depths fighting every frame, which reads
    // as flicker. D3D11 never disables culling for ordinary world/VOB/skeletal draws — only the dedicated
    // GVegetationBox grass path (own PSO below) opts into CM_CULL_NONE for actual double-sided cards.
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    pso.RasterizerState.DepthClipEnable = TRUE;

    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    // Reversed-Z GREATER_EQUAL, depth write OFF: the Forward+ depth prepass already laid this geometry's depth.
    // Serves the alpha-tested run, and everything when OpaquePSO is missing. VOB/skeletal color PSOs stay
    // GREATER_EQUAL: their prepass VSs are not position-invariant with the lit ones.
    //
    // Does NOT apply to vegetation: DrawVegetationDepthPrepass is range-limited (kVegetationPrepassRange), so
    // distant grass has no prepass depth and must keep writing its own or it stops occluding other grass.
    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    pso.DepthStencilState.StencilEnable = FALSE;

    if ( FAILED( device->CreateGraphicsPipelineState( &pso, World.PSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (world)." );
        return false;
    }
    CreatePullTwin( pso, World.VsBlobPull.Get(), World.PSOPull.ReleaseAndGetAddressOf(), "world lit" );

    // Opaque run: EQUAL is safe because VSMain and the prepass VSs compute a `precise` SV_Position from the same
    // expression. The prepass already cut alpha holes, so no clip and forced early depth.
    World.OpaquePSO.Reset();
    if ( World.OpaquePsBlob ) {
        pso.PS = { World.OpaquePsBlob->GetBufferPointer(), World.OpaquePsBlob->GetBufferSize() };
        pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_EQUAL;
        if ( FAILED( device->CreateGraphicsPipelineState( &pso, World.OpaquePSO.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (world opaque EQUAL) — opaque world draws keep the alpha-test PSO." );
            World.OpaquePSO.Reset();
        } else {
            CreatePullTwin( pso, World.VsBlobPull.Get(), World.OpaquePSOPull.ReleaseAndGetAddressOf(), "world opaque" );
        }
    }

    // WORLD_CMD_STREAM twins of the lit pass (the GPU world draws them through the draw-only signature).
    World.PSOStream.Reset();
    World.OpaquePSOStream.Reset();
    if ( World.PSOPull && CompileWorldStream( "VSMain", Shadermodel_VS, false, World.StreamLitVsBlob, D3D12_SHADER_VISIBILITY_VERTEX, false, "World.hlsl" )
        && CompileWorldStream( "PSMain", Shadermodel_PS, false, World.StreamLitPsBlob, D3D12_SHADER_VISIBILITY_PIXEL, false, "World.hlsl" ) ) {
        Rhi::GraphicsPipelineStateDesc lit = pso;
        lit.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
        CreateWorldStreamTwin( lit, World.StreamLitVsBlob.Get(), World.StreamLitPsBlob.Get(), World.PSOStream.ReleaseAndGetAddressOf(), "world lit" );
        if ( World.OpaquePSOPull && CompileWorldStream( "PSMainOpaque", Shadermodel_PS, false, World.StreamLitOpaquePsBlob, D3D12_SHADER_VISIBILITY_PIXEL, false, "World.hlsl" ) ) {
            lit.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_EQUAL;
            CreateWorldStreamTwin( lit, World.StreamLitVsBlob.Get(), World.StreamLitOpaquePsBlob.Get(), World.OpaquePSOStream.ReleaseAndGetAddressOf(), "world opaque" );
        }
    }

    // World tessellation (non-fatal): VSWorldTess + HSWorldTess shared by every tess PSO, DSWorld for the lit pair.
    World.TessVsBlob.Reset();
    World.TessHsBlob.Reset();
    World.TessDsBlob.Reset();
    if ( !device->GetCaps().Tessellation || VertexPullFailed || !World.OpaquePSO ) {
        World.TessFailed = true;
    } else if ( !m_Shaders->CompileFromFile( "World.hlsl", "VSWorldTess", Shadermodel_VS, World.TessVsBlob.ReleaseAndGetAddressOf(), kVertexPullDefines )
             || !m_Shaders->CompileFromFile( "World.hlsl", "HSWorldTess", Shadermodel_HS, World.TessHsBlob.ReleaseAndGetAddressOf(), kVertexPullDefines )
             || !m_Shaders->CompileFromFile( "World.hlsl", "DSWorld", Shadermodel_DS, World.TessDsBlob.ReleaseAndGetAddressOf(), kVertexPullDefines ) ) {
        FailWorldTess( "World.hlsl shaders" );
    } else {
        rs.ValidateShaders( {
            { World.TessVsBlob.Get(), "World.hlsl:VSWorldTess", D3D12_SHADER_VISIBILITY_VERTEX },
            { World.TessHsBlob.Get(), "World.hlsl:HSWorldTess", D3D12_SHADER_VISIBILITY_HULL },
            { World.TessDsBlob.Get(), "World.hlsl:DSWorld",     D3D12_SHADER_VISIBILITY_DOMAIN },
        } );
        pso.PS = { World.PsBlob->GetBufferPointer(), World.PsBlob->GetBufferSize() };
        pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
        bool ok = CreateWorldTessPso( pso, World.TessDsBlob.Get(), World.TessPSO.ReleaseAndGetAddressOf(), "world lit" );
        pso.PS = { World.OpaquePsBlob->GetBufferPointer(), World.OpaquePsBlob->GetBufferSize() };
        pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_EQUAL;
        ok = ok && CreateWorldTessPso( pso, World.TessDsBlob.Get(), World.TessOpaquePSO.ReleaseAndGetAddressOf(), "world opaque" );
        if ( !ok ) FailWorldTess( "world lit" );
        // WORLD_CMD_STREAM twins: VS + HS carry the command through the control points, DSWorld hands it to the PS.
        if ( ok && World.PSOStream && CompileWorldStream( "VSWorldTess", Shadermodel_VS, false, World.StreamTessVsBlob, D3D12_SHADER_VISIBILITY_VERTEX, false, "World.hlsl" )
            && CompileWorldStream( "HSWorldTess", Shadermodel_HS, false, World.StreamTessHsBlob, D3D12_SHADER_VISIBILITY_HULL, false, "World.hlsl" )
            && CompileWorldStream( "DSWorld", Shadermodel_DS, false, World.StreamTessDsBlob, D3D12_SHADER_VISIBILITY_DOMAIN, false, "World.hlsl" ) ) {
            pso.PS = { World.StreamLitPsBlob->GetBufferPointer(), World.StreamLitPsBlob->GetBufferSize() };
            pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
            CreateWorldTessStreamPso( pso, World.StreamTessDsBlob.Get(), World.TessPSOStream.ReleaseAndGetAddressOf(), "world lit" );
            if ( World.StreamLitOpaquePsBlob ) {
                pso.PS = { World.StreamLitOpaquePsBlob->GetBufferPointer(), World.StreamLitOpaquePsBlob->GetBufferSize() };
                pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_EQUAL;
                CreateWorldTessStreamPso( pso, World.StreamTessDsBlob.Get(), World.TessOpaquePSOStream.ReleaseAndGetAddressOf(), "world opaque" );
            }
        } else {
            World.StreamTessVsBlob.Reset();
            World.StreamTessHsBlob.Reset();
        }
    }
    return true;
}

bool D3D12PipelineState::CreateWorldTransparency() {
    // Alpha-blended world-mesh surfaces (ice, glass, magic barriers) — port of D3D11's
    // DrawMeshInfoListAlphablended. These are NOT lit on either backend (D3D11 routes BLEND/ADD materials to
    // PS_Simple_FF), so this pipeline needs none of the Forward+ light/shadow/AO bindings the World root sig
    // carries. It gets its OWN small root sig rather than a 14th World.RootSig parameter, which keeps that
    // signature's root-DWORD budget (56 of 64 used) and its two ExecuteIndirect command signatures untouched.
    //   b0 = ViewProj (16 consts, VS) — same value DrawWorldMesh uploads
    //   b5 = TransparencyCB (8 consts, PS) — the per-material FF tint + the sun height (AC_LightPos.y) the
    //        portal/foam variants darken by; passing that one scalar avoids binding the whole Atmosphere CB
    //   b6 = MaterialCB (4 consts, VS+PS) — reuses World.hlsl's declaration; only MatDiffuseIndex is read
    //   b4 = TransparencyViewCB (16 consts, VS) — world->view, read ONLY by VSTransparentPortal
    // Register numbers match World.hlsl's existing file-scope cbuffers, so the shared VS_IN / includes there
    // need no renumbering for these extra entry points.
    Rhi::Device* device = m_Device;

    D3D12RootLayout& rs = Layout( "WorldTransparency" );
    rs.AddConstants( 0, 16, D3D12_SHADER_VISIBILITY_VERTEX );  // 0: b0 ViewProj
    // 1: b5 TransparencyCB { float4 TextureFactor; float SunHeight; float3 EnvCamPosWS; uint EnvCubeIndex; float3 pad }
    // The env tail is written only by the env-map overlay draw; the first 5 DWORDs keep their old meaning.
    rs.AddConstants( 5, 12, D3D12_SHADER_VISIBILITY_PIXEL );
    rs.AddPerDrawConstants( GdLayout_WorldTransparency::MATERIAL, D3D12_SHADER_VISIBILITY_ALL );   // 2: b6 MaterialCB { normal, orm, diffuse, normalStrength }
    // 3: b4 TransparencyViewCB { float4x4 View } — portal VS only
    rs.AddConstants( 4, 16, D3D12_SHADER_VISIBILITY_VERTEX );
    // 4: b9 WorldPullCB { world VB heap index } — [Debug] VertexPulling A/B (include/WorldVertexPull.hlsl)
    WorldTransparency.PullRootParam = rs.AddConstants( 9, 2, D3D12_SHADER_VISIBILITY_VERTEX );

    // s0 diffuse: same 16x anisotropic wrap sampler the opaque world pass uses.
    rs.AddStaticSampler( D3D12RootLayout::SamplerAniso( 0, D3D12_SHADER_VISIBILITY_PIXEL ) );
    // s1: trilinear clamp for the ice's planar-reflection mips (include/TransparentReflection.hlsl)
    rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 1, D3D12_SHADER_VISIBILITY_PIXEL ) );

    // The diffuse texture is fetched bindlessly (ResourceDescriptorHeap[MatDiffuseIndex]), like the opaque
    // world pass — no per-material descriptor table.
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                          | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    WorldTransparency.RootSig = rs.RootSig();
    WorldTransparency.BlendPipelines.clear();   // built on the old root sig; DepthFillPSO below comes from this cache
    WorldTransparency.BlendPipelinesPull.clear();
    WorldTransparency.DepthFillPSOPull.Reset();

    if ( !m_Shaders->CompileFromFile( "World.hlsl", "VSTransparent", Shadermodel_VS, WorldTransparency.VsBlob.ReleaseAndGetAddressOf(), kWorldTransparencyDefines ) ) {
        return false;
    }
    if ( !m_Shaders->CompileFromFile( "World.hlsl", "PSTransparent", Shadermodel_PS, WorldTransparency.PsBlob.ReleaseAndGetAddressOf(), kWorldTransparencyDefines ) ) {
        return false;
    }
    // MT_WaterfallFoam + MT_Portal variants (D3D11's PS_WaterfallFoam / PS_PortalDiffuse). Non-fatal: the
    // pass falls back to the plain PS_Simple_FF-equivalent for a kind whose blob is missing, which is what
    // those surfaces got before they were peeled out at all.
    if ( !m_Shaders->CompileFromFile( "World.hlsl", "PSTransparentFoam", Shadermodel_PS, WorldTransparency.FoamPsBlob.ReleaseAndGetAddressOf(), kWorldTransparencyDefines ) ) {
        Logging::Wrn( "D3D12: PSTransparentFoam failed to compile — waterfall foam falls back to the plain transparent shader." );
        WorldTransparency.FoamPsBlob.Reset();
    }
    if ( !m_Shaders->CompileFromFile( "World.hlsl", "VSTransparentPortal", Shadermodel_VS, WorldTransparency.PortalVsBlob.ReleaseAndGetAddressOf(), kWorldTransparencyDefines )
      || !m_Shaders->CompileFromFile( "World.hlsl", "PSTransparentPortal", Shadermodel_PS, WorldTransparency.PortalPsBlob.ReleaseAndGetAddressOf(), kWorldTransparencyDefines ) ) {
        Logging::Wrn( "D3D12: the portal transparency shaders failed to compile — G1 forest portals will not be drawn." );
        WorldTransparency.PortalVsBlob.Reset();
        WorldTransparency.PortalPsBlob.Reset();
    }
    // Env-map overlay stage. Non-fatal in the same way: the caller checks these blobs and simply skips the
    // overlay, leaving the base blended surface — which is exactly what shipped before the stage existed.
    // The reflective ice traces inline where ray queries exist (include/TransparentReflection.hlsl)
    WorldTransparency.EnvRayQuery = device->GetCaps().RayQuery;
    const D3D_SHADER_MACRO envDefines[] = { { "WORLD_TRANSPARENCY", "1" },
        { "RT_TRANSPARENT_REFLECT", WorldTransparency.EnvRayQuery ? "1" : "0" }, { nullptr, nullptr } };
    if ( !m_Shaders->CompileFromFile( "World.hlsl", "VSTransparentEnv", Shadermodel_VS, WorldTransparency.EnvVsBlob.ReleaseAndGetAddressOf(), kWorldTransparencyDefines )
      || !m_Shaders->CompileFromFile( "World.hlsl", "PSTransparentEnv", Shadermodel_PS, WorldTransparency.EnvPsBlob.ReleaseAndGetAddressOf(), envDefines ) ) {
        Logging::Wrn( "D3D12: the env-map transparency shaders failed to compile — env-mapped surfaces lose their sheen." );
        WorldTransparency.EnvVsBlob.Reset();
        WorldTransparency.EnvPsBlob.Reset();
    }

    if ( !m_Shaders->CompileFromFile( "World.hlsl", "VSTransparent", Shadermodel_VS, WorldTransparency.VsBlobPull.ReleaseAndGetAddressOf(), kVertexPullWorldTransparencyDefines )
      || !m_Shaders->CompileFromFile( "World.hlsl", "VSTransparentPortal", Shadermodel_VS, WorldTransparency.PortalVsBlobPull.ReleaseAndGetAddressOf(), kVertexPullWorldTransparencyDefines )
      || !m_Shaders->CompileFromFile( "World.hlsl", "VSTransparentEnv", Shadermodel_VS, WorldTransparency.EnvVsBlobPull.ReleaseAndGetAddressOf(), kVertexPullWorldTransparencyDefines ) )
        VertexPullFailed = true;

    rs.ValidateShaders( {
        { WorldTransparency.VsBlobPull.Get(),       "World.hlsl:VSTransparent[pull]",       D3D12_SHADER_VISIBILITY_VERTEX },
        { WorldTransparency.PortalVsBlobPull.Get(), "World.hlsl:VSTransparentPortal[pull]", D3D12_SHADER_VISIBILITY_VERTEX },
        { WorldTransparency.EnvVsBlobPull.Get(),    "World.hlsl:VSTransparentEnv[pull]",    D3D12_SHADER_VISIBILITY_VERTEX },
        { WorldTransparency.VsBlob.Get(),       "World.hlsl:VSTransparent",       D3D12_SHADER_VISIBILITY_VERTEX },
        { WorldTransparency.PsBlob.Get(),       "World.hlsl:PSTransparent",       D3D12_SHADER_VISIBILITY_PIXEL  },
        { WorldTransparency.FoamPsBlob.Get(),   "World.hlsl:PSTransparentFoam",   D3D12_SHADER_VISIBILITY_PIXEL  },
        { WorldTransparency.PortalVsBlob.Get(), "World.hlsl:VSTransparentPortal", D3D12_SHADER_VISIBILITY_VERTEX },
        { WorldTransparency.PortalPsBlob.Get(), "World.hlsl:PSTransparentPortal", D3D12_SHADER_VISIBILITY_PIXEL  },
        { WorldTransparency.EnvVsBlob.Get(),    "World.hlsl:VSTransparentEnv",    D3D12_SHADER_VISIBILITY_VERTEX },
        { WorldTransparency.EnvPsBlob.Get(),    "World.hlsl:PSTransparentEnv",    D3D12_SHADER_VISIBILITY_PIXEL  },
    } );

    // Warm the two states every transparent world frame needs: plain alpha blending (by far the most common
    // Gothic alpha func on these materials) and the depth-fill re-draw.
    GothicBlendStateInfo alpha;
    alpha.SetAlphaBlending();
    if ( !GetOrCreateWorldTransparencyPipeline( alpha, false ) ) {
        Logging::Wrn( "D3D12: failed to create the default world-transparency blend pipeline." );
        return false;
    }

    GothicBlendStateInfo depthOnly;
    depthOnly.SetDefault();
    depthOnly.ColorWritesEnabled = false;   // D3D11's second loop: color writes off, depth-write back on
    WorldTransparency.DepthFillPSO = GetOrCreateWorldTransparencyPipeline( depthOnly, true );
    if ( !WorldTransparency.DepthFillPSO ) {
        Logging::Wrn( "D3D12: failed to create the world-transparency depth-fill pipeline." );
        return false;
    }
    {
        const bool prev = VertexPullActive;
        VertexPullActive = true;   // warm the pulled twins too
        GetOrCreateWorldTransparencyPipeline( alpha, false );
        WorldTransparency.DepthFillPSOPull = GetOrCreateWorldTransparencyPipeline( depthOnly, true );
        VertexPullActive = prev;
        if ( VertexPullFailed ) WorldTransparency.DepthFillPSOPull.Reset();
    }
    return true;
}

Rhi::PipelineState* D3D12PipelineState::GetOrCreateWorldTransparencyPipeline( const GothicBlendStateInfo& blend, bool depthWrite,
    WorldTransparencyPipeline::EKind kind ) {
    // BlendKey occupies bits 0..28, so the material kind takes 29..30 and the depth-write flag the top bit.
    const uint32_t key = BlendKey( blend ) | (static_cast<uint32_t>(kind) << 29) | (depthWrite ? (1u << 31) : 0u);
    const bool pulled = VertexPullActive && !VertexPullFailed;   // [Debug] VertexPulling A/B
    auto& cache = pulled ? WorldTransparency.BlendPipelinesPull : WorldTransparency.BlendPipelines;
    auto it = cache.find( key );
    if ( it != cache.end() ) return it->second.Get();
    if ( !WorldTransparency.RootSig || !WorldTransparency.VsBlob || !WorldTransparency.PsBlob ) return nullptr;

    // Per-kind shader selection; a kind whose blobs failed to compile degrades to the plain variant rather
    // than dropping the geometry (the portal caller checks the blobs itself and skips instead).
    ID3DBlob* vs = pulled ? WorldTransparency.VsBlobPull.Get() : WorldTransparency.VsBlob.Get();
    ID3DBlob* ps = WorldTransparency.PsBlob.Get();
    if ( kind == WorldTransparencyPipeline::EKind::Foam && WorldTransparency.FoamPsBlob ) {
        ps = WorldTransparency.FoamPsBlob.Get();
    } else if ( kind == WorldTransparencyPipeline::EKind::Portal
        && WorldTransparency.PortalVsBlob && WorldTransparency.PortalPsBlob ) {
        vs = pulled ? WorldTransparency.PortalVsBlobPull.Get() : WorldTransparency.PortalVsBlob.Get();
        ps = WorldTransparency.PortalPsBlob.Get();
    } else if ( kind == WorldTransparencyPipeline::EKind::Env
        && WorldTransparency.EnvVsBlob && WorldTransparency.EnvPsBlob ) {
        vs = pulled ? WorldTransparency.EnvVsBlobPull.Get() : WorldTransparency.EnvVsBlob.Get();
        ps = WorldTransparency.EnvPsBlob.Get();
    }

    // Same packed 36-byte world vertex the opaque pass consumes; VSTransparent just doesn't read NORMAL/TANGENT.
    // (Kept as a superset of what the VS declares so the color and depth-fill PSOs are byte-identical apart
    // from blend/depth state — see the water Z-prepass lesson about ULP-divergent depth.) VS_IN in World.hlsl
    // (shared by VSTransparent/VSTransparentEnv/VSTransparentPortal) now declares TANGENT — must match or
    // CreateGraphicsPipelineState fails E_INVALIDARG (signature/layout mismatch).
    const D3D12_INPUT_ELEMENT_DESC layout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT,   0,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "NORMAL",   0, DXGI_FORMAT_R16G16_SNORM,      0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TANGENT",  0, DXGI_FORMAT_R10G10B10A2_UNORM, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,      0, 20, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "DIFFUSE",  0, DXGI_FORMAT_R8G8B8A8_UNORM,    0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };

    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = WorldTransparency.RootSig.Get();
    pso.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
    pso.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
    pso.InputLayout = pulled ? D3D12_INPUT_LAYOUT_DESC{ nullptr, 0 } : D3D12_INPUT_LAYOUT_DESC{ layout, _countof( layout ) };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = kSceneColorFormat;
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    // CULL_BACK: D3D11's pass explicitly forces CM_CULL_BACK before DrawMeshInfoListAlphablended.
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    pso.RasterizerState.DepthClipEnable = TRUE;

    // Gothic blend enums are laid out for D3D11, whose _BLEND/_OP values equal D3D12's — cast directly.
    D3D12_RENDER_TARGET_BLEND_DESC& rt = pso.BlendState.RenderTarget[0];
    rt.BlendEnable = blend.BlendEnabled ? TRUE : FALSE;
    rt.SrcBlend = static_cast<D3D12_BLEND>(blend.SrcBlend);
    rt.DestBlend = static_cast<D3D12_BLEND>(blend.DestBlend);
    rt.BlendOp = static_cast<D3D12_BLEND_OP>(blend.BlendOp);
    rt.SrcBlendAlpha = static_cast<D3D12_BLEND>(blend.SrcBlendAlpha);
    rt.DestBlendAlpha = static_cast<D3D12_BLEND>(blend.DestBlendAlpha);
    rt.BlendOpAlpha = static_cast<D3D12_BLEND_OP>(blend.BlendOpAlpha);
    rt.RenderTargetWriteMask = blend.ColorWritesEnabled ? D3D12_COLOR_WRITE_ENABLE_ALL : 0;

    // Reversed-Z, tested against the finished opaque scene. Depth-write follows D3D11's state machine:
    // on until the first alpha-func switch turns it off, then on again for the trailing depth-fill loop.
    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.DepthWriteMask = depthWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    pso.DepthStencilState.StencilEnable = FALSE;

    ComPtr<Rhi::PipelineState> state;
    HRESULT hr;
    LE( m_Device->CreateGraphicsPipelineState( &pso, state.GetAddressOf() ) );
    if ( FAILED(hr) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed for world-transparency key 0x{:x}.", key );
        return nullptr;
    }
    Rhi::PipelineState* raw = state.Get();
    cache.emplace( key, std::move( state ) );
    return raw;
}

bool D3D12PipelineState::CreatePreview() {
    // Single-VOB inventory-item preview (GInventory::DrawVobSingle): drawn straight onto the swapchain
    // backbuffer + its depth buffer from Gothic's own UI-phase zCWorld::Render hook, not through the
    // Forward+ scene passes. Mirrors D3D11's VS_Ex + PS_Preview_Textured (RENDERMODE==1: plain textured,
    // alpha-clip, no lighting/fog) — its own minimal root sig, no Forward+ light/shadow bindings needed.
    Rhi::Device* device = m_Device;

    D3D12RootLayout& rs = Layout( "Preview" );
    rs.AddConstants( 0, 16, D3D12_SHADER_VISIBILITY_VERTEX );  // 0: b0 ViewProj
    // 1: b1 World (per-instance, single draw — no instance buffer needed) + texAniMap offset
    rs.AddPerDrawConstants( GdLayout_Preview::WORLD, D3D12_SHADER_VISIBILITY_VERTEX );
    rs.AddTable( D3D12RootLayout::SRVRange( 0 ), D3D12_SHADER_VISIBILITY_PIXEL );   // 2: t0 diffuse
    // s0 diffuse: 16x anisotropic wrap, matches D3D11's DefaultSamplerState used for this draw.
    rs.AddStaticSampler( D3D12RootLayout::SamplerAniso( 0, D3D12_SHADER_VISIBILITY_PIXEL ) );

    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT ) )
        return false;
    Preview.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "Preview.hlsl", "VSMain", Shadermodel_VS, Preview.VsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }
    if ( !m_Shaders->CompileFromFile( "Preview.hlsl", "PSMain", Shadermodel_PS, Preview.PsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }

    rs.ValidateShaders( {
        { Preview.VsBlob.Get(), "Preview.hlsl:VSMain", D3D12_SHADER_VISIBILITY_VERTEX },
        { Preview.PsBlob.Get(), "Preview.hlsl:PSMain", D3D12_SHADER_VISIBILITY_PIXEL  },
    } );

    // MeshInfo (VOB submesh) vertex buffers are laid out as the CPU-side ExVertexStruct (stride 60 bytes,
    // NOT the packed 36-byte ExVertexStructGPU world format) — Position @0, TexCoord0 @24 (matches Vob.hlsl's
    // VSDepth/DepthPrepassVobPSO layout above). Normal/TexCoord2/Color/Tangent unused (unlit preview).
    const D3D12_INPUT_ELEMENT_DESC layout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };

    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = Preview.RootSig.Get();
    pso.VS = { Preview.VsBlob->GetBufferPointer(), Preview.VsBlob->GetBufferSize() };
    pso.PS = { Preview.PsBlob->GetBufferPointer(), Preview.PsBlob->GetBufferSize() };
    pso.InputLayout = { layout, _countof( layout ) };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = DisplayFormat;   // drawn directly onto the display target, not the HDR scene target
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;

    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;   // matches D3D11's explicit CM_CULL_BACK for this draw
    pso.RasterizerState.DepthClipEnable = TRUE;

    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    // Reversed-Z: test + write against the shared swapchain depth buffer (cleared to 0.0, GREATER_EQUAL) —
    // matches D3D11's comment that the swapchain-sized depth buffer must be bound or the preview looks wrong.
    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    pso.DepthStencilState.StencilEnable = FALSE;

    if ( FAILED( device->CreateGraphicsPipelineState( &pso, Preview.PSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (preview)." );
        return false;
    }
    return true;
}

bool D3D12PipelineState::CreatePreviewSkeletal() {
    // Skinned inventory-item preview (D3D12GraphicsEngine::DrawVobSingle(SkeletalVobInfo*)): same target,
    // depth and alpha-clip as Preview above, but skins the vertex against the model's node palette. Its own
    // root sig because Preview's has no b2 — everything else matches, and it reuses Preview.hlsl's PSMain.
    Rhi::Device* device = m_Device;

    D3D12RootLayout& rs = Layout( "PreviewSkeletal" );
    rs.AddConstants( 0, 16, D3D12_SHADER_VISIBILITY_VERTEX );  // 0: b0 ViewProj
    rs.AddPerDrawConstants( GdLayout_PreviewSkeletal::WORLD, D3D12_SHADER_VISIBILITY_VERTEX );  // 1: b1 World + texAniMap offset
    // 2: b2 bone palette. Points into the per-frame skeletal ring, whose cursor only ADVANCES within a
    // frame, so the handed-out address stays valid until Present.
    rs.AddCBV( 2, D3D12_SHADER_VISIBILITY_VERTEX, 0, D3D12RootLayout::RootDataStatic );
    rs.AddTable( D3D12RootLayout::SRVRange( 0 ), D3D12_SHADER_VISIBILITY_PIXEL );   // 3: t0 diffuse
    rs.AddStaticSampler( D3D12RootLayout::SamplerAniso( 0, D3D12_SHADER_VISIBILITY_PIXEL ) );

    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT ) )
        return false;
    PreviewSkeletal.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "Preview.hlsl", "VSSkeletal", Shadermodel_VS, PreviewSkeletal.VsBlob.ReleaseAndGetAddressOf(),
             kPreviewSkeletalDefines ) ) {
        return false;
    }
    if ( !m_Shaders->CompileFromFile( "Preview.hlsl", "PSMain", Shadermodel_PS, PreviewSkeletal.PsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }

    rs.ValidateShaders( {
        { PreviewSkeletal.VsBlob.Get(), "Preview.hlsl:VSSkeletal", D3D12_SHADER_VISIBILITY_VERTEX },
        { PreviewSkeletal.PsBlob.Get(), "Preview.hlsl:PSMain",     D3D12_SHADER_VISIBILITY_PIXEL  },
    } );

    // 76-byte ExSkelVertexStruct — same layout as Skeletal's PSOs, see CreateSkeletal.
    const D3D12_INPUT_ELEMENT_DESC layout[] = {
        { "POSITION", 0, DXGI_FORMAT_R16G16B16A16_FLOAT, 0,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "POSITION", 1, DXGI_FORMAT_R16G16B16A16_FLOAT, 0,  8, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "POSITION", 2, DXGI_FORMAT_R16G16B16A16_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "POSITION", 3, DXGI_FORMAT_R16G16B16A16_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT,    0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32B32_FLOAT,    0, 44, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 1, DXGI_FORMAT_R32G32_FLOAT,       0, 56, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "BONEIDS",  0, DXGI_FORMAT_R8G8B8A8_UINT,      0, 64, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "WEIGHTS",  0, DXGI_FORMAT_R16G16B16A16_FLOAT, 0, 68, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };

    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = PreviewSkeletal.RootSig.Get();
    pso.VS = { PreviewSkeletal.VsBlob->GetBufferPointer(), PreviewSkeletal.VsBlob->GetBufferSize() };
    pso.PS = { PreviewSkeletal.PsBlob->GetBufferPointer(), PreviewSkeletal.PsBlob->GetBufferSize() };
    pso.InputLayout = { layout, _countof( layout ) };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = DisplayFormat;
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;

    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    pso.RasterizerState.DepthClipEnable = TRUE;

    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    pso.DepthStencilState.StencilEnable = FALSE;

    if ( FAILED( device->CreateGraphicsPipelineState( &pso, PreviewSkeletal.PSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (skinned preview)." );
        return false;
    }
    return true;
}

bool D3D12PipelineState::CreateGhost() {
    // Ghost/transparency VOBs (GothicAPI::TransparencyVobs — invisible-potion/fade-out items, GetVisualAlpha()):
    // single-object, non-instanced, alpha-blended draw. Mirrors D3D11's PS_Transparency (unlit: sample diffuse,
    // alpha *= per-vob GhostAlpha) — reuses Preview.hlsl's VSMain (identical single-object World/ViewProj layout)
    // plus a new PSGhost entry point, with its own root sig (adds the GhostAlpha root constant Preview lacks).
    // Simplification vs. D3D11: D3D11 does a same-mesh Z-prepass first so a ghost's own back faces don't double-
    // blend through its front faces; this single-pass version skips that (rare/minor artifact on chunky ghost
    // meshes, acceptable for a niche effect) — no depth WRITE either, so multiple overlapping ghosts all show.
    Rhi::Device* device = m_Device;

    D3D12RootLayout& rs = Layout( "Ghost" );
    rs.AddConstants( 0, 16, D3D12_SHADER_VISIBILITY_VERTEX );  // 0: b0 ViewProj
    // 1: b1 World (per-instance, single draw — no instance buffer needed) + texAniMap offset
    rs.AddPerDrawConstants( GdLayout_Ghost::WORLD, D3D12_SHADER_VISIBILITY_VERTEX );
    rs.AddPerDrawConstants( GdLayout_Ghost::GHOST, D3D12_SHADER_VISIBILITY_PIXEL );    // 2: b2 GhostAlpha
    rs.AddTable( D3D12RootLayout::SRVRange( 0 ), D3D12_SHADER_VISIBILITY_PIXEL );  // 3: t0 diffuse
    // s0 diffuse: matches Preview's sampler (16x anisotropic wrap).
    rs.AddStaticSampler( D3D12RootLayout::SamplerAniso( 0, D3D12_SHADER_VISIBILITY_PIXEL ) );

    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT ) )
        return false;
    Ghost.RootSig = rs.RootSig();

    // PREVIEW_GHOST: Preview.hlsl declares this root signature's layout (its own VSMain compile for that).
    if ( !m_Shaders->CompileFromFile( "Preview.hlsl", "VSMain", Shadermodel_VS, Ghost.VsBlob.ReleaseAndGetAddressOf(), kPreviewGhostDefines ) ) {
        return false;
    }
    if ( !m_Shaders->CompileFromFile( "Preview.hlsl", "PSGhost", Shadermodel_PS, Ghost.PsBlob.ReleaseAndGetAddressOf(), kPreviewGhostDefines ) ) {
        return false;
    }

    rs.ValidateShaders( {
        { Ghost.VsBlob.Get(), "Preview.hlsl:VSMain",  D3D12_SHADER_VISIBILITY_VERTEX },
        { Ghost.PsBlob.Get(), "Preview.hlsl:PSGhost", D3D12_SHADER_VISIBILITY_PIXEL  },
    } );

    // Position (@0) + TexCoord0 (@24) from ExVertexStruct — identical to Preview's layout (same CPU-side mesh format).
    const D3D12_INPUT_ELEMENT_DESC layout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };

    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = Ghost.RootSig.Get();
    pso.VS = { Ghost.VsBlob->GetBufferPointer(), Ghost.VsBlob->GetBufferSize() };
    pso.PS = { Ghost.PsBlob->GetBufferPointer(), Ghost.PsBlob->GetBufferSize() };
    pso.InputLayout = { layout, _countof( layout ) };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = kSceneColorFormat;   // ghosts draw into the HDR scene color, before the tonemap resolve
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;

    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;   // matches D3D11's RasterizerState.SetDefault() for ghosts
    pso.RasterizerState.DepthClipEnable = TRUE;

    D3D12_RENDER_TARGET_BLEND_DESC& rt = pso.BlendState.RenderTarget[0];
    rt.BlendEnable = TRUE;
    rt.SrcBlend = D3D12_BLEND_SRC_ALPHA;
    rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    rt.BlendOp = D3D12_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D12_BLEND_ONE;
    rt.DestBlendAlpha = D3D12_BLEND_ZERO;
    rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;    // don't occlude other ghosts/opaque geo
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL; // reversed-Z, tested against opaque depth
    pso.DepthStencilState.StencilEnable = FALSE;

    if ( FAILED( device->CreateGraphicsPipelineState( &pso, Ghost.PSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (ghost)." );
        return false;
    }
    return true;
}

bool D3D12PipelineState::CreateGhostSkeletal() {
    // Skeletal ghost VOBs (GothicAPI::TransparencyVobs.skeletalVob — invisible/fading NPCs): Skeletal.hlsl's VSGhost,
    // the one skeletal VS that still skins (ghosts are not compute-skinned), plus PSGhost. Own root sig, same shape as
    // the non-skeletal Ghost pipeline but with Skeletal.RootSig's t3 skeletal ring + b10 instance row instead of a
    // single World root-constant. No same-mesh Z-prepass (matches the non-skeletal
    // Ghost's simplification — rare/minor artifact on chunky ghost meshes, acceptable for a niche effect).
    Rhi::Device* device = m_Device;

    D3D12RootLayout& rs = Layout( "GhostSkeletal" );
    rs.AddConstants( 0, 16, D3D12_SHADER_VISIBILITY_VERTEX );  // 0: b0 ViewProj
    // Same skeletal ring + instance row as Skeletal.RootSig's t3/b10 — see there.
    rs.AddSRV( 3, D3D12_SHADER_VISIBILITY_VERTEX );                // 1: t3 SkelData
    rs.AddPerDrawConstants( GdLayout_GhostSkeletal::DRAW, D3D12_SHADER_VISIBILITY_VERTEX );     // 2: b10 SkelDrawCB { SkelInstanceRow, SkelVertexBase, SkelDrawKey }
    // 3: b7 GhostAlpha (Skeletal.hlsl's b0..b6 are all spoken for)
    rs.AddPerDrawConstants( GdLayout_GhostSkeletal::GHOST, D3D12_SHADER_VISIBILITY_PIXEL );
    // 4: b6 MaterialCB { normal, ORM, DIFFUSE } — the same bindless material block Skeletal.RootSig uses, so
    // PSGhost shares SampleSkelDiffuse with the lit/prepass/shadow entry points and no skeletal pass needs a
    // diffuse descriptor table any more. PSGhost only reads the diffuse index; the other two ride along.
    rs.AddPerDrawConstants( GdLayout_GhostSkeletal::MATERIAL, D3D12_SHADER_VISIBILITY_PIXEL );
    // 5: b11 SkelPullCB { stream-table base } for the pulled VSGhost, A/B-only.
    GhostSkeletal.PullRootParam = rs.AddConstants( 11, 1, D3D12_SHADER_VISIBILITY_VERTEX );
    rs.AddStaticSampler( D3D12RootLayout::SamplerAniso( 0, D3D12_SHADER_VISIBILITY_PIXEL ) );

    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                          | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )   // SM6.6 bindless diffuse
        return false;
    GhostSkeletal.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "Skeletal.hlsl", "VSGhost", Shadermodel_VS, GhostSkeletal.VsBlob.ReleaseAndGetAddressOf(), kSkeletalGhostDefines ) ) {
        return false;
    }
    if ( !m_Shaders->CompileFromFile( "Skeletal.hlsl", "PSGhost", Shadermodel_PS, GhostSkeletal.PsBlob.ReleaseAndGetAddressOf(), kSkeletalGhostDefines ) ) {
        return false;
    }

    if ( !m_Shaders->CompileFromFile( "Skeletal.hlsl", "VSGhost", Shadermodel_VS, GhostSkeletal.VsBlobPull.ReleaseAndGetAddressOf(), kSkeletalGhostPullDefines ) )
        VertexPullFailed = true;

    rs.ValidateShaders( {
        { GhostSkeletal.VsBlobPull.Get(), "Skeletal.hlsl:VSGhost[pull]", D3D12_SHADER_VISIBILITY_VERTEX },
        { GhostSkeletal.VsBlob.Get(), "Skeletal.hlsl:VSGhost", D3D12_SHADER_VISIBILITY_VERTEX },
        { GhostSkeletal.PsBlob.Get(), "Skeletal.hlsl:PSGhost", D3D12_SHADER_VISIBILITY_PIXEL  },
    } );

    // Same skinned-vertex layout as Skeletal.RootSig's PSOs — VSDepth (VS_IN) needs BONEIDS/WEIGHTS too.
    const D3D12_INPUT_ELEMENT_DESC layout[] = {
        { "POSITION", 0, DXGI_FORMAT_R16G16B16A16_FLOAT, 0,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "POSITION", 1, DXGI_FORMAT_R16G16B16A16_FLOAT, 0,  8, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "POSITION", 2, DXGI_FORMAT_R16G16B16A16_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "POSITION", 3, DXGI_FORMAT_R16G16B16A16_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT,    0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32B32_FLOAT,    0, 44, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 1, DXGI_FORMAT_R32G32_FLOAT,       0, 56, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "BONEIDS",  0, DXGI_FORMAT_R8G8B8A8_UINT,      0, 64, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "WEIGHTS",  0, DXGI_FORMAT_R16G16B16A16_FLOAT, 0, 68, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };

    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = GhostSkeletal.RootSig.Get();
    pso.VS = { GhostSkeletal.VsBlob->GetBufferPointer(), GhostSkeletal.VsBlob->GetBufferSize() };
    pso.PS = { GhostSkeletal.PsBlob->GetBufferPointer(), GhostSkeletal.PsBlob->GetBufferSize() };
    pso.InputLayout = { layout, _countof( layout ) };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = kSceneColorFormat;
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;

    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    pso.RasterizerState.DepthClipEnable = TRUE;

    D3D12_RENDER_TARGET_BLEND_DESC& rt = pso.BlendState.RenderTarget[0];
    rt.BlendEnable = TRUE;
    rt.SrcBlend = D3D12_BLEND_SRC_ALPHA;
    rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    rt.BlendOp = D3D12_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D12_BLEND_ONE;
    rt.DestBlendAlpha = D3D12_BLEND_ZERO;
    rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    pso.DepthStencilState.StencilEnable = FALSE;

    if ( FAILED( device->CreateGraphicsPipelineState( &pso, GhostSkeletal.PSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (ghost skeletal)." );
        return false;
    }
    CreatePullTwin( pso, GhostSkeletal.VsBlobPull.Get(), GhostSkeletal.PSOPull.ReleaseAndGetAddressOf(), "ghost skeletal" );
    return true;
}

bool D3D12PipelineState::CreateGrass() {
    // GVegetationBox instanced grass cards (P2.12) — own root sig rather than reusing World.RootSig: grass
    // needs a SECOND texture (the ground/undercoat tint sampled beneath the blade, GVegetationBox::MeshTexture)
    // and its own small per-frame CB (wind/hero-push/time), neither of which cleanly fits World.RootSig's shape.
    // Same Forward+ tiled-light + CSM-shadow param shapes as World/Vob/Skeletal, just renumbered for this sig
    // (including the point-shadow cube table — PBRLighting.hlsl's AccumTiledPointLights hard-requires that
    // symbol to be declared and bound, even though grass rarely sits in a torch's small shadow radius).
    Rhi::Device* device = m_Device;

    D3D12RootLayout& rs = Layout( "Grass" );
    rs.AddConstants( 0, 16, D3D12_SHADER_VISIBILITY_VERTEX );  // 0: b0 ViewProj
    rs.AddTable( D3D12RootLayout::SRVRange( 0 ), D3D12_SHADER_VISIBILITY_PIXEL );  // 1: t0 grass blade texture
    rs.AddTable( D3D12RootLayout::SRVRange( 1 ), D3D12_SHADER_VISIBILITY_PIXEL );  // 2: t1 ground/undercoat texture
    // 3: b1 GrassCB { Time, WindStrength, HeroAffectStrength, pad, PlayerPosWS, pad }
    // VS: all of it; PS: none currently, but cheap to keep visible.
    rs.AddPerDrawConstants( GdLayout_Grass::GRASS, D3D12_SHADER_VISIBILITY_ALL );
    rs.AddConstants( 2, 8, D3D12_SHADER_VISIBILITY_ALL );      // 4: b2 fog — VS: CamPosWS; PS: color/near/far
    // t2 + b4 carry World.RootSig's RootDataStatic promises; the GPU-written grid (t3) stays volatile.
    rs.AddSRV( 2, D3D12_SHADER_VISIBILITY_PIXEL, 0, D3D12RootLayout::RootDataStatic );   // 5: t2 light StructuredBuffer (root SRV)
    rs.AddCBV( 3, D3D12_SHADER_VISIBILITY_PIXEL );   // 6: b3 LightCB (root CBV, see World)
    rs.AddSRV( 3, D3D12_SHADER_VISIBILITY_PIXEL );   // 7: t3 per-cluster LightGrid (64-bit mask)
    // 8 = b6 MotionCB (root CBV), read ONLY by the G-buffer depth-prepass entry points (VSDepthGBuf); every
    // other PSO on this root signature leaves it unbound, which is legal for a parameter no shader references.
    rs.AddCBV( 6, D3D12_SHADER_VISIBILITY_VERTEX, 0, D3D12RootLayout::RootDataStatic );   // 8: b6 MotionCB (see World's b5)
    rs.AddCBV( 4, D3D12_SHADER_VISIBILITY_PIXEL, 0, D3D12RootLayout::RootDataStatic );   // 9: b4 shadow-sampling CB (root CBV)
    rs.AddTable( D3D12RootLayout::SRVRange( 5, 1, 0, D3D12RootLayout::RangeStatic ), D3D12_SHADER_VISIBILITY_PIXEL );  // 10: t5 CSM shadow-map array
    // 11: t6 point-shadow cube array (PBRLighting.hlsl requires this symbol)
    rs.AddTable( D3D12RootLayout::SRVRange( 6, 1, 0, D3D12RootLayout::RangeStatic ), D3D12_SHADER_VISIBILITY_PIXEL );
    // 12 = simple-SSAO mask bindless SRV-heap index (b5 AOCB, PS only), set once per frame by DrawVegetation.
    // Grass gets real AO now that it joins the depth prepass RenderSSAO builds the mask from — see
    // Vegetation.hlsl's PSMain. The grass shadow CASTER (D3D12ShadowMap::CreateGrassCaster) shares this root sig
    // but reads none of this.
    rs.AddConstants( 5, 1, D3D12_SHADER_VISIBILITY_PIXEL );    // 12: b5 AOCB { AoMaskIndex }
    // 13/14: t7 mesh VB, t8 instance matrices (VERTEX_PULL only; root SRVs at buffer offset 0). 51 DWORDs.
    Grass.PullRootParam = rs.AddSRV( 7, D3D12_SHADER_VISIBILITY_VERTEX );
    rs.AddSRV( 8, D3D12_SHADER_VISIBILITY_VERTEX );

    rs.AddStaticSampler( D3D12RootLayout::SamplerAniso( 0, D3D12_SHADER_VISIBILITY_PIXEL ) );      // s0 diffuse
    // s2 PCF, matches World/Vob/Skeletal.
    rs.AddStaticSampler( D3D12RootLayout::SamplerComparison( 2, D3D12_SHADER_VISIBILITY_PIXEL ) );
    // s1: point-clamp for the AO mask + the reprojection depth fetch — identical to World/Vob/Skeletal's s1.
    rs.AddStaticSampler( D3D12RootLayout::SamplerPoint( 1, D3D12_SHADER_VISIBILITY_PIXEL ) );

    // CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED: the PS reaches the AO mask and the previous-frame depth through
    // SM6.6 ResourceDescriptorHeap[...] (see ScreenSpaceAO.hlsl), same as the World/Vob/Skeletal sigs.
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                          | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    Grass.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "Vegetation.hlsl", "VSMain", Shadermodel_VS, Grass.VsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }
    if ( !m_Shaders->CompileFromFile( "Vegetation.hlsl", "PSMain", Shadermodel_PS, Grass.PsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }

    if ( !m_Shaders->CompileFromFile( "Vegetation.hlsl", "VSMain", Shadermodel_VS, Grass.VsBlobPull.ReleaseAndGetAddressOf(), kVertexPullDefines ) )
        VertexPullFailed = true;

    rs.ValidateShaders( {
        { Grass.VsBlob.Get(), "Vegetation.hlsl:VSMain", D3D12_SHADER_VISIBILITY_VERTEX },
        { Grass.PsBlob.Get(), "Vegetation.hlsl:PSMain", D3D12_SHADER_VISIBILITY_PIXEL  },
        { Grass.VsBlobPull.Get(), "Vegetation.hlsl:VSMain[pull]", D3D12_SHADER_VISIBILITY_VERTEX },
    } );

    // Slot 0 = SimpleObjectVertexStruct (Position@0, TexCoord@12, stride 20); slot 1 = per-instance world matrix
    // (GVegetationBox::VegetationSpots, stride 64, already transposed on upload).
    const D3D12_INPUT_ELEMENT_DESC layout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT,    0,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,       0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "INSTANCE_WORLD_MATRIX", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1,  0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_WORLD_MATRIX", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 16, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_WORLD_MATRIX", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 32, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_WORLD_MATRIX", 3, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 48, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
    };

    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = Grass.RootSig.Get();
    pso.VS = { Grass.VsBlob->GetBufferPointer(), Grass.VsBlob->GetBufferSize() };
    pso.PS = { Grass.PsBlob->GetBufferPointer(), Grass.PsBlob->GetBufferSize() };
    pso.InputLayout = { layout, _countof( layout ) };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = kSceneColorFormat;
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;

    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    // CULL_NONE: grass cards are thin single-sided planes crossed at angles to fake volume — D3D11 uses the
    // same CM_CULL_NONE for this exact reason (see D3D11 GVegetationBox::PrepareRenderGeometryPipeline).
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;   // reversed-Z
    pso.DepthStencilState.StencilEnable = FALSE;

    if ( FAILED( device->CreateGraphicsPipelineState( &pso, Grass.PSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (grass)." );
        return false;
    }
    CreatePullTwin( pso, Grass.VsBlobPull.Get(), Grass.PSOPull.ReleaseAndGetAddressOf(), "grass lit" );

    if ( !CreateGrassDepthPrepass( layout, _countof( layout ) ) ) {
        // Non-fatal by design, exactly like the World-family G-buffer prepass PSOs: the lit grass PSO above is
        // untouched, and DrawVegetationDepthPrepass just skips itself. Cost is grass being absent from the depth
        // prepass again, i.e. no AO on the blades — never a broken frame.
        Logging::Wrn( "D3D12: grass depth-prepass PSOs unavailable — vegetation stays out of the depth prepass (no screen-space AO on grass)." );
        Grass.DepthPrepassPSO.Reset();
        Grass.DepthPrepassGBufPSO.Reset();
    }
    return true;
}

/** The two Forward+ depth-prepass PSOs for grass (see GrassPipeline). Split out of CreateGrass so a failure here
    can be swallowed without also losing the lit grass pass. `layout`/`layoutCount` are CreateGrass's input
    layout, reused verbatim: both prepass vertex shaders read the same POSITION/TEXCOORD + instance matrix. */
bool D3D12PipelineState::CreateGrassDepthPrepass( const D3D12_INPUT_ELEMENT_DESC* layout, UINT layoutCount ) {
    Rhi::Device* device = m_Device;
    if ( !Grass.RootSig ) return false;

    if ( !m_Shaders->CompileFromFile( "Vegetation.hlsl", "VSDepth", Shadermodel_VS, Grass.DepthVsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    if ( !m_Shaders->CompileFromFile( "Vegetation.hlsl", "PSShadowClip", Shadermodel_PS, Grass.DepthPsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    if ( !m_Shaders->CompileFromFile( "Vegetation.hlsl", "VSDepthGBuf", Shadermodel_VS, Grass.DepthGBufVsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    if ( !m_Shaders->CompileFromFile( "Vegetation.hlsl", "PSDepthClipGBuf", Shadermodel_PS, Grass.DepthGBufPsBlob.ReleaseAndGetAddressOf(), VisBuffer ? kVisBufferVelocityDefines : nullptr ) )
        return false;
    if ( !m_Shaders->CompileFromFile( "Vegetation.hlsl", "VSDepth", Shadermodel_VS, Grass.DepthVsBlobPull.ReleaseAndGetAddressOf(), kVertexPullDefines )
        || !m_Shaders->CompileFromFile( "Vegetation.hlsl", "VSDepthGBuf", Shadermodel_VS, Grass.DepthGBufVsBlobPull.ReleaseAndGetAddressOf(), kVertexPullDefines ) )
        VertexPullFailed = true;
    if ( D3D12RootLayout* grassLayout = GetLayout( "Grass" ) )
        grassLayout->ValidateShaders( {
            { Grass.DepthVsBlobPull.Get(), "Vegetation.hlsl:VSDepth[pull]", D3D12_SHADER_VISIBILITY_VERTEX },
            { Grass.DepthGBufVsBlobPull.Get(), "Vegetation.hlsl:VSDepthGBuf[pull]", D3D12_SHADER_VISIBILITY_VERTEX },
        } );

    // Shared state: identical to the LIT grass PSO's (CULL_NONE for the crossed double-sided cards, reversed-Z
    // GREATER_EQUAL with depth-write) so the depth laid down here is bit-identical to what the lit pass would
    // write — which is the whole point, since the lit pass then re-tests GREATER_EQUAL against it.
    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = Grass.RootSig.Get();
    pso.InputLayout = { layout, layoutCount };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    pso.DepthStencilState.StencilEnable = FALSE;

    // Depth-only variant: one scene-color RTV with every channel masked off, matching what the prepass has bound
    // when the motion G-buffer is unavailable (same shape as World.DepthPrepassPSO).
    pso.VS = { Grass.DepthVsBlob->GetBufferPointer(), Grass.DepthVsBlob->GetBufferSize() };
    pso.PS = { Grass.DepthPsBlob->GetBufferPointer(), Grass.DepthPsBlob->GetBufferSize() };
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = kSceneColorFormat;
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = 0;
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, Grass.DepthPrepassPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (grass depth prepass)." );
        return false;
    }
    CreatePullTwin( pso, Grass.DepthVsBlobPull.Get(), Grass.DepthPrepassPSOPull.ReleaseAndGetAddressOf(), "grass prepass" );

    // G-buffer variant: the two real prepass targets instead.
    pso.VS = { Grass.DepthGBufVsBlob->GetBufferPointer(), Grass.DepthGBufVsBlob->GetBufferSize() };
    pso.PS = { Grass.DepthGBufPsBlob->GetBufferPointer(), Grass.DepthGBufPsBlob->GetBufferSize() };
    SetGBufTargets( pso, VisBuffer, NormalFormat, true );
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, Grass.DepthPrepassGBufPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (grass G-buffer depth prepass)." );
        return false;
    }
    CreatePullTwin( pso, Grass.DepthGBufVsBlobPull.Get(), Grass.DepthPrepassGBufPSOPull.ReleaseAndGetAddressOf(), "grass G-buffer prepass" );
    return true;
}

bool D3D12PipelineState::CreateVideo() {
    // Bink cutscene playback (zBinkPlayer.cpp): a single pre-transformed (XYZRHW) fullscreen-ish quad,
    // sampling three R8 planes (Y/U/V) and converting to RGB in the PS. Mirrors D3D11's VS_TransformedEx +
    // PS_Video. No blend/depth variants — zBinkPlayer always disables alpha blend/z-write/z-test/culling/fog
    // itself via the D3D7 zRenderer state before drawing, same as the opaque default below.
    Rhi::Device* device = m_Device;

    // Three SEPARATE single-descriptor tables (not one 3-wide range): the Y/U/V planes are independent
    // GfxTextures, each with its own persistent slot in the engine's SRV heap allocated at texture-Init
    // time — they are not contiguous, so a single multi-descriptor range/table wouldn't be valid here.
    D3D12RootLayout& rs = Layout( "Video" );
    rs.AddConstants( 0, 4, D3D12_SHADER_VISIBILITY_VERTEX );   // 0: b0 viewport (float2 pos + float2 size)
    for ( UINT i = 0; i < 3; ++i )                             // 1..3: t0 Y, t1 U, t2 V
        rs.AddTable( D3D12RootLayout::SRVRange( i ), D3D12_SHADER_VISIBILITY_PIXEL );
    rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 0, D3D12_SHADER_VISIBILITY_PIXEL ) );   // s0

    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT ) )
        return false;
    Video.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "Video.hlsl", "VSMain", Shadermodel_VS, Video.VsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }
    if ( !m_Shaders->CompileFromFile( "Video.hlsl", "PSMain", Shadermodel_PS, Video.PsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }

    rs.ValidateShaders( {
        { Video.VsBlob.Get(), "Video.hlsl:VSMain", D3D12_SHADER_VISIBILITY_VERTEX },
        { Video.PsBlob.Get(), "Video.hlsl:PSMain", D3D12_SHADER_VISIBILITY_PIXEL  },
    } );

    // Same ExVertexStruct HUD layout as the 2D/UI pipeline (rhw packed into Normal.x).
    const D3D12_INPUT_ELEMENT_DESC layout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT, 0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 1, DXGI_FORMAT_R32G32_FLOAT,    0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "DIFFUSE",  0, DXGI_FORMAT_R8G8B8A8_UNORM,  0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };

    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = Video.RootSig.Get();
    pso.VS = { Video.VsBlob->GetBufferPointer(), Video.VsBlob->GetBufferSize() };
    pso.PS = { Video.PsBlob->GetBufferPointer(), Video.PsBlob->GetBufferSize() };
    pso.InputLayout = { layout, _countof( layout ) };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = DisplayFormat;   // drawn straight onto the display target, like the 2D/UI path
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;

    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;    // zBinkPlayer disables culling before drawing
    pso.RasterizerState.DepthClipEnable = FALSE;

    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    // No depth test/write, no DSV bound — zBinkPlayer sets the D3D7 z-compare to "always pass"/z-write off
    // before drawing, and the frame is otherwise a plain 2D overlay (matches the 2D/UI depth-disabled path).
    pso.DepthStencilState.DepthEnable = FALSE;
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pso.DepthStencilState.StencilEnable = FALSE;
    pso.DSVFormat = DXGI_FORMAT_UNKNOWN;

    if ( FAILED( device->CreateGraphicsPipelineState( &pso, Video.PSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (video)." );
        return false;
    }
    return true;
}

bool D3D12PipelineState::CreateDepthPrepass() {
    // Forward+ opaque depth prepass (P2.9b-1): a depth-only variant of the world-mesh pass. Reuses
    // World.RootSig (only b0 ViewProj + t0/s0 are referenced by the prepass shaders) and the world's
    // packed 36-byte vertex, but binds just Position + TexCoord0, writes NO color (write mask 0), and
    // keeps the exact reversed-Z GREATER_EQUAL depth-write state so the depth it lays down is bit-identical
    // to what the opaque world pass would write. Must run AFTER CreateWorld (needs World.RootSig).
    Rhi::Device* device = m_Device;
    if ( !World.RootSig ) { Logging::Wrn( "D3D12: depth prepass needs the world root sig." ); return false; }

    if ( !m_Shaders->CompileFromFile( "DepthPrepass.hlsl", "VSWorld", Shadermodel_VS, World.DepthPrepassVsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }
    if ( !m_Shaders->CompileFromFile( "DepthPrepass.hlsl", "PSClip", Shadermodel_PS, World.DepthPrepassPsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }

    // Only Position (@0) + TexCoord0 (@20) from the packed 36-byte ExVertexStructGPU (stride comes from the VBV).
    const D3D12_INPUT_ELEMENT_DESC layout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 20, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };

    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = World.RootSig.Get();
    pso.VS = { World.DepthPrepassVsBlob->GetBufferPointer(), World.DepthPrepassVsBlob->GetBufferSize() };
    pso.PS = { World.DepthPrepassPsBlob->GetBufferPointer(), World.DepthPrepassPsBlob->GetBufferSize() };
    pso.InputLayout = { layout, _countof( layout ) };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    // Keep NumRenderTargets=1 with the HDR scene-color format so the PSO matches the RTV bound during the world
    // pass (OnStartWorldRendering) — but mask off all color writes so only depth is touched.
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = kSceneColorFormat;
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;

    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;   // match the world/VOB color PSOs' cull mode
    pso.RasterizerState.DepthClipEnable = TRUE;

    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = 0;   // DEPTH ONLY — discard color

    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;   // reversed-Z
    pso.DepthStencilState.StencilEnable = FALSE;

    if ( FAILED( device->CreateGraphicsPipelineState( &pso, World.DepthPrepassPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (depth prepass)." );
        return false;
    }
    // [Debug] VertexPulling A/B twins; the same blob also builds the CSM / rain world casters (D3D12ShadowMap).
    if ( !m_Shaders->CompileFromFile( "DepthPrepass.hlsl", "VSWorld", Shadermodel_VS, World.DepthPrepassVsBlobPull.ReleaseAndGetAddressOf(), kVertexPullDefines ) )
        VertexPullFailed = true;
    else if ( GetLayout( "World" ) )
        GetLayout( "World" )->ValidateShaders( { { World.DepthPrepassVsBlobPull.Get(), "DepthPrepass.hlsl:VSWorld[pull]", D3D12_SHADER_VISIBILITY_VERTEX } } );
    CreatePullTwin( pso, World.DepthPrepassVsBlobPull.Get(), World.DepthPrepassPSOPull.ReleaseAndGetAddressOf(), "world prepass" );
    if ( !m_Shaders->CompileFromFile( "DepthPrepass.hlsl", "VSWorldCaster", Shadermodel_VS, World.CasterVsBlobPull.ReleaseAndGetAddressOf(), kVertexPullDefines ) )
        World.CasterVsBlobPull.Reset();   // the casters fall back to the prepass VS

    // ...and the same with NO pixel shader, for the majority of materials that don't need the cutout. PSClip
    // can `discard`, forcing the draw onto the late-Z path; with no PS the rasterizer runs depth-only at
    // double rate. Non-fatal: DrawDepthPrepass falls back to the clipping PSO for everything.
    {
        Rhi::GraphicsPipelineStateDesc noAlpha = pso;
        noAlpha.PS = {};
        if ( FAILED( device->CreateGraphicsPipelineState( &noAlpha, World.DepthPrepassNoAlphaPSO.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (depth prepass, no-alpha) — the world prepass keeps alpha-clipping every material." );
            World.DepthPrepassNoAlphaPSO.Reset();
        } else {
            CreatePullTwin( noAlpha, World.DepthPrepassVsBlobPull.Get(), World.DepthPrepassNoAlphaPSOPull.ReleaseAndGetAddressOf(), "world prepass no-alpha" );
        }
    }

    // WORLD_CMD_STREAM twins (see World.DepthPrepassPSOStream); the casters' blobs are built here for D3D12ShadowMap.
    World.DepthPrepassPSOStream.Reset();
    World.DepthPrepassNoAlphaPSOStream.Reset();
    CompileWorldStream( "VSWorld", Shadermodel_VS, false, World.StreamVsBlob, D3D12_SHADER_VISIBILITY_VERTEX );
    CompileWorldStream( "VSWorldCaster", Shadermodel_VS, false, World.StreamCasterVsBlob, D3D12_SHADER_VISIBILITY_VERTEX );
    CompileWorldStream( "PSClip", Shadermodel_PS, false, World.StreamClipPsBlob, D3D12_SHADER_VISIBILITY_PIXEL );
    CompileWorldStream( "PSShadowClip", Shadermodel_PS, false, World.StreamShadowClipPsBlob, D3D12_SHADER_VISIBILITY_PIXEL );
    CreateWorldStreamTwin( pso, World.StreamVsBlob.Get(), World.StreamClipPsBlob.Get(), World.DepthPrepassPSOStream.ReleaseAndGetAddressOf(), "world prepass" );
    if ( World.DepthPrepassNoAlphaPSO ) {
        Rhi::GraphicsPipelineStateDesc noAlpha = pso;
        noAlpha.PS = {};
        CreateWorldStreamTwin( noAlpha, World.StreamVsBlob.Get(), nullptr, World.DepthPrepassNoAlphaPSOStream.ReleaseAndGetAddressOf(), "world prepass no-alpha" );
    }

    // World tessellation depth prepass (non-fatal): DSWorldDepth with PSClip, and with no pixel shader.
    World.TessDepthDsBlob.Reset();
    if ( !World.TessFailed && World.TessVsBlob && World.TessHsBlob ) {
        if ( !m_Shaders->CompileFromFile( "DepthPrepass.hlsl", "DSWorldDepth", Shadermodel_DS, World.TessDepthDsBlob.ReleaseAndGetAddressOf(), kVertexPullDefines ) ) {
            FailWorldTess( "DepthPrepass.hlsl DSWorldDepth" );
        } else {
            GetLayout( "World" )->ValidateShaders( { { World.TessDepthDsBlob.Get(), "DepthPrepass.hlsl:DSWorldDepth", D3D12_SHADER_VISIBILITY_DOMAIN } } );
            Rhi::GraphicsPipelineStateDesc noAlpha = pso;
            noAlpha.PS = {};
            if ( !CreateWorldTessPso( pso, World.TessDepthDsBlob.Get(), World.TessDepthPrepassPSO.ReleaseAndGetAddressOf(), "world prepass" )
              || !CreateWorldTessPso( noAlpha, World.TessDepthDsBlob.Get(), World.TessDepthPrepassNoAlphaPSO.ReleaseAndGetAddressOf(), "world prepass no-alpha" ) )
                FailWorldTess( "world prepass" );
        }
    }
    World.TessDepthPrepassPSOStream.Reset();
    World.TessDepthPrepassNoAlphaPSOStream.Reset();
    if ( !World.TessFailed && World.StreamTessVsBlob && World.StreamClipPsBlob
        && CompileWorldStream( "DSWorldDepth", Shadermodel_DS, false, World.StreamTessDepthDsBlob, D3D12_SHADER_VISIBILITY_DOMAIN ) ) {
        Rhi::GraphicsPipelineStateDesc clip = pso;
        clip.PS = { World.StreamClipPsBlob->GetBufferPointer(), World.StreamClipPsBlob->GetBufferSize() };
        CreateWorldTessStreamPso( clip, World.StreamTessDepthDsBlob.Get(), World.TessDepthPrepassPSOStream.ReleaseAndGetAddressOf(), "world prepass" );
        clip.PS = {};
        CreateWorldTessStreamPso( clip, World.StreamTessDepthDsBlob.Get(), World.TessDepthPrepassNoAlphaPSOStream.ReleaseAndGetAddressOf(), "world prepass no-alpha" );
    }

    // Instanced-VOB depth prepass PSO (P2.9b-4a): same depth-only state, but the VOB two-stream input layout
    // (packed vertex slot 0 + per-instance world matrix slot 1) and the VOB shader's VSDepth/PSDepthClip.
    if ( !m_Shaders->CompileFromFile( "Vob.hlsl", "VSDepth", Shadermodel_VS, World.DepthPrepassVobVsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }
    if ( !m_Shaders->CompileFromFile( "Vob.hlsl", "PSDepthClip", Shadermodel_PS, World.DepthPrepassVobPsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }

    // Position (@0) + TexCoord0 (@24) from ExVertexStruct (stride 60 bytes). VSDepth now applies the same wind
    // sway as VSMain (ApplyVobWind, Vob.hlsl) so the prepass depth matches the color pass exactly for swaying
    // VOBs — it unconditionally reads INSTANCE_WINDFLUENCE, so every PSO built from this VS blob needs the
    // element (node attachments/non-wind VOBs just carry zeroes there, a no-op per ApplyVobWind's iwind>0 gate).
    const D3D12_INPUT_ELEMENT_DESC vobLayout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "INSTANCE_WORLD_MATRIX", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1,  0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_WORLD_MATRIX", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 16, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_WORLD_MATRIX", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 32, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_WINDFLUENCE",  0, DXGI_FORMAT_R32G32_FLOAT,       1, 52, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
    };

    // pso still carries the depth-only state (color mask 0, GREATER_EQUAL depth-write) — only swap VS/PS/layout.
    pso.VS = { World.DepthPrepassVobVsBlob->GetBufferPointer(), World.DepthPrepassVobVsBlob->GetBufferSize() };
    pso.PS = { World.DepthPrepassVobPsBlob->GetBufferPointer(), World.DepthPrepassVobPsBlob->GetBufferSize() };
    pso.InputLayout = { vobLayout, _countof( vobLayout ) };
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, World.DepthPrepassVobPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (VOB depth prepass)." );
        return false;
    }

    // Bindless-diffuse VOB depth-prepass PS (PSDepthClipBindless): the diffuse alpha-clip texture comes from the
    // SRV heap by b6.MatDiffuseIndex instead of the t0 table. Compiled here (before the attachment PSO) because
    // BOTH the ExecuteIndirect VOB prepass PSO below and the node-attachment prepass PSO use it.
    if ( !m_Shaders->CompileFromFile( "Vob.hlsl", "PSDepthClipBindless", Shadermodel_PS, World.DepthPrepassVobIndirectPsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }

    // Node-attachment depth-prepass variant (VSDepthAttach: Fatness/Scaling inflate-along-normal instead of
    // wind — see Vob.hlsl). Needs NORMAL in the layout (the plain VOB depth prepass doesn't read it at all),
    // so this is its own input layout, not a reuse of vobLayout above. Bindless like every other attachment
    // pass (PSDepthClipBindless) — the alpha cutout reads b6.MatDiffuseIndex, so no t0 descriptor table is
    // bound for attachments anywhere.
    if ( !m_Shaders->CompileFromFile( "Vob.hlsl", "VSDepthAttach", Shadermodel_VS, World.DepthPrepassVobAttachVsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }
    const D3D12_INPUT_ELEMENT_DESC vobAttachLayout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "INSTANCE_WORLD_MATRIX", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1,  0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_WORLD_MATRIX", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 16, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_WORLD_MATRIX", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 32, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_COLOR",        0, DXGI_FORMAT_R8G8B8A8_UNORM,     1, 48, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_WINDFLUENCE",  0, DXGI_FORMAT_R32G32_FLOAT,       1, 52, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        // VSDepthAttach takes the full VS_IN (Vob.hlsl), which declares INSTANCE_GP_SLOT — required here too.
        { "INSTANCE_GP_SLOT",      0, DXGI_FORMAT_R32_UINT,           1, 60, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
    };
    pso.VS = { World.DepthPrepassVobAttachVsBlob->GetBufferPointer(), World.DepthPrepassVobAttachVsBlob->GetBufferSize() };
    pso.PS = { World.DepthPrepassVobIndirectPsBlob->GetBufferPointer(), World.DepthPrepassVobIndirectPsBlob->GetBufferSize() };
    pso.InputLayout = { vobAttachLayout, _countof( vobAttachLayout ) };
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, World.DepthPrepassVobAttachPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (VOB attachment depth prepass)." );
        return false;
    }
    // Pulled twins (VertexPulling A/B): the arena VOB / attachment draws, with the same VS body fed from the arena and the instance buffer.
    const bool pullAttach = VobPullCompiled( m_Shaders->CompileFromFile( "Vob.hlsl", "VSDepthAttach", Shadermodel_VS, World.DepthPrepassVobAttachVsBlobPull.ReleaseAndGetAddressOf(), kVertexPullDefines ), World.DepthPrepassVobAttachVsBlobPull, "Vob.hlsl:VSDepthAttach[pull]" );
    if ( pullAttach )
        CreatePullTwin( pso, World.DepthPrepassVobAttachVsBlobPull.Get(), World.DepthPrepassVobAttachPSOPull.ReleaseAndGetAddressOf(), "VOB attachment depth prepass" );
    {
        Rhi::GraphicsPipelineStateDesc noAlpha = pso;
        noAlpha.PS = {};
        if ( FAILED( device->CreateGraphicsPipelineState( &noAlpha, World.DepthPrepassVobAttachNoAlphaPSO.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (VOB attachment depth prepass, no-alpha)." );
            World.DepthPrepassVobAttachNoAlphaPSO.Reset();
        } else if ( pullAttach ) {
            CreatePullTwin( noAlpha, World.DepthPrepassVobAttachVsBlobPull.Get(), World.DepthPrepassVobAttachNoAlphaPSOPull.ReleaseAndGetAddressOf(), "VOB attachment depth prepass no-alpha" );
        }
    }

    // Bindless-diffuse VOB depth-prepass PSO (ExecuteIndirect, P2.12): same VSDepth blob + wind-only vobLayout +
    // depth-only state as DepthPrepassVobPSO, only the PS swapped to PSDepthClipBindless (compiled above, shared
    // with the attachment prepass PSO). Consumed by the one ExecuteIndirect the VOB depth prepass now issues.
    pso.VS = { World.DepthPrepassVobVsBlob->GetBufferPointer(), World.DepthPrepassVobVsBlob->GetBufferSize() };
    pso.PS = { World.DepthPrepassVobIndirectPsBlob->GetBufferPointer(), World.DepthPrepassVobIndirectPsBlob->GetBufferSize() };
    pso.InputLayout = { vobLayout, _countof( vobLayout ) };
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, World.DepthPrepassVobIndirectPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (VOB depth prepass, indirect)." );
        return false;
    }
    const bool pullVobDepth = VobPullCompiled( m_Shaders->CompileFromFile( "Vob.hlsl", "VSDepth", Shadermodel_VS, World.DepthPrepassVobVsBlobPull.ReleaseAndGetAddressOf(), kVertexPullDefines ), World.DepthPrepassVobVsBlobPull, "Vob.hlsl:VSDepth[pull]" );
    if ( pullVobDepth )
        CreatePullTwin( pso, World.DepthPrepassVobVsBlobPull.Get(), World.DepthPrepassVobIndirectPSOPull.ReleaseAndGetAddressOf(), "VOB depth prepass" );
    {
        Rhi::GraphicsPipelineStateDesc noAlpha = pso;
        noAlpha.PS = {};
        if ( FAILED( device->CreateGraphicsPipelineState( &noAlpha, World.DepthPrepassVobNoAlphaPSO.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (VOB depth prepass, no-alpha)." );
            World.DepthPrepassVobNoAlphaPSO.Reset();
        } else if ( pullVobDepth ) {
            CreatePullTwin( noAlpha, World.DepthPrepassVobVsBlobPull.Get(), World.DepthPrepassVobNoAlphaPSOPull.ReleaseAndGetAddressOf(), "VOB depth prepass no-alpha" );
        }
    }
    // VOB_CMD_STREAM twins (see World.DepthPrepassVobIndirectPSOStream). Optional.
    World.DepthPrepassVobIndirectPSOStream.Reset();
    World.DepthPrepassVobNoAlphaPSOStream.Reset();
    if ( pullVobDepth && CompileWorldStream( "VSDepth", Shadermodel_VS, false, World.VobStreamDepthVsBlob, D3D12_SHADER_VISIBILITY_VERTEX, true ) ) {
        if ( CompileWorldStream( "PSDepthClipBindless", Shadermodel_PS, false, World.VobStreamClipPsBlob, D3D12_SHADER_VISIBILITY_PIXEL, true ) )
            CreateWorldStreamTwin( pso, World.VobStreamDepthVsBlob.Get(), World.VobStreamClipPsBlob.Get(), World.DepthPrepassVobIndirectPSOStream.ReleaseAndGetAddressOf(), "VOB depth prepass", true );
        // The shadow casters' clip PS (D3D12ShadowMap builds their PSOs over VobStreamDepthVsBlob).
        if ( !CompileWorldStream( "PSShadowClipBindless", Shadermodel_PS, false, World.VobStreamShadowClipPsBlob, D3D12_SHADER_VISIBILITY_PIXEL, true ) )
            World.VobStreamShadowClipPsBlob.Reset();
        if ( World.DepthPrepassVobNoAlphaPSO ) {
            Rhi::GraphicsPipelineStateDesc noAlpha = pso;
            noAlpha.PS = {};
            CreateWorldStreamTwin( noAlpha, World.VobStreamDepthVsBlob.Get(), nullptr, World.DepthPrepassVobNoAlphaPSOStream.ReleaseAndGetAddressOf(), "VOB depth prepass no-alpha", true );
        }
    }
    // Node attachments: the same twins over VSDepthAttach (Fatness/Scaling), for the prepass and the cascades.
    World.DepthPrepassVobAttachPSOStream.Reset();
    World.DepthPrepassVobAttachNoAlphaPSOStream.Reset();
    World.VobStreamAttachDepthVsBlob.Reset();
    if ( World.DepthPrepassVobAttachPSOPull && World.VobStreamClipPsBlob
        && CompileWorldStream( "VSDepthAttach", Shadermodel_VS, false, World.VobStreamAttachDepthVsBlob, D3D12_SHADER_VISIBILITY_VERTEX, true ) ) {
        CreateWorldStreamTwin( pso, World.VobStreamAttachDepthVsBlob.Get(), World.VobStreamClipPsBlob.Get(), World.DepthPrepassVobAttachPSOStream.ReleaseAndGetAddressOf(), "VOB attachment depth prepass", true );
        if ( World.DepthPrepassVobAttachNoAlphaPSO ) {
            Rhi::GraphicsPipelineStateDesc noAlpha = pso;
            noAlpha.PS = {};
            CreateWorldStreamTwin( noAlpha, World.VobStreamAttachDepthVsBlob.Get(), nullptr, World.DepthPrepassVobAttachNoAlphaPSOStream.ReleaseAndGetAddressOf(), "VOB attachment depth prepass no-alpha", true );
        }
    }

    if ( !CreateDepthPrepassGBuf() ) {
        // Non-fatal by design: the plain depth-only PSOs above are untouched and still drive a correct frame.
        // Losing this costs the motion-vector + normal G-buffer (so TAA/FSR3/XeGTAO downstream), not rendering.
        Logging::Wrn( "D3D12: motion-vector/normal G-buffer prepass PSOs unavailable — falling back to the plain depth-only prepass (no motion vectors, no normal buffer)." );
        World.DepthPrepassGBufPSO.Reset();
        World.DepthPrepassVobGBufPSO.Reset();
        World.DepthPrepassVobAttachGBufPSO.Reset();
        World.DepthPrepassGBufOpaquePSO.Reset(); World.DepthPrepassGBufOpaquePSOPull.Reset(); World.TessDepthPrepassGBufOpaquePSO.Reset();
        World.DepthPrepassGBufPSOStream.Reset(); World.DepthPrepassGBufOpaquePSOStream.Reset();
        World.DepthPrepassVobGBufPSOStream.Reset(); World.DepthPrepassVobGBufOpaquePSOStream.Reset();
        World.DepthPrepassVobGBufOpaquePSO.Reset(); World.DepthPrepassVobGBufOpaquePSOPull.Reset();
        World.DepthPrepassVobAttachGBufOpaquePSO.Reset(); World.DepthPrepassVobAttachGBufOpaquePSOPull.Reset();
        World.DepthPrepassVobAttachGBufPSOStream.Reset(); World.DepthPrepassVobAttachGBufOpaquePSOStream.Reset();
    }
    return true;
}

/** G-buffer variants of the three World-family depth-prepass PSOs: same depth state, but writing motion vectors
    (RT0) + octahedral normals (RT1) instead of masking off a scene-color RTV. Split out of CreateDepthPrepass so
    a failure here can be swallowed without also losing the depth prepass itself. See D3D12Motion.cpp. */
bool D3D12PipelineState::CreateDepthPrepassGBuf() {
    Rhi::Device* device = m_Device;
    if ( !World.RootSig ) return false;

    if ( !m_Shaders->CompileFromFile( "DepthPrepass.hlsl", "VSWorldGBuf", Shadermodel_VS, World.DepthPrepassGBufVsBlob.ReleaseAndGetAddressOf(), VisBuffer ? kVisBufferDefines : nullptr ) )
        return false;
    if ( !m_Shaders->CompileFromFile( "DepthPrepass.hlsl", "PSClipGBuf", Shadermodel_PS, World.DepthPrepassGBufPsBlob.ReleaseAndGetAddressOf(), VisBuffer ? kVisBufferDefines : nullptr ) )
        return false;
    if ( !m_Shaders->CompileFromFile( "Vob.hlsl", "VSDepthGBuf", Shadermodel_VS, World.DepthPrepassVobGBufVsBlob.ReleaseAndGetAddressOf(), VisBuffer ? kVisBufferDefines : nullptr ) )
        return false;
    if ( !m_Shaders->CompileFromFile( "Vob.hlsl", "VSDepthAttachGBuf", Shadermodel_VS, World.DepthPrepassVobAttachGBufVsBlob.ReleaseAndGetAddressOf(), VisBuffer ? kVisBufferDefines : nullptr ) )
        return false;
    if ( !m_Shaders->CompileFromFile( "Vob.hlsl", "PSDepthClipBindlessGBuf", Shadermodel_PS, World.DepthPrepassVobGBufPsBlob.ReleaseAndGetAddressOf(), VisBuffer ? kVisBufferDefines : nullptr ) )
        return false;
    if ( !m_Shaders->CompileFromFile( "Vob.hlsl", "PSDepthOpaqueBindlessGBuf", Shadermodel_PS, World.DepthPrepassVobGBufOpaquePsBlob.ReleaseAndGetAddressOf(), VisBuffer ? kVisBufferDefines : nullptr ) ) {
        World.DepthPrepassVobGBufOpaquePsBlob.Reset();   // optional (opaque twins below stay null)
    } else if ( D3D12RootLayout* layout = GetLayout( "World" ) ) {
        layout->ValidateShaders( { { World.DepthPrepassVobGBufOpaquePsBlob.Get(), "Vob.hlsl:PSDepthOpaqueBindlessGBuf", D3D12_SHADER_VISIBILITY_PIXEL } } );
    }

    // Shared state: identical to the depth-only prepass (reversed-Z GREATER_EQUAL, depth-write on, back-face
    // cull) so the depth laid down is bit-identical — only the render targets differ. Both RTs write all
    // channels; the formats are RG16F so "all channels" is the .xy each PS returns.
    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = World.RootSig.Get();
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    SetGBufTargets( pso, VisBuffer, NormalFormat );
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    pso.DepthStencilState.StencilEnable = FALSE;

    // World mesh: Position (@0) + the packed OCTAHEDRAL normal (@12, R16G16_SNORM — already world-space, so
    // PSClipGBuf forwards it to the normal target without a decode/encode round trip) + TexCoord0 (@20).
    const D3D12_INPUT_ELEMENT_DESC worldLayout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "NORMAL",   0, DXGI_FORMAT_R16G16_SNORM,    0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 20, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };
    pso.VS = { World.DepthPrepassGBufVsBlob->GetBufferPointer(), World.DepthPrepassGBufVsBlob->GetBufferSize() };
    pso.PS = { World.DepthPrepassGBufPsBlob->GetBufferPointer(), World.DepthPrepassGBufPsBlob->GetBufferSize() };
    pso.InputLayout = { worldLayout, _countof( worldLayout ) };
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, World.DepthPrepassGBufPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (world G-buffer prepass)." );
        return false;
    }
    if ( !m_Shaders->CompileFromFile( "DepthPrepass.hlsl", "VSWorldGBuf", Shadermodel_VS, World.DepthPrepassGBufVsBlobPull.ReleaseAndGetAddressOf(), VisBuffer ? kVisBufferPullDefines : kVertexPullDefines ) )
        VertexPullFailed = true;
    CreatePullTwin( pso, World.DepthPrepassGBufVsBlobPull.Get(), World.DepthPrepassGBufPSOPull.ReleaseAndGetAddressOf(), "world G-buffer prepass" );

    // World tessellation G-buffer prepass (non-fatal): DSWorldGBuf + PSClipGBuf.
    World.TessGBufDsBlob.Reset();
    if ( !World.TessFailed && World.TessVsBlob && World.TessHsBlob ) {
        if ( !m_Shaders->CompileFromFile( "DepthPrepass.hlsl", "DSWorldGBuf", Shadermodel_DS, World.TessGBufDsBlob.ReleaseAndGetAddressOf(), VisBuffer ? kVisBufferPullDefines : kVertexPullDefines ) ) {
            FailWorldTess( "DepthPrepass.hlsl DSWorldGBuf" );
        } else {
            GetLayout( "World" )->ValidateShaders( { { World.TessGBufDsBlob.Get(), "DepthPrepass.hlsl:DSWorldGBuf", D3D12_SHADER_VISIBILITY_DOMAIN } } );
            if ( !CreateWorldTessPso( pso, World.TessGBufDsBlob.Get(), World.TessDepthPrepassGBufPSO.ReleaseAndGetAddressOf(), "world G-buffer prepass" ) )
                FailWorldTess( "world G-buffer prepass" );
        }
    }

    // Opaque-prefix twins (PSOpaqueGBuf: no cutout, early depth). Optional, see World.DepthPrepassGBufOpaquePSO.
    World.TessDepthPrepassGBufOpaquePSO.Reset();
    if ( !m_Shaders->CompileFromFile( "DepthPrepass.hlsl", "PSOpaqueGBuf", Shadermodel_PS, World.DepthPrepassGBufOpaquePsBlob.ReleaseAndGetAddressOf(), VisBuffer ? kVisBufferDefines : nullptr ) ) {
        World.DepthPrepassGBufOpaquePsBlob.Reset();
    } else if ( D3D12RootLayout* layout = GetLayout( "World" ) ) {
        layout->ValidateShaders( { { World.DepthPrepassGBufOpaquePsBlob.Get(), "DepthPrepass.hlsl:PSOpaqueGBuf", D3D12_SHADER_VISIBILITY_PIXEL } } );
    }
    CreateOpaqueGBufTwin( pso, World.DepthPrepassGBufOpaquePsBlob.Get(), World.DepthPrepassGBufPSOPull ? World.DepthPrepassGBufVsBlobPull.Get() : nullptr,
        World.DepthPrepassGBufOpaquePSO.ReleaseAndGetAddressOf(), World.DepthPrepassGBufOpaquePSOPull.ReleaseAndGetAddressOf(), "world" );
    World.DepthPrepassGBufPSOStream.Reset();
    World.DepthPrepassGBufOpaquePSOStream.Reset();
    if ( CompileWorldStream( "VSWorldGBuf", Shadermodel_VS, VisBuffer, World.StreamGBufVsBlob, D3D12_SHADER_VISIBILITY_VERTEX ) ) {
        if ( CompileWorldStream( "PSClipGBuf", Shadermodel_PS, VisBuffer, World.StreamClipGBufPsBlob, D3D12_SHADER_VISIBILITY_PIXEL ) )
            CreateWorldStreamTwin( pso, World.StreamGBufVsBlob.Get(), World.StreamClipGBufPsBlob.Get(), World.DepthPrepassGBufPSOStream.ReleaseAndGetAddressOf(), "world G-buffer prepass" );
        if ( World.DepthPrepassGBufPSOStream
            && CompileWorldStream( "PSOpaqueGBuf", Shadermodel_PS, VisBuffer, World.StreamOpaqueGBufPsBlob, D3D12_SHADER_VISIBILITY_PIXEL ) )
            CreateWorldStreamTwin( pso, World.StreamGBufVsBlob.Get(), World.StreamOpaqueGBufPsBlob.Get(), World.DepthPrepassGBufOpaquePSOStream.ReleaseAndGetAddressOf(), "world opaque G-buffer prepass" );
    }
    World.TessDepthPrepassGBufPSOStream.Reset();
    World.TessDepthPrepassGBufOpaquePSOStream.Reset();
    if ( !World.TessFailed && World.TessDepthPrepassGBufPSO && World.StreamTessVsBlob && World.StreamClipGBufPsBlob
        && CompileWorldStream( "DSWorldGBuf", Shadermodel_DS, VisBuffer, World.StreamTessGBufDsBlob, D3D12_SHADER_VISIBILITY_DOMAIN ) ) {
        Rhi::GraphicsPipelineStateDesc tess = pso;
        tess.PS = { World.StreamClipGBufPsBlob->GetBufferPointer(), World.StreamClipGBufPsBlob->GetBufferSize() };
        CreateWorldTessStreamPso( tess, World.StreamTessGBufDsBlob.Get(), World.TessDepthPrepassGBufPSOStream.ReleaseAndGetAddressOf(), "world G-buffer prepass" );
        if ( World.StreamOpaqueGBufPsBlob && World.DepthPrepassGBufOpaquePSOStream ) {
            tess.PS = { World.StreamOpaqueGBufPsBlob->GetBufferPointer(), World.StreamOpaqueGBufPsBlob->GetBufferSize() };
            CreateWorldTessStreamPso( tess, World.StreamTessGBufDsBlob.Get(), World.TessDepthPrepassGBufOpaquePSOStream.ReleaseAndGetAddressOf(), "world opaque G-buffer prepass" );
        }
    }
    if ( World.DepthPrepassGBufOpaquePSO && World.TessDepthPrepassGBufPSO ) {
        Rhi::GraphicsPipelineStateDesc tessOpaque = pso;
        tessOpaque.PS = { World.DepthPrepassGBufOpaquePsBlob->GetBufferPointer(), World.DepthPrepassGBufOpaquePsBlob->GetBufferSize() };
        if ( !CreateWorldTessPso( tessOpaque, World.TessGBufDsBlob.Get(), World.TessDepthPrepassGBufOpaquePSO.ReleaseAndGetAddressOf(), "world opaque G-buffer prepass" ) )
            World.TessDepthPrepassGBufOpaquePSO.Reset();   // optional: the clipping tess PSO draws the opaque prefix
    }

    // Instanced VOBs + node attachments share one layout: the full ExVertexStruct (stride 60) triple plus the
    // instance world matrix @0, the PREVIOUS-frame world matrix @64 and the wind/fatness pair @132. prevWorld has
    // always been in the uploaded VobInstanceInfo (D3D12RenderQueue::PushStaticVob writes it); declaring it here
    // is what finally makes it reach a shader, at zero bandwidth cost.
    const D3D12_INPUT_ELEMENT_DESC vobLayout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "INSTANCE_WORLD_MATRIX",      0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1,  0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_WORLD_MATRIX",      1, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 16, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_WORLD_MATRIX",      2, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 32, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_WINDFLUENCE",       0, DXGI_FORMAT_R32G32_FLOAT,       1, 52, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_PREV_WORLD_MATRIX", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 64, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_PREV_WORLD_MATRIX", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 80, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_PREV_WORLD_MATRIX", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 96, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
    };
    pso.PS = { World.DepthPrepassVobGBufPsBlob->GetBufferPointer(), World.DepthPrepassVobGBufPsBlob->GetBufferSize() };
    pso.InputLayout = { vobLayout, _countof( vobLayout ) };
    pso.VS = { World.DepthPrepassVobGBufVsBlob->GetBufferPointer(), World.DepthPrepassVobGBufVsBlob->GetBufferSize() };
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, World.DepthPrepassVobGBufPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (VOB G-buffer prepass)." );
        return false;
    }
    if ( VobPullCompiled( m_Shaders->CompileFromFile( "Vob.hlsl", "VSDepthGBuf", Shadermodel_VS, World.DepthPrepassVobGBufVsBlobPull.ReleaseAndGetAddressOf(), VisBuffer ? kVisBufferPullDefines : kVertexPullDefines ), World.DepthPrepassVobGBufVsBlobPull, "Vob.hlsl:VSDepthGBuf[pull]" ) )
        CreatePullTwin( pso, World.DepthPrepassVobGBufVsBlobPull.Get(), World.DepthPrepassVobGBufPSOPull.ReleaseAndGetAddressOf(), "VOB G-buffer prepass" );
    CreateOpaqueGBufTwin( pso, World.DepthPrepassVobGBufOpaquePsBlob.Get(), World.DepthPrepassVobGBufPSOPull ? World.DepthPrepassVobGBufVsBlobPull.Get() : nullptr,
        World.DepthPrepassVobGBufOpaquePSO.ReleaseAndGetAddressOf(), World.DepthPrepassVobGBufOpaquePSOPull.ReleaseAndGetAddressOf(), "VOB" );
    World.DepthPrepassVobGBufPSOStream.Reset();
    World.DepthPrepassVobGBufOpaquePSOStream.Reset();
    if ( World.DepthPrepassVobGBufPSOPull && CompileWorldStream( "VSDepthGBuf", Shadermodel_VS, VisBuffer, World.VobStreamGBufVsBlob, D3D12_SHADER_VISIBILITY_VERTEX, true ) ) {
        if ( CompileWorldStream( "PSDepthClipBindlessGBuf", Shadermodel_PS, VisBuffer, World.VobStreamClipGBufPsBlob, D3D12_SHADER_VISIBILITY_PIXEL, true ) )
            CreateWorldStreamTwin( pso, World.VobStreamGBufVsBlob.Get(), World.VobStreamClipGBufPsBlob.Get(), World.DepthPrepassVobGBufPSOStream.ReleaseAndGetAddressOf(), "VOB G-buffer prepass", true );
        if ( World.DepthPrepassVobGBufPSOStream
            && CompileWorldStream( "PSDepthOpaqueBindlessGBuf", Shadermodel_PS, VisBuffer, World.VobStreamOpaqueGBufPsBlob, D3D12_SHADER_VISIBILITY_PIXEL, true ) )
            CreateWorldStreamTwin( pso, World.VobStreamGBufVsBlob.Get(), World.VobStreamOpaqueGBufPsBlob.Get(), World.DepthPrepassVobGBufOpaquePSOStream.ReleaseAndGetAddressOf(), "VOB opaque G-buffer prepass", true );
    }
    pso.VS = { World.DepthPrepassVobAttachGBufVsBlob->GetBufferPointer(), World.DepthPrepassVobAttachGBufVsBlob->GetBufferSize() };
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, World.DepthPrepassVobAttachGBufPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (VOB attachment G-buffer prepass)." );
        return false;
    }
    if ( VobPullCompiled( m_Shaders->CompileFromFile( "Vob.hlsl", "VSDepthAttachGBuf", Shadermodel_VS, World.DepthPrepassVobAttachGBufVsBlobPull.ReleaseAndGetAddressOf(), VisBuffer ? kVisBufferPullDefines : kVertexPullDefines ), World.DepthPrepassVobAttachGBufVsBlobPull, "Vob.hlsl:VSDepthAttachGBuf[pull]" ) )
        CreatePullTwin( pso, World.DepthPrepassVobAttachGBufVsBlobPull.Get(), World.DepthPrepassVobAttachGBufPSOPull.ReleaseAndGetAddressOf(), "VOB attachment G-buffer prepass" );
    CreateOpaqueGBufTwin( pso, World.DepthPrepassVobGBufOpaquePsBlob.Get(), World.DepthPrepassVobAttachGBufPSOPull ? World.DepthPrepassVobAttachGBufVsBlobPull.Get() : nullptr,
        World.DepthPrepassVobAttachGBufOpaquePSO.ReleaseAndGetAddressOf(), World.DepthPrepassVobAttachGBufOpaquePSOPull.ReleaseAndGetAddressOf(), "VOB attachment" );
    World.DepthPrepassVobAttachGBufPSOStream.Reset();
    World.DepthPrepassVobAttachGBufOpaquePSOStream.Reset();
    if ( World.DepthPrepassVobAttachGBufPSOPull && World.VobStreamClipGBufPsBlob
        && CompileWorldStream( "VSDepthAttachGBuf", Shadermodel_VS, VisBuffer, World.VobStreamAttachGBufVsBlob, D3D12_SHADER_VISIBILITY_VERTEX, true ) ) {
        CreateWorldStreamTwin( pso, World.VobStreamAttachGBufVsBlob.Get(), World.VobStreamClipGBufPsBlob.Get(), World.DepthPrepassVobAttachGBufPSOStream.ReleaseAndGetAddressOf(), "VOB attachment G-buffer prepass", true );
        if ( World.DepthPrepassVobAttachGBufPSOStream && World.VobStreamOpaqueGBufPsBlob )
            CreateWorldStreamTwin( pso, World.VobStreamAttachGBufVsBlob.Get(), World.VobStreamOpaqueGBufPsBlob.Get(), World.DepthPrepassVobAttachGBufOpaquePSOStream.ReleaseAndGetAddressOf(), "VOB attachment opaque G-buffer prepass", true );
    }
    return true;
}

bool D3D12PipelineState::CreateVob() {
    // Lit instanced static VOBs. Reuses World.RootSig (b0 ViewProj + t0 SRV + static sampler s0 — identical
    // needs). GPU RESOURCE creation (the per-instance upload ring) stays in the engine, called after this.
    Rhi::Device* device = m_Device;

    if ( !m_Shaders->CompileFromFile( "Vob.hlsl", "VSMain", Shadermodel_VS, World.VobVsBlob.ReleaseAndGetAddressOf() ) ) {
            return false;
    }
    if ( !m_Shaders->CompileFromFile( "Vob.hlsl", "PSMain", Shadermodel_PS, World.VobPsBlob.ReleaseAndGetAddressOf() ) ) {
            return false;
    }

    // Slot 0 = ExVertexStruct (Position@0, Normal@12, TexCoord0@24); slot 1 = per-instance data
    // read from VobInstanceInfo (stride 112): world matrix rows @0/16/32, instance color @48,
    // {windStrenth, canBeAffectedByPlayer} @52, GP_Slot @60 (bit 31 = focus highlight).
    const D3D12_INPUT_ELEMENT_DESC layout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "INSTANCE_WORLD_MATRIX", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1,  0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_WORLD_MATRIX", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 16, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_WORLD_MATRIX", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 32, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_COLOR",        0, DXGI_FORMAT_R8G8B8A8_UNORM,     1, 48, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_WINDFLUENCE",  0, DXGI_FORMAT_R32G32_FLOAT,       1, 52, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "INSTANCE_GP_SLOT",      0, DXGI_FORMAT_R32_UINT,           1, 60, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
    };

    // Reuse the world root signature (b0 ViewProj + t0 SRV + static sampler s0 — identical needs).
    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = World.RootSig.Get();
    pso.VS = { World.VobVsBlob->GetBufferPointer(), World.VobVsBlob->GetBufferSize() };
    pso.PS = { World.VobPsBlob->GetBufferPointer(), World.VobPsBlob->GetBufferSize() };
    pso.InputLayout = { layout, _countof( layout ) };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = kSceneColorFormat;
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;

    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;   // matches D3D11's CM_CULL_BACK default for VOBs
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso.DepthStencilState.DepthEnable = TRUE;
    // Depth write OFF — DrawVobDepthPrepass already wrote this geometry's depth; see the note at the world
    // color PSO (CreateWorld). Inherited by VobAttachPSO/VobIndirectPSO below, which draw the same prepassed
    // geometry; the alpha-BLENDED VOB PSOs after them set the mask themselves.
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;  // reversed-Z
    pso.DepthStencilState.StencilEnable = FALSE;

    if ( FAILED( device->CreateGraphicsPipelineState( &pso, World.VobPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (VOB)." );
        return false;
    }

    // Bindless-diffuse VOB pixel shader (PSMainBindless): diffuse sampled from the SRV heap by
    // b6.MatDiffuseIndex instead of the t0 table. Shared by the ExecuteIndirect VOB color PSO below and by the
    // node-attachment color PSO — compiled before both.
    if ( !m_Shaders->CompileFromFile( "Vob.hlsl", "PSMainBindless", Shadermodel_PS, World.VobIndirectPsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }

    // Node-attachment color variant (VSMainAttach: Fatness/Scaling instead of wind — see Vob.hlsl). Reuses this
    // same input `layout` (already has NORMAL, needed for the fatness-along-normal inflate); PS is the bindless
    // variant so node attachments need no t0 descriptor table (see DrawSkeletalColor's attachment pass).
    if ( !m_Shaders->CompileFromFile( "Vob.hlsl", "VSMainAttach", Shadermodel_VS, World.VobAttachVsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }
    pso.VS = { World.VobAttachVsBlob->GetBufferPointer(), World.VobAttachVsBlob->GetBufferSize() };
    pso.PS = { World.VobIndirectPsBlob->GetBufferPointer(), World.VobIndirectPsBlob->GetBufferSize() };
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, World.VobAttachPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (VOB attachment)." );
        return false;
    }
    if ( VobPullCompiled( m_Shaders->CompileFromFile( "Vob.hlsl", "VSMainAttach", Shadermodel_VS, World.VobAttachVsBlobPull.ReleaseAndGetAddressOf(), kVertexPullDefines ), World.VobAttachVsBlobPull, "Vob.hlsl:VSMainAttach[pull]" ) )
        CreatePullTwin( pso, World.VobAttachVsBlobPull.Get(), World.VobAttachPSOPull.ReleaseAndGetAddressOf(), "VOB attachment" );

    // Bindless-diffuse instanced-VOB color PSO (ExecuteIndirect, P2.12): identical to VobPSO (VSMain + the
    // wind-carrying `layout` + lit reversed-Z state) except for that same PSMainBindless PS. Lets the whole
    // instanced-VOB color pass submit as one ExecuteIndirect. Restore pso.VS (the attach block moved it).
    pso.VS = { World.VobVsBlob->GetBufferPointer(), World.VobVsBlob->GetBufferSize() };
    pso.PS = { World.VobIndirectPsBlob->GetBufferPointer(), World.VobIndirectPsBlob->GetBufferSize() };
    pso.InputLayout = { layout, _countof( layout ) };
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, World.VobIndirectPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (VOB, indirect)." );
        return false;
    }
    if ( VobPullCompiled( m_Shaders->CompileFromFile( "Vob.hlsl", "VSMain", Shadermodel_VS, World.VobVsBlobPull.ReleaseAndGetAddressOf(), kVertexPullDefines ), World.VobVsBlobPull, "Vob.hlsl:VSMain[pull]" ) )
        CreatePullTwin( pso, World.VobVsBlobPull.Get(), World.VobIndirectPSOPull.ReleaseAndGetAddressOf(), "VOB lit" );
    // VOB_CMD_STREAM twins of the lit VOB and attachment PSOs: the material comes from the command stream.
    World.VobIndirectPSOStream.Reset();
    World.VobAttachPSOStream.Reset();
    if ( World.VobIndirectPSOPull && CompileWorldStream( "PSMainBindless", Shadermodel_PS, false, World.VobStreamLitPsBlob, D3D12_SHADER_VISIBILITY_PIXEL, true ) ) {
        if ( CompileWorldStream( "VSMain", Shadermodel_VS, false, World.VobStreamLitVsBlob, D3D12_SHADER_VISIBILITY_VERTEX, true ) )
            CreateWorldStreamTwin( pso, World.VobStreamLitVsBlob.Get(), World.VobStreamLitPsBlob.Get(), World.VobIndirectPSOStream.ReleaseAndGetAddressOf(), "VOB lit", true );
        if ( World.VobAttachPSOPull && CompileWorldStream( "VSMainAttach", Shadermodel_VS, false, World.VobStreamAttachLitVsBlob, D3D12_SHADER_VISIBILITY_VERTEX, true ) )
            CreateWorldStreamTwin( pso, World.VobStreamAttachLitVsBlob.Get(), World.VobStreamLitPsBlob.Get(), World.VobAttachPSOStream.ReleaseAndGetAddressOf(), "VOB attachment lit", true );
    }

    // Unlit blended instanced VOBs (cobwebs, hanging cloth) — D3D11's DrawFrameAlphaMeshes. Same VSMain + wind
    // layout as the indirect color PSO above (so a peeled material sways exactly as it did in the opaque set),
    // but PSAlphaBlendBindless and blended-without-depth-write state. Non-fatal on failure: both PSOs stay null
    // and BuildVobDrawCommands then leaves these materials in the opaque set (i.e. today's behaviour).
    // With ray queries the blended surfaces trace their own sun ray (RtSunInline.hlsl)
    const D3D_SHADER_MACRO rtSunDefines[] = { { "RT_SUN_INLINE", device->GetCaps().RayQuery ? "1" : "0" }, { nullptr, nullptr } };
    if ( !m_Shaders->CompileFromFile( "Vob.hlsl", "PSAlphaBlendBindless", Shadermodel_PS, World.VobAlphaPsBlob.ReleaseAndGetAddressOf(),
        rtSunDefines ) ) {
        Logging::Wrn( "D3D12: PSAlphaBlendBindless failed to compile — blended VOBs stay alpha-clipped in the opaque pass." );
        World.VobAlphaPsBlob.Reset();
        return true;
    }
    pso.PS = { World.VobAlphaPsBlob->GetBufferPointer(), World.VobAlphaPsBlob->GetBufferSize() };
    // Depth-tested against the finished opaque scene but never written — blended geometry must not occlude the
    // blended geometry behind it (and these were already excluded from the VOB depth prepass).
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;

    // Gothic's GothicBlendStateInfo::SetAlphaBlending, verbatim (its enum values are the D3D11/D3D12 ones).
    D3D12_RENDER_TARGET_BLEND_DESC& rt = pso.BlendState.RenderTarget[0];
    rt.BlendEnable = TRUE;
    rt.SrcBlend = D3D12_BLEND_SRC_ALPHA;
    rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    rt.BlendOp = D3D12_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D12_BLEND_ONE;
    rt.DestBlendAlpha = D3D12_BLEND_ZERO;
    rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, World.VobAlphaBlendPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (VOB, alpha-blended)." );
        World.VobAlphaBlendPSO.Reset();
        return true;
    }

    // ...and SetAdditiveBlending: same, with DestBlend = ONE.
    rt.DestBlend = D3D12_BLEND_ONE;
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, World.VobAlphaAddPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (VOB, additive)." );
        World.VobAlphaAddPSO.Reset();
        // The BLEND PSO survives; DrawVobAlphaMeshes falls back to it for ADD materials.
    }
    return true;
}

bool D3D12PipelineState::CreateUI() {
    Rhi::Device* device = m_Device;

    // --- Root signature: b0 root constants (viewport), t0 SRV table, static linear-wrap sampler s0 ---
    // FFPipelineConstantBuffer (b1) is fed Gothic's GraphicsState each draw as root constants — the
    // struct layout matches the HLSL cbuffer 1:1 (same reason D3D11 memcpy's it into the CB).
    static_assert( sizeof( GothicGraphicsState ) == 144, "FF constant layout must match FFPipelineConstantBuffer" );

    D3D12RootLayout& rs = Layout( "UI" );
    rs.AddPerDrawConstants( GdLayout_UI::VIEWPORT, D3D12_SHADER_VISIBILITY_VERTEX );   // 0: b0 float2 pos + float2 size
    rs.AddTable( D3D12RootLayout::SRVRange( 0 ), D3D12_SHADER_VISIBILITY_PIXEL );   // 1: t0
    // 2: b1 FF state (36 DWORDs)
    static_assert( sizeof( GothicGraphicsState ) == GdLayout_UI::FF.Dwords * 4, "UI b1 is GothicGraphicsState" );
    rs.AddPerDrawConstants( GdLayout_UI::FF, D3D12_SHADER_VISIBILITY_PIXEL );
    rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 0, D3D12_SHADER_VISIBILITY_PIXEL,
        D3D12_TEXTURE_ADDRESS_MODE_WRAP ) );   // s0

    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT ) )
        return false;
    UI.RootSig = rs.RootSig();

    // --- Compile shaders ---
    if ( !m_Shaders->CompileFromFile( "UI.hlsl", "VSMain", Shadermodel_VS, UI.VsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }
    if ( !m_Shaders->CompileFromFile( "UI.hlsl", "PSMain", Shadermodel_PS, UI.PsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }
    // Sky pass variant (D3D11 VS_TransformedEx_MAX_Z equivalent) — same VS, z pinned to the reversed-Z far plane.
    const D3D_SHADER_MACRO maxZDefines[] = { { "FORCE_MAX_Z", "1" }, { nullptr, nullptr } };
    if ( !m_Shaders->CompileFromFile( "UI.hlsl", "VSMain", Shadermodel_VS, UI.VsBlobMaxZ.ReleaseAndGetAddressOf(), maxZDefines ) ) {
        return false;
    }
    // Sky pass PS variant: linearize the sRGB-encoded FF output before it lands in the linear HDR scene
    // target (plain 2D UI writes straight to the swapchain post-tonemap and must NOT linearize).
    const D3D_SHADER_MACRO linearizeDefines[] = { { "LINEARIZE_OUTPUT", "1" }, { nullptr, nullptr } };
    if ( !m_Shaders->CompileFromFile( "UI.hlsl", "PSMain", Shadermodel_PS, UI.PsBlobHdr.ReleaseAndGetAddressOf(), linearizeDefines ) ) {
        return false;
    }
    // D3D7 FF vertex-buffer variants (DrawVertexBufferFF): same VS, but the IA feeds Gothic's native
    // 28-byte Gothic_XYZRHW_DIF_T1_Vertex. The sky dome goes through this path too, hence the MAX_Z pair.
    const D3D_SHADER_MACRO ffDefines[] = { { "FF_VB_LAYOUT", "1" }, { nullptr, nullptr } };
    if ( !m_Shaders->CompileFromFile( "UI.hlsl", "VSMain", Shadermodel_VS, UI.VsBlobFF.ReleaseAndGetAddressOf(), ffDefines ) ) {
        return false;
    }
    const D3D_SHADER_MACRO ffMaxZDefines[] = { { "FF_VB_LAYOUT", "1" }, { "FORCE_MAX_Z", "1" }, { nullptr, nullptr } };
    if ( !m_Shaders->CompileFromFile( "UI.hlsl", "VSMain", Shadermodel_VS, UI.VsBlobFFMaxZ.ReleaseAndGetAddressOf(), ffMaxZDefines ) ) {
        return false;
    }

    rs.ValidateShaders( {
        { UI.VsBlob.Get(),     "UI.hlsl:VSMain",                D3D12_SHADER_VISIBILITY_VERTEX },
        { UI.PsBlob.Get(),     "UI.hlsl:PSMain",                D3D12_SHADER_VISIBILITY_PIXEL  },
        { UI.VsBlobMaxZ.Get(), "UI.hlsl:VSMain[FORCE_MAX_Z]",   D3D12_SHADER_VISIBILITY_VERTEX },
        { UI.PsBlobHdr.Get(),  "UI.hlsl:PSMain[LINEARIZE_OUTPUT]", D3D12_SHADER_VISIBILITY_PIXEL },
        { UI.VsBlobFF.Get(),     "UI.hlsl:VSMain[FF_VB_LAYOUT]",              D3D12_SHADER_VISIBILITY_VERTEX },
        { UI.VsBlobFFMaxZ.Get(), "UI.hlsl:VSMain[FF_VB_LAYOUT,FORCE_MAX_Z]",  D3D12_SHADER_VISIBILITY_VERTEX },
    } );

    // PSOs are built per blend state on demand (GetOrCreateUIPipeline). Warm the default (opaque) one so
    // any Init-time failure surfaces here rather than mid-frame.
    GothicBlendStateInfo defaultBlend;
    defaultBlend.SetDefault();

    GothicDepthBufferStateInfo defaultDepth;
    defaultDepth.SetDefault();
    if ( !GetOrCreateUIPipeline( defaultBlend, defaultDepth ) ) {
        Logging::Wrn( "D3D12: failed to create the default 2D/UI pipeline state." );
        return false;
    }
    return true;
}

Rhi::PipelineState* D3D12PipelineState::GetOrCreateUIPipeline(
    const GothicBlendStateInfo& blend,
    const GothicDepthBufferStateInfo& depth,
    D3D12_CULL_MODE cullMode, bool rtvIsHdr, bool forceMaxZ, bool frontCCW, bool ffVbLayout ) {
    const uint64_t key = static_cast<uint64_t>(BlendKey( blend )) | (static_cast<uint64_t>(DepthKey( depth )) << 32)
        | (static_cast<uint64_t>(cullMode) << 34) | (static_cast<uint64_t>(rtvIsHdr) << 36) | (static_cast<uint64_t>(forceMaxZ) << 37)
        | (static_cast<uint64_t>(frontCCW) << 38) | (static_cast<uint64_t>(ffVbLayout) << 39);
    auto it = UI.Pipelines.find( key );
    if ( it != UI.Pipelines.end() ) return it->second.Get();

    // --- Input layout: mirrors layout1 (the ExVertexStruct HUD layout; tangent treated as padding) ---
    const D3D12_INPUT_ELEMENT_DESC layout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT, 0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 1, DXGI_FORMAT_R32G32_FLOAT,    0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "DIFFUSE",  0, DXGI_FORMAT_R8G8B8A8_UNORM,  0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };
    // --- FF input layout: Gothic's native 28-byte Gothic_XYZRHW_DIF_T1_Vertex, mirrors D3D11's layout7.
    // xyz+rhw are read as one float4 POSITION, so the D3D7 vertex buffer binds without any conversion.
    const D3D12_INPUT_ELEMENT_DESC ffLayout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "DIFFUSE",  0, DXGI_FORMAT_R8G8B8A8_UNORM,     0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,       0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };

    // --- PSO: blend emulates Gothic's per-draw state; RTV/cull/VS vary by caller (plain 2D vs sky pass) ---
    ID3DBlob* vsBlob = ffVbLayout ? ( forceMaxZ ? UI.VsBlobFFMaxZ.Get() : UI.VsBlobFF.Get() )
                                  : ( forceMaxZ ? UI.VsBlobMaxZ.Get()   : UI.VsBlob.Get() );
    // The HDR scene-color target holds linear values; the plain-2D swapchain target is already tonemapped/
    // sRGB. Only the former needs the FF output's sRGB encoding undone (see UI.hlsl's LINEARIZE_OUTPUT).
    ID3DBlob* psBlob = rtvIsHdr ? UI.PsBlobHdr.Get() : UI.PsBlob.Get();
    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = UI.RootSig.Get();
    pso.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
    pso.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
    pso.InputLayout = ffVbLayout ? D3D12_INPUT_LAYOUT_DESC{ ffLayout, _countof( ffLayout ) }
                                 : D3D12_INPUT_LAYOUT_DESC{ layout, _countof( layout ) };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    // Plain 2D UI draws straight to the swapchain (after the tonemap resolve); the sky pass (rtvIsHdr) runs
    // during OnStartWorldRendering with the R16F HDR scene-color target bound.
    pso.RTVFormats[0] = rtvIsHdr ? kSceneColorFormat : DisplayFormat;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;

    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = cullMode;
    pso.RasterizerState.FrontCounterClockwise = frontCCW ? TRUE : FALSE;
    // Depth clip OFF for the 2D path (matches GothicRasterizerStateInfo::SetDefault's D3D11 default). The
    // pre-transformed UI/glyph verts carry z = camera near+1 (AppendGlyphs), which exceeds the [0,1] clip
    // range — with clipping enabled the driver discards them ("depth clipped"); disabled, z is just clamped.
    pso.RasterizerState.DepthClipEnable = FALSE;

    D3D12_RENDER_TARGET_BLEND_DESC& rt = pso.BlendState.RenderTarget[0];
    rt.BlendEnable = blend.BlendEnabled ? TRUE : FALSE;
    rt.SrcBlend = static_cast<D3D12_BLEND>(blend.SrcBlend);
    rt.DestBlend = static_cast<D3D12_BLEND>(blend.DestBlend);
    rt.BlendOp = static_cast<D3D12_BLEND_OP>(blend.BlendOp);
    rt.SrcBlendAlpha = static_cast<D3D12_BLEND>(blend.SrcBlendAlpha);
    rt.DestBlendAlpha = static_cast<D3D12_BLEND>(blend.DestBlendAlpha);
    rt.BlendOpAlpha = static_cast<D3D12_BLEND_OP>(blend.BlendOpAlpha);
    rt.RenderTargetWriteMask = blend.ColorWritesEnabled ? D3D12_COLOR_WRITE_ENABLE_ALL : 0;
    pso.BlendState.AlphaToCoverageEnable = blend.AlphaToCoverage ? TRUE : FALSE;

    // Honor the caller's depth state. A DSV is bound for the whole frame (OnBeginFrame), so DSVFormat must
    // match it (D32_FLOAT) even when the test is disabled — otherwise the bound-DSV/PSO-format mismatch makes
    // the driver reject the draw ("depth test failed"). DrawString forces this state off so text never tests.
    if ( depth.DepthBufferEnabled ) {
        pso.DepthStencilState.DepthEnable = TRUE;
        pso.DepthStencilState.DepthWriteMask = depth.DepthWriteEnabled ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
        pso.DepthStencilState.DepthFunc = static_cast<D3D12_COMPARISON_FUNC>(depth.DepthBufferCompareFunc);
        pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    } else {
        pso.DepthStencilState.DepthEnable = FALSE;
        pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        pso.DSVFormat = DXGI_FORMAT_UNKNOWN;
    }
    pso.DepthStencilState.StencilEnable = FALSE;

    ComPtr<Rhi::PipelineState> state;
    HRESULT hr;
    LE( m_Device->CreateGraphicsPipelineState( &pso, state.GetAddressOf() ) );
    if ( FAILED(hr) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed for UI pipeline key 0x{:x}.", key );
        return nullptr;
    }
    Rhi::PipelineState* raw = state.Get();
    UI.Pipelines.emplace( key, std::move( state ) );
    return raw;
}

bool D3D12PipelineState::CreateParticle() {
    Rhi::Device* device = m_Device;

    // Root signature: b0 = ViewProj (16 root consts, VS), b1 = camera world pos (4 consts, VS), t0 =
    // diffuse SRV table (PS), static linear-clamp sampler s0 (PS). Particles sample [0,1] UVs, so CLAMP
    // avoids the billboard edge bleeding into the opposite side of the atlas frame.
    D3D12RootLayout& rs = Layout( "Particle" );
    rs.AddConstants( 0, 16, D3D12_SHADER_VISIBILITY_VERTEX );  // 0: b0 ViewProj
    rs.AddConstants( 1, 4, D3D12_SHADER_VISIBILITY_VERTEX );   // 1: b1 camera pos
    rs.AddTable( D3D12RootLayout::SRVRange( 0 ), D3D12_SHADER_VISIBILITY_PIXEL );  // 2: t0 diffuse
    rs.AddPerDrawConstants( GdLayout_Particle::PS, D3D12_SHADER_VISIBILITY_PIXEL );    // 3: b2 { opaque scene index, gamma-space add }
    // 4/5: t1 instance-ring root SRV (offset 0), b3 { first instance } (VERTEX_PULL only). 26 DWORDs.
    Particle.PullRootParam = rs.AddSRV( 1, D3D12_SHADER_VISIBILITY_VERTEX );
    rs.AddPerDrawConstants( GdLayout_Particle::PULL, D3D12_SHADER_VISIBILITY_VERTEX );
    rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 0, D3D12_SHADER_VISIBILITY_PIXEL ) );  // s0
    rs.AddStaticSampler( D3D12RootLayout::SamplerComparison( 1, D3D12_SHADER_VISIBILITY_PIXEL ) );  // s1: rain map (sky exposure)

    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                          | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    Particle.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "Particle.hlsl", "VSMain", Shadermodel_VS, Particle.VsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }
    if ( !m_Shaders->CompileFromFile( "Particle.hlsl", "PSMain", Shadermodel_PS, Particle.PsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }

    if ( !m_Shaders->CompileFromFile( "Particle.hlsl", "VSMain", Shadermodel_VS, Particle.VsBlobPull.ReleaseAndGetAddressOf(), kVertexPullDefines ) )
        VertexPullFailed = true;

    rs.ValidateShaders( {
        { Particle.VsBlob.Get(), "Particle.hlsl:VSMain", D3D12_SHADER_VISIBILITY_VERTEX },
        { Particle.PsBlob.Get(), "Particle.hlsl:PSMain", D3D12_SHADER_VISIBILITY_PIXEL  },
        { Particle.VsBlobPull.Get(), "Particle.hlsl:VSMain[pull]", D3D12_SHADER_VISIBILITY_VERTEX },
    } );

    // PSOs are built per blend state on demand (GetOrCreateParticlePipeline). Warm the alpha-blend one so
    // the common case never stalls at first draw.
    GothicBlendStateInfo defaultBlend;
    defaultBlend.SetAlphaBlending();
    if ( !GetOrCreateParticlePipeline( defaultBlend ) ) {
        Logging::Wrn( "D3D12: failed to create the default particle pipeline." );
        return false;
    }
    if ( !GetOrCreateParticlePipeline( defaultBlend, true ) )
        VertexPullFailed = true;
    return true;
}

Rhi::PipelineState* D3D12PipelineState::GetOrCreateParticlePipeline( const GothicBlendStateInfo& blend, bool pulled ) {
    const uint32_t key = BlendKey( blend ) | ( pulled ? 1u << 31 : 0u );
    auto it = Particle.Pipelines.find( key );
    if ( it != Particle.Pipelines.end() ) return it->second.Get();

    // Fully per-instance layout: one ParticleInstanceInfo (56B) per particle, the VS expands the quad from
    // SV_VertexID. DIFFUSE is a real float4 here (not a packed DWORD), so R32G32B32A32_FLOAT.
    const D3D12_INPUT_ELEMENT_DESC layout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT,    0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "DIFFUSE",  0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "SIZE",     0, DXGI_FORMAT_R32G32B32_FLOAT,    0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "TYPE",     0, DXGI_FORMAT_R32_UINT,           0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
        { "VELOCITY", 0, DXGI_FORMAT_R32G32B32_FLOAT,    0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 },
    };

    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = Particle.RootSig.Get();
    ID3DBlob* vs = pulled ? Particle.VsBlobPull.Get() : Particle.VsBlob.Get();
    if ( !vs ) return nullptr;
    pso.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
    pso.PS = { Particle.PsBlob->GetBufferPointer(), Particle.PsBlob->GetBufferSize() };
    pso.InputLayout = pulled ? D3D12_INPUT_LAYOUT_DESC{ nullptr, 0 } : D3D12_INPUT_LAYOUT_DESC{ layout, _countof( layout ) };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;   // strips still use the TRIANGLE type
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = kSceneColorFormat;
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;

    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;

    D3D12_RENDER_TARGET_BLEND_DESC& rt = pso.BlendState.RenderTarget[0];
    rt.BlendEnable = blend.BlendEnabled ? TRUE : FALSE;
    rt.SrcBlend = static_cast<D3D12_BLEND>(blend.SrcBlend);
    rt.DestBlend = static_cast<D3D12_BLEND>(blend.DestBlend);
    rt.BlendOp = static_cast<D3D12_BLEND_OP>(blend.BlendOp);
    rt.SrcBlendAlpha = static_cast<D3D12_BLEND>(blend.SrcBlendAlpha);
    rt.DestBlendAlpha = static_cast<D3D12_BLEND>(blend.DestBlendAlpha);
    rt.BlendOpAlpha = static_cast<D3D12_BLEND_OP>(blend.BlendOpAlpha);
    rt.RenderTargetWriteMask = blend.ColorWritesEnabled ? D3D12_COLOR_WRITE_ENABLE_ALL : 0;

    // Reversed-Z: test GREATER_EQUAL against the opaque scene depth, but DO NOT write — particles are
    // transparent, must not occlude, and blend painter-style over whatever depth is already there.
    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    pso.DepthStencilState.StencilEnable = FALSE;

    ComPtr<Rhi::PipelineState> state;
    HRESULT hr;
    LE( m_Device->CreateGraphicsPipelineState( &pso, state.GetAddressOf() ) );
    if ( FAILED(hr) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed for particle blend key 0x{:x}.", key );
        return nullptr;
    }
    Rhi::PipelineState* raw = state.Get();
    Particle.Pipelines.emplace( key, std::move( state ) );
    return raw;
}

bool D3D12PipelineState::CreateDecal() {
    Rhi::Device* device = m_Device;

    // Root signature: b0 = ViewProj (16 root consts, VS), t0 = diffuse SRV table (PS), static linear-clamp
    // sampler s0 (PS). CLAMP because a decal is a single [0,1] sprite; wrap would bleed the opposite edge.
    // Params 2..9 are the Forward+ lighting set, laid out in the SAME order as the World layout so both can
    // be bound by the same call sequence (BindFrameLights's default 3/4/5 lands correctly here too). Decals
    // are lit as of the "cobwebs blazing white" fix — see the header comment in Decal.hlsl.
    D3D12RootLayout& rs = Layout( "Decal" );
    rs.AddConstants( 0, 16, D3D12_SHADER_VISIBILITY_VERTEX );  // 0: b0 ViewProj
    rs.AddTable( D3D12RootLayout::SRVRange( 0 ), D3D12_SHADER_VISIBILITY_PIXEL );  // 1: t0 diffuse
    rs.AddConstants( 1, 8, D3D12_SHADER_VISIBILITY_ALL );      // 2: b1 fog — VS: CamPosWS; PS: color/near/far
    // t1/t2 + b3 + t4/t5 carry World.RootSig's promises verbatim — same buffers, same frame ordering
    // (DrawDecalList runs well after the light cull and FinishShadowPasses).
    rs.AddSRV( 1, D3D12_SHADER_VISIBILITY_PIXEL, 0, D3D12RootLayout::RootDataStatic );   // 3: t1 light StructuredBuffer
    rs.AddCBV( 2, D3D12_SHADER_VISIBILITY_PIXEL );    // 4: b2 LightCB (root CBV, see World)
    rs.AddSRV( 2, D3D12_SHADER_VISIBILITY_PIXEL );   // 5: t2 per-cluster LightGrid (64-bit mask)
    rs.AddConstants( 7, 1, D3D12_SHADER_VISIBILITY_PIXEL );    // 6: b7 AOCB { AoMaskIndex }
    rs.AddCBV( 3, D3D12_SHADER_VISIBILITY_PIXEL, 0, D3D12RootLayout::RootDataStatic );   // 7: b3 shadow CB
    rs.AddTable( D3D12RootLayout::SRVRange( 4, 1, 0, D3D12RootLayout::RangeStatic ), D3D12_SHADER_VISIBILITY_PIXEL );  // 8: t4 CSM array
    rs.AddTable( D3D12RootLayout::SRVRange( 5, 1, 0, D3D12RootLayout::RangeStatic ), D3D12_SHADER_VISIBILITY_PIXEL );  // 9: t5 point-shadow cubes
    // 10..12: t6 quad VB, t7 instance ring (root SRVs at offset 0), b8 { first instance } (VERTEX_PULL only). 41 DWORDs.
    Decal.PullRootParam = rs.AddSRV( 6, D3D12_SHADER_VISIBILITY_VERTEX );
    rs.AddSRV( 7, D3D12_SHADER_VISIBILITY_VERTEX );
    rs.AddPerDrawConstants( GdLayout_Decal::PULL, D3D12_SHADER_VISIBILITY_VERTEX );
    rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 0, D3D12_SHADER_VISIBILITY_PIXEL ) );  // s0
    // s2 PCF comparison for the CSM, s1 point-clamp for the SSAO mask — same roles as in the World layout;
    // ComputeSunShadow / SampleScreenSpaceAO hard-code those registers.
    rs.AddStaticSampler( D3D12RootLayout::SamplerComparison( 2, D3D12_SHADER_VISIBILITY_PIXEL ) );
    rs.AddStaticSampler( D3D12RootLayout::SamplerPoint( 1, D3D12_SHADER_VISIBILITY_PIXEL ) );
    // s3: alpha test of the blended decals' sun ray (RtSunInline.hlsl)
    rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 3, D3D12_SHADER_VISIBILITY_PIXEL, D3D12_TEXTURE_ADDRESS_MODE_WRAP ) );

    // CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED: the shared lighting helpers reach the SSAO mask, the sky-IBL cubes
    // and the sky-occlusion map through ResourceDescriptorHeap[...].
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                          | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    Decal.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "Decal.hlsl", "VSMain", Shadermodel_VS, Decal.VsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }
    if ( !m_Shaders->CompileFromFile( "Decal.hlsl", "PSMainLit", Shadermodel_PS, Decal.LitPsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }
    // With ray queries the blended decals trace their own sun ray (RtSunInline.hlsl)
    const D3D_SHADER_MACRO rtSunDefines[] = { { "RT_SUN_INLINE", device->GetCaps().RayQuery ? "1" : "0" }, { nullptr, nullptr } };
    if ( !m_Shaders->CompileFromFile( "Decal.hlsl", "PSMainBlend", Shadermodel_PS, Decal.BlendPsBlob.ReleaseAndGetAddressOf(),
        rtSunDefines ) ) {
        return false;
    }

    // The pulled PSOs' pixel shaders read each decal's texture slot from the instance (DECAL_BINDLESS).
    const D3D_SHADER_MACRO bindlessDefines[] = { { "DECAL_BINDLESS", "1" }, { nullptr, nullptr } };
    const D3D_SHADER_MACRO bindlessRtDefines[] = { { "DECAL_BINDLESS", "1" }, { "RT_SUN_INLINE", device->GetCaps().RayQuery ? "1" : "0" }, { nullptr, nullptr } };
    if ( !m_Shaders->CompileFromFile( "Decal.hlsl", "VSMain", Shadermodel_VS, Decal.VsBlobPull.ReleaseAndGetAddressOf(), kVertexPullDefines )
        || !m_Shaders->CompileFromFile( "Decal.hlsl", "PSMainLit", Shadermodel_PS, Decal.LitPsBlobPull.ReleaseAndGetAddressOf(), bindlessDefines )
        || !m_Shaders->CompileFromFile( "Decal.hlsl", "PSMainBlend", Shadermodel_PS, Decal.BlendPsBlobPull.ReleaseAndGetAddressOf(), bindlessRtDefines ) ) {
        Decal.VsBlobPull.Reset();
        VertexPullFailed = true;
    }

    rs.ValidateShaders( {
        { Decal.VsBlobPull.Get(),  "Decal.hlsl:VSMain[pull]", D3D12_SHADER_VISIBILITY_VERTEX },
        { Decal.VsBlob.Get(),      "Decal.hlsl:VSMain",      D3D12_SHADER_VISIBILITY_VERTEX },
        { Decal.LitPsBlob.Get(),   "Decal.hlsl:PSMainLit",   D3D12_SHADER_VISIBILITY_PIXEL  },
        { Decal.BlendPsBlob.Get(), "Decal.hlsl:PSMainBlend", D3D12_SHADER_VISIBILITY_PIXEL  },
        { Decal.LitPsBlobPull.Get(),   "Decal.hlsl:PSMainLit[bindless]",   D3D12_SHADER_VISIBILITY_PIXEL },
        { Decal.BlendPsBlobPull.Get(), "Decal.hlsl:PSMainBlend[bindless]", D3D12_SHADER_VISIBILITY_PIXEL },
    } );

    // Lit / opaque PSO: alpha-test cutout, depth test GREATER_EQUAL + WRITE (draws with the opaque scene).
    // The shared unit-quad VB + instance ring buffers are created by the engine (GPU resources).
    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = Decal.RootSig.Get();
    pso.VS = { Decal.VsBlob->GetBufferPointer(), Decal.VsBlob->GetBufferSize() };
    pso.PS = { Decal.LitPsBlob->GetBufferPointer(), Decal.LitPsBlob->GetBufferSize() };
    pso.InputLayout = { kDecalInputLayout, _countof( kDecalInputLayout ) };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = kSceneColorFormat;
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;   // decals are double-sided
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;   // reversed-Z; coplanar decals win ties
    pso.DepthStencilState.StencilEnable = FALSE;
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, Decal.LitPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (decal lit)." );
        return false;
    }
    if ( Decal.LitPsBlobPull ) {
        Rhi::GraphicsPipelineStateDesc pull = pso;
        pull.PS = { Decal.LitPsBlobPull->GetBufferPointer(), Decal.LitPsBlobPull->GetBufferSize() };
        CreatePullTwin( pull, Decal.VsBlobPull.Get(), Decal.LitPSOPull.ReleaseAndGetAddressOf(), "decal lit" );
    }

    // Warm the common transparent (alpha) PSO so the first blended decal never stalls.
    GothicBlendStateInfo defaultBlend;
    defaultBlend.SetAlphaBlending();
    if ( !GetOrCreateDecalBlendPipeline( defaultBlend ) ) {
        Logging::Wrn( "D3D12: failed to create the default decal blend pipeline." );
        return false;
    }
    if ( !GetOrCreateDecalBlendPipeline( defaultBlend, true ) )
        VertexPullFailed = true;
    return true;
}

Rhi::PipelineState* D3D12PipelineState::GetOrCreateDecalBlendPipeline( const GothicBlendStateInfo& blend, bool pulled ) {
    const uint32_t key = BlendKey( blend ) | ( pulled ? 1u << 31 : 0u );
    auto it = Decal.BlendPipelines.find( key );
    if ( it != Decal.BlendPipelines.end() ) return it->second.Get();

    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = Decal.RootSig.Get();
    ID3DBlob* vs = pulled ? Decal.VsBlobPull.Get() : Decal.VsBlob.Get();
    if ( !vs ) return nullptr;
    pso.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
    ID3DBlob* ps = pulled ? Decal.BlendPsBlobPull.Get() : Decal.BlendPsBlob.Get();
    if ( !ps ) return nullptr;
    pso.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
    pso.InputLayout = pulled ? D3D12_INPUT_LAYOUT_DESC{ nullptr, 0 } : D3D12_INPUT_LAYOUT_DESC{ kDecalInputLayout, _countof( kDecalInputLayout ) };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = kSceneColorFormat;
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;

    // Gothic blend enums are laid out for D3D11, whose _BLEND/_OP values equal D3D12's — cast directly.
    D3D12_RENDER_TARGET_BLEND_DESC& rt = pso.BlendState.RenderTarget[0];
    rt.BlendEnable = blend.BlendEnabled ? TRUE : FALSE;
    rt.SrcBlend = static_cast<D3D12_BLEND>(blend.SrcBlend);
    rt.DestBlend = static_cast<D3D12_BLEND>(blend.DestBlend);
    rt.BlendOp = static_cast<D3D12_BLEND_OP>(blend.BlendOp);
    rt.SrcBlendAlpha = static_cast<D3D12_BLEND>(blend.SrcBlendAlpha);
    rt.DestBlendAlpha = static_cast<D3D12_BLEND>(blend.DestBlendAlpha);
    rt.BlendOpAlpha = static_cast<D3D12_BLEND_OP>(blend.BlendOpAlpha);
    rt.RenderTargetWriteMask = blend.ColorWritesEnabled ? D3D12_COLOR_WRITE_ENABLE_ALL : 0;

    // Reversed-Z: test GREATER_EQUAL against the opaque scene, DO NOT write depth (transparent overlay).
    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    pso.DepthStencilState.StencilEnable = FALSE;

    ComPtr<Rhi::PipelineState> state;
    HRESULT hr;
    LE( m_Device->CreateGraphicsPipelineState( &pso, state.GetAddressOf() ) );
    if ( FAILED(hr) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed for decal blend key 0x{:x}.", key );
        return nullptr;
    }
    Rhi::PipelineState* raw = state.Get();
    Decal.BlendPipelines.emplace( key, std::move( state ) );
    return raw;
}

D3D12_INPUT_LAYOUT_DESC D3D12PipelineState::PosedSkinLayout( bool withNormalStream ) {
    // The two streams SkinVertices.hlsl writes: {pos, uv} (20 B) and {octahedral normal, previous pos} (16 B).
    static const D3D12_INPUT_ELEMENT_DESC layout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "NORMAL",   0, DXGI_FORMAT_R16G16_SNORM,    1,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 1, DXGI_FORMAT_R32G32B32_FLOAT, 1,  4, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };
    return { layout, withNormalStream ? 4u : 2u };
}

bool D3D12PipelineState::CreateSkeletal() {
    Rhi::Device* device = m_Device;

    // Root signature: b0 = ViewProj (16 root 32-bit constants, VS); t3 = the per-frame skeletal ring as a float4
    // row buffer (instance records + bone palettes, VS); b10 = the draw's instance row; static sampler s0 (PS).
    // NOTE: there is deliberately NO diffuse SRV table here any more. Skeletal.hlsl fetches diffuse, normal
    // and ORM bindlessly out of the b6 MaterialCB indices (param 11), the same way the world/VOB
    // ExecuteIndirect paths do, so a per-material bind is three root constants instead of a descriptor-table
    // set. The ghost/transparency skeletal PSO keeps its own root sig (and its own t0 table) — see
    // CreateGhostSkeletal.
    D3D12RootLayout& rs = Layout( "Skeletal" );
    rs.AddConstants( 0, 16, D3D12_SHADER_VISIBILITY_VERTEX );  // 0: b0 ViewProj
    // Volatile: the ring keeps receiving records (ghosts, inventory) after a pass binds it.
    rs.AddSRV( 3, D3D12_SHADER_VISIBILITY_VERTEX );                    // 1: t3 SkelData
    // Per-draw, like b6: the skeletal ExecuteIndirect's constant-argument fallback signature writes both.
    rs.AddPerDrawConstants( GdLayout_Skeletal::DRAW, D3D12_SHADER_VISIBILITY_VERTEX );  // 2: b10 SkelDrawCB { SkelInstanceRow, SkelVertexBase, SkelDrawKey }
    // 3: b3 fog — FogConstants (8 DWORDs); VS: CamPosWS; PS: color/near/far
    rs.AddConstants( 3, 8, D3D12_SHADER_VISIBILITY_ALL );
    // Forward+ point lights (mirrors World.RootSig params 3/4/5, here at 4..6 — see BindFrameLights). All
    // MUST be bound at every skeletal draw or the PS light-loop bound/grid is undefined → GPU hang.
    // t1 carries World.RootSig's RootDataStatic promise; the GPU-written grid (t2) does not (see there).
    rs.AddSRV( 1, D3D12_SHADER_VISIBILITY_PIXEL, 0, D3D12RootLayout::RootDataStatic );   // 4: t1 light StructuredBuffer (root SRV)
    rs.AddCBV( 4, D3D12_SHADER_VISIBILITY_PIXEL );    // 5: b4 LightCB (root CBV, see World)
    rs.AddSRV( 2, D3D12_SHADER_VISIBILITY_PIXEL );   // 6: t2 per-cluster LightGrid (64-bit mask)
    // 7 = motion-vector CB (b9 — b5 is the shadow CB here), root CBV read ONLY by Skeletal.hlsl's VSDepthGBuf.
    rs.AddCBV( 9, D3D12_SHADER_VISIBILITY_VERTEX, 0, D3D12RootLayout::RootDataStatic );   // 7: b9 MotionCB (see World's b5)
    // 8: b5 shadow-sampling CB (skeletal's b3/b4 are fog/light count) — same shared CB, same promise as World's b3.
    rs.AddCBV( 5, D3D12_SHADER_VISIBILITY_PIXEL, 0, D3D12RootLayout::RootDataStatic );
    // CSM sampling (P2.9c-4b): shadow-map array SRV at t4 (skeletal PS samples it like world/VOB);
    // point-light shadow cube array SRV at t5 (P2.10d). RangeStatic — see World.RootSig params 8/9.
    rs.AddTable( D3D12RootLayout::SRVRange( 4, 1, 0, D3D12RootLayout::RangeStatic ), D3D12_SHADER_VISIBILITY_PIXEL );  // 9: t4 CSM array
    rs.AddTable( D3D12RootLayout::SRVRange( 5, 1, 0, D3D12RootLayout::RangeStatic ), D3D12_SHADER_VISIBILITY_PIXEL );  // 10: t5 point-shadow cube array
    // 11: b6 MaterialCB { MatNormalIndex, MatOrmIndex, MatDiffuseIndex } — bindless indices. The diffuse index
    // is the third constant, matching World.RootSig's b6 layout so BindMaterialMaps serves both.
    rs.AddPerDrawConstants( GdLayout_Skeletal::MATERIAL, D3D12_SHADER_VISIBILITY_PIXEL );
    // 12 = simple-SSAO mask bindless SRV-heap index (b8 AOCB — b7 is GhostCB, used only by the separate
    // GhostSkeletal root sig/PSO, not this one). Set once per frame by DrawSkeletalColor before the base-mesh
    // draws; Skeletal.hlsl's PSMain reads it via ResourceDescriptorHeap[AoMaskIndex].
    rs.AddConstants( 8, 1, D3D12_SHADER_VISIBILITY_PIXEL );    // 12: b8 AOCB { AoMaskIndex }
    // 13: b11 SkelPullCB { stream-table base } for the pulled posed-stream VSs, A/B-only. Not per draw.
    Skeletal.PullRootParam = rs.AddConstants( 11, 1, D3D12_SHADER_VISIBILITY_VERTEX );

    // s0 diffuse: anisotropic per RendererSettings.AnisotropicFiltering (matches D3D11's main texture sampler).
    rs.AddStaticSampler( D3D12RootLayout::SamplerAniso( 0, D3D12_SHADER_VISIBILITY_PIXEL ) );
    // s2 PCF (see world root sig).
    rs.AddStaticSampler( D3D12RootLayout::SamplerComparison( 2, D3D12_SHADER_VISIBILITY_PIXEL ) );
    // s1: point-clamp for the simple-SSAO mask fetch — see World.RootSig's identical s1 for why Load() (raw
    // texel coords) is wrong for the 1x1 "AO disabled" fallback and CLAMP-addressed Sample must be used instead.
    rs.AddStaticSampler( D3D12RootLayout::SamplerPoint( 1, D3D12_SHADER_VISIBILITY_PIXEL ) );

    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                          | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )   // SM6.6 bindless normal/ORM
        return false;
    Skeletal.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "Skeletal.hlsl", "VSMain", Shadermodel_VS, Skeletal.VsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }
    if ( !m_Shaders->CompileFromFile( "Skeletal.hlsl", "PSMain", Shadermodel_PS, Skeletal.PsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }
    // [Debug] VertexPulling A/B twins: the same entries with VERTEX_PULL=1 (the pulled blobs are validated below).
    if ( !m_Shaders->CompileFromFile( "Skeletal.hlsl", "VSMain", Shadermodel_VS, Skeletal.VsBlobPull.ReleaseAndGetAddressOf(), kVertexPullDefines ) )
        VertexPullFailed = true;

    // Every pass draws the vertices SkinVertices.hlsl posed (see PosedSkinLayout); the depth-only ones fetch
    // just the {pos, uv} stream.
    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = Skeletal.RootSig.Get();
    pso.VS = { Skeletal.VsBlob->GetBufferPointer(), Skeletal.VsBlob->GetBufferSize() };
    pso.PS = { Skeletal.PsBlob->GetBufferPointer(), Skeletal.PsBlob->GetBufferSize() };
    pso.InputLayout = PosedSkinLayout( true );
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = kSceneColorFormat;
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;

    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;   // matches D3D11's CM_CULL_BACK default for skinned meshes
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso.DepthStencilState.DepthEnable = TRUE;
    // Depth write OFF — DrawSkeletalDepthPrepass already wrote it. See the world color PSO (CreateWorld).
    // NOTE: the depth-prepass PSO built further down re-enables the write; it is the one that lays the depth.
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;  // reversed-Z
    pso.DepthStencilState.StencilEnable = FALSE;

    if ( FAILED( device->CreateGraphicsPipelineState( &pso, Skeletal.PSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (skeletal)." );
        return false;
    }
    CreatePullTwin( pso, Skeletal.VsBlobPull.Get(), Skeletal.PSOPull.ReleaseAndGetAddressOf(), "skeletal lit" );
    // SKEL_CMD_STREAM twin of the lit PSO: the material comes from the command stream.
    Skeletal.PSOStream.Reset();
    if ( Skeletal.PSOPull && CompileSkelStream( "VSMain", Shadermodel_VS, false, Skeletal.StreamLitVsBlob, D3D12_SHADER_VISIBILITY_VERTEX )
        && CompileSkelStream( "PSMain", Shadermodel_PS, false, Skeletal.StreamLitPsBlob, D3D12_SHADER_VISIBILITY_PIXEL ) )
        CreateSkelStreamTwin( pso, Skeletal.StreamLitVsBlob.Get(), Skeletal.StreamLitPsBlob.Get(), Skeletal.PSOStream.ReleaseAndGetAddressOf(), "skeletal lit" );

    // Skeletal depth-prepass PSO (P2.9b-4b): same root sig + depth state, but VSDepth/PSDepthClip, the {pos, uv}
    // stream only, and color writes masked off. Lays down NPC/monster depth so the light cull bounds tiles to
    // them (fixing the near-skeletal cutoff).
    if ( !m_Shaders->CompileFromFile( "Skeletal.hlsl", "VSDepth", Shadermodel_VS, Skeletal.DepthPrepassVsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }
    if ( !m_Shaders->CompileFromFile( "Skeletal.hlsl", "PSDepthClip", Shadermodel_PS, Skeletal.DepthPrepassPsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }

    if ( !m_Shaders->CompileFromFile( "Skeletal.hlsl", "VSDepth", Shadermodel_VS, Skeletal.DepthPrepassVsBlobPull.ReleaseAndGetAddressOf(), kVertexPullDefines ) )
        VertexPullFailed = true;

    rs.ValidateShaders( {
        { Skeletal.VsBlobPull.Get(),             "Skeletal.hlsl:VSMain[pull]",  D3D12_SHADER_VISIBILITY_VERTEX },
        { Skeletal.DepthPrepassVsBlobPull.Get(), "Skeletal.hlsl:VSDepth[pull]", D3D12_SHADER_VISIBILITY_VERTEX },
        { Skeletal.VsBlob.Get(),             "Skeletal.hlsl:VSMain",      D3D12_SHADER_VISIBILITY_VERTEX },
        { Skeletal.PsBlob.Get(),             "Skeletal.hlsl:PSMain",      D3D12_SHADER_VISIBILITY_PIXEL  },
        { Skeletal.DepthPrepassVsBlob.Get(), "Skeletal.hlsl:VSDepth",     D3D12_SHADER_VISIBILITY_VERTEX },
        { Skeletal.DepthPrepassPsBlob.Get(), "Skeletal.hlsl:PSDepthClip", D3D12_SHADER_VISIBILITY_PIXEL  },
    } );

    pso.VS = { Skeletal.DepthPrepassVsBlob->GetBufferPointer(), Skeletal.DepthPrepassVsBlob->GetBufferSize() };
    pso.PS = { Skeletal.DepthPrepassPsBlob->GetBufferPointer(), Skeletal.DepthPrepassPsBlob->GetBufferSize() };
    pso.InputLayout = PosedSkinLayout( false );
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = 0;   // DEPTH ONLY — discard color
    // ...and depth write back ON: the color PSO above leaves it OFF, and inheriting that would make the
    // prepass write nothing. Every PSO built from `pso` from here down is a prepass/G-buffer variant.
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, Skeletal.DepthPrepassPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (skeletal depth prepass)." );
        return false;
    }
    CreatePullTwin( pso, Skeletal.DepthPrepassVsBlobPull.Get(), Skeletal.DepthPrepassPSOPull.ReleaseAndGetAddressOf(), "skeletal depth prepass" );
    {
        Rhi::GraphicsPipelineStateDesc noAlpha = pso;
        noAlpha.PS = {};
        if ( FAILED( device->CreateGraphicsPipelineState( &noAlpha, Skeletal.DepthPrepassNoAlphaPSO.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (skeletal depth prepass, no-alpha)." );
            Skeletal.DepthPrepassNoAlphaPSO.Reset();
        } else {
            CreatePullTwin( noAlpha, Skeletal.DepthPrepassVsBlobPull.Get(), Skeletal.DepthPrepassNoAlphaPSOPull.ReleaseAndGetAddressOf(), "skeletal depth prepass no-alpha" );
        }
    }
    // SKEL_CMD_STREAM twins (see Skeletal.DepthPrepassPSOStream). Optional; only with the pulled PSOs.
    Skeletal.DepthPrepassPSOStream.Reset();
    Skeletal.DepthPrepassNoAlphaPSOStream.Reset();
    Skeletal.StreamShadowClipPsBlob.Reset();
    if ( Skeletal.DepthPrepassPSOPull && CompileSkelStream( "VSDepth", Shadermodel_VS, false, Skeletal.StreamDepthVsBlob, D3D12_SHADER_VISIBILITY_VERTEX ) ) {
        if ( CompileSkelStream( "PSDepthClip", Shadermodel_PS, false, Skeletal.StreamDepthClipPsBlob, D3D12_SHADER_VISIBILITY_PIXEL ) )
            CreateSkelStreamTwin( pso, Skeletal.StreamDepthVsBlob.Get(), Skeletal.StreamDepthClipPsBlob.Get(), Skeletal.DepthPrepassPSOStream.ReleaseAndGetAddressOf(), "skeletal depth prepass" );
        // The shadow casters' clip PS (D3D12ShadowMap builds their PSOs over StreamDepthVsBlob).
        CompileSkelStream( "PSShadowClip", Shadermodel_PS, false, Skeletal.StreamShadowClipPsBlob, D3D12_SHADER_VISIBILITY_PIXEL );
        if ( Skeletal.DepthPrepassPSOStream && Skeletal.DepthPrepassNoAlphaPSO ) {
            Rhi::GraphicsPipelineStateDesc noAlpha = pso;
            noAlpha.PS = {};
            CreateSkelStreamTwin( noAlpha, Skeletal.StreamDepthVsBlob.Get(), nullptr, Skeletal.DepthPrepassNoAlphaPSOStream.ReleaseAndGetAddressOf(), "skeletal depth prepass no-alpha" );
        }
    }

    // G-buffer prepass variant: motion vectors + normals for skinned meshes (the previous-frame position comes
    // posed from SkinVertices.hlsl, in the second stream). Optional —
    // on failure DrawSkeletalDepthPrepass falls back to the depth-only PSO above and NPCs simply contribute no
    // per-vertex motion (they still get camera velocity from FillCameraVelocity). Never fails the whole pipeline.
    if ( m_Shaders->CompileFromFile( "Skeletal.hlsl", "VSDepthGBuf", Shadermodel_VS, Skeletal.DepthPrepassGBufVsBlob.ReleaseAndGetAddressOf(), VisBuffer ? kVisBufferDefines : nullptr )
        && m_Shaders->CompileFromFile( "Skeletal.hlsl", "PSDepthClipGBuf", Shadermodel_PS, Skeletal.DepthPrepassGBufPsBlob.ReleaseAndGetAddressOf(), VisBuffer ? kVisBufferDefines : nullptr ) ) {
        rs.ValidateShaders( {
            { Skeletal.DepthPrepassGBufVsBlob.Get(), "Skeletal.hlsl:VSDepthGBuf",     D3D12_SHADER_VISIBILITY_VERTEX },
            { Skeletal.DepthPrepassGBufPsBlob.Get(), "Skeletal.hlsl:PSDepthClipGBuf", D3D12_SHADER_VISIBILITY_PIXEL  },
        } );
        pso.VS = { Skeletal.DepthPrepassGBufVsBlob->GetBufferPointer(), Skeletal.DepthPrepassGBufVsBlob->GetBufferSize() };
        pso.PS = { Skeletal.DepthPrepassGBufPsBlob->GetBufferPointer(), Skeletal.DepthPrepassGBufPsBlob->GetBufferSize() };
        pso.InputLayout = PosedSkinLayout( true );
        SetGBufTargets( pso, VisBuffer, NormalFormat );
        if ( FAILED( device->CreateGraphicsPipelineState( &pso, Skeletal.DepthPrepassGBufPSO.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (skeletal G-buffer prepass) — NPCs will have no per-vertex motion vectors." );
            Skeletal.DepthPrepassGBufPSO.Reset();
        } else if ( !m_Shaders->CompileFromFile( "Skeletal.hlsl", "VSDepthGBuf", Shadermodel_VS, Skeletal.DepthPrepassGBufVsBlobPull.ReleaseAndGetAddressOf(), VisBuffer ? kVisBufferPullDefines : kVertexPullDefines ) ) {
            VertexPullFailed = true;
        } else {
            rs.ValidateShaders( { { Skeletal.DepthPrepassGBufVsBlobPull.Get(), "Skeletal.hlsl:VSDepthGBuf[pull]", D3D12_SHADER_VISIBILITY_VERTEX } } );
            CreatePullTwin( pso, Skeletal.DepthPrepassGBufVsBlobPull.Get(), Skeletal.DepthPrepassGBufPSOPull.ReleaseAndGetAddressOf(), "skeletal G-buffer prepass" );
        }
        // SKEL_CMD_STREAM twins of the pulled G-buffer prepass (clipping and opaque).
        Skeletal.DepthPrepassGBufPSOStream.Reset();
        Skeletal.DepthPrepassGBufOpaquePSOStream.Reset();
        if ( Skeletal.DepthPrepassGBufPSOPull && CompileSkelStream( "VSDepthGBuf", Shadermodel_VS, VisBuffer, Skeletal.StreamGBufVsBlob, D3D12_SHADER_VISIBILITY_VERTEX ) ) {
            if ( CompileSkelStream( "PSDepthClipGBuf", Shadermodel_PS, VisBuffer, Skeletal.StreamClipGBufPsBlob, D3D12_SHADER_VISIBILITY_PIXEL ) )
                CreateSkelStreamTwin( pso, Skeletal.StreamGBufVsBlob.Get(), Skeletal.StreamClipGBufPsBlob.Get(), Skeletal.DepthPrepassGBufPSOStream.ReleaseAndGetAddressOf(), "skeletal G-buffer prepass" );
            if ( Skeletal.DepthPrepassGBufPSOStream
                && CompileSkelStream( "PSDepthOpaqueGBuf", Shadermodel_PS, VisBuffer, Skeletal.StreamOpaqueGBufPsBlob, D3D12_SHADER_VISIBILITY_PIXEL ) )
                CreateSkelStreamTwin( pso, Skeletal.StreamGBufVsBlob.Get(), Skeletal.StreamOpaqueGBufPsBlob.Get(), Skeletal.DepthPrepassGBufOpaquePSOStream.ReleaseAndGetAddressOf(), "skeletal opaque G-buffer prepass" );
        }
        // Opaque-prefix twin (PSDepthOpaqueGBuf: no cutout, early depth). Optional.
        Skeletal.DepthPrepassGBufOpaquePSO.Reset();
        Skeletal.DepthPrepassGBufOpaquePSOPull.Reset();
        if ( Skeletal.DepthPrepassGBufPSO
            && m_Shaders->CompileFromFile( "Skeletal.hlsl", "PSDepthOpaqueGBuf", Shadermodel_PS, Skeletal.DepthPrepassGBufOpaquePsBlob.ReleaseAndGetAddressOf(), VisBuffer ? kVisBufferDefines : nullptr ) ) {
            rs.ValidateShaders( { { Skeletal.DepthPrepassGBufOpaquePsBlob.Get(), "Skeletal.hlsl:PSDepthOpaqueGBuf", D3D12_SHADER_VISIBILITY_PIXEL } } );
            CreateOpaqueGBufTwin( pso, Skeletal.DepthPrepassGBufOpaquePsBlob.Get(), Skeletal.DepthPrepassGBufPSOPull ? Skeletal.DepthPrepassGBufVsBlobPull.Get() : nullptr,
                Skeletal.DepthPrepassGBufOpaquePSO.ReleaseAndGetAddressOf(), Skeletal.DepthPrepassGBufOpaquePSOPull.ReleaseAndGetAddressOf(), "skeletal" );
        }
    } else {
        Logging::Wrn( "D3D12: Skeletal.hlsl VSDepthGBuf/PSDepthClipGBuf failed to compile — NPCs will have no per-vertex motion vectors." );
        Skeletal.DepthPrepassGBufPSO.Reset();
    }
    return true;
}

bool D3D12PipelineState::CreatePointShadow() {
    // P2.10a: the point-light shadow cube caster PIPELINES only (the cube array textures, per-slot DSVs, array
    // SRV, and per-frame CB/instance rings are GPU resources built in D3D12PointShadows::Init).
    // Two root sigs (world/VOB share one; skeletal has its own with the 6-face CBV at b0), four VS/PS blobs, and
    // three single-pass-6-face caster PSOs. Non-fatal at init: on failure the point lights simply stay unshadowed.
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    // --- Root signature: b0 = the 6 face view-projs as a root CBV (VS); b1 = the bindless diffuse slot (PS
    // alpha-clip); static linear sampler s0. (b0 is a CBV not root consts — 6 matrices = 384B exceed the budget.)
    D3D12RootLayout& rs = Layout( "PointShadow" );
    // PrepareShadowPasses resolves every face CB into the per-frame ring BEFORE BeginShadowRecording
    // launches the recorders that bind them; the recorders only ever replay already-final addresses.
    rs.AddCBV( 0, D3D12_SHADER_VISIBILITY_VERTEX, 0, D3D12RootLayout::RootDataStatic );   // 0: b0 PCR_ViewProj[6]
    // Per draw: the casters' constant-argument fallback signature writes it.
    rs.AddPerDrawConstants( GdLayout_PointShadow::CASTER, D3D12_SHADER_VISIBILITY_PIXEL );   // 1: b1 CasterCB { DiffuseIndex }
    // 2: b9 WorldPullCB { stream-table base, PackedVobInfo } for the pulled casters, A/B-only. Not per draw.
    PointShadow.PullRootParam = rs.AddConstants( 9, 2, D3D12_SHADER_VISIBILITY_VERTEX );
    PointShadow.VobPull.Cb = PointShadow.PullRootParam;
    // 3: b10 { VertexBase, InstanceBase } per draw (the cube command signature writes it), 4: t6 the instance buffer (VSCubeVobPull).
    PointShadow.VobPull.Draw = rs.AddPerDrawConstants( GdLayout_PointShadow::VOBDRAW, D3D12_SHADER_VISIBILITY_VERTEX );
    PointShadow.VobPull.InstSrv = rs.AddSRV( 6, D3D12_SHADER_VISIBILITY_VERTEX );
    rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 0, D3D12_SHADER_VISIBILITY_PIXEL,
        D3D12_TEXTURE_ADDRESS_MODE_WRAP ) );   // s0

    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                          | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    PointShadow.RootSig = rs.RootSig();

    // --- Caster shader: single-pass 6-face via instancing. instanceID (0..5) picks the face view-proj AND is
    // written to SV_RenderTargetArrayIndex to route the primitive to that cube face slice (no geometry shader —
    // needs VS-stage RT-array-index support, present on the target AMD GPU). World verts are already world-space.
    if ( !m_Shaders->CompileFromFile( "PointShadow.hlsl", "VSCube", Shadermodel_VS, PointShadow.VsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    if ( !m_Shaders->CompileFromFile( "PointShadow.hlsl", "VSCubeVob", Shadermodel_VS, PointShadow.VobVsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    if ( !m_Shaders->CompileFromFile( "PointShadow.hlsl", "PSCubeClip", Shadermodel_PS, PointShadow.PsBlob.ReleaseAndGetAddressOf() ) )
        return false;

    // The pulled twins: the world caster and the skinned casters (posed streams through the stream table).
    if ( !m_Shaders->CompileFromFile( "PointShadow.hlsl", "VSCubeWorldPull", Shadermodel_VS, PointShadow.WorldVsBlobPull.ReleaseAndGetAddressOf() ) )
        VertexPullFailed = true;
    if ( !m_Shaders->CompileFromFile( "PointShadow.hlsl", "VSCubeVobPull", Shadermodel_VS, PointShadow.VobVsBlobPull.ReleaseAndGetAddressOf() ) )
        VertexPullFailed = true;
    if ( !m_Shaders->CompileFromFile( "PointShadow.hlsl", "VSCubeSkinnedPull", Shadermodel_VS, PointShadow.SkinnedVsBlobPull.ReleaseAndGetAddressOf() ) )
        VertexPullFailed = true;

    rs.ValidateShaders( {
        { PointShadow.WorldVsBlobPull.Get(), "PointShadow.hlsl:VSCubeWorldPull", D3D12_SHADER_VISIBILITY_VERTEX },
        { PointShadow.VobVsBlobPull.Get(), "PointShadow.hlsl:VSCubeVobPull", D3D12_SHADER_VISIBILITY_VERTEX },
        { PointShadow.SkinnedVsBlobPull.Get(), "PointShadow.hlsl:VSCubeSkinnedPull", D3D12_SHADER_VISIBILITY_VERTEX },
        { PointShadow.VsBlob.Get(),    "PointShadow.hlsl:VSCube",     D3D12_SHADER_VISIBILITY_VERTEX },
        { PointShadow.VobVsBlob.Get(), "PointShadow.hlsl:VSCubeVob",  D3D12_SHADER_VISIBILITY_VERTEX },
        { PointShadow.PsBlob.Get(),    "PointShadow.hlsl:PSCubeClip", D3D12_SHADER_VISIBILITY_PIXEL  },
    } );

    // Caster PSO. Single stream: Position + TexCoord0 from the packed 36-byte world vertex. Depth-only (no RTV),
    // NORMAL-Z LESS_EQUAL, CULL_NONE (D3D11 renders cubes with cullFront=false; bias is applied at sample time).
    const D3D12_INPUT_ELEMENT_DESC layout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 20, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };
    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = PointShadow.RootSig.Get();
    pso.VS = { PointShadow.VsBlob->GetBufferPointer(), PointShadow.VsBlob->GetBufferSize() };
    pso.PS = { PointShadow.PsBlob->GetBufferPointer(), PointShadow.PsBlob->GetBufferSize() };
    pso.InputLayout = { layout, _countof( layout ) };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 0;
    pso.DSVFormat = DXGI_FORMAT_D16_UNORM;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.RasterizerState.DepthBias = 100;                 // hardware depth bias (hyperbolic depth) to fight acne
    pso.RasterizerState.SlopeScaledDepthBias = 2.0f;     // — free with early-Z, unlike an in-shader bias
    pso.RasterizerState.DepthBiasClamp = 0.0f;
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = 0;
    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;   // normal-Z
    pso.DepthStencilState.StencilEnable = FALSE;
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, PointShadow.CasterWorldPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (point-shadow world caster)." );
        return false;
    }
    // No-pixel-shader twin — see PointShadowPipeline::CasterWorldNoAlphaPSO. Non-fatal.
    {
        Rhi::GraphicsPipelineStateDesc noAlpha = pso;
        noAlpha.PS = {};
        if ( FAILED( device->CreateGraphicsPipelineState( &noAlpha, PointShadow.CasterWorldNoAlphaPSO.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (point-shadow world caster, no-alpha)." );
            PointShadow.CasterWorldNoAlphaPSO.Reset();
        }
    }
    CreatePullTwin( pso, PointShadow.WorldVsBlobPull.Get(), PointShadow.CasterWorldPSOPull.ReleaseAndGetAddressOf(), "point-shadow world caster" );
    {
        Rhi::GraphicsPipelineStateDesc noAlpha = pso;
        noAlpha.PS = {};
        CreatePullTwin( noAlpha, PointShadow.WorldVsBlobPull.Get(), PointShadow.CasterWorldNoAlphaPSOPull.ReleaseAndGetAddressOf(), "point-shadow world caster no-alpha" );
    }

    // --- VOB caster PSO (P2.10e): same root sig (per-instance world rides the vertex stream, not the root) + the
    // same caster state, but VSCubeVob and a two-stream layout whose instance rows carry InstanceDataStepRate=6 —
    // so one real instance is fetched for 6 consecutive instanceIDs and each renders to one cube face. The instance
    // stream is a TIGHT 64-byte world matrix (packed by PreparePointShadows; not the full 144B VobInstanceInfo).
    {
        const D3D12_INPUT_ELEMENT_DESC vobLayout[] = {
            { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
            // InstanceDataStepRate=6: one real instance's matrix is fetched for 6 consecutive instanceIDs (the 6
            // cube faces). Must match VSCubeVob (face = iid % 6) and the count-matrices / count*6-instances draw —
            // step rate 1 here would demand count*6 matrices (slot-1-too-small spam) and fetch matrix[iid] per face.
            { "INSTANCE_WORLD_MATRIX", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1,  0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 6 },
            { "INSTANCE_WORLD_MATRIX", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 16, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 6 },
            { "INSTANCE_WORLD_MATRIX", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 32, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 6 },
            { "INSTANCE_WORLD_MATRIX", 3, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 48, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 6 },
        };
        pso.pRootSignature = PointShadow.RootSig.Get();
        pso.VS = { PointShadow.VobVsBlob->GetBufferPointer(), PointShadow.VobVsBlob->GetBufferSize() };
        pso.PS = { PointShadow.PsBlob->GetBufferPointer(), PointShadow.PsBlob->GetBufferSize() };
        pso.InputLayout = { vobLayout, _countof( vobLayout ) };
        if ( FAILED( device->CreateGraphicsPipelineState( &pso, PointShadow.CasterVobPSO.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (point-shadow VOB caster)." );
            return false;
        }
        CreatePullTwin( pso, PointShadow.VobVsBlobPull.Get(), PointShadow.CasterVobPSOPull.ReleaseAndGetAddressOf(), "point-shadow VOB caster" );
        {
            Rhi::GraphicsPipelineStateDesc noAlpha = pso;
            noAlpha.PS = {};
            if ( FAILED( device->CreateGraphicsPipelineState( &noAlpha, PointShadow.CasterVobNoAlphaPSO.ReleaseAndGetAddressOf() ) ) ) {
                Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (point-shadow VOB caster, no-alpha)." );
                PointShadow.CasterVobNoAlphaPSO.Reset();
            } else {
                CreatePullTwin( noAlpha, PointShadow.VobVsBlobPull.Get(), PointShadow.CasterVobNoAlphaPSOPull.ReleaseAndGetAddressOf(), "point-shadow VOB caster no-alpha" );
            }
        }
    }

    // --- Skeletal caster: the world caster's VSCube and root sig over the {pos, uv} stream SkinVertices.hlsl
    // posed in world space (VSCubeSkinnedPull reads the same stream through the stream table).
    {
        pso.pRootSignature = PointShadow.RootSig.Get();
        pso.VS = { PointShadow.VsBlob->GetBufferPointer(), PointShadow.VsBlob->GetBufferSize() };
        pso.PS = { PointShadow.PsBlob->GetBufferPointer(), PointShadow.PsBlob->GetBufferSize() };
        pso.InputLayout = PosedSkinLayout( false );
        if ( FAILED( device->CreateGraphicsPipelineState( &pso, PointShadow.CasterSkeletalPSO.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (point-shadow skeletal caster)." );
            return false;
        }
        CreatePullTwin( pso, PointShadow.SkinnedVsBlobPull.Get(), PointShadow.CasterSkeletalPSOPull.ReleaseAndGetAddressOf(), "point-shadow skeletal caster" );
        {
            Rhi::GraphicsPipelineStateDesc noAlpha = pso;
            noAlpha.PS = {};
            if ( FAILED( device->CreateGraphicsPipelineState( &noAlpha, PointShadow.CasterSkeletalNoAlphaPSO.ReleaseAndGetAddressOf() ) ) ) {
                Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (point-shadow skeletal caster, no-alpha)." );
                PointShadow.CasterSkeletalNoAlphaPSO.Reset();
            } else {
                CreatePullTwin( noAlpha, PointShadow.SkinnedVsBlobPull.Get(), PointShadow.CasterSkeletalNoAlphaPSOPull.ReleaseAndGetAddressOf(), "point-shadow skeletal caster no-alpha" );
            }
        }
    }

    // CUBE_CMD_STREAM twins of the pulled world and VOB casters (optional: null keeps the b1 / b10 signature).
    PointShadow.CasterWorldPSOStream.Reset();
    PointShadow.CasterWorldNoAlphaPSOStream.Reset();
    PointShadow.CasterVobPSOStream.Reset();
    PointShadow.CasterVobNoAlphaPSOStream.Reset();
    PointShadow.CasterSkeletalPSOStream.Reset();
    PointShadow.CasterSkeletalNoAlphaPSOStream.Reset();
    auto compileCube = [&]( const char* entry, const char* model, Microsoft::WRL::ComPtr<ID3DBlob>& out, D3D12_SHADER_VISIBILITY vis ) {
        if ( !m_Shaders->CompileFromFile( "PointShadow.hlsl", entry, model, out.ReleaseAndGetAddressOf(), kCubeStreamDefines ) ) {
            Logging::Wrn( "D3D12: PointShadow.hlsl {} (command stream) failed to compile; GPU-built cube casters keep their per-draw constants.", entry );
            out.Reset();
            return false;
        }
        rs.ValidateShaders( { { out.Get(), entry, vis } } );
        return true;
    };
    if ( compileCube( "PSCubeClip", Shadermodel_PS, PointShadow.StreamPsBlob, D3D12_SHADER_VISIBILITY_PIXEL ) ) {
        auto cubeTwin = [&]( ID3DBlob* vs, bool withPs, Microsoft::WRL::ComPtr<Rhi::PipelineState>& out, const char* what ) {
            Rhi::GraphicsPipelineStateDesc d = pso;
            d.InputLayout = { kCubeCmdStreamLayout, _countof( kCubeCmdStreamLayout ) };
            d.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
            d.PS = withPs ? D3D12_SHADER_BYTECODE{ PointShadow.StreamPsBlob->GetBufferPointer(), PointShadow.StreamPsBlob->GetBufferSize() } : D3D12_SHADER_BYTECODE{};
            if ( FAILED( device->CreateGraphicsPipelineState( &d, out.ReleaseAndGetAddressOf() ) ) ) {
                Logging::Wrn( "D3D12: point-shadow {} command-stream PSO unavailable; it keeps its per-draw constants.", what );
                out.Reset();
            }
        };
        if ( compileCube( "VSCubeWorldPull", Shadermodel_VS, PointShadow.StreamWorldVsBlob, D3D12_SHADER_VISIBILITY_VERTEX ) ) {
            cubeTwin( PointShadow.StreamWorldVsBlob.Get(), true, PointShadow.CasterWorldPSOStream, "world caster" );
            cubeTwin( PointShadow.StreamWorldVsBlob.Get(), false, PointShadow.CasterWorldNoAlphaPSOStream, "world caster no-alpha" );
        }
        if ( compileCube( "VSCubeVobPull", Shadermodel_VS, PointShadow.StreamVobVsBlob, D3D12_SHADER_VISIBILITY_VERTEX ) ) {
            cubeTwin( PointShadow.StreamVobVsBlob.Get(), true, PointShadow.CasterVobPSOStream, "VOB caster" );
            cubeTwin( PointShadow.StreamVobVsBlob.Get(), false, PointShadow.CasterVobNoAlphaPSOStream, "VOB caster no-alpha" );
        }
        if ( compileCube( "VSCubeSkinnedPull", Shadermodel_VS, PointShadow.StreamSkinnedVsBlob, D3D12_SHADER_VISIBILITY_VERTEX ) ) {
            cubeTwin( PointShadow.StreamSkinnedVsBlob.Get(), true, PointShadow.CasterSkeletalPSOStream, "skeletal caster" );
            cubeTwin( PointShadow.StreamSkinnedVsBlob.Get(), false, PointShadow.CasterSkeletalNoAlphaPSOStream, "skeletal caster no-alpha" );
        }
    }
    return true;
}

bool D3D12PipelineState::CreateTonemap() {
    // Fullscreen HDR->swapchain resolve (Phase 3). Dynamic exposure (Exposure * MiddleGray / AdaptedLum) *
    // scene HDR -> a user-selectable tonemap curve (RendererSettings.HDRToneMap, same 6 operators as D3D11's
    // ImGui combo — Tonemap.hlsl branches on it at runtime, no PSO variants needed) -> DisplayFormat. Runs once
    // per world frame after all 3D. No vertex buffer
    // (SV_VertexID fullscreen triangle), no depth. Created once. AdaptedLum (t1) is a root SRV (not a table —
    // it's a raw StructuredBuffer), fed every frame by CS_LumReduce/CS_LumAdapt in RenderLuminanceAdapt(); the
    // PS reads it UNCONDITIONALLY, so m_LumAdaptedBuffer's creation is a fatal Init failure, same as this PSO.
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    D3D12RootLayout& rs = Layout( "Tonemap" );
    // RangeStatic: m_SceneColorSrvSlot is engine-owned, allocated once per swapchain size, and the whole
    // 3D scene has finished rendering into it by the time this resolve binds the table.
    rs.AddTable( D3D12RootLayout::SRVRange( 0, 1, 0, D3D12RootLayout::RangeStatic ), D3D12_SHADER_VISIBILITY_PIXEL );   // 0: t0 scene HDR
    // 1: b0 { Exposure, LumWhite, ToneMapMode, HdrOutput, DisplayHeadroom, MiddleGray, AutoExposureStrength,
    // AutoExposureMin, AutoExposureMax, pad[3] }. HdrOutput switches the PS off the SDR operators entirely and
    // onto the highlight roll-off for a real HDR scanout; a runtime branch rather than a PSO variant, since it
    // is uniform for the whole process (see DisplayFormat). The count is asserted against
    // D3D12GraphicsEngine::TonemapRootConstants at the SetGraphicsRoot32BitConstants call site (that struct is
    // private, so it can't be named from here).
    rs.AddConstants( 0, 16, D3D12_SHADER_VISIBILITY_PIXEL );   // + BloomIntensity, BloomIndex (bindless), pad
    // CS_LumAdapt writes AdaptedLum earlier in this same list, so it stays volatile.
    rs.AddSRV( 1, D3D12_SHADER_VISIBILITY_PIXEL );   // 2: t1 AdaptedLum
    rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 0, D3D12_SHADER_VISIBILITY_PIXEL ) );   // s0

    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    Tonemap.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "Tonemap.hlsl", "VSFullscreen", Shadermodel_VS, Tonemap.VsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    if ( !m_Shaders->CompileFromFile( "Tonemap.hlsl", "PSTonemap", Shadermodel_PS, Tonemap.PsBlob.ReleaseAndGetAddressOf() ) )
        return false;

    rs.ValidateShaders( {
        { Tonemap.VsBlob.Get(), "Tonemap.hlsl:VSFullscreen", D3D12_SHADER_VISIBILITY_VERTEX },
        { Tonemap.PsBlob.Get(), "Tonemap.hlsl:PSTonemap",    D3D12_SHADER_VISIBILITY_PIXEL  },
    } );

    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = Tonemap.RootSig.Get();
    pso.VS = { Tonemap.VsBlob->GetBufferPointer(), Tonemap.VsBlob->GetBufferSize() };
    pso.PS = { Tonemap.PsBlob->GetBufferPointer(), Tonemap.PsBlob->GetBufferSize() };
    pso.InputLayout = { nullptr, 0 };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = DisplayFormat;   // resolves to the display target (swapchain, or m_HdrDisplay in HDR)
    pso.DSVFormat = DXGI_FORMAT_UNKNOWN;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso.DepthStencilState.DepthEnable = FALSE;
    pso.DepthStencilState.StencilEnable = FALSE;
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, Tonemap.PSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (tonemap)." );
        return false;
    }

    // Screenshot/thumbnail variant: always targets GetBackbufferData's BGRA8 capture texture. Aliases the
    // main PSO when they'd be the same object anyway.
    if ( DisplayFormat == kSdrBackBufferFormat ) {
        TonemapCapturePSO = Tonemap.PSO;
    } else {
        pso.RTVFormats[0] = kSdrBackBufferFormat;
        if ( FAILED( device->CreateGraphicsPipelineState( &pso, TonemapCapturePSO.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (tonemap capture variant)." );
            return false;
        }
    }
    return true;
}

bool D3D12PipelineState::CreateHdrEncode() {
    // Final ST.2084 scanout encode for the real-HDR path: reads the extended-sRGB FP16 display buffer (which by
    // then holds the tonemapped scene plus the 2D UI, SMAA/sharpen and the ImGui overlay) and writes the
    // PQ/Rec.2020 swapchain. Only called when the engine actually brought HDR output up; see
    // D3D12GraphicsEngine::EncodeHdrDisplayToBackBuffer. Fullscreen triangle, no IA, no depth, no blend.
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    D3D12RootLayout& rs = Layout( "HdrEncode" );
    // 0: b0 { SrcIndex, PaperWhiteNits, EncodeMode, pad }
    rs.AddConstants( 0, 4, D3D12_SHADER_VISIBILITY_PIXEL );
    // s0 point-clamp: this is a 1:1 fullscreen blit, so any filtering would only smear the image.
    D3D12_STATIC_SAMPLER_DESC pointClamp = D3D12RootLayout::SamplerLinear( 0, D3D12_SHADER_VISIBILITY_PIXEL );
    pointClamp.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    rs.AddStaticSampler( pointClamp );

    // DIRECTLY_INDEXED enables the SM6.6 ResourceDescriptorHeap[SrcIndex] fetch of the display buffer.
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                          | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    HdrEncode.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "HdrEncode.hlsl", "VSFullscreen", Shadermodel_VS, HdrEncode.VsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "HdrEncode.hlsl", "PSEncode", Shadermodel_PS, HdrEncode.PsBlob.ReleaseAndGetAddressOf() ) )
        return false;

    rs.ValidateShaders( {
        { HdrEncode.VsBlob.Get(), "HdrEncode.hlsl:VSFullscreen", D3D12_SHADER_VISIBILITY_VERTEX },
        { HdrEncode.PsBlob.Get(), "HdrEncode.hlsl:PSEncode",     D3D12_SHADER_VISIBILITY_PIXEL  },
    } );

    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = HdrEncode.RootSig.Get();
    pso.VS = { HdrEncode.VsBlob->GetBufferPointer(), HdrEncode.VsBlob->GetBufferSize() };
    pso.PS = { HdrEncode.PsBlob->GetBufferPointer(), HdrEncode.PsBlob->GetBufferSize() };
    pso.InputLayout = { nullptr, 0 };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = SwapchainFormat;   // the real swapchain, NOT DisplayFormat — this pass is the bridge
    pso.DSVFormat = DXGI_FORMAT_UNKNOWN;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso.DepthStencilState.DepthEnable = FALSE;
    pso.DepthStencilState.StencilEnable = FALSE;
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, HdrEncode.PSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (HDR scanout encode)." );
        return false;
    }
    return true;
}

bool D3D12PipelineState::CreateLumAdapt() {
    // Dynamic exposure: two independent compute pipelines. LumReduce (t0 scene-color descriptor table, u0
    // PartialSums root UAV) writes one {sum,count} per 16x16 group; LumAdapt (t0 PartialSums root SRV, u0
    // AdaptedLum root UAV) finishes the reduction and temporally adapts it. Both buffers are raw
    // StructuredBuffers, so — mirroring CreateLightCull's SB_Lights/RW_LightGrid pattern — they ride root
    // descriptors, not descriptor-table heap slots; only the scene-color Texture2D needs a table (it's not a
    // buffer, so it can't be a root SRV).
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    // --- LumReduce root sig: b0 4x32-bit consts, t0 SRV table (scene color), u0 UAV root descriptor ---
    D3D12RootLayout& reduceRs = Layout( "LumReduce" );
    reduceRs.AddConstants( 0, 8, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 LumReduceCB (+ folded bloom index/intensity)
    // RangeStatic: engine-owned scene-colour slot (see Tonemap), scene already final at this point.
    reduceRs.AddTable( D3D12RootLayout::SRVRange( 0, 1, 0, D3D12RootLayout::RangeStatic ), D3D12_SHADER_VISIBILITY_ALL );   // 1: t0 SceneHDR
    reduceRs.AddUAV( 0, D3D12_SHADER_VISIBILITY_ALL );            // 2: u0 PartialSums
    reduceRs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 0, D3D12_SHADER_VISIBILITY_ALL ) );   // s0: 4x4-block variant
    if ( !reduceRs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    LumReduce.RootSig = reduceRs.RootSig();

    if ( !m_Shaders->CompileFromFile( "CS_LumReduce.hlsl", "CSMain", Shadermodel_CS, LumReduce.CsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    reduceRs.ValidateShaders( { { LumReduce.CsBlob.Get(), "CS_LumReduce.hlsl:CSMain", D3D12_SHADER_VISIBILITY_ALL } } );
    {
        Rhi::ComputePipelineStateDesc pso = {};
        pso.pRootSignature = LumReduce.RootSig.Get();
        pso.CS = { LumReduce.CsBlob->GetBufferPointer(), LumReduce.CsBlob->GetBufferSize() };
        if ( FAILED( device->CreateComputePipelineState( &pso, LumReduce.PSO.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: CreateComputePipelineState failed (lum-reduce)." );
            return false;
        }
    }
    // 4x4 pixels per thread from four bilinear taps; optional, the per-pixel reduce stays the fallback.
    LumReduceBlock4.PSO.Reset();
    {
        static const D3D_SHADER_MACRO block4[] = { { "LUM_REDUCE_BLOCK4", "1" }, { nullptr, nullptr } };
        if ( m_Shaders->CompileFromFile( "CS_LumReduce.hlsl", "CSMain", Shadermodel_CS, LumReduceBlock4.CsBlob.ReleaseAndGetAddressOf(), block4 ) ) {
            reduceRs.ValidateShaders( { { LumReduceBlock4.CsBlob.Get(), "CS_LumReduce.hlsl:CSMain(BLOCK4)", D3D12_SHADER_VISIBILITY_ALL } } );
            Rhi::ComputePipelineStateDesc pso = {};
            pso.pRootSignature = LumReduce.RootSig.Get();
            pso.CS = { LumReduceBlock4.CsBlob->GetBufferPointer(), LumReduceBlock4.CsBlob->GetBufferSize() };
            if ( FAILED( device->CreateComputePipelineState( &pso, LumReduceBlock4.PSO.ReleaseAndGetAddressOf() ) ) )
                LumReduceBlock4.PSO.Reset();
        }
    }

    // --- LumAdapt root sig: b0 4x32-bit consts, t0 SRV root descriptor (PartialSums), u0 UAV root descriptor ---
    D3D12RootLayout& adaptRs = Layout( "LumAdapt" );
    adaptRs.AddConstants( 0, 4, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 LumAdaptCB
    // CS_LumReduce writes PartialSums immediately before this dispatch, so it stays volatile.
    adaptRs.AddSRV( 0, D3D12_SHADER_VISIBILITY_ALL );   // 1: t0 PartialSums
    adaptRs.AddUAV( 0, D3D12_SHADER_VISIBILITY_ALL );            // 2: u0 AdaptedLum
    if ( !adaptRs.Build( device ) )
        return false;
    LumAdapt.RootSig = adaptRs.RootSig();

    if ( !m_Shaders->CompileFromFile( "CS_LumAdapt.hlsl", "CSMain", Shadermodel_CS, LumAdapt.CsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    adaptRs.ValidateShaders( { { LumAdapt.CsBlob.Get(), "CS_LumAdapt.hlsl:CSMain", D3D12_SHADER_VISIBILITY_ALL } } );
    {
        Rhi::ComputePipelineStateDesc pso = {};
        pso.pRootSignature = LumAdapt.RootSig.Get();
        pso.CS = { LumAdapt.CsBlob->GetBufferPointer(), LumAdapt.CsBlob->GetBufferSize() };
        if ( FAILED( device->CreateComputePipelineState( &pso, LumAdapt.PSO.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: CreateComputePipelineState failed (lum-adapt)." );
            return false;
        }
    }
    return true;
}

bool D3D12PipelineState::CreateOcean() {
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    D3D12RootLayout& rs = Layout( "Ocean" );
    rs.AddConstants( 0, 32, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 OceanCB (pass constants + 8 bindless indices)
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;

    auto make = [&]( ComputePipeline& pipe, const char* entry, const D3D_SHADER_MACRO* defines ) {
        pipe.RootSig = rs.RootSig();
        if ( !m_Shaders->CompileFromFile( "Ocean.hlsl", entry, Shadermodel_CS, pipe.CsBlob.ReleaseAndGetAddressOf(), defines ) )
            return false;
        rs.ValidateShaders( { { pipe.CsBlob.Get(), "Ocean.hlsl", D3D12_SHADER_VISIBILITY_ALL } } );
        Rhi::ComputePipelineStateDesc pso = {};
        pso.pRootSignature = pipe.RootSig.Get();
        pso.CS = { pipe.CsBlob->GetBufferPointer(), pipe.CsBlob->GetBufferSize() };
        if ( FAILED( device->CreateComputePipelineState( &pso, pipe.PSO.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: CreateComputePipelineState failed (ocean {}).", entry );
            return false;
        }
        return true;
    };
    bool ok = make( Ocean.Spectrum, "CSSpectrum", nullptr ) && make( Ocean.Evolve, "CSEvolve", nullptr )
        && make( Ocean.Resolve, "CSResolve", nullptr ) && make( Ocean.Mip, "CSMip", nullptr );
    static const D3D_SHADER_MACRO d128[] = { { "OCEAN_N", "128" }, { "OCEAN_LOG2N", "7" }, { nullptr, nullptr } };
    static const D3D_SHADER_MACRO d256[] = { { "OCEAN_N", "256" }, { "OCEAN_LOG2N", "8" }, { nullptr, nullptr } };
    static const D3D_SHADER_MACRO d512[] = { { "OCEAN_N", "512" }, { "OCEAN_LOG2N", "9" }, { nullptr, nullptr } };
    ok = ok && make( Ocean.Fft[0], "CSFFT", d128 ) && make( Ocean.Fft[1], "CSFFT", d256 ) && make( Ocean.Fft[2], "CSFFT", d512 );
    return ok;
}

bool D3D12PipelineState::CreateWaterRipples() {
    Rhi::Device* device = m_Device;
    if ( !device ) return false;
    WaterRipples = {};
    D3D12RootLayout& rs = Layout( "WaterRipples" );
    rs.AddConstants( 0, 12, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 RippleCB (step constants + bindless indices)
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;

    auto make = [&]( ComputePipeline& pipe, const char* entry ) {
        pipe.RootSig = rs.RootSig();
        if ( !m_Shaders->CompileFromFile( "WaterRipples.hlsl", entry, Shadermodel_CS, pipe.CsBlob.ReleaseAndGetAddressOf() ) )
            return false;
        rs.ValidateShaders( { { pipe.CsBlob.Get(), "WaterRipples.hlsl", D3D12_SHADER_VISIBILITY_ALL } } );
        Rhi::ComputePipelineStateDesc pso = {};
        pso.pRootSignature = pipe.RootSig.Get();
        pso.CS = { pipe.CsBlob->GetBufferPointer(), pipe.CsBlob->GetBufferSize() };
        if ( FAILED( device->CreateComputePipelineState( &pso, pipe.PSO.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: CreateComputePipelineState failed (water ripples {}).", entry );
            pipe.PSO.Reset();
            return false;
        }
        return true;
    };
    return make( WaterRipples.Clear, "CSClear" ) && make( WaterRipples.Step, "CSStep" ) && make( WaterRipples.Slope, "CSSlope" );
}

bool D3D12PipelineState::CreateSnowTracks() {
    Rhi::Device* device = m_Device;
    if ( !device ) return false;
    SnowTracks = {};
    D3D12RootLayout& rs = Layout( "SnowTracks" );
    rs.AddConstants( 0, 32, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 SnowTracksCB (D3D12SnowTracks::Consts) (rects, counts, rain camera, bindless indices)
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;

    auto make = [&]( ComputePipeline& pipe, const char* entry ) {
        pipe.RootSig = rs.RootSig();
        if ( !m_Shaders->CompileFromFile( "SnowTracks.hlsl", entry, Shadermodel_CS, pipe.CsBlob.ReleaseAndGetAddressOf() ) )
            return false;
        rs.ValidateShaders( { { pipe.CsBlob.Get(), "SnowTracks.hlsl", D3D12_SHADER_VISIBILITY_ALL } } );
        Rhi::ComputePipelineStateDesc pso = {};
        pso.pRootSignature = pipe.RootSig.Get();
        pso.CS = { pipe.CsBlob->GetBufferPointer(), pipe.CsBlob->GetBufferSize() };
        if ( FAILED( device->CreateComputePipelineState( &pso, pipe.PSO.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: CreateComputePipelineState failed (snow tracks {}).", entry );
            pipe.PSO.Reset();
            return false;
        }
        return true;
    };
    return make( SnowTracks.ClearRect, "CSClearRect" ) && make( SnowTracks.Rebase, "CSRebase" )
        && make( SnowTracks.Stamp, "CSStamp" ) && make( SnowTracks.Probe, "CSProbe" );
}

bool D3D12PipelineState::CreateSsrGate() {
    Rhi::Device* device = m_Device;
    if ( !device ) return false;
    SsrGate = {};
    D3D12RootLayout& rs = Layout( "SsrGate" );
    rs.AddConstants( 0, 8, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 SsrGateCB
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    SsrGate.RootSig = rs.RootSig();

    auto make = [&]( const char* entry, Microsoft::WRL::ComPtr<Rhi::PipelineState>& out ) -> bool {
        Microsoft::WRL::ComPtr<ID3DBlob> cs;
        if ( !m_Shaders->CompileFromFile( "SsrGate.hlsl", entry, Shadermodel_CS, cs.ReleaseAndGetAddressOf() ) ) return false;
        const std::string name = std::string( "SsrGate.hlsl:" ) + entry;
        rs.ValidateShaders( { { cs.Get(), name.c_str(), D3D12_SHADER_VISIBILITY_ALL } } );
        Rhi::ComputePipelineStateDesc pso = {};
        pso.pRootSignature = SsrGate.RootSig.Get();
        pso.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
        return SUCCEEDED( device->CreateComputePipelineState( &pso, out.ReleaseAndGetAddressOf() ) );
        };
    if ( !make( "CSBegin", SsrGate.BeginPSO ) || !make( "CSArgs", SsrGate.ArgsPSO ) || !make( "CSCopy", SsrGate.CopyPSO ) ) {
        SsrGate = {};
        return false;
    }
    return true;
}

bool D3D12PipelineState::CreateSspr() {
    Rhi::Device* device = m_Device;
    if ( !device ) return false;
    Sspr = {};
    D3D12RootLayout& rs = Layout( "Sspr" );
    rs.AddConstants( 0, 24, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 SsprCB
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    Sspr.RootSig = rs.RootSig();

    auto make = [&]( const char* entry, Microsoft::WRL::ComPtr<Rhi::PipelineState>& out ) -> bool {
        Microsoft::WRL::ComPtr<ID3DBlob> cs;
        if ( !m_Shaders->CompileFromFile( "Sspr.hlsl", entry, Shadermodel_CS, cs.ReleaseAndGetAddressOf() ) ) return false;
        const std::string name = std::string( "Sspr.hlsl:" ) + entry;
        rs.ValidateShaders( { { cs.Get(), name.c_str(), D3D12_SHADER_VISIBILITY_ALL } } );
        Rhi::ComputePipelineStateDesc pso = {};
        pso.pRootSignature = Sspr.RootSig.Get();
        pso.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
        return SUCCEEDED( device->CreateComputePipelineState( &pso, out.ReleaseAndGetAddressOf() ) );
        };
    if ( !make( "CSClear", Sspr.ClearPSO ) || !make( "CSProject", Sspr.ProjectPSO ) || !make( "CSResolve", Sspr.ResolvePSO )
        || !make( "CSDownsample", Sspr.DownsamplePSO ) ) {
        Sspr = {};
        return false;
    }
    return true;
}

bool D3D12PipelineState::CreateWaterSkyAverage() {
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    D3D12RootLayout& rs = Layout( "WaterSkyAverage" );
    rs.AddConstants( 0, 8, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 WaterSkyAverageCB
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    WaterSkyAverage.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "WaterSkyAverage.hlsl", "CSMain", Shadermodel_CS, WaterSkyAverage.CsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    rs.ValidateShaders( { { WaterSkyAverage.CsBlob.Get(), "WaterSkyAverage.hlsl:CSMain", D3D12_SHADER_VISIBILITY_ALL } } );

    Rhi::ComputePipelineStateDesc pso = {};
    pso.pRootSignature = WaterSkyAverage.RootSig.Get();
    pso.CS = { WaterSkyAverage.CsBlob->GetBufferPointer(), WaterSkyAverage.CsBlob->GetBufferSize() };
    if ( FAILED( device->CreateComputePipelineState( &pso, WaterSkyAverage.PSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateComputePipelineState failed (water sky average)." );
        return false;
    }
    return true;
}

namespace {
    /** b0 pass CB, b1 ShadowCB, then the ray-traced scene (include/RtScene.hlsl) at t0-t12; see D3D12RayTracing::Impl::BindScene. */
    void AddRtSceneParams( D3D12RootLayout& rs ) {
        rs.AddCBV( 0, D3D12_SHADER_VISIBILITY_ALL );
        rs.AddCBV( 1, D3D12_SHADER_VISIBILITY_ALL );
        rs.AddSRV( 0, D3D12_SHADER_VISIBILITY_ALL );    // 2: t0 TLAS
        rs.AddSRV( 1, D3D12_SHADER_VISIBILITY_ALL );    // 3: t1 geometry records
        rs.AddSRV( 2, D3D12_SHADER_VISIBILITY_ALL );    // 4: t2 instance data
        rs.AddSRV( 3, D3D12_SHADER_VISIBILITY_ALL );    // 5: t3 world geometry table
        rs.AddSRV( 4, D3D12_SHADER_VISIBILITY_ALL );    // 6: t4 world materials
        rs.AddSRV( 5, D3D12_SHADER_VISIBILITY_ALL );    // 7: t5 world VB
        rs.AddSRV( 6, D3D12_SHADER_VISIBILITY_ALL );    // 8: t6 world IB
        rs.AddSRV( 7, D3D12_SHADER_VISIBILITY_ALL );    // 9: t7 VOB arena VB
        rs.AddSRV( 8, D3D12_SHADER_VISIBILITY_ALL );    // 10: t8 VOB arena IB
        rs.AddSRV( 9, D3D12_SHADER_VISIBILITY_ALL );    // 11: t9 attachment arena VB
        rs.AddSRV( 10, D3D12_SHADER_VISIBILITY_ALL );   // 12: t10 attachment arena IB
        rs.AddSRV( 11, D3D12_SHADER_VISIBILITY_ALL );   // 13: t11 posed skinning stream
        rs.AddSRV( 12, D3D12_SHADER_VISIBILITY_ALL );   // 14: t12 skeletal arena IB
        rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 0, D3D12_SHADER_VISIBILITY_ALL, D3D12_TEXTURE_ADDRESS_MODE_WRAP ) );
    }
}

bool D3D12PipelineState::CreateRtShadows() {
    Rhi::Device* device = m_Device;
    if ( !device || !device->GetCaps().RayQuery ) return true;   // nothing to build; RtShadows.PSO stays null

    // The scene, the frame's lights and light grid, the counters; the depth input and the mask UAV are bindless
    D3D12RootLayout& rs = Layout( "RtShadows" );
    AddRtSceneParams( rs );
    rs.AddSRV( 13, D3D12_SHADER_VISIBILITY_ALL );   // 15: t13 lights
    rs.AddSRV( 14, D3D12_SHADER_VISIBILITY_ALL );   // 16: t14 light grid
    rs.AddUAV( 0, D3D12_SHADER_VISIBILITY_ALL );    // 17: u0 overflow counters
    rs.AddUAV( 1, D3D12_SHADER_VISIBILITY_ALL );    // 18: u1 per-cluster slot table (filtered point lights)
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    RtShadows.RootSig = rs.RootSig();
    RtShadowFilter.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "RtShadows.hlsl", "CSMain", Shadermodel_CS, RtShadows.CsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    rs.ValidateShaders( { { RtShadows.CsBlob.Get(), "RtShadows.hlsl:CSMain", D3D12_SHADER_VISIBILITY_ALL } } );

    Rhi::ComputePipelineStateDesc pso = {};
    pso.pRootSignature = RtShadows.RootSig.Get();
    pso.CS = { RtShadows.CsBlob->GetBufferPointer(), RtShadows.CsBlob->GetBufferSize() };
    if ( FAILED( device->CreateComputePipelineState( &pso, RtShadows.PSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateComputePipelineState failed (ray-traced shadows)." );
        return false;
    }

    // Optional: without it the "Smooth" modes trace like "Hard"
    RtShadowFilter.PSO.Reset();
    if ( m_Shaders->CompileFromFile( "RtShadows.hlsl", "CSFilter", Shadermodel_CS, RtShadowFilter.CsBlob.ReleaseAndGetAddressOf() ) ) {
        rs.ValidateShaders( { { RtShadowFilter.CsBlob.Get(), "RtShadows.hlsl:CSFilter", D3D12_SHADER_VISIBILITY_ALL } } );
        pso.CS = { RtShadowFilter.CsBlob->GetBufferPointer(), RtShadowFilter.CsBlob->GetBufferSize() };
        if ( FAILED( device->CreateComputePipelineState( &pso, RtShadowFilter.PSO.ReleaseAndGetAddressOf() ) ) )
            Logging::Wrn( "D3D12: CreateComputePipelineState failed (ray-traced shadow filter); smooth shadows trace hard." );
    } else {
        Logging::Wrn( "D3D12: RtShadows.hlsl:CSFilter failed to compile; smooth shadows trace hard." );
    }
    return true;
}

bool D3D12PipelineState::CreateRtScene() {
    Rhi::Device* device = m_Device;
    RtSceneClear = RtSceneInstances = RtSceneTail = {};
    if ( !device || !device->GetCaps().RayQuery ) return true;   // nothing to build; the RT scene collects on the CPU

    D3D12RootLayout& rs = Layout( "RtScene" );
    rs.AddConstants( 0, 12, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 RtSceneCB
    for ( UINT t = 0; t < 4; ++t )                            // 1-4: t0 Visuals, t1 Table, t2 Templates, t3 VisualRts
        rs.AddSRV( t, D3D12_SHADER_VISIBILITY_ALL );
    for ( UINT u = 0; u < 4; ++u )                            // 5-8: u0 InstanceDescs, u1 Instances, u2 Geoms, u3 Feedback
        rs.AddUAV( u, D3D12_SHADER_VISIBILITY_ALL );
    if ( !rs.Build( device ) ) return false;

    for ( auto [pipe, entry] : { std::pair{ &RtSceneClear, "CSClear" }, std::pair{ &RtSceneInstances, "CSInstances" },
              std::pair{ &RtSceneTail, "CSTail" } } ) {
        pipe->RootSig = rs.RootSig();
        if ( !m_Shaders->CompileFromFile( "RtSceneInstances.hlsl", entry, Shadermodel_CS, pipe->CsBlob.ReleaseAndGetAddressOf() ) ) {
            RtSceneClear = RtSceneInstances = RtSceneTail = {};
            return false;
        }
        rs.ValidateShaders( { { pipe->CsBlob.Get(), entry, D3D12_SHADER_VISIBILITY_ALL } } );
        Rhi::ComputePipelineStateDesc pso = {};
        pso.pRootSignature = pipe->RootSig.Get();
        pso.CS = { pipe->CsBlob->GetBufferPointer(), pipe->CsBlob->GetBufferSize() };
        if ( FAILED( device->CreateComputePipelineState( &pso, pipe->PSO.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: CreateComputePipelineState failed (RT scene, {}).", entry );
            RtSceneClear = RtSceneInstances = RtSceneTail = {};
            return false;
        }
    }
    return true;
}

bool D3D12PipelineState::CreateWaterRT() {
    Rhi::Device* device = m_Device;
    if ( !device || !device->GetCaps().RayQuery ) return true;   // nothing to build; WaterRT.PSO stays null

    // Root descriptors only; textures and the two output UAVs are bindless
    D3D12RootLayout& rs = Layout( "WaterRT" );
    AddRtSceneParams( rs );
    rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 1, D3D12_SHADER_VISIBILITY_ALL ) );
    // s2: wave distortion with explicit footprint gradients, no global mip bias
    D3D12_STATIC_SAMPLER_DESC waveSampler = D3D12RootLayout::SamplerAniso( 2, D3D12_SHADER_VISIBILITY_ALL, 16, D3D12_TEXTURE_ADDRESS_MODE_WRAP );
    waveSampler.MipLODBias = 0.0f;
    rs.AddStaticSampler( waveSampler );
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    WaterRT.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "WaterRT.hlsl", "CSMain", Shadermodel_CS, WaterRT.CsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    rs.ValidateShaders( { { WaterRT.CsBlob.Get(), "WaterRT.hlsl:CSMain", D3D12_SHADER_VISIBILITY_ALL } } );

    Rhi::ComputePipelineStateDesc pso = {};
    pso.pRootSignature = WaterRT.RootSig.Get();
    pso.CS = { WaterRT.CsBlob->GetBufferPointer(), WaterRT.CsBlob->GetBufferSize() };
    if ( FAILED( device->CreateComputePipelineState( &pso, WaterRT.PSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateComputePipelineState failed (water ray tracing)." );
        return false;
    }
    return true;
}

bool D3D12PipelineState::CreateWater() {
    Rhi::Device* device = m_Device;

    // Root signature: b0 ViewProj (16 consts, VS), t0 diffuse SRV table (PS — rebound per texture batch),
    // b2 the water/refraction CB (root CBV; VS reads the scroll time + view matrix, PS reads everything
    // else), b1 the atmosphere CB (root CBV, PS — ApplyAtmosphericScatteringGround).
    //
    // The refraction/reflection inputs (scene copy, depth copy, distortion, reflection cube) are NOT in the
    // table: they are fetched bindlessly out of the shared SRV heap by index from the water CB, hence the
    // CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED flag. That keeps this root signature small while the D3D11
    // equivalent needs five fixed t-slots, and avoids having to build a heap-contiguous descriptor run for
    // resources that live in unrelated slots.
    D3D12RootLayout& rs = Layout( "Water" );
    rs.AddConstants( 0, 16, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 ViewProj (the ocean's domain shader transforms too)
    rs.AddTable( D3D12RootLayout::SRVRange( 0 ), D3D12_SHADER_VISIBILITY_PIXEL );   // 1: t0 diffuse
    // 2: b2 WaterCB (projection/view/params/bindless indices). Both CBs are per-frame ring writes that
    // DrawWaterSurfaces completes before it binds them, and no later pass rewrites them this frame.
    rs.AddCBV( 2, D3D12_SHADER_VISIBILITY_ALL, 0, D3D12RootLayout::RootDataStatic );
    rs.AddCBV( 1, D3D12_SHADER_VISIBILITY_PIXEL, 0, D3D12RootLayout::RootDataStatic );   // 3: b1 AtmosphereConstantBuffer
    rs.AddPerDrawConstants( GdLayout_Water::BATCH, D3D12_SHADER_VISIBILITY_PIXEL );   // 4: b3 IsOcean, per texture batch
    // 5: b9 WorldPullCB { world VB heap index }, A/B-only (include/WorldVertexPull.hlsl)
    Water.PullRootParam = rs.AddConstants( 9, 2, D3D12_SHADER_VISIBILITY_VERTEX );

    // s0 — diffuse + the world-space distortion lookups.
    rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 0, D3D12_SHADER_VISIBILITY_ALL,   // the ocean's domain shader samples the FFT
        D3D12_TEXTURE_ADDRESS_MODE_WRAP ) );
    // s1: screen-space fetches (scene copy / depth copy). CLAMP, not WRAP — a distorted UV that walks a
    // texel past the viewport edge must repeat the border pixel, not wrap around to the opposite side of
    // the screen (which shows up as a bright seam along the water's screen-edge silhouette).
    rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 1, D3D12_SHADER_VISIBILITY_ALL ) );   // the ocean's domain shader reads the shore field through it

    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                          | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    Water.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "Water.hlsl", "VSMain", Shadermodel_VS, Water.VsBlob.ReleaseAndGetAddressOf() ) ) {
            return false;
    }
    if ( !m_Shaders->CompileFromFile( "Water.hlsl", "PSMain", Shadermodel_PS, Water.PsBlob.ReleaseAndGetAddressOf() ) ) {
            return false;
    }

    if ( !m_Shaders->CompileFromFile( "Water.hlsl", "VSMain", Shadermodel_VS, Water.VsBlobPull.ReleaseAndGetAddressOf(), kVertexPullDefines ) )
        VertexPullFailed = true;

    rs.ValidateShaders( {
        { Water.VsBlobPull.Get(), "Water.hlsl:VSMain[pull]", D3D12_SHADER_VISIBILITY_VERTEX },
        { Water.VsBlob.Get(), "Water.hlsl:VSMain", D3D12_SHADER_VISIBILITY_VERTEX },
        { Water.PsBlob.Get(), "Water.hlsl:PSMain", D3D12_SHADER_VISIBILITY_PIXEL  },
    } );

    // Same packed 36-byte ExVertexStructGPU as the world mesh; here TexCoord2 (@28, half2) is the water
    // UV-scroll delta (bound as TEXCOORD1), and DIFFUSE (@32) is the baked vertex tint. NORMAL (@12,
    // octahedral) feeds the PS's waterfall test — near-vertical water surfaces suppress their reflection.
    const D3D12_INPUT_ELEMENT_DESC layout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "NORMAL",   0, DXGI_FORMAT_R16G16_SNORM,    0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },  // octahedral, world-space
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 20, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 1, DXGI_FORMAT_R16G16_FLOAT,    0, 28, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "DIFFUSE",  0, DXGI_FORMAT_R8G8B8A8_UNORM,  0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };

    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = Water.RootSig.Get();
    pso.VS = { Water.VsBlob->GetBufferPointer(), Water.VsBlob->GetBufferSize() };
    pso.PS = { Water.PsBlob->GetBufferPointer(), Water.PsBlob->GetBufferSize() };
    pso.InputLayout = { layout, _countof( layout ) };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = kSceneColorFormat;
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;

    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    // Back-face culling, matching D3D11: DrawWaterSurfaces calls SetDefaultStates(), and the rasterizer
    // default is CM_CULL_BACK (GothicRasterizerStateInfo::SetDefault) — same cull the opaque world pass uses,
    // and water lives in the same wrapped world mesh with the same winding. This was CULL_NONE, which drew
    // both sides of every water polygon: harmless-looking while water never wrote depth (the extra layer just
    // blended twice), but once the Z-prepass below writes depth the duplicate/back-facing layers fight with
    // the front ones and read as flickering stacked water textures.
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    pso.RasterizerState.DepthClipEnable = TRUE;

    // NO blending — this is an OPAQUE draw, matching D3D11: DrawWaterSurfaces calls SetDefaultStates() and
    // GothicBlendStateInfo::SetDefault() leaves BlendEnabled = false. The water's see-through appearance is
    // composited inside the pixel shader from a copy of the finished scene (refraction), not by the blender.
    // The old SRC_ALPHA/INV_SRC_ALPHA blend with a constant 0.7 alpha is exactly what made D3D12 water read
    // as a solid tinted sheet: a flat texture lerped over the scene can't darken with depth, refract, or
    // reflect.
    D3D12_RENDER_TARGET_BLEND_DESC& rt = pso.BlendState.RenderTarget[0];
    rt.BlendEnable = FALSE;
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    // Reversed-Z: test GREATER_EQUAL, but DO NOT write depth — transparent water must not occlude, and
    // overlapping water blends painter-style over whatever opaque depth is already there.
    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    pso.DepthStencilState.StencilEnable = FALSE;

    if ( FAILED( device->CreateGraphicsPipelineState( &pso, Water.PSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (water)." );
        return false;
    }
    CreatePullTwin( pso, Water.VsBlobPull.Get(), Water.PSOPull.ReleaseAndGetAddressOf(), "water" );
    const Rhi::GraphicsPipelineStateDesc colorDesc = pso;

    // Water depth-only prepass PSO (mirrors D3D11's DrawWaterSurfaces Z-prepass). Everything about the color
    // PSO above is kept — same root sig, same input layout, and critically the **same VS blob** — so the depth
    // it lays down is bit-identical to what the color pass rasterizes (see Water.hlsl's PSDepth comment: a
    // separate position-only VS is only algebraically equal and ULP disagreements show up as z-fighting on
    // Gothic's coplanar water surfaces). Only the PS (writes nothing), the color write mask and the depth-write
    // mask differ. Cull mode is inherited from the color PSO, so the depth silhouette is exactly the shape that
    // later blends on top.
    if ( !m_Shaders->CompileFromFile( "Water.hlsl", "PSDepth", Shadermodel_PS, Water.DepthPrepassPsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }

    pso.PS = { Water.DepthPrepassPsBlob->GetBufferPointer(), Water.DepthPrepassPsBlob->GetBufferSize() };
    // Keep NumRenderTargets=1/kSceneColorFormat (the scene-color RTV stays bound through this pass, same as
    // the world/VOB depth prepass) but mask off every color write.
    pso.BlendState.RenderTarget[0] = {};
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = 0;   // DEPTH ONLY
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;

    if ( FAILED( device->CreateGraphicsPipelineState( &pso, Water.DepthPrepassPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (water depth prepass)." );
        return false;
    }
    CreatePullTwin( pso, Water.VsBlobPull.Get(), Water.DepthPrepassPSOPull.ReleaseAndGetAddressOf(), "water prepass" );

    // Visibility twins (PSVisible, depth test only). A failure only costs the GPU water test.
    Water.VisPSO.Reset(); Water.VisPSOPull.Reset(); Water.OceanVisPSO.Reset(); Water.OceanVisPSOPull.Reset();
    Water.TessVisPSO.Reset(); Water.TessVisPSOPull.Reset();
    if ( !m_Shaders->CompileFromFile( "Water.hlsl", "PSVisible", Shadermodel_PS, Water.VisiblePsBlob.ReleaseAndGetAddressOf() ) )
        Water.VisiblePsBlob.Reset();
    // Builds the visibility twin of prepass desc `d` (and of its pulled twin when `pullVs` is set).
    auto buildVis = [&]( Rhi::GraphicsPipelineStateDesc d, ID3DBlob* pullVs, Microsoft::WRL::ComPtr<Rhi::PipelineState>& vis,
                         Microsoft::WRL::ComPtr<Rhi::PipelineState>& visPull ) {
        if ( !Water.VisiblePsBlob ) return;
        d.PS = { Water.VisiblePsBlob->GetBufferPointer(), Water.VisiblePsBlob->GetBufferSize() };
        d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        if ( FAILED( device->CreateGraphicsPipelineState( &d, vis.ReleaseAndGetAddressOf() ) ) ) { vis.Reset(); return; }
        if ( pullVs ) {
            d.InputLayout = { nullptr, 0 };
            d.VS = { pullVs->GetBufferPointer(), pullVs->GetBufferSize() };
            if ( FAILED( device->CreateGraphicsPipelineState( &d, visPull.ReleaseAndGetAddressOf() ) ) ) visPull.Reset();
        }
        };
    buildVis( pso, Water.DepthPrepassPSOPull ? Water.VsBlobPull.Get() : nullptr, Water.VisPSO, Water.VisPSOPull );

    // Simulated ocean variants (optional): the same state, tessellated
    Water.OceanPSO.Reset();
    Water.OceanDepthPrepassPSO.Reset();
    Water.OceanPSOPull.Reset();
    Water.OceanDepthPrepassPSOPull.Reset();
    Water.TessPSO.Reset();
    Water.TessDepthPrepassPSO.Reset();
    Water.TessPSOPull.Reset();
    Water.TessDepthPrepassPSOPull.Reset();
    if ( device->GetCaps().Tessellation
        && m_Shaders->CompileFromFile( "Water.hlsl", "VSOcean", Shadermodel_VS, Water.OceanVsBlob.ReleaseAndGetAddressOf() ) ) {
        const bool pullVs = m_Shaders->CompileFromFile( "Water.hlsl", "VSOcean", Shadermodel_VS, Water.OceanVsBlobPull.ReleaseAndGetAddressOf(), kVertexPullDefines );
        if ( !pullVs ) VertexPullFailed = true;
        rs.ValidateShaders( { { Water.OceanVsBlob.Get(), "Water.hlsl:VSOcean", D3D12_SHADER_VISIBILITY_VERTEX } } );

        // Colour + depth-prepass PSOs (and pull twins) for one HS/DS pair over the shared VSOcean control points
        auto buildTess = [&]( Microsoft::WRL::ComPtr<ID3DBlob>& hs, Microsoft::WRL::ComPtr<ID3DBlob>& ds,
                              Microsoft::WRL::ComPtr<Rhi::PipelineState>& color, Microsoft::WRL::ComPtr<Rhi::PipelineState>& depth,
                              Microsoft::WRL::ComPtr<Rhi::PipelineState>& colorPull, Microsoft::WRL::ComPtr<Rhi::PipelineState>& depthPull,
                              Microsoft::WRL::ComPtr<Rhi::PipelineState>& vis, Microsoft::WRL::ComPtr<Rhi::PipelineState>& visPull, const char* what ) {
            rs.ValidateShaders( {
                { hs.Get(), "Water.hlsl:HS", D3D12_SHADER_VISIBILITY_HULL },
                { ds.Get(), "Water.hlsl:DS", D3D12_SHADER_VISIBILITY_DOMAIN },
            } );
            Rhi::GraphicsPipelineStateDesc od = colorDesc;
            od.VS = { Water.OceanVsBlob->GetBufferPointer(), Water.OceanVsBlob->GetBufferSize() };
            od.HS = { hs->GetBufferPointer(), hs->GetBufferSize() };
            od.DS = { ds->GetBufferPointer(), ds->GetBufferSize() };
            od.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
            bool ok = SUCCEEDED( device->CreateGraphicsPipelineState( &od, color.ReleaseAndGetAddressOf() ) );
            od.PS = { Water.DepthPrepassPsBlob->GetBufferPointer(), Water.DepthPrepassPsBlob->GetBufferSize() };
            od.BlendState.RenderTarget[0] = {};
            od.BlendState.RenderTarget[0].RenderTargetWriteMask = 0;
            od.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            ok = ok && SUCCEEDED( device->CreateGraphicsPipelineState( &od, depth.ReleaseAndGetAddressOf() ) );
            if ( !ok ) {
                Logging::Wrn( "D3D12: tessellated {} pipelines failed; the surface keeps the vertex waves.", what );
                color.Reset();
                depth.Reset();
                return;
            }
            // od still holds the prepass state; the color twin restores PS/blend/depth from colorDesc.
            CreatePullTwin( od, pullVs ? Water.OceanVsBlobPull.Get() : nullptr, depthPull.ReleaseAndGetAddressOf(), what );
            buildVis( od, depthPull && pullVs ? Water.OceanVsBlobPull.Get() : nullptr, vis, visPull );
            od.PS = colorDesc.PS;
            od.BlendState = colorDesc.BlendState;
            od.DepthStencilState = colorDesc.DepthStencilState;
            CreatePullTwin( od, pullVs ? Water.OceanVsBlobPull.Get() : nullptr, colorPull.ReleaseAndGetAddressOf(), what );
        };
        if ( m_Shaders->CompileFromFile( "Water.hlsl", "HSOcean", Shadermodel_HS, Water.OceanHsBlob.ReleaseAndGetAddressOf() )
            && m_Shaders->CompileFromFile( "Water.hlsl", "DSOcean", Shadermodel_DS, Water.OceanDsBlob.ReleaseAndGetAddressOf() ) )
            buildTess( Water.OceanHsBlob, Water.OceanDsBlob, Water.OceanPSO, Water.OceanDepthPrepassPSO,
                Water.OceanPSOPull, Water.OceanDepthPrepassPSOPull, Water.OceanVisPSO, Water.OceanVisPSOPull, "ocean" );
        if ( m_Shaders->CompileFromFile( "Water.hlsl", "HSWater", Shadermodel_HS, Water.TessHsBlob.ReleaseAndGetAddressOf() )
            && m_Shaders->CompileFromFile( "Water.hlsl", "DSWater", Shadermodel_DS, Water.TessDsBlob.ReleaseAndGetAddressOf() ) )
            buildTess( Water.TessHsBlob, Water.TessDsBlob, Water.TessPSO, Water.TessDepthPrepassPSO,
                Water.TessPSOPull, Water.TessDepthPrepassPSOPull, Water.TessVisPSO, Water.TessVisPSOPull, "wave water" );
    }
    return true;
}

bool D3D12PipelineState::CreateLightCull() {
    // CLUSTERED Forward+ light-culling compute pipeline (P2.14; tiled P2.9b-2 predecessor). One GLOBAL compute
    // root signature + PSO, created once. b0 = cull constants (8 root 32-bit values); t0 = the point-light
    // StructuredBuffer as a root SRV (same UPLOAD buffer the world PS reads); u0 = the per-cluster 64-bit mask
    // DEFAULT-heap UAV as a root UAV (RWStructuredBuffer is valid as a root UAV; stride comes from the HLSL
    // declaration). Cluster Z bounds are now analytic (log-distributed over CullCB's NearZ/FarZ), not derived
    // from the depth prepass, so this pass no longer touches the depth buffer at all — no t1 DepthTex table,
    // no depth-buffer barrier round-trip in DispatchLightCulling, and no ordering dependency on the prepass.
    Rhi::Device* device = m_Device;

    D3D12RootLayout& rs = Layout( "LightCull" );
    // 0: b0 CullCB — ProjScale(2) + ScreenDim(2) + TotalLights + NumTilesX + NearZ + FarZ
    rs.AddConstants( 0, 8, D3D12_SHADER_VISIBILITY_ALL );
    // t0: the same per-frame light buffer the lit passes read, filled by BuildFrameLightBuffer long
    // before this dispatch — final from the bind. u0 is GPU-written and stays volatile by construction.
    rs.AddSRV( 0, D3D12_SHADER_VISIBILITY_ALL, 0, D3D12RootLayout::RootDataStatic );   // 1: t0 SB_Lights
    rs.AddUAV( 0, D3D12_SHADER_VISIBILITY_ALL );   // 2: u0 RW_LightGrid (per-cluster 64-bit mask)

    if ( !rs.Build( device ) )   // compute: no IA input layout
        return false;
    LightCull.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "LightCull.hlsl", "CSMain", Shadermodel_CS, LightCull.CsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }

    rs.ValidateShaders( { { LightCull.CsBlob.Get(), "LightCull.hlsl:CSMain", D3D12_SHADER_VISIBILITY_ALL } } );

    Rhi::ComputePipelineStateDesc pso = {};
    pso.pRootSignature = LightCull.RootSig.Get();
    pso.CS = { LightCull.CsBlob->GetBufferPointer(), LightCull.CsBlob->GetBufferSize() };
    if ( FAILED( device->CreateComputePipelineState( &pso, LightCull.PSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateComputePipelineState failed (light cull)." );
        return false;
    }
    return true;
}

bool D3D12PipelineState::CreateAdvanceRain() {
    // Rain/snow particle advance compute (D3D12 rain parity, step 1). Same shape as CreateLightCull:
    // b0 = AdvanceRainConstantBuffer as 16 root 32-bit values (3+1 + 3+1 + 1+3 + 1+3 floats), t0 = the
    // immutable per-particle StructuredBuffer as a root SRV, u0 = the dynamic {position,velocity}
    // StructuredBuffer as a root UAV — both plain/structured buffers, so neither needs a descriptor-heap
    // slot (only Texture2D-shaped resources need the heap-table path CreateLightCull's t1 depth SRV uses).
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    D3D12RootLayout& rs = Layout( "AdvanceRain" );
    rs.AddConstants( 0, 16, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 AdvanceRainCB
    // t0 is the immutable per-particle static seed buffer, uploaded once at rain init.
    rs.AddSRV( 0, D3D12_SHADER_VISIBILITY_ALL, 0, D3D12RootLayout::RootDataStatic );   // 1: t0 StaticData
    rs.AddUAV( 0, D3D12_SHADER_VISIBILITY_ALL );             // 2: u0 DynamicData

    if ( !rs.Build( device ) )   // compute: no IA input layout
        return false;
    AdvanceRain.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "AdvanceRain.hlsl", "CSMain", Shadermodel_CS, AdvanceRain.CsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }

    rs.ValidateShaders( { { AdvanceRain.CsBlob.Get(), "AdvanceRain.hlsl:CSMain", D3D12_SHADER_VISIBILITY_ALL } } );

    Rhi::ComputePipelineStateDesc pso = {};
    pso.pRootSignature = AdvanceRain.RootSig.Get();
    pso.CS = { AdvanceRain.CsBlob->GetBufferPointer(), AdvanceRain.CsBlob->GetBufferSize() };
    if ( FAILED( device->CreateComputePipelineState( &pso, AdvanceRain.PSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateComputePipelineState failed (advance rain)." );
        return false;
    }
    return true;
}

bool D3D12PipelineState::CreateRainDraw() {
    // Rain/snow billboard draw. No input-assembler layout at all — the VS reads both particle buffers
    // as StructuredBuffers via root SRV, indexed by SV_InstanceID (see Shaders/D3D12/Rain.hlsl).
    // CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED is set because the PS reads the active rain/snow Texture2DArray
    // bindlessly (ResourceDescriptorHeap[TexArrayIndex]) — the array choice is a per-draw root const.
    // b0/b1/b3 are root CBVs into m_RainDrawCB: as VS root constants next to an ALL-visible one, NVIDIA's VS
    // read b1 from b3's data. The PS reads the same RainInfoCB data at b4, a CBV of its own for the same reason
    // (at b1 it would make Vulkan's one binding 1 fed from two parameters).
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    D3D12RootLayout& rs = Layout( "RainDraw" );
    rs.AddCBV( 0, D3D12_SHADER_VISIBILITY_VERTEX, 0, D3D12RootLayout::RootDataStatic );   // 0: b0 ViewProjCB
    rs.AddCBV( 1, D3D12_SHADER_VISIBILITY_VERTEX, 0, D3D12RootLayout::RootDataStatic );   // 1: b1 RainInfoCB (VS)
    // t0 is rewritten by AdvanceRain's compute pass in this list, so volatile; t1 is the immutable seed buffer.
    rs.AddSRV( 0, D3D12_SHADER_VISIBILITY_VERTEX );   // 2: t0 DynamicData
    rs.AddSRV( 1, D3D12_SHADER_VISIBILITY_VERTEX, 0, D3D12RootLayout::RootDataStatic );   // 3: t1 StaticData
    rs.AddConstants( 2, 2, D3D12_SHADER_VISIBILITY_PIXEL );     // 4: b2 RainTexCB
    rs.AddCBV( 3, D3D12_SHADER_VISIBILITY_VERTEX, 0, D3D12RootLayout::RootDataStatic );   // 5: b3 RainShadowCB (IsWet)
    rs.AddCBV( 4, D3D12_SHADER_VISIBILITY_PIXEL, 0, D3D12RootLayout::RootDataStatic );    // 6: b4 RainInfoPsCB (b1's data)

    rs.AddStaticSampler( D3D12RootLayout::SamplerAniso( 0, D3D12_SHADER_VISIBILITY_PIXEL, 4 ) );   // s0 rain/snow texture array
    // s1: rain shadowmap comparison sampler — matches D3D11's m_RainDropShadowSamplerState (WRAP, LESS_EQUAL).
    D3D12_STATIC_SAMPLER_DESC rainShadowSampler =
        D3D12RootLayout::SamplerComparison( 1, D3D12_SHADER_VISIBILITY_VERTEX );
    rainShadowSampler.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR;
    rainShadowSampler.AddressU = rainShadowSampler.AddressV = rainShadowSampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    rs.AddStaticSampler( rainShadowSampler );

    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
        | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    RainDraw.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "Rain.hlsl", "VSMain", Shadermodel_VS, RainDraw.VsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }
    if ( !m_Shaders->CompileFromFile( "Rain.hlsl", "PSMain", Shadermodel_PS, RainDraw.PsBlob.ReleaseAndGetAddressOf() ) ) {
        return false;
    }

    rs.ValidateShaders( {
        { RainDraw.VsBlob.Get(), "Rain.hlsl:VSMain", D3D12_SHADER_VISIBILITY_VERTEX },
        { RainDraw.PsBlob.Get(), "Rain.hlsl:PSMain", D3D12_SHADER_VISIBILITY_PIXEL  },
    } );

    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = RainDraw.RootSig.Get();
    pso.VS = { RainDraw.VsBlob->GetBufferPointer(), RainDraw.VsBlob->GetBufferSize() };
    pso.PS = { RainDraw.PsBlob->GetBufferPointer(), RainDraw.PsBlob->GetBufferSize() };
    pso.InputLayout = { nullptr, 0 };   // no IA — VS pulls everything from root SRVs by SV_VertexID/InstanceID
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;   // strips still use the TRIANGLE type
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = kSceneColorFormat;
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;

    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;

    // Alpha blend, matching D3D11's rain state block (SetAlphaBlending + DepthWriteEnabled=false).
    D3D12_RENDER_TARGET_BLEND_DESC& rt = pso.BlendState.RenderTarget[0];
    rt.BlendEnable = TRUE;
    rt.SrcBlend = D3D12_BLEND_SRC_ALPHA;
    rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    rt.BlendOp = D3D12_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D12_BLEND_ONE;
    rt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    // Reversed-Z: test GREATER_EQUAL against the opaque scene depth, no write — rain is transparent and
    // must not occlude, same reasoning as the particle PSOs.
    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    pso.DepthStencilState.StencilEnable = FALSE;

    if ( FAILED( device->CreateGraphicsPipelineState( &pso, RainDraw.PSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (rain draw)." );
        return false;
    }

    // FSR 2/3 variant: + R8 reactive mask, MAX so overlapping flakes keep the strongest value.
    RainDraw.ReactivePSO.Reset();
    if ( m_Shaders->CompileFromFile( "Rain.hlsl", "PSMainReactive", Shadermodel_PS, RainDraw.ReactivePsBlob.ReleaseAndGetAddressOf() ) ) {
        pso.PS = { RainDraw.ReactivePsBlob->GetBufferPointer(), RainDraw.ReactivePsBlob->GetBufferSize() };
        pso.NumRenderTargets = 2;
        pso.RTVFormats[1] = kFsrReactiveFormat;
        pso.BlendState.IndependentBlendEnable = TRUE;
        D3D12_RENDER_TARGET_BLEND_DESC& reactive = pso.BlendState.RenderTarget[1];
        reactive.BlendEnable = TRUE;
        reactive.SrcBlend = reactive.DestBlend = D3D12_BLEND_ONE;
        reactive.BlendOp = D3D12_BLEND_OP_MAX;
        reactive.SrcBlendAlpha = reactive.DestBlendAlpha = D3D12_BLEND_ONE;
        reactive.BlendOpAlpha = D3D12_BLEND_OP_MAX;
        reactive.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED;
        if ( FAILED( device->CreateGraphicsPipelineState( &pso, RainDraw.ReactivePSO.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (rain draw, FSR reactive mask)." );
            RainDraw.ReactivePSO.Reset();
        }
    }
    return true;
}

bool D3D12PipelineState::CreateBloom() {
    // Bloom pyramid (P2.11): mirrors D3D11PFX_Bloom's compute pipeline exactly (same HLSL math, ported
    // verbatim into Shaders/D3D12/CS_Bloom_*.hlsl since D3D12ShaderBackend only looks under shaders/D3D12/).
    // Prefilter/downsample share one descriptor-table layout (t0 SRV, u0 UAV); upsample needs a second SRV
    // (t1, the same-size downsampled mip) so it gets its own root sig. Composite is a fullscreen-triangle
    // graphics pass (additive blend, no depth) mirroring Tonemap's structure. Pyramid TEXTURES stay in the
    // engine (resolution-dependent, recreated on resize) — this only builds pipeline state.
    Rhi::Device* device = m_Device;

    // s0, shared by all three compute passes + the composite.
    const D3D12_STATIC_SAMPLER_DESC sampler =
        D3D12RootLayout::SamplerLinear( 0, D3D12_SHADER_VISIBILITY_ALL );

    // --- Down root sig (prefilter + downsample): b0 8x32-bit consts, t0 SRV table, u0 UAV table ---
    D3D12RootLayout& downRs = Layout( "BloomDown" );
    downRs.AddConstants( 0, 8, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 BloomConstantBuffer
    downRs.AddTable( D3D12RootLayout::SRVRange( 0 ), D3D12_SHADER_VISIBILITY_ALL );   // 1: t0
    downRs.AddTable( D3D12RootLayout::UAVRange( 0 ), D3D12_SHADER_VISIBILITY_ALL );   // 2: u0
    downRs.AddStaticSampler( sampler );
    if ( !downRs.Build( device ) )
        return false;
    Bloom.DownRootSig = downRs.RootSig();

    // --- Up root sig (upsample): b0 8x32-bit consts, t0+t1 SRV table (2 contiguous descriptors), u0 UAV table ---
    D3D12RootLayout& upRs = Layout( "BloomUp" );
    upRs.AddConstants( 0, 8, D3D12_SHADER_VISIBILITY_ALL );     // 0: b0 BloomConstantBuffer
    upRs.AddTable( D3D12RootLayout::SRVRange( 0, 2 ), D3D12_SHADER_VISIBILITY_ALL );  // 1: t0, t1
    upRs.AddTable( D3D12RootLayout::UAVRange( 0 ), D3D12_SHADER_VISIBILITY_ALL );     // 2: u0
    upRs.AddStaticSampler( sampler );
    if ( !upRs.Build( device ) )
        return false;
    Bloom.UpRootSig = upRs.RootSig();

    const D3D_SHADER_MACRO prefilterMacro[] = { { "BLOOM_PREFILTER", "1" }, { nullptr, nullptr } };
    if ( !m_Shaders->CompileFromFile( "CS_Bloom_Downsample.hlsl", "CSMain", Shadermodel_CS, Bloom.PrefilterCsBlob.ReleaseAndGetAddressOf(), prefilterMacro ) )
        return false;
    if ( !m_Shaders->CompileFromFile( "CS_Bloom_Downsample.hlsl", "CSMain", Shadermodel_CS, Bloom.DownsampleCsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    if ( !m_Shaders->CompileFromFile( "CS_Bloom_Upsample.hlsl", "CSMain", Shadermodel_CS, Bloom.UpsampleCsBlob.ReleaseAndGetAddressOf() ) )
        return false;

    downRs.ValidateShaders( {
        { Bloom.PrefilterCsBlob.Get(),  "CS_Bloom_Downsample.hlsl:CSMain[BLOOM_PREFILTER]", D3D12_SHADER_VISIBILITY_ALL },
        { Bloom.DownsampleCsBlob.Get(), "CS_Bloom_Downsample.hlsl:CSMain",                  D3D12_SHADER_VISIBILITY_ALL },
    } );
    upRs.ValidateShaders( { { Bloom.UpsampleCsBlob.Get(), "CS_Bloom_Upsample.hlsl:CSMain", D3D12_SHADER_VISIBILITY_ALL } } );

    auto makeComputePSO = [&]( Rhi::RootSignature* rootSig, ID3DBlob* cs, ComPtr<Rhi::PipelineState>& out, const char* name ) {
        Rhi::ComputePipelineStateDesc pso = {};
        pso.pRootSignature = rootSig;
        pso.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
        if ( FAILED( device->CreateComputePipelineState( &pso, out.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: CreateComputePipelineState failed (bloom {}).", name );
            return false;
        }
        return true;
    };
    if ( !makeComputePSO( Bloom.DownRootSig.Get(), Bloom.PrefilterCsBlob.Get(), Bloom.PrefilterPSO, "prefilter" ) ) return false;
    if ( !makeComputePSO( Bloom.DownRootSig.Get(), Bloom.DownsampleCsBlob.Get(), Bloom.DownsamplePSO, "downsample" ) ) return false;
    if ( !makeComputePSO( Bloom.UpRootSig.Get(), Bloom.UpsampleCsBlob.Get(), Bloom.UpsamplePSO, "upsample" ) ) return false;

    // --- Composite (graphics): fullscreen triangle, additive blend, writes into the HDR scene-color target ---
    {
        D3D12RootLayout& compositeRs = Layout( "BloomComposite" );
        compositeRs.AddTable( D3D12RootLayout::SRVRange( 0 ), D3D12_SHADER_VISIBILITY_PIXEL );   // 0: t0
        compositeRs.AddConstants( 0, 1, D3D12_SHADER_VISIBILITY_PIXEL );   // 1: b0 { Intensity }
        compositeRs.AddStaticSampler( sampler );
        if ( !compositeRs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT ) )
            return false;
        Bloom.CompositeRootSig = compositeRs.RootSig();

        if ( !m_Shaders->CompileFromFile( "Bloom_Composite.hlsl", "VSFullscreen", Shadermodel_VS, Bloom.CompositeVsBlob.ReleaseAndGetAddressOf() ) )
            return false;
        if ( !m_Shaders->CompileFromFile( "Bloom_Composite.hlsl", "PSComposite", Shadermodel_PS, Bloom.CompositePsBlob.ReleaseAndGetAddressOf() ) )
            return false;

        compositeRs.ValidateShaders( {
            { Bloom.CompositeVsBlob.Get(), "Bloom_Composite.hlsl:VSFullscreen", D3D12_SHADER_VISIBILITY_VERTEX },
            { Bloom.CompositePsBlob.Get(), "Bloom_Composite.hlsl:PSComposite",  D3D12_SHADER_VISIBILITY_PIXEL  },
        } );

        Rhi::GraphicsPipelineStateDesc pso = {};
        pso.pRootSignature = Bloom.CompositeRootSig.Get();
        pso.VS = { Bloom.CompositeVsBlob->GetBufferPointer(), Bloom.CompositeVsBlob->GetBufferSize() };
        pso.PS = { Bloom.CompositePsBlob->GetBufferPointer(), Bloom.CompositePsBlob->GetBufferSize() };
        pso.InputLayout = { nullptr, 0 };
        pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pso.NumRenderTargets = 1;
        pso.RTVFormats[0] = kSceneColorFormat;   // composites additively onto the HDR scene, before tonemap
        pso.DSVFormat = DXGI_FORMAT_UNKNOWN;
        pso.SampleDesc.Count = 1;
        pso.SampleMask = UINT_MAX;
        pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pso.RasterizerState.DepthClipEnable = TRUE;
        // Additive: dst + src*1 (Intensity already baked into the PS output), no destination read needed.
        pso.BlendState.RenderTarget[0].BlendEnable = TRUE;
        pso.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;
        pso.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_ONE;
        pso.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
        pso.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
        pso.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ONE;
        pso.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
        pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pso.DepthStencilState.DepthEnable = FALSE;
        pso.DepthStencilState.StencilEnable = FALSE;
        if ( FAILED( device->CreateGraphicsPipelineState( &pso, Bloom.CompositePSO.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (bloom composite)." );
            return false;
        }
    }
    return true;
}


bool D3D12PipelineState::CreateSmaa() {
    // SMAA (Subpixel Morphological Anti-Aliasing) — runtime toggle (RendererSettings.AntiAliasingMode ==
    // AA_SMAA). Mirrors the D3D11 3-pass structure (D3D11SMAA::Render): edge detection, blend-weight
    // calculation, neighborhood blending. All three passes share one bindless root signature; the pixel
    // shaders fetch color/edges/blend/area/search from the shader-visible heap by index (root consts), so no
    // per-pass descriptor tables are needed. Non-fatal on failure — RenderSMAA() guards on the PSOs existing.
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    D3D12RootLayout& rs = Layout( "SMAA" );
    // 0: b0 cbSMAA — 9 root constants { float4 RT_METRICS; uint Color/Edges/Blend/Area/Search index }.
    // ALL because RT_METRICS is read by both the VS and PS.
    rs.AddConstants( 0, 9, D3D12_SHADER_VISIBILITY_ALL );
    // s0 linear-clamp, s1 point-clamp (matches D3D11SMAA::Init's two sampler states).
    D3D12_STATIC_SAMPLER_DESC linearClamp = D3D12RootLayout::SamplerLinear( 0, D3D12_SHADER_VISIBILITY_PIXEL );
    linearClamp.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    rs.AddStaticSampler( linearClamp );
    rs.AddStaticSampler( D3D12RootLayout::SamplerPoint( 1, D3D12_SHADER_VISIBILITY_PIXEL ) );

    // DIRECTLY_INDEXED enables SM6.6 ResourceDescriptorHeap[...] bindless fetch of the SMAA textures.
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                          | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    Smaa.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "SMAA.hlsl", "EdgeDetectionVS", Shadermodel_VS, Smaa.EdgeVsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "SMAA.hlsl", "ColorEdgeDetectionPS", Shadermodel_PS, Smaa.EdgePsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "SMAA.hlsl", "BlendingWeightCalculationVS", Shadermodel_VS, Smaa.BlendVsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "SMAA.hlsl", "BlendingWeightCalculationPS", Shadermodel_PS, Smaa.BlendPsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "SMAA.hlsl", "NeighborhoodBlendingVS", Shadermodel_VS, Smaa.NeighborVsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "SMAA.hlsl", "NeighborhoodBlendingPS", Shadermodel_PS, Smaa.NeighborPsBlob.ReleaseAndGetAddressOf() ) )
        return false;

    rs.ValidateShaders( {
        { Smaa.EdgeVsBlob.Get(),     "SMAA.hlsl:EdgeDetectionVS",             D3D12_SHADER_VISIBILITY_VERTEX },
        { Smaa.EdgePsBlob.Get(),     "SMAA.hlsl:ColorEdgeDetectionPS",        D3D12_SHADER_VISIBILITY_PIXEL  },
        { Smaa.BlendVsBlob.Get(),    "SMAA.hlsl:BlendingWeightCalculationVS", D3D12_SHADER_VISIBILITY_VERTEX },
        { Smaa.BlendPsBlob.Get(),    "SMAA.hlsl:BlendingWeightCalculationPS", D3D12_SHADER_VISIBILITY_PIXEL  },
        { Smaa.NeighborVsBlob.Get(), "SMAA.hlsl:NeighborhoodBlendingVS",      D3D12_SHADER_VISIBILITY_VERTEX },
        { Smaa.NeighborPsBlob.Get(), "SMAA.hlsl:NeighborhoodBlendingPS",      D3D12_SHADER_VISIBILITY_PIXEL  },
    } );

    // Shared PSO skeleton: fullscreen triangle (no VB / input layout), no depth, no blend (each pass fully
    // overwrites its target). Only VS/PS and the RTV format differ per pass.
    auto makePso = [&]( ID3DBlob* vs, ID3DBlob* ps, DXGI_FORMAT rtv, Rhi::PipelineState** out, const char* name ) -> bool {
        Rhi::GraphicsPipelineStateDesc pso = {};
        pso.pRootSignature = Smaa.RootSig.Get();
        pso.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
        pso.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
        pso.InputLayout = { nullptr, 0 };
        pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pso.NumRenderTargets = 1;
        pso.RTVFormats[0] = rtv;
        pso.DSVFormat = DXGI_FORMAT_UNKNOWN;
        pso.SampleDesc.Count = 1;
        pso.SampleMask = UINT_MAX;
        pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pso.RasterizerState.DepthClipEnable = TRUE;
        pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pso.DepthStencilState.DepthEnable = FALSE;
        pso.DepthStencilState.StencilEnable = FALSE;
        if ( FAILED( device->CreateGraphicsPipelineState( &pso, out ) ) ) {
            Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (SMAA {}).", name );
            return false;
        }
        return true;
        };

    // Edge + blend passes render to the R8G8B8A8 intermediates; the final neighborhood pass writes the swapchain.
    if ( !makePso( Smaa.EdgeVsBlob.Get(), Smaa.EdgePsBlob.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, Smaa.EdgePSO.ReleaseAndGetAddressOf(), "edge" ) )
        return false;
    if ( !makePso( Smaa.BlendVsBlob.Get(), Smaa.BlendPsBlob.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, Smaa.BlendPSO.ReleaseAndGetAddressOf(), "blend" ) )
        return false;

    // Reduced set (preset capped at MEDIUM) for integrated GPUs. Non-fatal: without it SMAA keeps the player's preset.
    {
        Smaa.ReducedEdgePSO.Reset();
        Smaa.ReducedBlendPSO.Reset();
        static const D3D_SHADER_MACRO capDefines[] = { { "SMAA_QUALITY_CAP", "1" }, { nullptr, nullptr } };
        Microsoft::WRL::ComPtr<ID3DBlob> edgePs, blendVs, blendPs;
        if ( m_Shaders->CompileFromFile( "SMAA.hlsl", "ColorEdgeDetectionPS", Shadermodel_PS, edgePs.ReleaseAndGetAddressOf(), capDefines )
            && m_Shaders->CompileFromFile( "SMAA.hlsl", "BlendingWeightCalculationVS", Shadermodel_VS, blendVs.ReleaseAndGetAddressOf(), capDefines )
            && m_Shaders->CompileFromFile( "SMAA.hlsl", "BlendingWeightCalculationPS", Shadermodel_PS, blendPs.ReleaseAndGetAddressOf(), capDefines ) ) {
            rs.ValidateShaders( {
                { edgePs.Get(),  "SMAA.hlsl:ColorEdgeDetectionPS (capped)",        D3D12_SHADER_VISIBILITY_PIXEL  },
                { blendVs.Get(), "SMAA.hlsl:BlendingWeightCalculationVS (capped)", D3D12_SHADER_VISIBILITY_VERTEX },
                { blendPs.Get(), "SMAA.hlsl:BlendingWeightCalculationPS (capped)", D3D12_SHADER_VISIBILITY_PIXEL  },
            } );
            if ( !makePso( Smaa.EdgeVsBlob.Get(), edgePs.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, Smaa.ReducedEdgePSO.ReleaseAndGetAddressOf(), "edge, reduced" )
                || !makePso( blendVs.Get(), blendPs.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, Smaa.ReducedBlendPSO.ReleaseAndGetAddressOf(), "blend, reduced" ) ) {
                Smaa.ReducedEdgePSO.Reset();
                Smaa.ReducedBlendPSO.Reset();
            }
        }
    }
    if ( !makePso( Smaa.NeighborVsBlob.Get(), Smaa.NeighborPsBlob.Get(), DisplayFormat, Smaa.NeighborPSO.ReleaseAndGetAddressOf(), "neighbor" ) )
        return false;

    return true;
}

Rhi::PipelineState* D3D12PipelineState::GetOrCreateQuadMarkPipeline( const GothicBlendStateInfo& blend, bool depthWrite ) {
    // Lit quad marks: World.RootSig + World.hlsl's VSQuadMark/PSQuadMark (ShadeWorld). Reusing the world PIXEL shader
    // is the whole point — it is what gives the marks the same SrgbToLinear -> DelightDiffuse albedo handling,
    // CSM shadows, tiled point lights, SSAO, wetness and sky IBL the world mesh gets, with no duplicated
    // lighting code to drift. Only the VS + input layout differ (see VSQuadMark), plus the blend/depth state,
    // which is Gothic's per-material alpha func, hence the same blend-keyed cache shape the FX pass uses.
    const uint32_t key = BlendKey( blend ) | (depthWrite ? (1u << 31) : 0u);
    auto it = World.QuadMarkPipelines.find( key );
    if ( it != World.QuadMarkPipelines.end() ) return it->second.Get();
    if ( !World.RootSig || !World.QuadMarkVsBlob || !World.QuadMarkPsBlob ) return nullptr;

    // CPU-side ExVertexStruct (stride 60): Position @0, full-precision float3 Normal @12, TexCoord0 @24,
    // Color @40. Unlike the world mesh's packed 36-byte vertex, nothing here is quantized — quad marks are
    // built per-mark on the CPU (WorldConverter::UpdateQuadMarkInfo) and never go through the packer.
    const D3D12_INPUT_ELEMENT_DESC layout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "DIFFUSE",  0, DXGI_FORMAT_R8G8B8A8_UNORM,  0, 40, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };

    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = World.RootSig.Get();
    pso.VS = { World.QuadMarkVsBlob->GetBufferPointer(), World.QuadMarkVsBlob->GetBufferSize() };
    pso.PS = { World.QuadMarkPsBlob->GetBufferPointer(), World.QuadMarkPsBlob->GetBufferSize() };
    pso.InputLayout = { layout, _countof( layout ) };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = kSceneColorFormat;
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;   // D3D11's DrawQuadMarks forces CM_CULL_NONE
    pso.RasterizerState.DepthClipEnable = TRUE;
    // Marks lie flat ON the surface they were projected onto, so they z-fight it without a bias. The world
    // mesh writes that depth in the prepass; a small slope-scaled pull toward the camera (reversed-Z: POSITIVE
    // depth bias moves toward the near plane) keeps them on top without visibly detaching them.
    pso.RasterizerState.DepthBias = 200;
    pso.RasterizerState.SlopeScaledDepthBias = 1.0f;

    D3D12_RENDER_TARGET_BLEND_DESC& rt = pso.BlendState.RenderTarget[0];
    rt.BlendEnable = blend.BlendEnabled ? TRUE : FALSE;
    rt.SrcBlend = static_cast<D3D12_BLEND>(blend.SrcBlend);
    rt.DestBlend = static_cast<D3D12_BLEND>(blend.DestBlend);
    rt.BlendOp = static_cast<D3D12_BLEND_OP>(blend.BlendOp);
    rt.SrcBlendAlpha = static_cast<D3D12_BLEND>(blend.SrcBlendAlpha);
    rt.DestBlendAlpha = static_cast<D3D12_BLEND>(blend.DestBlendAlpha);
    rt.BlendOpAlpha = static_cast<D3D12_BLEND_OP>(blend.BlendOpAlpha);
    rt.RenderTargetWriteMask = blend.ColorWritesEnabled ? D3D12_COLOR_WRITE_ENABLE_ALL : 0;

    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.DepthWriteMask = depthWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;   // reversed-Z
    pso.DepthStencilState.StencilEnable = FALSE;

    ComPtr<Rhi::PipelineState> state;
    HRESULT hr;
    LE( m_Device->CreateGraphicsPipelineState( &pso, state.GetAddressOf() ) );
    if ( FAILED(hr) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed for lit quad-mark key 0x{:x}.", key );
        return nullptr;
    }
    Rhi::PipelineState* raw = state.Get();
    World.QuadMarkPipelines.emplace( key, std::move( state ) );
    return raw;
}

bool D3D12PipelineState::CreateFx() {
    // Quad marks (zCQuadMark) + poly strips (weapon/spell trails, lightning flashes) — see D3D12Fx.cpp.
    // Both feed CPU-built ExVertexStruct triangle lists through one unlit shader with a per-draw blend mode,
    // so one root signature and one blend-keyed PSO cache serve both. Non-fatal — the draw paths guard on
    // the root sig existing.
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    D3D12_ROOT_PARAMETER params[3] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    D3D12RootLayout& rs = Layout( "Fx" );
    rs.AddConstants( 0, 16, D3D12_SHADER_VISIBILITY_VERTEX );   // 0: b0 ViewProj
    // 1: b1 World (identity for poly strips, per-mark for quad marks)
    rs.AddPerDrawConstants( GdLayout_Fx::WORLD, D3D12_SHADER_VISIBILITY_VERTEX );
    // 2: b2 { bindless diffuse index, alpha-test flag }
    rs.AddPerDrawConstants( GdLayout_Fx::MATERIAL, D3D12_SHADER_VISIBILITY_PIXEL );
    // s0: same 16x aniso wrap the world/VOB passes use for diffuse maps.
    rs.AddStaticSampler( D3D12RootLayout::SamplerAniso( 0, D3D12_SHADER_VISIBILITY_PIXEL ) );

    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                          | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    Fx.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "Fx.hlsl", "VSMain", Shadermodel_VS, Fx.VsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "Fx.hlsl", "PSMain", Shadermodel_PS, Fx.PsBlob.ReleaseAndGetAddressOf() ) )
        return false;

    rs.ValidateShaders( {
        { Fx.VsBlob.Get(), "Fx.hlsl:VSMain", D3D12_SHADER_VISIBILITY_VERTEX },
        { Fx.PsBlob.Get(), "Fx.hlsl:PSMain", D3D12_SHADER_VISIBILITY_PIXEL  },
    } );

    // Warm the state both passes start from (D3D11's SetDefaultStates: no blending, depth-write on).
    GothicBlendStateInfo defaultBlend;
    defaultBlend.SetDefault();
    if ( !GetOrCreateFxPipeline( defaultBlend, true ) ) {
        Logging::Wrn( "D3D12: failed to create the default FX pipeline." );
        return false;
    }
    return true;
}

Rhi::PipelineState* D3D12PipelineState::GetOrCreateFxPipeline( const GothicBlendStateInfo& blend, bool depthWrite, bool cullBack ) {
    const uint32_t key = BlendKey( blend ) | (depthWrite ? (1u << 31) : 0u) | (cullBack ? (1u << 30) : 0u);
    auto it = Fx.BlendPipelines.find( key );
    if ( it != Fx.BlendPipelines.end() ) return it->second.Get();
    if ( !Fx.RootSig || !Fx.VsBlob || !Fx.PsBlob ) return nullptr;

    // CPU-side ExVertexStruct (stride 60): Position @0, TexCoord0 @24, Color @40. Normal/TexCoord2/Tangent
    // are unread by this unlit shader and left out of the layout.
    const D3D12_INPUT_ELEMENT_DESC layout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "DIFFUSE",  0, DXGI_FORMAT_R8G8B8A8_UNORM,  0, 40, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };

    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = Fx.RootSig.Get();
    pso.VS = { Fx.VsBlob->GetBufferPointer(), Fx.VsBlob->GetBufferSize() };
    pso.PS = { Fx.PsBlob->GetBufferPointer(), Fx.PsBlob->GetBufferSize() };
    pso.InputLayout = { layout, _countof( layout ) };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = kSceneColorFormat;   // both passes run inside world rendering, on the HDR scene target
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    // CULL_NONE: both quad-mark and poly-strip passes explicitly force CM_CULL_NONE (quad marks lie flat on
    // arbitrary geometry, poly strips are camera-facing double-sided ribbons). Particle prog-meshes instead
    // keep SetDefaultStates' CM_CULL_BACK — they are closed meshes, and drawing both faces would double the
    // contribution of every additively-blended one.
    pso.RasterizerState.CullMode = cullBack ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
    // FALSE, unlike the world PSOs: the barrier's bolts sit way past our far plane, and clamping them to it
    // beats slicing them up. Matches D3D11, whose rasterizer default leaves depth clipping off for FF draws.
    pso.RasterizerState.DepthClipEnable = FALSE;

    // Gothic blend enums are laid out for D3D11, whose _BLEND/_OP values equal D3D12's — cast directly.
    D3D12_RENDER_TARGET_BLEND_DESC& rt = pso.BlendState.RenderTarget[0];
    rt.BlendEnable = blend.BlendEnabled ? TRUE : FALSE;
    rt.SrcBlend = static_cast<D3D12_BLEND>(blend.SrcBlend);
    rt.DestBlend = static_cast<D3D12_BLEND>(blend.DestBlend);
    rt.BlendOp = static_cast<D3D12_BLEND_OP>(blend.BlendOp);
    rt.SrcBlendAlpha = static_cast<D3D12_BLEND>(blend.SrcBlendAlpha);
    rt.DestBlendAlpha = static_cast<D3D12_BLEND>(blend.DestBlendAlpha);
    rt.BlendOpAlpha = static_cast<D3D12_BLEND_OP>(blend.BlendOpAlpha);
    rt.RenderTargetWriteMask = blend.ColorWritesEnabled ? D3D12_COLOR_WRITE_ENABLE_ALL : 0;

    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.DepthWriteMask = depthWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;   // reversed-Z
    pso.DepthStencilState.StencilEnable = FALSE;

    ComPtr<Rhi::PipelineState> state;
    HRESULT hr;
    LE( m_Device->CreateGraphicsPipelineState( &pso, state.GetAddressOf() ) );
    if ( FAILED(hr) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed for FX key 0x{:x}.", key );
        return nullptr;
    }
    Rhi::PipelineState* raw = state.Get();
    Fx.BlendPipelines.emplace( key, std::move( state ) );
    return raw;
}

bool D3D12PipelineState::CreateSharpen() {
    // Post-tonemap sharpening — port of D3D11's two SHARPEN_* modes (D3D11PFX_CAS::Apply and
    // D3D11PfxRenderer::RenderSimpleSharpen). Both modes are fullscreen-triangle passes reading the LDR copy
    // of the swapchain bindlessly and writing the swapchain, so they share one root signature and differ only
    // in the pixel shader. Non-fatal on failure — RenderSharpen() guards on the PSO for the selected mode.
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    D3D12RootLayout& rs = Layout( "Sharpen" );
    // 0: b0 SharpenCB — 12 root constants { uint4 CasConst0; uint4 CasConst1; uint SrcIndex;
    // float SharpenStrength; float2 TextureSize }. CAS reads only the first 9, the simple mode only the
    // last 4 — one layout keeps the two PSOs on the same root signature (no rebind between modes; only
    // one ever runs per frame).
    rs.AddConstants( 0, 12, D3D12_SHADER_VISIBILITY_PIXEL );
    // s0 linear-clamp: the simple mode's 3x3 box blur samples off-pixel-center UVs and must repeat the border
    // at the screen edge rather than wrap. CAS uses Load() and ignores the sampler entirely.
    D3D12_STATIC_SAMPLER_DESC linearClamp = D3D12RootLayout::SamplerLinear( 0, D3D12_SHADER_VISIBILITY_PIXEL );
    linearClamp.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    rs.AddStaticSampler( linearClamp );

    // DIRECTLY_INDEXED enables the SM6.6 ResourceDescriptorHeap[SrcIndex] fetch of the LDR copy.
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                          | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    Sharpen.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "Sharpen.hlsl", "VSFullscreen", Shadermodel_VS, Sharpen.VsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "Sharpen.hlsl", "PSSimple", Shadermodel_PS, Sharpen.SimplePsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "Sharpen.hlsl", "PSCas", Shadermodel_PS, Sharpen.CasPsBlob.ReleaseAndGetAddressOf() ) )
        return false;

    rs.ValidateShaders( {
        { Sharpen.VsBlob.Get(),       "Sharpen.hlsl:VSFullscreen", D3D12_SHADER_VISIBILITY_VERTEX },
        { Sharpen.SimplePsBlob.Get(), "Sharpen.hlsl:PSSimple",     D3D12_SHADER_VISIBILITY_PIXEL  },
        { Sharpen.CasPsBlob.Get(),    "Sharpen.hlsl:PSCas",        D3D12_SHADER_VISIBILITY_PIXEL  },
    } );

    auto makePso = [&]( ID3DBlob* ps, Rhi::PipelineState** out, const char* name ) -> bool {
        Rhi::GraphicsPipelineStateDesc pso = {};
        pso.pRootSignature = Sharpen.RootSig.Get();
        pso.VS = { Sharpen.VsBlob->GetBufferPointer(), Sharpen.VsBlob->GetBufferSize() };
        pso.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
        pso.InputLayout = { nullptr, 0 };
        pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pso.NumRenderTargets = 1;
        pso.RTVFormats[0] = DisplayFormat;
        pso.DSVFormat = DXGI_FORMAT_UNKNOWN;
        pso.SampleDesc.Count = 1;
        pso.SampleMask = UINT_MAX;
        pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pso.RasterizerState.DepthClipEnable = TRUE;
        pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pso.DepthStencilState.DepthEnable = FALSE;
        pso.DepthStencilState.StencilEnable = FALSE;
        if ( FAILED( device->CreateGraphicsPipelineState( &pso, out ) ) ) {
            Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (Sharpen {}).", name );
            return false;
        }
        return true;
        };

    if ( !makePso( Sharpen.SimplePsBlob.Get(), Sharpen.SimplePSO.ReleaseAndGetAddressOf(), "simple" ) ) return false;
    if ( !makePso( Sharpen.CasPsBlob.Get(), Sharpen.CasPSO.ReleaseAndGetAddressOf(), "cas" ) ) return false;

    return true;
}

bool D3D12PipelineState::CreateGammaCorrect() {
    // Final brightness/contrast blit — port of D3D11's PS_PFX_GammaCorrectInv swapchain pass. Runs over the
    // finished image (UI included) at the very end of Present, so it targets DisplayFormat like the sharpen
    // pass. Non-fatal on failure — ApplyDisplayGammaCorrection() guards on the PSO.
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    D3D12RootLayout& rs = Layout( "GammaCorrect" );
    // 0: b0 GammaCorrectCB — 4 root constants { uint SrcIndex; float Brightness; float Gamma; float EncodedMax }.
    rs.AddConstants( 0, 4, D3D12_SHADER_VISIBILITY_PIXEL );
    // No sampler: the pass is a 1:1 Load() of the display-target copy.
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                          | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    GammaCorrect.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "GammaCorrect.hlsl", "VSFullscreen", Shadermodel_VS, GammaCorrect.VsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "GammaCorrect.hlsl", "PSMain", Shadermodel_PS, GammaCorrect.PsBlob.ReleaseAndGetAddressOf() ) )
        return false;

    rs.ValidateShaders( {
        { GammaCorrect.VsBlob.Get(), "GammaCorrect.hlsl:VSFullscreen", D3D12_SHADER_VISIBILITY_VERTEX },
        { GammaCorrect.PsBlob.Get(), "GammaCorrect.hlsl:PSMain",       D3D12_SHADER_VISIBILITY_PIXEL  },
    } );

    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = GammaCorrect.RootSig.Get();
    pso.VS = { GammaCorrect.VsBlob->GetBufferPointer(), GammaCorrect.VsBlob->GetBufferSize() };
    pso.PS = { GammaCorrect.PsBlob->GetBufferPointer(), GammaCorrect.PsBlob->GetBufferSize() };
    pso.InputLayout = { nullptr, 0 };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = DisplayFormat;
    pso.DSVFormat = DXGI_FORMAT_UNKNOWN;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso.DepthStencilState.DepthEnable = FALSE;
    pso.DepthStencilState.StencilEnable = FALSE;
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, GammaCorrect.PSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (GammaCorrect)." );
        return false;
    }
    return true;
}

bool D3D12PipelineState::CreateUnderwater() {
    // Underwater screen effect (Shaders/D3D12/Underwater.hlsl) — port of D3D11GraphicsEngine::DrawUnderwaterEffects.
    // Non-fatal: DrawUnderwaterEffects() guards on every object here and simply leaves the frame untinted while
    // the camera is below a water surface.
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    // --- Quarter-res separable Gaussian (compute). One PSO run twice; the pass direction rides in the
    // BlurTexelStep root constant, exactly as D3D11 rewrites B_PixelSize between its two blur draws. ---
    D3D12RootLayout& blurRs = Layout( "UnderwaterBlur" );
    blurRs.AddConstants( 0, 12, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 UnderwaterBlurCB
    // s0 linear-clamp: pass 1 downsamples the full-res frame, so filtering is the point; the kernel's UVs are
    // saturate()d (as in Shaders/GaussBlur.h) and must clamp rather than wrap at the screen edge.
    blurRs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 0, D3D12_SHADER_VISIBILITY_ALL,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP ) );
    if ( !blurRs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    Underwater.BlurRootSig = blurRs.RootSig();

    if ( !m_Shaders->CompileFromFile( "Underwater.hlsl", "CSBlur", Shadermodel_CS, Underwater.BlurCsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    blurRs.ValidateShaders( {
        { Underwater.BlurCsBlob.Get(), "Underwater.hlsl:CSBlur", D3D12_SHADER_VISIBILITY_ALL },
        } );

    {
        Rhi::ComputePipelineStateDesc pso = {};
        pso.pRootSignature = Underwater.BlurRootSig.Get();
        pso.CS = { Underwater.BlurCsBlob->GetBufferPointer(), Underwater.BlurCsBlob->GetBufferSize() };
        if ( FAILED( device->CreateComputePipelineState( &pso, Underwater.BlurPSO.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: CreateComputePipelineState failed (underwater blur)." );
            return false;
        }
    }

    // --- Full-res composite (graphics): the blurred quarter-res image, UV-distorted, over the display target. ---
    D3D12RootLayout& compRs = Layout( "UnderwaterComposite" );
    compRs.AddConstants( 0, 4, D3D12_SHADER_VISIBILITY_PIXEL );   // 0: b0 UnderwaterCompositeCB
    compRs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 0, D3D12_SHADER_VISIBILITY_PIXEL,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP ) );
    // s1 linear-WRAP: the two distortion lookups scroll by RI_Time and leave [0,1] within seconds, so this one
    // has to tile (D3D11 samples them through its default wrap sampler).
    compRs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 1, D3D12_SHADER_VISIBILITY_PIXEL,
        D3D12_TEXTURE_ADDRESS_MODE_WRAP ) );
    if ( !compRs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                              | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    Underwater.CompositeRootSig = compRs.RootSig();

    if ( !m_Shaders->CompileFromFile( "Underwater.hlsl", "VSFullscreen", Shadermodel_VS, Underwater.CompositeVsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "Underwater.hlsl", "PSComposite", Shadermodel_PS, Underwater.CompositePsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    compRs.ValidateShaders( {
        { Underwater.CompositeVsBlob.Get(), "Underwater.hlsl:VSFullscreen", D3D12_SHADER_VISIBILITY_VERTEX },
        { Underwater.CompositePsBlob.Get(), "Underwater.hlsl:PSComposite", D3D12_SHADER_VISIBILITY_PIXEL  },
        } );

    {
        Rhi::GraphicsPipelineStateDesc pso = {};
        pso.pRootSignature = Underwater.CompositeRootSig.Get();
        pso.VS = { Underwater.CompositeVsBlob->GetBufferPointer(), Underwater.CompositeVsBlob->GetBufferSize() };
        pso.PS = { Underwater.CompositePsBlob->GetBufferPointer(), Underwater.CompositePsBlob->GetBufferSize() };
        pso.InputLayout = { nullptr, 0 };
        pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pso.NumRenderTargets = 1;
        pso.RTVFormats[0] = DisplayFormat;
        pso.DSVFormat = DXGI_FORMAT_UNKNOWN;
        pso.SampleDesc.Count = 1;
        pso.SampleMask = UINT_MAX;
        pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pso.RasterizerState.DepthClipEnable = TRUE;
        pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pso.DepthStencilState.DepthEnable = FALSE;
        pso.DepthStencilState.StencilEnable = FALSE;
        if ( FAILED( device->CreateGraphicsPipelineState( &pso, Underwater.CompositePSO.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (underwater composite)." );
            return false;
        }
    }

    return true;
}

bool D3D12PipelineState::CreateAO() {
    // Simple screen-space AO (plan item #4, "SAO"). Two compute root sigs sharing one shape (b0 32-bit
    // consts, one SRV descriptor table, one UAV descriptor table): the main pass (Shaders/D3D12/SSAO.hlsl
    // CSMain) reads only the depth SRV; the blur pass (CSBlur, run horizontal then vertical) additionally
    // reads the AO estimate, so its SRV table is 2-wide. Non-fatal — RenderSSAO() guards on both PSOs.
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    // s0: point-clamp — depth/AO are sampled at the source pixel grid; no filtering wanted across depth
    // discontinuities (bilinear would blend unrelated surfaces' AO/depth together at edges).
    const D3D12_STATIC_SAMPLER_DESC sampler =
        D3D12RootLayout::SamplerPoint( 0, D3D12_SHADER_VISIBILITY_ALL );

    // --- Main pass root sig: b0 12x32-bit SSAOCB, t0 depth SRV table, u0 AO-output UAV table ---
    D3D12RootLayout& mainRs = Layout( "AOMain" );
    mainRs.AddConstants( 0, 12, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 SSAOCB
    // RangeStatic: m_DepthSrvSlot is engine-owned (recreated only on resize, behind WaitForGpuIdle) and
    // the depth prepass has finished + barriered to SRV before RenderSSAO binds this.
    mainRs.AddTable( D3D12RootLayout::SRVRange( 0, 1, 0, D3D12RootLayout::RangeStatic ), D3D12_SHADER_VISIBILITY_ALL );   // 1: t0 DepthTex
    mainRs.AddTable( D3D12RootLayout::UAVRange( 0 ), D3D12_SHADER_VISIBILITY_ALL );   // 2: u0 OutputAO
    mainRs.AddStaticSampler( sampler );
    if ( !mainRs.Build( device ) )
        return false;
    AO.MainRootSig = mainRs.RootSig();

    // --- Blur pass root sig: b0 8x32-bit BlurCB, t0+t1 SRV table (AO input + depth), u0 UAV table ---
    D3D12RootLayout& blurRs = Layout( "AOBlur" );
    blurRs.AddConstants( 0, 8, D3D12_SHADER_VISIBILITY_ALL );    // 0: b0 BlurCB
    // 1: t0 BlurAOTex, t1 BlurDepthTex. Volatile: both AO targets go back to UAV while this table is still bound.
    blurRs.AddTable( D3D12RootLayout::SRVRange( 0, 2 ), D3D12_SHADER_VISIBILITY_ALL );
    blurRs.AddTable( D3D12RootLayout::UAVRange( 0 ), D3D12_SHADER_VISIBILITY_ALL );   // 2: u0 OutputAO
    blurRs.AddStaticSampler( sampler );
    if ( !blurRs.Build( device ) )
        return false;
    AO.BlurRootSig = blurRs.RootSig();

    if ( !m_Shaders->CompileFromFile( "SSAO.hlsl", "CSMain", Shadermodel_CS, AO.MainCsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    if ( !m_Shaders->CompileFromFile( "SSAO.hlsl", "CSBlur", Shadermodel_CS, AO.BlurCsBlob.ReleaseAndGetAddressOf() ) )
        return false;

    mainRs.ValidateShaders( { { AO.MainCsBlob.Get(), "SSAO.hlsl:CSMain", D3D12_SHADER_VISIBILITY_ALL } } );
    blurRs.ValidateShaders( { { AO.BlurCsBlob.Get(), "SSAO.hlsl:CSBlur", D3D12_SHADER_VISIBILITY_ALL } } );

    Rhi::ComputePipelineStateDesc mainPso = {};
    mainPso.pRootSignature = AO.MainRootSig.Get();
    mainPso.CS = { AO.MainCsBlob->GetBufferPointer(), AO.MainCsBlob->GetBufferSize() };
    if ( FAILED( device->CreateComputePipelineState( &mainPso, AO.MainPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateComputePipelineState failed (AO main)." );
        return false;
    }
    Rhi::ComputePipelineStateDesc blurPso = {};
    blurPso.pRootSignature = AO.BlurRootSig.Get();
    blurPso.CS = { AO.BlurCsBlob->GetBufferPointer(), AO.BlurCsBlob->GetBufferSize() };
    if ( FAILED( device->CreateComputePipelineState( &blurPso, AO.BlurPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateComputePipelineState failed (AO blur)." );
        return false;
    }
    return true;
}

bool D3D12PipelineState::CreateGtao() {
    // Intel XeGTAO — what AOMode::AO_ASSAO selects on D3D12 (Shaders/D3D12/XeGTAO.hlsl drives the vendored
    // XeGTAO.h/.hlsli next to it). One root signature for all eight passes:
    //   0 = b0, 24 root constants: XeGTAO's GTAOConstants block (see the static_assert in D3D12GTAO.cpp).
    //   1 = b1, 28 root constants: the bindless heap indices for whichever pass is dispatching, plus the
    //       normal-source flag and the view matrix LoadNormal needs for the G-buffer normal path.
    // Every texture and UAV is fetched through ResourceDescriptorHeap (SM6.6), so there are no descriptor
    // tables — hence CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED, the same shape as the TAA resolve.
    // Non-fatal throughout: RenderGTAO() guards on the PSOs and the AO chain falls back to the simple SSAO path.
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    D3D12RootLayout& rs = Layout( "Gtao" );
    rs.AddConstants( 0, 24, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 GTAOConstants
    rs.AddConstants( 1, 28, D3D12_SHADER_VISIBILITY_ALL );   // 1: b1 GTAOBindingsCB
    // s0 point-clamp: XeGTAO gathers depth quads and samples explicit MIP levels. Any filtering would blend
    // across depth discontinuities and, per Intel's note in the main pass, interpolate depths within a MIP.
    rs.AddStaticSampler( D3D12RootLayout::SamplerPoint( 0, D3D12_SHADER_VISIBILITY_ALL ) );
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    Gtao.RootSig = rs.RootSig();

    // Compile + PSO in one step per entry point; the whole feature is all-or-nothing (a missing quality level
    // would silently downgrade at runtime), so any failure aborts and leaves every Gtao PSO null.
    auto makePass = [&]( const char* entry, ID3DBlob** blob, Rhi::PipelineState** pso ) -> bool {
        if ( !m_Shaders->CompileFromFile( "XeGTAO.hlsl", entry, Shadermodel_CS, blob ) )
            return false;
        rs.ValidateShaders( { { *blob, entry, D3D12_SHADER_VISIBILITY_ALL } } );
        Rhi::ComputePipelineStateDesc desc = {};
        desc.pRootSignature = Gtao.RootSig.Get();
        desc.CS = { ( *blob )->GetBufferPointer(), ( *blob )->GetBufferSize() };
        if ( FAILED( device->CreateComputePipelineState( &desc, pso ) ) ) {
            Logging::Wrn( "D3D12: CreateComputePipelineState failed (XeGTAO {}).", entry );
            return false;
        }
        return true;
        };

    // Intel's quality tiers, in GTAOSettings::QualityLevel order.
    static const char* const kMainEntries[4] = { "CSGTAOLow", "CSGTAOMedium", "CSGTAOHigh", "CSGTAOUltra" };

    if ( !makePass( "CSDownsampleDepth", Gtao.DownsampleCsBlob.ReleaseAndGetAddressOf(), Gtao.DownsamplePSO.ReleaseAndGetAddressOf() )
        || !makePass( "CSPrefilterDepths16x16", Gtao.PrefilterCsBlob.ReleaseAndGetAddressOf(), Gtao.PrefilterPSO.ReleaseAndGetAddressOf() )
        || !makePass( "CSGenerateNormals", Gtao.NormalsCsBlob.ReleaseAndGetAddressOf(), Gtao.NormalsPSO.ReleaseAndGetAddressOf() )
        || !makePass( "CSDenoisePass", Gtao.DenoiseCsBlob.ReleaseAndGetAddressOf(), Gtao.DenoisePSO.ReleaseAndGetAddressOf() )
        || !makePass( "CSDenoiseLastPass", Gtao.DenoiseLastCsBlob.ReleaseAndGetAddressOf(), Gtao.DenoiseLastPSO.ReleaseAndGetAddressOf() ) ) {
        return false;
    }
    for ( int q = 0; q < 4; ++q ) {
        if ( !makePass( kMainEntries[q], Gtao.MainCsBlob[q].ReleaseAndGetAddressOf(), Gtao.MainPSO[q].ReleaseAndGetAddressOf() ) )
            return false;
    }
    return true;
}

bool D3D12PipelineState::CreateSsgi() {
    // b0 MotionCB (camera matrices) + b1 SsgiCB root constants; every texture is bindless.
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    D3D12RootLayout& rs = Layout( "Ssgi" );
    rs.AddCBV( 0, D3D12_SHADER_VISIBILITY_ALL, 0, D3D12RootLayout::RootDataStatic );   // 0: b0 MotionCB
    rs.AddConstants( 1, 28, D3D12_SHADER_VISIBILITY_ALL );                              // 1: b1 SsgiCB
    rs.AddStaticSampler( D3D12RootLayout::SamplerPoint( 0, D3D12_SHADER_VISIBILITY_ALL ) );
    rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 1, D3D12_SHADER_VISIBILITY_ALL ) );
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    Ssgi.RootSig = rs.RootSig();

    auto makePass = [&]( const char* entry, ID3DBlob** blob, Rhi::PipelineState** pso ) -> bool {
        if ( !m_Shaders->CompileFromFile( "SSGI.hlsl", entry, Shadermodel_CS, blob ) )
            return false;
        rs.ValidateShaders( { { *blob, "SSGI.hlsl", D3D12_SHADER_VISIBILITY_ALL } } );
        Rhi::ComputePipelineStateDesc desc = {};
        desc.pRootSignature = Ssgi.RootSig.Get();
        desc.CS = { ( *blob )->GetBufferPointer(), ( *blob )->GetBufferSize() };
        if ( FAILED( device->CreateComputePipelineState( &desc, pso ) ) ) {
            Logging::Wrn( "D3D12: CreateComputePipelineState failed (SSGI {}).", entry );
            return false;
        }
        return true;
    };
    return makePass( "CSTrace", Ssgi.TraceCsBlob.ReleaseAndGetAddressOf(), Ssgi.TracePSO.ReleaseAndGetAddressOf() )
        && makePass( "CSTemporal", Ssgi.TemporalCsBlob.ReleaseAndGetAddressOf(), Ssgi.TemporalPSO.ReleaseAndGetAddressOf() )
        && makePass( "CSBlur", Ssgi.BlurCsBlob.ReleaseAndGetAddressOf(), Ssgi.BlurPSO.ReleaseAndGetAddressOf() );
}

bool D3D12PipelineState::CreateDdgi() {
    Rhi::Device* device = m_Device;
    if ( !device || !device->GetCaps().RayQuery ) return true;   // nothing to build; Ddgi PSOs stay null

    // b0 shadow CB (sun, sky, DDGI block), b1 DdgiCB root constants, t0 the frame's lights; the rest is bindless
    D3D12RootLayout& rs = Layout( "Ddgi" );
    rs.AddCBV( 0, D3D12_SHADER_VISIBILITY_ALL );                // 0: b0 ShadowCB
    rs.AddConstants( 1, 23, D3D12_SHADER_VISIBILITY_ALL );      // 1: b1 DdgiCB
    rs.AddSRV( 0, D3D12_SHADER_VISIBILITY_ALL );                // 2: t0 lights
    rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 0, D3D12_SHADER_VISIBILITY_ALL, D3D12_TEXTURE_ADDRESS_MODE_WRAP ) );
    rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 1, D3D12_SHADER_VISIBILITY_ALL ) );
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    Ddgi.RootSig = rs.RootSig();

    auto makePass = [&]( const char* entry, ID3DBlob** blob, Rhi::PipelineState** pso ) -> bool {
        if ( !m_Shaders->CompileFromFile( "DDGI.hlsl", entry, Shadermodel_CS, blob ) )
            return false;
        rs.ValidateShaders( { { *blob, "DDGI.hlsl", D3D12_SHADER_VISIBILITY_ALL } } );
        Rhi::ComputePipelineStateDesc desc = {};
        desc.pRootSignature = Ddgi.RootSig.Get();
        desc.CS = { ( *blob )->GetBufferPointer(), ( *blob )->GetBufferSize() };
        if ( FAILED( device->CreateComputePipelineState( &desc, pso ) ) ) {
            Logging::Wrn( "D3D12: CreateComputePipelineState failed (DDGI {}).", entry );
            return false;
        }
        return true;
    };
    return makePass( "CSTrace", Ddgi.TraceCsBlob.ReleaseAndGetAddressOf(), Ddgi.TracePSO.ReleaseAndGetAddressOf() )
        && makePass( "CSUpdateIrradiance", Ddgi.IrradianceCsBlob.ReleaseAndGetAddressOf(), Ddgi.IrradiancePSO.ReleaseAndGetAddressOf() )
        && makePass( "CSUpdateDistance", Ddgi.DistanceCsBlob.ReleaseAndGetAddressOf(), Ddgi.DistancePSO.ReleaseAndGetAddressOf() );
}

bool D3D12PipelineState::CreateMotion() {
    // Motion-vector G-buffer support passes (D3D12Motion.cpp). Non-fatal throughout: the engine guards on each
    // PSO, and losing them costs the fill (leaving sky/grass/water at the clear sentinel) or the debug view,
    // never the frame. The per-object velocity/normal writes are in the *GBuf prepass PSOs, not here.
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    // --- Fill pass: b0 MotionCB root CBV (3 matrices — too big for root constants), b1 4x32-bit indices/size.
    // Fully bindless (SM6.6 ResourceDescriptorHeap) for both the depth SRV and the velocity UAV, so there is no
    // descriptor table and nothing to rebind per frame — same shape as the god-ray compute passes.
    D3D12RootLayout& fillRs = Layout( "MotionFill" );
    // UploadMotionConstants wrote this at the top of the frame; FillCameraVelocity runs at the end.
    fillRs.AddCBV( 0, D3D12_SHADER_VISIBILITY_ALL, 0, D3D12RootLayout::RootDataStatic );   // 0: b0 MotionCB
    fillRs.AddConstants( 1, 4, D3D12_SHADER_VISIBILITY_ALL );   // 1: b1 FillCB { depthIdx, velUavIdx, w, h }
    if ( !fillRs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    Motion.FillRootSig = fillRs.RootSig();

    if ( !m_Shaders->CompileFromFile( "CameraVelocity.hlsl", "CSMain", Shadermodel_CS, Motion.FillCsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    fillRs.ValidateShaders( { { Motion.FillCsBlob.Get(), "CameraVelocity.hlsl:CSMain", D3D12_SHADER_VISIBILITY_ALL } } );

    Rhi::ComputePipelineStateDesc fillPso = {};
    fillPso.pRootSignature = Motion.FillRootSig.Get();
    fillPso.CS = { Motion.FillCsBlob->GetBufferPointer(), Motion.FillCsBlob->GetBufferSize() };
    if ( FAILED( device->CreateComputePipelineState( &fillPso, Motion.FillPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateComputePipelineState failed (camera-velocity fill)." );
        return false;
    }

    // --- Debug overlay: fullscreen triangle over the finished display image. b0 4x32-bit { srcIdx, mode,
    // amplification, pad }, one point-clamp static sampler, bindless source. RTV format is DisplayFormat (NOT
    // SwapchainFormat) so it composites correctly when real HDR scanout is on — same rule every other
    // display-space pass follows.
    D3D12RootLayout& dbgRs = Layout( "MotionDebug" );
    dbgRs.AddConstants( 0, 4, D3D12_SHADER_VISIBILITY_PIXEL );  // 0: b0 MotionDebugCB
    dbgRs.AddStaticSampler( D3D12RootLayout::SamplerPoint( 0, D3D12_SHADER_VISIBILITY_PIXEL ) );
    if ( !dbgRs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                             | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    Motion.DebugRootSig = dbgRs.RootSig();

    if ( !m_Shaders->CompileFromFile( "MotionDebug.hlsl", "VSFullscreen", Shadermodel_VS, Motion.DebugVsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "MotionDebug.hlsl", "PSMain", Shadermodel_PS, Motion.DebugPsBlob.ReleaseAndGetAddressOf() ) ) {
        Logging::Wrn( "D3D12: MotionDebug.hlsl failed to compile — the velocity/normal debug overlay is unavailable." );
        Motion.DebugPSO.Reset();
        return true;   // the fill pass above is the part that matters; the overlay is developer-only
    }
    dbgRs.ValidateShaders( {
        { Motion.DebugVsBlob.Get(), "MotionDebug.hlsl:VSFullscreen", D3D12_SHADER_VISIBILITY_VERTEX },
        { Motion.DebugPsBlob.Get(), "MotionDebug.hlsl:PSMain",       D3D12_SHADER_VISIBILITY_PIXEL  },
    } );

    Rhi::GraphicsPipelineStateDesc dbgPso = {};
    dbgPso.pRootSignature = Motion.DebugRootSig.Get();
    dbgPso.VS = { Motion.DebugVsBlob->GetBufferPointer(), Motion.DebugVsBlob->GetBufferSize() };
    dbgPso.PS = { Motion.DebugPsBlob->GetBufferPointer(), Motion.DebugPsBlob->GetBufferSize() };
    dbgPso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    dbgPso.NumRenderTargets = 1;
    dbgPso.RTVFormats[0] = DisplayFormat;
    dbgPso.SampleDesc.Count = 1;
    dbgPso.SampleMask = UINT_MAX;
    dbgPso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    dbgPso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    dbgPso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    dbgPso.DepthStencilState.DepthEnable = FALSE;   // it replaces the image outright, no depth involved
    dbgPso.DepthStencilState.StencilEnable = FALSE;
    if ( FAILED( device->CreateGraphicsPipelineState( &dbgPso, Motion.DebugPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (motion debug overlay)." );
        Motion.DebugPSO.Reset();
    }
    return true;
}

bool D3D12PipelineState::CreateTaa() {
    // Intel's Graphics Optimized TAA resolve (Shaders/D3D12/TAAResolve.hlsl). Non-fatal: RenderTAA guards on the
    // PSO and the frame simply stays un-anti-aliased (or on SMAA) if this fails.
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    // 0 = b0 MotionCB as a ROOT CBV: the SAME three matrices the G-buffer prepass and the camera-velocity fill
    // bind. The resolve needs InvUnjitteredViewProj + PrevViewProj to reconstruct the expected previous depth,
    // which is how the depth-confidence test works without Intel's third velocity channel (the motion-vector
    // buffer stays a 2-channel RG16F for the other temporal consumers). Three matrices are far past the
    // root-constant budget, hence a CBV.
    // 1 = b1 18 root constants (resolution, this frame's AND the previous frame's jitter, frame number, feature
    // flags, six bindless heap indices and the depth tolerance). Every texture and the output UAV are fetched
    // through ResourceDescriptorHeap, so there is no descriptor table at all — hence
    // CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED.
    D3D12RootLayout& rs = Layout( "Taa" );
    // Same once-per-frame MotionCB the prepass reads — final long before the TAA resolve binds it.
    rs.AddCBV( 0, D3D12_SHADER_VISIBILITY_ALL, 0, D3D12RootLayout::RootDataStatic );   // 0: b0 MotionCB
    rs.AddConstants( 1, 19, D3D12_SHADER_VISIBILITY_ALL );   // 1: b1 TaaCB
    // s0 linear-clamp: the bicubic/bilinear history fetches. s1 point-clamp: the depth gathers, which must not
    // filter across a depth discontinuity.
    rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 0, D3D12_SHADER_VISIBILITY_ALL,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP ) );
    rs.AddStaticSampler( D3D12RootLayout::SamplerPoint( 1, D3D12_SHADER_VISIBILITY_ALL ) );
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    Taa.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "TAAResolve.hlsl", "CSMain", Shadermodel_CS, Taa.CsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    rs.ValidateShaders( { { Taa.CsBlob.Get(), "TAAResolve.hlsl:CSMain", D3D12_SHADER_VISIBILITY_ALL } } );

    Rhi::ComputePipelineStateDesc pso = {};
    pso.pRootSignature = Taa.RootSig.Get();
    pso.CS = { Taa.CsBlob->GetBufferPointer(), Taa.CsBlob->GetBufferSize() };
    if ( FAILED( device->CreateComputePipelineState( &pso, Taa.PSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateComputePipelineState failed (TAA resolve)." );
        return false;
    }
    return true;
}

bool D3D12PipelineState::CreateDoF() {
    // Depth of field (Shaders/D3D12/DoF.hlsl) — the compute port of D3D11PFX_DepthOfField::RenderCS. Non-fatal:
    // RenderDepthOfField guards on every PSO and simply leaves the scene in focus if this fails.
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    // One root signature for all four PSOs — the three compute ones and the graphics composite: b0 as 16 root
    // constants (the three tuning values, the history-valid flag, six bindless heap indices and the two
    // resolutions — see DoF.hlsl's DoFCB). Every texture and UAV is fetched through ResourceDescriptorHeap, so
    // there is no descriptor table — hence CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED, same as the TAA resolve above.
    // The composite draws a fullscreen triangle off SV_VertexID, so no ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT.
    D3D12RootLayout& rs = Layout( "DoF" );
    rs.AddConstants( 0, 16, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 DoFCB
    // s0 linear-clamp only. The one place the D3D11 shader deliberately avoids filtering — the half-res pass's
    // centre depth — uses Load() rather than a point sampler, so there is nothing for an s1 to do here.
    rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 0, D3D12_SHADER_VISIBILITY_ALL,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP ) );
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    DoF.RootSig = rs.RootSig();

    // The Gaussian variant is the same CSBlur entry point recompiled with DOF_GAUSS_BLUR — exactly how the D3D11
    // side splits CS_PFX_DoF into CS_PFX_DoF / CS_PFX_DoF_Gauss.
    const D3D_SHADER_MACRO gaussMacros[] = { { "DOF_GAUSS_BLUR", "1" }, { nullptr, nullptr } };
    const D3D_SHADER_MACRO gaussVMacros[] = { { "DOF_GAUSS_BLUR", "1" }, { "DOF_GAUSS_VERTICAL", "1" }, { nullptr, nullptr } };
    if ( !m_Shaders->CompileFromFile( "DoF.hlsl", "CSFocusResolve", Shadermodel_CS, DoF.FocusCsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "DoF.hlsl", "CSBlur", Shadermodel_CS, DoF.BlurCsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "DoF.hlsl", "CSBlur", Shadermodel_CS, DoF.GaussCsBlob.ReleaseAndGetAddressOf(), gaussMacros )
        || !m_Shaders->CompileFromFile( "DoF.hlsl", "CSBlur", Shadermodel_CS, DoF.GaussVCsBlob.ReleaseAndGetAddressOf(), gaussVMacros )
        || !m_Shaders->CompileFromFile( "DoF.hlsl", "VSFullscreen", Shadermodel_VS, DoF.CompositeVsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "DoF.hlsl", "PSComposite", Shadermodel_PS, DoF.CompositePsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    rs.ValidateShaders( {
        { DoF.FocusCsBlob.Get(),     "DoF.hlsl:CSFocusResolve",           D3D12_SHADER_VISIBILITY_ALL    },
        { DoF.BlurCsBlob.Get(),      "DoF.hlsl:CSBlur",                   D3D12_SHADER_VISIBILITY_ALL    },
        { DoF.GaussCsBlob.Get(),     "DoF.hlsl:CSBlur (DOF_GAUSS_BLUR)",  D3D12_SHADER_VISIBILITY_ALL    },
        { DoF.GaussVCsBlob.Get(),    "DoF.hlsl:CSBlur (DOF_GAUSS_VERTICAL)", D3D12_SHADER_VISIBILITY_ALL },
        { DoF.CompositeVsBlob.Get(), "DoF.hlsl:VSFullscreen",             D3D12_SHADER_VISIBILITY_VERTEX },
        { DoF.CompositePsBlob.Get(), "DoF.hlsl:PSComposite",              D3D12_SHADER_VISIBILITY_PIXEL  },
        } );

    struct { ID3DBlob* cs; Microsoft::WRL::ComPtr<Rhi::PipelineState>* pso; const char* name; } passes[] = {
        { DoF.FocusCsBlob.Get(), &DoF.FocusPSO, "focus resolve" },
        { DoF.BlurCsBlob.Get(),  &DoF.BlurPSO,  "bokeh blur" },
        { DoF.GaussCsBlob.Get(), &DoF.GaussPSO, "gaussian blur" },
        { DoF.GaussVCsBlob.Get(), &DoF.GaussVPSO, "vertical gaussian blur" },
    };
    for ( const auto& p : passes ) {
        Rhi::ComputePipelineStateDesc pso = {};
        pso.pRootSignature = DoF.RootSig.Get();
        pso.CS = { p.cs->GetBufferPointer(), p.cs->GetBufferSize() };
        if ( FAILED( device->CreateComputePipelineState( &pso, p.pso->ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: CreateComputePipelineState failed (depth of field, {}).", p.name );
            return false;
        }
    }

    // Composite: fullscreen triangle blended straight onto the HDR scene colour. SRC_ALPHA/INV_SRC_ALPHA is
    // exactly the lerp(sharp, blur, coc) the pass used to compute by hand, so the scene colour never has to be
    // read as a texture and no scratch target or copy-back is needed. Alpha is masked out of the write so the
    // target keeps its own; the PS uses that channel for the blend factor only.
    Rhi::GraphicsPipelineStateDesc gpso = {};
    gpso.pRootSignature = DoF.RootSig.Get();
    gpso.VS = { DoF.CompositeVsBlob->GetBufferPointer(), DoF.CompositeVsBlob->GetBufferSize() };
    gpso.PS = { DoF.CompositePsBlob->GetBufferPointer(), DoF.CompositePsBlob->GetBufferSize() };
    gpso.InputLayout = { nullptr, 0 };
    gpso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    gpso.NumRenderTargets = 1;
    gpso.RTVFormats[0] = kSceneColorFormat;
    gpso.DSVFormat = DXGI_FORMAT_UNKNOWN;
    gpso.SampleDesc.Count = 1;
    gpso.SampleMask = UINT_MAX;
    gpso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    gpso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    gpso.RasterizerState.DepthClipEnable = TRUE;
    gpso.BlendState.RenderTarget[0].BlendEnable = TRUE;
    gpso.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
    gpso.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    gpso.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
    gpso.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ZERO;
    gpso.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ONE;
    gpso.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
    gpso.BlendState.RenderTarget[0].RenderTargetWriteMask =
        D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
    gpso.DepthStencilState.DepthEnable = FALSE;
    gpso.DepthStencilState.StencilEnable = FALSE;
    if ( FAILED( device->CreateGraphicsPipelineState( &gpso, DoF.CompositePSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (depth of field, composite)." );
        return false;
    }
    return true;
}

bool D3D12PipelineState::CreateSky() {
    // Procedural atmospheric-scattering sky dome (Shaders/D3D12/Sky.hlsl) — the replacement for Gothic's
    // fixed-function sky. Non-fatal: DrawAtmosphereSkyDome() guards on both PSOs and DrawSky() falls back to
    // zCSkyController_Outdoor::RenderSkyPre() if either is missing, so a failed compile costs performance,
    // never the sky itself.
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    D3D12RootLayout& rs = Layout( "Sky" );
    rs.AddConstants( 0, 16, D3D12_SHADER_VISIBILITY_VERTEX );   // 0: b0 ViewProj
    // 1: b1 Atmosphere — a real CBV, not root constants: AtmosphereConstantBuffer is 128 bytes (32 DWORDs) and
    // it is the same struct D3D11 uploads, filled once per frame by GSky::RenderSky() — i.e. final before
    // DrawSky binds it, and untouched for the rest of the frame.
    rs.AddCBV( 1, D3D12_SHADER_VISIBILITY_PIXEL, 0, D3D12RootLayout::RootDataStatic );
    rs.AddConstants( 2, 16, D3D12_SHADER_VISIBILITY_VERTEX );   // 2: b2 World (dome scale + camera translation)
    // 3: b3 SkyMaterialCB — { cloud/night/moon SRV slots + pad, moon centre px, moon half-size px, moon colour }
    rs.AddConstants( 3, 12, D3D12_SHADER_VISIBILITY_PIXEL );
    Sky.PullRootParam = rs.AddSRV( 0, D3D12_SHADER_VISIBILITY_VERTEX );   // 4: t0 dome VB (VERTEX_PULL only). 48 DWORDs.
    // s0: linear WRAP — both sky layers are scrolled by world XZ well outside [0,1] and are authored to tile
    // (D3D11 samples them through its SS_Linear wrap sampler).
    rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 0, D3D12_SHADER_VISIBILITY_PIXEL,
        D3D12_TEXTURE_ADDRESS_MODE_WRAP ) );
    // s1: linear CLAMP for the moon sprite — it is a bounded decal, not a tiling layer, so wrapping would
    // smear the opposite edge back in along the sprite border.
    rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 1, D3D12_SHADER_VISIBILITY_PIXEL,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP ) );

    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                          | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    Sky.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "Sky.hlsl", "VSMain", Shadermodel_VS, Sky.VsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "Sky.hlsl", "PSMain", Shadermodel_PS, Sky.PsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "Sky.hlsl", "PSMainOuter", Shadermodel_PS, Sky.OuterPsBlob.ReleaseAndGetAddressOf() ) )
        return false;

    if ( !m_Shaders->CompileFromFile( "Sky.hlsl", "VSMain", Shadermodel_VS, Sky.VsBlobPull.ReleaseAndGetAddressOf(), kVertexPullDefines ) )
        VertexPullFailed = true;

    rs.ValidateShaders( {
        { Sky.VsBlobPull.Get(),  "Sky.hlsl:VSMain[pull]", D3D12_SHADER_VISIBILITY_VERTEX },
        { Sky.VsBlob.Get(),      "Sky.hlsl:VSMain",      D3D12_SHADER_VISIBILITY_VERTEX },
        { Sky.PsBlob.Get(),      "Sky.hlsl:PSMain",      D3D12_SHADER_VISIBILITY_PIXEL  },
        { Sky.OuterPsBlob.Get(), "Sky.hlsl:PSMainOuter", D3D12_SHADER_VISIBILITY_PIXEL  },
    } );

    // GSky's dome is a raw ExVertexStruct buffer (stride 60, Position at offset 0) — MeshInfo::Create uploads
    // the CPU struct unpacked, unlike the world/VOB paths' 36-byte ExVertexStructGPU. Only POSITION is read:
    // the cloud layers are sampled by world XZ, so the dome's own UVs/normals/colour are all unused.
    const D3D12_INPUT_ELEMENT_DESC layout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };

    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = Sky.RootSig.Get();
    pso.VS = { Sky.VsBlob->GetBufferPointer(), Sky.VsBlob->GetBufferSize() };
    pso.PS = { Sky.PsBlob->GetBufferPointer(), Sky.PsBlob->GetBufferSize() };
    pso.InputLayout = { layout, _countof( layout ) };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = kSceneColorFormat;   // the HDR scene target; the dome writes linear radiance
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    // CM_CULL_BACK, exactly as D3D11's DrawSky sets it — the camera sits INSIDE the dome, so the front faces
    // are the ones pointing away and back-face culling is what keeps the near hemisphere from occluding the far.
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    // Depth test ON, depth write OFF, GREATER_EQUAL (reversed-Z): the sky must never occlude anything, it only
    // fills where nothing else drew. D3D11 uses the identical trio.
    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;

    if ( FAILED( device->CreateGraphicsPipelineState( &pso, Sky.PSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (sky dome)." );
        return false;
    }
    CreatePullTwin( pso, Sky.VsBlobPull.Get(), Sky.PSOPull.ReleaseAndGetAddressOf(), "sky dome" );

    pso.PS = { Sky.OuterPsBlob->GetBufferPointer(), Sky.OuterPsBlob->GetBufferSize() };
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, Sky.OuterPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (sky dome, outer)." );
        return false;
    }
    CreatePullTwin( pso, Sky.VsBlobPull.Get(), Sky.OuterPSOPull.ReleaseAndGetAddressOf(), "sky dome (outer)" );
    return true;
}

bool D3D12PipelineState::CreateSkyIbl() {
    // Sky image-based lighting (Shaders/D3D12/SkyIbl.hlsl) — the indirect-light source that replaces the flat
    // greyscale ambient in PBRLighting.hlsl's ComputeSunLightingPBR. Non-fatal: RenderSkyIBL() guards on every
    // PSO below, and the lit shaders fall back to the old flat ambient whenever the cube indices are invalid.
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    // s0: linear WRAP is wrong for cube faces (it would bleed across the seam); CLAMP is what cube sampling
    // wants, and the hardware handles the cross-face filtering itself.
    const D3D12_STATIC_SAMPLER_DESC sampler =
        D3D12RootLayout::SamplerLinear( 0, D3D12_SHADER_VISIBILITY_ALL );

    // --- Radiance root sig: b0 24x32-bit SkyRadianceCB, u0 UAV table, b2 the sky dome's Atmosphere CB ---
    D3D12RootLayout& radianceRs = Layout( "SkyIblRadiance" );
    radianceRs.AddConstants( 0, 24, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 SkyRadianceCB
    radianceRs.AddTable( D3D12RootLayout::UAVRange( 0 ), D3D12_SHADER_VISIBILITY_ALL );   // 1: u0 OutputCube
    radianceRs.AddCBV( 2, D3D12_SHADER_VISIBILITY_ALL );             // 2: b2 AtmoCB
    if ( !radianceRs.Build( device ) )
        return false;
    SkyIbl.RadianceRootSig = radianceRs.RootSig();

    // --- Filter root sig (prefilter + irradiance): b1 4x32-bit PrefilterCB, t0 mip-0 SRV table, u0 UAV table ---
    D3D12RootLayout& filterRs = Layout( "SkyIblFilter" );
    filterRs.AddConstants( 1, 4, D3D12_SHADER_VISIBILITY_ALL );      // 0: b1 PrefilterCB
    // 1: t0 TX_SkySource (mip-0-only cube view)
    filterRs.AddTable( D3D12RootLayout::SRVRange( 0 ), D3D12_SHADER_VISIBILITY_ALL );
    filterRs.AddTable( D3D12RootLayout::UAVRange( 0 ), D3D12_SHADER_VISIBILITY_ALL );     // 2: u0 OutputCube
    filterRs.AddStaticSampler( sampler );
    if ( !filterRs.Build( device ) )
        return false;
    SkyIbl.FilterRootSig = filterRs.RootSig();

    if ( !m_Shaders->CompileFromFile( "SkyIbl.hlsl", "CSSkyRadiance", Shadermodel_CS, SkyIbl.RadianceCsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    if ( !m_Shaders->CompileFromFile( "SkyIbl.hlsl", "CSPrefilter", Shadermodel_CS, SkyIbl.PrefilterCsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    if ( !m_Shaders->CompileFromFile( "SkyIbl.hlsl", "CSIrradiance", Shadermodel_CS, SkyIbl.IrradianceCsBlob.ReleaseAndGetAddressOf() ) )
        return false;

    radianceRs.ValidateShaders( { { SkyIbl.RadianceCsBlob.Get(), "SkyIbl.hlsl:CSSkyRadiance", D3D12_SHADER_VISIBILITY_ALL } } );
    filterRs.ValidateShaders( {
        { SkyIbl.PrefilterCsBlob.Get(),  "SkyIbl.hlsl:CSPrefilter",  D3D12_SHADER_VISIBILITY_ALL },
        { SkyIbl.IrradianceCsBlob.Get(), "SkyIbl.hlsl:CSIrradiance", D3D12_SHADER_VISIBILITY_ALL },
    } );

    struct { Rhi::RootSignature* rs; ID3DBlob* cs; Rhi::PipelineState** pso; const char* name; } psos[] = {
        { SkyIbl.RadianceRootSig.Get(), SkyIbl.RadianceCsBlob.Get(),   SkyIbl.RadiancePSO.ReleaseAndGetAddressOf(),   "SkyIbl radiance" },
        { SkyIbl.FilterRootSig.Get(),   SkyIbl.PrefilterCsBlob.Get(),  SkyIbl.PrefilterPSO.ReleaseAndGetAddressOf(),  "SkyIbl prefilter" },
        { SkyIbl.FilterRootSig.Get(),   SkyIbl.IrradianceCsBlob.Get(), SkyIbl.IrradiancePSO.ReleaseAndGetAddressOf(), "SkyIbl irradiance" },
    };
    for ( const auto& p : psos ) {
        Rhi::ComputePipelineStateDesc pd = {};
        pd.pRootSignature = p.rs;
        pd.CS = { p.cs->GetBufferPointer(), p.cs->GetBufferSize() };
        if ( FAILED( device->CreateComputePipelineState( &pd, p.pso ) ) ) {
            Logging::Wrn( "D3D12: CreateComputePipelineState failed ({}).", p.name );
            return false;
        }
    }
    return true;
}

bool D3D12PipelineState::CreateFog() {
    // Height fog + god rays (plan item #5) — mirrors D3D11's PostFX composition (D3D11PfxRenderer::
    // RenderPostFXComposition + D3D11PFX_GodRays::RenderToTextureCS). Non-fatal on failure:
    // RenderFogAndGodRays() guards on every PSO below.
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    // --- God-ray compute root sig (shared by CSMask + CSZoom) ---
    // b0: 12 root constants. CSMask reads the first 4 (3 heap indices + pad), CSZoom all 12 (blur params +
    // 2 heap indices) — two cbuffers declared at b0 in the same file, only the one an entry point references
    // survives into that PSO (same pattern as SSAO.hlsl's SSAOCB/BlurCB). Everything else is bindless.
    D3D12RootLayout& godRayRs = Layout( "FogGodRay" );
    godRayRs.AddConstants( 0, 12, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0
    D3D12_STATIC_SAMPLER_DESC godRaySampler = D3D12RootLayout::SamplerLinear( 0, D3D12_SHADER_VISIBILITY_ALL );
    godRaySampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;   // s0 SS_LinearClamp
    godRayRs.AddStaticSampler( godRaySampler );
    if ( !godRayRs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )   // SM6.6 ResourceDescriptorHeap
        return false;
    Fog.GodRayRootSig = godRayRs.RootSig();

    // --- Composition graphics root sig: b0 height-fog CBV, b1 atmosphere CBV, b2 4 root consts ---
    D3D12RootLayout& compositeRs = Layout( "FogComposite" );
    // Both are per-frame ring writes RenderFogAndGodRays completes before binding them.
    compositeRs.AddCBV( 0, D3D12_SHADER_VISIBILITY_PIXEL, 0, D3D12RootLayout::RootDataStatic );   // 0: b0 PFXBuffer (HeightfogConstantBuffer)
    compositeRs.AddCBV( 1, D3D12_SHADER_VISIBILITY_PIXEL, 0, D3D12RootLayout::RootDataStatic );   // 1: b1 Atmosphere (AtmosphereConstantBuffer)
    // 2: b2 FogCompositeCB { depthIdx, godRaysIdx, flags, halfIdx, halfDepthIdx, pad[3] }
    compositeRs.AddConstants( 2, 8, D3D12_SHADER_VISIBILITY_PIXEL );
    compositeRs.AddCBV( 3, D3D12_SHADER_VISIBILITY_PIXEL, 0, D3D12RootLayout::RootDataStatic );   // 3: b3 shadow CB (its DDGI block)
    // s0: god-ray upscale (quarter -> full res); s1: depth (1:1, never filtered).
    D3D12_STATIC_SAMPLER_DESC upscaleSampler = D3D12RootLayout::SamplerLinear( 0, D3D12_SHADER_VISIBILITY_PIXEL );
    upscaleSampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    compositeRs.AddStaticSampler( upscaleSampler );
    compositeRs.AddStaticSampler( D3D12RootLayout::SamplerPoint( 1, D3D12_SHADER_VISIBILITY_PIXEL ) );
    if ( !compositeRs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    Fog.CompositeRootSig = compositeRs.RootSig();

    if ( !m_Shaders->CompileFromFile( "GodRays.hlsl", "CSMask", Shadermodel_CS, Fog.MaskCsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "GodRays.hlsl", "CSZoom", Shadermodel_CS, Fog.ZoomCsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "HeightFog.hlsl", "VSFullscreen", Shadermodel_VS, Fog.CompositeVsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "HeightFog.hlsl", "PSComposite", Shadermodel_PS, Fog.CompositePsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    // Half-resolution path: optional, the full-resolution composite stays the fallback.
    const bool halfShaders = m_Shaders->CompileFromFile( "HeightFog.hlsl", "PSFogHalf", Shadermodel_PS, Fog.HalfPsBlob.ReleaseAndGetAddressOf() )
        && m_Shaders->CompileFromFile( "HeightFog.hlsl", "PSUpsample", Shadermodel_PS, Fog.UpsamplePsBlob.ReleaseAndGetAddressOf() );
    const bool skyVisShader = m_Shaders->CompileFromFile( "HeightFog.hlsl", "PSViewerSkyVis", Shadermodel_PS, Fog.SkyVisPsBlob.ReleaseAndGetAddressOf() );

    godRayRs.ValidateShaders( {
        { Fog.MaskCsBlob.Get(), "GodRays.hlsl:CSMask", D3D12_SHADER_VISIBILITY_ALL },
        { Fog.ZoomCsBlob.Get(), "GodRays.hlsl:CSZoom", D3D12_SHADER_VISIBILITY_ALL },
    } );
    compositeRs.ValidateShaders( {
        { Fog.CompositeVsBlob.Get(), "HeightFog.hlsl:VSFullscreen", D3D12_SHADER_VISIBILITY_VERTEX },
        { Fog.CompositePsBlob.Get(), "HeightFog.hlsl:PSComposite",  D3D12_SHADER_VISIBILITY_PIXEL  },
    } );
    if ( skyVisShader )
        compositeRs.ValidateShaders( { { Fog.SkyVisPsBlob.Get(), "HeightFog.hlsl:PSViewerSkyVis", D3D12_SHADER_VISIBILITY_PIXEL } } );
    if ( halfShaders ) {
        compositeRs.ValidateShaders( {
            { Fog.HalfPsBlob.Get(),     "HeightFog.hlsl:PSFogHalf",  D3D12_SHADER_VISIBILITY_PIXEL },
            { Fog.UpsamplePsBlob.Get(), "HeightFog.hlsl:PSUpsample", D3D12_SHADER_VISIBILITY_PIXEL },
        } );
    }

    Rhi::ComputePipelineStateDesc maskPso = {};
    maskPso.pRootSignature = Fog.GodRayRootSig.Get();
    maskPso.CS = { Fog.MaskCsBlob->GetBufferPointer(), Fog.MaskCsBlob->GetBufferSize() };
    if ( FAILED( device->CreateComputePipelineState( &maskPso, Fog.MaskPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateComputePipelineState failed (god-ray mask)." );
        return false;
    }
    Rhi::ComputePipelineStateDesc zoomPso = {};
    zoomPso.pRootSignature = Fog.GodRayRootSig.Get();
    zoomPso.CS = { Fog.ZoomCsBlob->GetBufferPointer(), Fog.ZoomCsBlob->GetBufferSize() };
    if ( FAILED( device->CreateComputePipelineState( &zoomPso, Fog.ZoomPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateComputePipelineState failed (god-ray zoom)." );
        return false;
    }

    // Composition: fullscreen triangle (no IA), no depth, PREMULTIPLIED-alpha blend onto the HDR scene color.
    // src = (fogColor*fogAlpha + godRays, fogAlpha), so ONE / INV_SRC_ALPHA reproduces D3D11's
    // `lerp(dst, fog.rgb, fog.a) + godrays` without ever reading the destination. Alpha is masked out of the
    // write so the scene target's alpha channel stays exactly as the geometry passes left it.
    {
        Rhi::GraphicsPipelineStateDesc pso = {};
        pso.pRootSignature = Fog.CompositeRootSig.Get();
        pso.VS = { Fog.CompositeVsBlob->GetBufferPointer(), Fog.CompositeVsBlob->GetBufferSize() };
        pso.PS = { Fog.CompositePsBlob->GetBufferPointer(), Fog.CompositePsBlob->GetBufferSize() };
        pso.InputLayout = { nullptr, 0 };
        pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pso.NumRenderTargets = 1;
        pso.RTVFormats[0] = kSceneColorFormat;
        pso.DSVFormat = DXGI_FORMAT_UNKNOWN;
        pso.SampleDesc.Count = 1;
        pso.SampleMask = UINT_MAX;
        pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pso.RasterizerState.DepthClipEnable = TRUE;
        pso.DepthStencilState.DepthEnable = FALSE;
        pso.DepthStencilState.StencilEnable = FALSE;
        auto& rt = pso.BlendState.RenderTarget[0];
        rt.BlendEnable = TRUE;
        rt.SrcBlend = D3D12_BLEND_ONE;
        rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        rt.BlendOp = D3D12_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
        rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
        if ( FAILED( device->CreateGraphicsPipelineState( &pso, Fog.CompositePSO.ReleaseAndGetAddressOf() ) ) ) {
            Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (fog composition)." );
            return false;
        }

        // Half-resolution fog: the upsample blends exactly like the composite; the half pass writes its
        // premultiplied result unblended into an RGBA16F target. Non-fatal: without them the fog stays full-res.
        Fog.HalfPSO.Reset();
        Fog.UpsamplePSO.Reset();
        if ( halfShaders ) {
            pso.PS = { Fog.UpsamplePsBlob->GetBufferPointer(), Fog.UpsamplePsBlob->GetBufferSize() };
            const bool upOk = SUCCEEDED( device->CreateGraphicsPipelineState( &pso, Fog.UpsamplePSO.ReleaseAndGetAddressOf() ) );
            pso.PS = { Fog.HalfPsBlob->GetBufferPointer(), Fog.HalfPsBlob->GetBufferSize() };
            pso.NumRenderTargets = 2;
            pso.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
            pso.RTVFormats[1] = DXGI_FORMAT_R16_FLOAT;   // log2 view distance for the upsample's depth test
            rt.BlendEnable = FALSE;
            rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            pso.BlendState.RenderTarget[1] = rt;
            const bool halfOk = SUCCEEDED( device->CreateGraphicsPipelineState( &pso, Fog.HalfPSO.ReleaseAndGetAddressOf() ) );
            if ( !upOk || !halfOk ) {
                Logging::Wrn( "D3D12: half-resolution fog pipelines failed; the fog stays full resolution." );
                Fog.HalfPSO.Reset();
                Fog.UpsamplePSO.Reset();
            }
        }

        // Viewer sky visibility, once per frame into a 1x1 R32F target. Non-fatal: the fog then evaluates it per pixel.
        Fog.SkyVisPSO.Reset();
        if ( skyVisShader ) {
            pso.PS = { Fog.SkyVisPsBlob->GetBufferPointer(), Fog.SkyVisPsBlob->GetBufferSize() };
            pso.NumRenderTargets = 1;
            pso.RTVFormats[0] = DXGI_FORMAT_R32_FLOAT;
            pso.RTVFormats[1] = DXGI_FORMAT_UNKNOWN;
            pso.BlendState.RenderTarget[0].BlendEnable = FALSE;
            pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            pso.BlendState.RenderTarget[1] = {};
            if ( FAILED( device->CreateGraphicsPipelineState( &pso, Fog.SkyVisPSO.ReleaseAndGetAddressOf() ) ) ) {
                Logging::Wrn( "D3D12: fog sky-visibility pipeline failed; the fog evaluates it per pixel." );
                Fog.SkyVisPSO.Reset();
            }
        }
    }

    return true;
}


bool D3D12PipelineState::CreateLowClouds() {
    // Non-fatal: GenerateLowClouds()/AddLowCloudCompositePass() guard on every PSO below.
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    // Same parameters for both: b0 4 pass constants (bindless indices), b2 LowCloudCB, b1 atmosphere, s0 noise sampler.
    auto buildLayout = [&]( const char* name, D3D12_SHADER_VISIBILITY vis, D3D12_ROOT_SIGNATURE_FLAGS flags ) -> D3D12RootLayout* {
        D3D12RootLayout& rs = Layout( name );
        rs.AddConstants( 0, 4, vis );
        rs.AddCBV( 2, vis, 0, D3D12RootLayout::RootDataStatic );
        rs.AddCBV( 1, vis, 0, D3D12RootLayout::RootDataStatic );
        rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 0, vis, D3D12_TEXTURE_ADDRESS_MODE_WRAP ) );
        return rs.Build( device, flags | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) ? &rs : nullptr;
    };
    D3D12RootLayout* generateRs = buildLayout( "LowCloudGenerate", D3D12_SHADER_VISIBILITY_ALL, D3D12_ROOT_SIGNATURE_FLAG_NONE );
    D3D12RootLayout* compositeRs = buildLayout( "LowCloudComposite", D3D12_SHADER_VISIBILITY_PIXEL, D3D12_ROOT_SIGNATURE_FLAG_NONE );
    if ( !generateRs || !compositeRs ) return false;
    LowClouds.GenerateRootSig = generateRs->RootSig();
    LowClouds.CompositeRootSig = compositeRs->RootSig();

    if ( !m_Shaders->CompileFromFile( "LowClouds.hlsl", "CSGenerate", Shadermodel_CS, LowClouds.GenerateCsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "LowClouds.hlsl", "CSNoise", Shadermodel_CS, LowClouds.NoiseCsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "LowClouds.hlsl", "VSFullscreen", Shadermodel_VS, LowClouds.CompositeVsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "LowClouds.hlsl", "PSComposite", Shadermodel_PS, LowClouds.CompositePsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    generateRs->ValidateShaders( {
        { LowClouds.GenerateCsBlob.Get(), "LowClouds.hlsl:CSGenerate", D3D12_SHADER_VISIBILITY_ALL },
        { LowClouds.NoiseCsBlob.Get(),    "LowClouds.hlsl:CSNoise",    D3D12_SHADER_VISIBILITY_ALL },
    } );
    compositeRs->ValidateShaders( {
        { LowClouds.CompositeVsBlob.Get(), "LowClouds.hlsl:VSFullscreen", D3D12_SHADER_VISIBILITY_VERTEX },
        { LowClouds.CompositePsBlob.Get(), "LowClouds.hlsl:PSComposite",  D3D12_SHADER_VISIBILITY_PIXEL  },
    } );

    Rhi::ComputePipelineStateDesc generatePso = {};
    generatePso.pRootSignature = LowClouds.GenerateRootSig.Get();
    generatePso.CS = { LowClouds.GenerateCsBlob->GetBufferPointer(), LowClouds.GenerateCsBlob->GetBufferSize() };
    if ( FAILED( device->CreateComputePipelineState( &generatePso, LowClouds.GeneratePSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateComputePipelineState failed (low clouds)." );
        return false;
    }
    Rhi::ComputePipelineStateDesc noisePso = generatePso;
    noisePso.CS = { LowClouds.NoiseCsBlob->GetBufferPointer(), LowClouds.NoiseCsBlob->GetBufferSize() };
    if ( FAILED( device->CreateComputePipelineState( &noisePso, LowClouds.NoisePSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateComputePipelineState failed (low cloud noise)." );
        return false;
    }

    // Fullscreen triangle, premultiplied ONE / INV_SRC_ALPHA onto the HDR scene, alpha channel untouched.
    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = LowClouds.CompositeRootSig.Get();
    pso.VS = { LowClouds.CompositeVsBlob->GetBufferPointer(), LowClouds.CompositeVsBlob->GetBufferSize() };
    pso.PS = { LowClouds.CompositePsBlob->GetBufferPointer(), LowClouds.CompositePsBlob->GetBufferSize() };
    pso.InputLayout = { nullptr, 0 };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = kSceneColorFormat;
    pso.DSVFormat = DXGI_FORMAT_UNKNOWN;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.DepthStencilState.DepthEnable = FALSE;
    pso.DepthStencilState.StencilEnable = FALSE;
    auto& rt = pso.BlendState.RenderTarget[0];
    rt.BlendEnable = TRUE;
    rt.SrcBlend = D3D12_BLEND_ONE;
    rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    rt.BlendOp = D3D12_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D12_BLEND_ONE;
    rt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, LowClouds.CompositePSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (low cloud composite)." );
        return false;
    }
    return true;
}


bool D3D12PipelineState::CreateFogZones() {
    // Non-fatal: GenerateFogZones()/AddFogZoneCompositePass() guard on every PSO below.
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    // Same parameters for both: b0 4 pass constants (bindless indices), b2 FogZoneCB, b1 atmosphere, s0 noise sampler.
    auto buildLayout = [&]( const char* name, D3D12_SHADER_VISIBILITY vis ) -> D3D12RootLayout* {
        D3D12RootLayout& rs = Layout( name );
        rs.AddConstants( 0, 4, vis );
        rs.AddCBV( 2, vis, 0, D3D12RootLayout::RootDataStatic );
        rs.AddCBV( 1, vis, 0, D3D12RootLayout::RootDataStatic );
        rs.AddStaticSampler( D3D12RootLayout::SamplerLinear( 0, vis, D3D12_TEXTURE_ADDRESS_MODE_WRAP ) );
        return rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) ? &rs : nullptr;
    };
    D3D12RootLayout* generateRs = buildLayout( "FogZoneGenerate", D3D12_SHADER_VISIBILITY_ALL );
    D3D12RootLayout* compositeRs = buildLayout( "FogZoneComposite", D3D12_SHADER_VISIBILITY_PIXEL );
    if ( !generateRs || !compositeRs ) return false;
    ZoneFog.GenerateRootSig = generateRs->RootSig();
    ZoneFog.CompositeRootSig = compositeRs->RootSig();

    if ( !m_Shaders->CompileFromFile( "FogZones.hlsl", "CSGenerate", Shadermodel_CS, ZoneFog.GenerateCsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "FogZones.hlsl", "VSFullscreen", Shadermodel_VS, ZoneFog.CompositeVsBlob.ReleaseAndGetAddressOf() )
        || !m_Shaders->CompileFromFile( "FogZones.hlsl", "PSComposite", Shadermodel_PS, ZoneFog.CompositePsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    generateRs->ValidateShaders( {
        { ZoneFog.GenerateCsBlob.Get(), "FogZones.hlsl:CSGenerate", D3D12_SHADER_VISIBILITY_ALL },
    } );
    compositeRs->ValidateShaders( {
        { ZoneFog.CompositeVsBlob.Get(), "FogZones.hlsl:VSFullscreen", D3D12_SHADER_VISIBILITY_VERTEX },
        { ZoneFog.CompositePsBlob.Get(), "FogZones.hlsl:PSComposite",  D3D12_SHADER_VISIBILITY_PIXEL  },
    } );

    Rhi::ComputePipelineStateDesc generatePso = {};
    generatePso.pRootSignature = ZoneFog.GenerateRootSig.Get();
    generatePso.CS = { ZoneFog.GenerateCsBlob->GetBufferPointer(), ZoneFog.GenerateCsBlob->GetBufferSize() };
    if ( FAILED( device->CreateComputePipelineState( &generatePso, ZoneFog.GeneratePSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateComputePipelineState failed (fog zones)." );
        return false;
    }

    // Fullscreen triangle, premultiplied ONE / INV_SRC_ALPHA onto the HDR scene, alpha channel untouched.
    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = ZoneFog.CompositeRootSig.Get();
    pso.VS = { ZoneFog.CompositeVsBlob->GetBufferPointer(), ZoneFog.CompositeVsBlob->GetBufferSize() };
    pso.PS = { ZoneFog.CompositePsBlob->GetBufferPointer(), ZoneFog.CompositePsBlob->GetBufferSize() };
    pso.InputLayout = { nullptr, 0 };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = kSceneColorFormat;
    pso.DSVFormat = DXGI_FORMAT_UNKNOWN;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.DepthStencilState.DepthEnable = FALSE;
    pso.DepthStencilState.StencilEnable = FALSE;
    auto& rt = pso.BlendState.RenderTarget[0];
    rt.BlendEnable = TRUE;
    rt.SrcBlend = D3D12_BLEND_ONE;
    rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    rt.BlendOp = D3D12_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D12_BLEND_ONE;
    rt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, ZoneFog.CompositePSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (fog zone composite)." );
        return false;
    }
    return true;
}

bool D3D12PipelineState::CreateCull() {
    // GPU-driven VOB culling (Shaders/D3D12/HiZ.hlsl + Shaders/D3D12/VobCull.hlsl). Non-fatal on failure:
    // BuildHiZ()/CullVobsGPU() guard on every PSO below and the engine falls back to the CPU frustum cull
    // (RendererSettings.GpuVobCulling is evaluated together with these — see EvaluateGpuVobCulling()).
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    auto makeComputePSO = [&]( const char* file, const char* entry, const D3D12RootLayout& rs,
        ID3DBlob** blob, Rhi::PipelineState** pso, const D3D_SHADER_MACRO* defines = nullptr ) -> bool {
        if ( !m_Shaders->CompileFromFile( file, entry, Shadermodel_CS, blob, defines ) ) return false;
        rs.ValidateShaders( { { *blob, entry, D3D12_SHADER_VISIBILITY_ALL } } );
        Rhi::ComputePipelineStateDesc desc = {};
        desc.pRootSignature = rs.Get();
        desc.CS = { (*blob)->GetBufferPointer(), (*blob)->GetBufferSize() };
        if ( FAILED( device->CreateComputePipelineState( &desc, pso ) ) ) {
            Logging::Wrn( "D3D12: CreateComputePipelineState failed ({}).", entry );
            return false;
        }
        return true;
        };

    // --- Hi-Z build root sig: b0 4 root consts (src/dst heap indices), fully bindless, no tables ---
    D3D12RootLayout& hiZRs = Layout( "CullHiZ" );
    hiZRs.AddPerDrawConstants( GdLayout_CullHiZ::CB, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 HiZCopyCB / HiZReduceCB, per mip
    if ( !hiZRs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )   // SM6.6 ResourceDescriptorHeap
        return false;
    Cull.HiZRootSig = hiZRs.RootSig();

    if ( !makeComputePSO( "HiZ.hlsl", "CSCopyDepth", hiZRs,
        Cull.HiZCopyCsBlob.ReleaseAndGetAddressOf(), Cull.HiZCopyPSO.ReleaseAndGetAddressOf() ) ) return false;
    // HIZ_REDUCE: HiZReduceCB is this entry point's (pushed) block, not HiZCopyCB (HiZ.hlsl).
    const D3D_SHADER_MACRO reduceDefines[] = { { "HIZ_REDUCE", "1" }, { nullptr, nullptr } };
    if ( !makeComputePSO( "HiZ.hlsl", "CSReduce", hiZRs,
        Cull.HiZReduceCsBlob.ReleaseAndGetAddressOf(), Cull.HiZReducePSO.ReleaseAndGetAddressOf(), reduceDefines ) ) return false;

    // --- VOB cull root sig: b0 32 consts (ViewProj + Hi-Z params + LOD + scene), t0/t1 root SRVs, u0/u1 root UAVs ---
    // The visual records + instance streams are plain structured buffers, so they ride as root descriptors
    // (no heap slots). Only the Hi-Z pyramid is a texture and it comes in bindlessly by heap index.
    D3D12RootLayout& vobCullRs = Layout( "CullVob" );
    vobCullRs.AddPerDrawConstants( GdLayout_CullVob::CB, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 VobCullCB — float4x4 ViewProj + 16
    // Volatile: the GPU-scene variants bind its records/table, which in-frame copies patch.
    vobCullRs.AddSRV( 0, D3D12_SHADER_VISIBILITY_ALL );   // 1: t0 Visuals
    vobCullRs.AddSRV( 1, D3D12_SHADER_VISIBILITY_ALL );   // 2: t1 InInstances
    vobCullRs.AddUAV( 0, D3D12_SHADER_VISIBILITY_ALL );             // 3: u0 OutInstances (compacted)
    vobCullRs.AddUAV( 1, D3D12_SHADER_VISIBILITY_ALL );             // 4: u1 VisibleCounts
    if ( !vobCullRs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) )
        return false;
    Cull.VobCullRootSig = vobCullRs.RootSig();

    if ( !makeComputePSO( "VobCull.hlsl", "CSCull", vobCullRs,
        Cull.VobCullCsBlob.ReleaseAndGetAddressOf(), Cull.VobCullPSO.ReleaseAndGetAddressOf() ) ) return false;
    // The struct CSCull compacts has to match whatever stride VobInstanceStride() uploaded at.
    const D3D_SHADER_MACRO noMotionDefines[] = { { "VOB_NO_MOTION", "1" }, { nullptr, nullptr } };
    if ( !makeComputePSO( "VobCull.hlsl", "CSCull", vobCullRs,
        Cull.VobCullNoMotionCsBlob.ReleaseAndGetAddressOf(), Cull.VobCullNoMotionPSO.ReleaseAndGetAddressOf(),
        noMotionDefines ) ) return false;

    // --- Indirect-arg patch root sig: b0 7 consts (count/stride/offsets), t0 counts + t1 visuals SRVs, u0 raw arg UAV ---
    D3D12RootLayout& patchRs = Layout( "CullPatch" );
    patchRs.AddConstants( 0, 7, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 VobPatchCB
    // t0 is the VisibleCounts UAV the cull dispatch just finished writing, so it stays volatile.
    patchRs.AddSRV( 0, D3D12_SHADER_VISIBILITY_ALL );   // 1: t0 PatchCounts
    // t1: the same per-visual records CSCull read — the far run's StartInstanceLocation is
    // (InstanceCount - farCount), so the patch pass needs each visual's capacity.
    patchRs.AddSRV( 1, D3D12_SHADER_VISIBILITY_ALL, 0, D3D12RootLayout::RootDataStatic );   // 2: t1 PatchVisuals
    patchRs.AddUAV( 0, D3D12_SHADER_VISIBILITY_ALL );            // 3: u0 PatchArgs (RWByteAddressBuffer)
    if ( !patchRs.Build( device ) )
        return false;
    Cull.PatchRootSig = patchRs.RootSig();

    if ( !makeComputePSO( "VobCull.hlsl", "CSPatchArgs", patchRs,
        Cull.PatchCsBlob.ReleaseAndGetAddressOf(), Cull.PatchPSO.ReleaseAndGetAddressOf() ) ) return false;

    // --- GPU scene: the same cull over the persistent table, then command generation. Non-fatal: the scene
    // stays off without them. ---
    const D3D_SHADER_MACRO sceneDefines[] = { { "VOB_SCENE", "1" }, { nullptr, nullptr } };
    const D3D_SHADER_MACRO sceneNoMotionDefines[] = { { "VOB_SCENE", "1" }, { "VOB_NO_MOTION", "1" }, { nullptr, nullptr } };
    if ( !makeComputePSO( "VobCull.hlsl", "CSCull", vobCullRs, Cull.VobCullSceneCsBlob.ReleaseAndGetAddressOf(),
            Cull.VobCullScenePSO.ReleaseAndGetAddressOf(), sceneDefines )
        || !makeComputePSO( "VobCull.hlsl", "CSCull", vobCullRs, Cull.VobCullSceneNoMotionCsBlob.ReleaseAndGetAddressOf(),
            Cull.VobCullSceneNoMotionPSO.ReleaseAndGetAddressOf(), sceneNoMotionDefines ) ) {
        Cull.VobCullScenePSO.Reset();
        Cull.VobCullSceneNoMotionPSO.Reset();
        return true;
    }
    // Shadow-cascade casters: always the no-motion stride, the caster layouts stop before prevWorld.
    const D3D_SHADER_MACRO casterDefines[] = { { "VOB_SCENE", "1" }, { "VOB_NO_MOTION", "1" }, { "VOB_SHADOW", "1" }, { nullptr, nullptr } };
    if ( !makeComputePSO( "VobCull.hlsl", "CSCull", vobCullRs, Cull.VobCullCasterCsBlob.ReleaseAndGetAddressOf(),
            Cull.VobCullCasterPSO.ReleaseAndGetAddressOf(), casterDefines ) )
        Cull.VobCullCasterPSO.Reset();
    if ( !makeComputePSO( "VobCull.hlsl", "CSCullSphere", vobCullRs, Cull.VobCullSphereCsBlob.ReleaseAndGetAddressOf(),
            Cull.VobCullSpherePSO.ReleaseAndGetAddressOf(), sceneNoMotionDefines )
        || !makeComputePSO( "VobCull.hlsl", "CSClearSphere", vobCullRs, Cull.VobSphereClearCsBlob.ReleaseAndGetAddressOf(),
            Cull.VobSphereClearPSO.ReleaseAndGetAddressOf(), sceneNoMotionDefines ) ) {
        Cull.VobCullSpherePSO.Reset();
        Cull.VobSphereClearPSO.Reset();
    }

    D3D12RootLayout& sceneArgsRs = Layout( "CullSceneArgs" );
    sceneArgsRs.AddPerDrawConstants( GdLayout_CullSceneArgs::CB, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 SceneArgsCB
    // Volatile: in-frame copies patch the templates/records, and the scene cull writes the counts.
    sceneArgsRs.AddSRV( 0, D3D12_SHADER_VISIBILITY_ALL );   // 1: t0 Templates
    sceneArgsRs.AddSRV( 1, D3D12_SHADER_VISIBILITY_ALL );   // 2: t1 SceneVisuals
    sceneArgsRs.AddSRV( 2, D3D12_SHADER_VISIBILITY_ALL );   // 3: t2 SceneCounts
    sceneArgsRs.AddUAV( 0, D3D12_SHADER_VISIBILITY_ALL );   // 4: u0 SceneArgs
    sceneArgsRs.AddUAV( 1, D3D12_SHADER_VISIBILITY_ALL );   // 5: u1 SceneArgCount
    sceneArgsRs.AddUAV( 2, D3D12_SHADER_VISIBILITY_ALL );   // 6: u2 BakeReport (cube commands only)
    if ( !sceneArgsRs.Build( device ) ) return true;
    Cull.SceneArgsRootSig = sceneArgsRs.RootSig();
    // VOBCULL_SCENE_ARGS: SceneArgsCB is these entry points' (pushed) block, not VobCullCB (VobCull.hlsl).
    const D3D_SHADER_MACRO sceneArgsDefines[] = { { "VOBCULL_SCENE_ARGS", "1" }, { nullptr, nullptr } };
    if ( !makeComputePSO( "VobCull.hlsl", "CSBuildArgs", sceneArgsRs,
            Cull.SceneArgsCsBlob.ReleaseAndGetAddressOf(), Cull.SceneArgsPSO.ReleaseAndGetAddressOf(), sceneArgsDefines )
        || !makeComputePSO( "VobCull.hlsl", "CSClearCounts", sceneArgsRs,
            Cull.SceneClearCsBlob.ReleaseAndGetAddressOf(), Cull.SceneClearPSO.ReleaseAndGetAddressOf(), sceneArgsDefines ) ) {
        Cull.SceneArgsPSO.Reset();
        Cull.SceneClearPSO.Reset();
    }
    if ( !makeComputePSO( "VobCull.hlsl", "CSBuildCasterArgs", sceneArgsRs,
            Cull.SceneCasterArgsCsBlob.ReleaseAndGetAddressOf(), Cull.SceneCasterArgsPSO.ReleaseAndGetAddressOf(), sceneArgsDefines ) )
        Cull.SceneCasterArgsPSO.Reset();
    if ( !makeComputePSO( "VobCull.hlsl", "CSBuildCubeArgs", sceneArgsRs,
            Cull.SceneCubeArgsCsBlob.ReleaseAndGetAddressOf(), Cull.SceneCubeArgsPSO.ReleaseAndGetAddressOf(), sceneArgsDefines ) )
        Cull.SceneCubeArgsPSO.Reset();
    return true;
}


bool D3D12PipelineState::CreateWorldCull() {
    Rhi::Device* device = m_Device;
    if ( !device ) return false;
    D3D12RootLayout& rs = Layout( "CullWorld" );
    rs.AddPerDrawConstants( GdLayout_CullWorld::CB, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 WorldCullCB
    for ( UINT t = 0; t < 3; ++t )   // 1-3: t0 Sections, t1 Meshes, t2 Clusters (uploaded once)
        rs.AddSRV( t, D3D12_SHADER_VISIBILITY_ALL, 0, D3D12RootLayout::RootDataStatic );
    rs.AddSRV( 3, D3D12_SHADER_VISIBILITY_ALL );   // 4: t3 Materials, patched by in-frame copies
    rs.AddUAV( 0, D3D12_SHADER_VISIBILITY_ALL );   // 5: u0 Args
    rs.AddUAV( 1, D3D12_SHADER_VISIBILITY_ALL );   // 6: u1 ArgCount
    rs.AddUAV( 2, D3D12_SHADER_VISIBILITY_ALL );   // 7: u2 MaterialSeen
    rs.AddCBV( 1, D3D12_SHADER_VISIBILITY_ALL );   // 8: b1 WorldCullExtCB, per view in an upload ring
    rs.AddUAV( 3, D3D12_SHADER_VISIBILITY_ALL );   // 9: u3 History
    rs.AddSRV( 4, D3D12_SHADER_VISIBILITY_ALL, 0, D3D12RootLayout::RootDataStatic );   // 10: t4 Cones (uploaded once)
    rs.AddSRV( 5, D3D12_SHADER_VISIBILITY_ALL );   // 11: t5 world IB (raw)
    rs.AddSRV( 6, D3D12_SHADER_VISIBILITY_ALL );   // 12: t6 world VB (raw)
    rs.AddUAV( 4, D3D12_SHADER_VISIBILITY_ALL );   // 13: u4 compacted cascade indices
    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) ) return false;   // the Hi-Z
    Cull.WorldCullRootSig = rs.RootSig();

    auto make = [&]( const char* entry, ComPtr<ID3DBlob>& blob, ComPtr<Rhi::PipelineState>& pso ) {
        if ( !m_Shaders->CompileFromFile( "WorldCull.hlsl", entry, Shadermodel_CS, blob.ReleaseAndGetAddressOf() ) ) return false;
        rs.ValidateShaders( { { blob.Get(), entry, D3D12_SHADER_VISIBILITY_ALL } } );
        Rhi::ComputePipelineStateDesc desc = {};
        desc.pRootSignature = rs.Get();
        desc.CS = { blob->GetBufferPointer(), blob->GetBufferSize() };
        if ( SUCCEEDED( device->CreateComputePipelineState( &desc, pso.ReleaseAndGetAddressOf() ) ) ) return true;
        Logging::Wrn( "D3D12: CreateComputePipelineState failed ({}).", entry );
        return false;
        };
    if ( make( "CSWorldCull", Cull.WorldCullCsBlob, Cull.WorldCullPSO )
        && make( "CSWorldClear", Cull.WorldClearCsBlob, Cull.WorldClearPSO ) ) return true;
    Cull.WorldCullPSO.Reset();
    Cull.WorldClearPSO.Reset();
    return false;
}


bool D3D12PipelineState::CreateMorphFold() {
    // GPU morph fold (Shaders/D3D12/MorphFold.hlsl + D3D12MorphFold.cpp). Everything rides on root
    // descriptors — no descriptor heap slots involved, so a dispatch is 4 Set calls.
    //
    // On failure MorphGpu::IsActive() stays false and morph attachments keep ZENGIN's CPU deform, so this is
    // non-fatal — but it must be attempted BEFORE the first world conversion (that is what decides whether
    // the morph vertex buffers are created CPU-writable), hence Init() calling it with the pre-load pipelines.
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    D3D12RootLayout& rs = Layout( "MorphFold" );
    rs.AddPerDrawConstants( GdLayout_MorphFold::CB, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 MorphFoldCB
    // t0/t1 are the immutable per-prototype tables — uploaded once, never rewritten, so DATA_STATIC is safe.
    rs.AddSRV( 0, D3D12_SHADER_VISIBILITY_ALL, 0, D3D12RootLayout::RootDataStatic );   // 1: t0 Positions
    rs.AddSRV( 1, D3D12_SHADER_VISIBILITY_ALL, 0, D3D12RootLayout::RootDataStatic );   // 2: t1 Indices
    // t2 is this frame's channel ring slice: fully written by DispatchMorphFold before the first dispatch is
    // recorded, and not touched again until this slot comes round kBackBufferCount frames later.
    rs.AddSRV( 2, D3D12_SHADER_VISIBILITY_ALL, 0, D3D12RootLayout::RootDataStatic );   // 3: t2 Channels
    rs.AddUAV( 0, D3D12_SHADER_VISIBILITY_ALL );                                       // 4: u0 OutVertices
    if ( !rs.Build( device ) )
        return false;
    MorphFold.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "MorphFold.hlsl", "CSFold", Shadermodel_CS,
        MorphFold.CsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    rs.ValidateShaders( { { MorphFold.CsBlob.Get(), "MorphFold.hlsl:CSFold", D3D12_SHADER_VISIBILITY_ALL } } );

    Rhi::ComputePipelineStateDesc desc = {};
    desc.pRootSignature = MorphFold.RootSig.Get();
    desc.CS = { MorphFold.CsBlob->GetBufferPointer(), MorphFold.CsBlob->GetBufferSize() };
    if ( FAILED( device->CreateComputePipelineState( &desc, MorphFold.PSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateComputePipelineState failed (CSFold)." );
        return false;
    }
    return true;
}


bool D3D12PipelineState::CreateSkinning() {
    // Compute skinning (Shaders/D3D12/SkinVertices.hlsl + D3D12Skinning.cpp): root descriptors only, one dispatch
    // per frame.
    Rhi::Device* device = m_Device;
    if ( !device ) return false;

    D3D12RootLayout& rs = Layout( "Skinning" );
    rs.AddConstants( 0, 4, D3D12_SHADER_VISIBILITY_ALL );   // 0: b0 SkinCB
    rs.AddSRV( 0, D3D12_SHADER_VISIBILITY_ALL );             // 1: t0 jobs (this frame's ring slice)
    rs.AddSRV( 1, D3D12_SHADER_VISIBILITY_ALL );             // 2: t1 group -> job table
    rs.AddSRV( 2, D3D12_SHADER_VISIBILITY_ALL );             // 3: t2 skeletal arena vertices (raw)
    rs.AddSRV( 3, D3D12_SHADER_VISIBILITY_ALL );             // 4: t3 SkelData (instance records + bones)
    rs.AddUAV( 0, D3D12_SHADER_VISIBILITY_ALL );             // 5: u0 posed {pos, uv}
    rs.AddUAV( 1, D3D12_SHADER_VISIBILITY_ALL );             // 6: u1 posed {normal, previous pos}
    if ( !rs.Build( device ) )
        return false;
    Skinning.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "SkinVertices.hlsl", "CSSkin", Shadermodel_CS, Skinning.CsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    rs.ValidateShaders( { { Skinning.CsBlob.Get(), "SkinVertices.hlsl:CSSkin", D3D12_SHADER_VISIBILITY_ALL } } );

    Rhi::ComputePipelineStateDesc desc = {};
    desc.pRootSignature = Skinning.RootSig.Get();
    desc.CS = { Skinning.CsBlob->GetBufferPointer(), Skinning.CsBlob->GetBufferSize() };
    if ( FAILED( device->CreateComputePipelineState( &desc, Skinning.PSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateComputePipelineState failed (CSSkin)." );
        return false;
    }
    return true;
}


bool D3D12PipelineState::CreateLines() {
    // Debug/editor line lists (D3D12LineRenderer) — port of D3D11's PS_Lines + VS_Lines / VS_Lines_XYZRHW.
    // Drawn INTO the HDR scene colour, before the TAA resolve (see DrawLines), so the PS sRGB-decodes the
    // vertex colour — the tonemap re-encodes on the way out.
    Rhi::Device* device = m_Device;

    // b0 ViewProj (world-space VS) + b1 viewport pos/size (screen-space VS). One root signature for both
    // PSOs; the draw path sets BOTH parameters every time so neither is ever left stale.
    D3D12RootLayout& rs = Layout( "Lines" );
    rs.AddConstants( 0, 16, D3D12_SHADER_VISIBILITY_VERTEX );   // 0: b0 ViewProj
    // 1: b1 { ViewportPos, ViewportSize } (+ padding to a float4x2)
    rs.AddConstants( 1, 8, D3D12_SHADER_VISIBILITY_VERTEX );

    if ( !rs.Build( device, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT ) )
        return false;
    Lines.RootSig = rs.RootSig();

    if ( !m_Shaders->CompileFromFile( "Lines.hlsl", "VSMain", Shadermodel_VS, Lines.VsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    if ( !m_Shaders->CompileFromFile( "Lines.hlsl", "VSScreen", Shadermodel_VS, Lines.ScreenVsBlob.ReleaseAndGetAddressOf() ) )
        return false;
    if ( !m_Shaders->CompileFromFile( "Lines.hlsl", "PSMain", Shadermodel_PS, Lines.PsBlob.ReleaseAndGetAddressOf() ) )
        return false;

    rs.ValidateShaders( {
        { Lines.VsBlob.Get(),       "Lines.hlsl:VSMain",   D3D12_SHADER_VISIBILITY_VERTEX },
        { Lines.ScreenVsBlob.Get(), "Lines.hlsl:VSScreen", D3D12_SHADER_VISIBILITY_VERTEX },
        { Lines.PsBlob.Get(),       "Lines.hlsl:PSMain",   D3D12_SHADER_VISIBILITY_PIXEL  },
    } );

    // BaseLineRenderer's LineVertex: float4 Position @0, float4 Color @16 (32 bytes, #pragma pack(1)).
    const D3D12_INPUT_ELEMENT_DESC layout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };

    Rhi::GraphicsPipelineStateDesc pso = {};
    pso.pRootSignature = Lines.RootSig.Get();
    pso.VS = { Lines.VsBlob->GetBufferPointer(), Lines.VsBlob->GetBufferSize() };
    pso.PS = { Lines.PsBlob->GetBufferPointer(), Lines.PsBlob->GetBufferSize() };
    pso.InputLayout = { layout, _countof( layout ) };
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = kSceneColorFormat;   // drawn into the HDR scene target, before the tonemap resolve
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleDesc.Count = 1;
    pso.SampleMask = UINT_MAX;

    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;   // lines have no facing
    pso.RasterizerState.DepthClipEnable = TRUE;

    // Alpha blending — D3D11's line flush forces BlendState.SetAlphaBlending() for both lists.
    D3D12_RENDER_TARGET_BLEND_DESC& rt = pso.BlendState.RenderTarget[0];
    rt.BlendEnable = TRUE;
    rt.SrcBlend = D3D12_BLEND_SRC_ALPHA;
    rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    rt.BlendOp = D3D12_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D12_BLEND_ONE;
    rt.DestBlendAlpha = D3D12_BLEND_ZERO;
    rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    // Depth-tested against the finished scene depth (reversed-Z), but never written: the lines are a debug
    // overlay drawn once every real geometry pass is done, and nothing re-reads depth for occlusion after.
    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    pso.DepthStencilState.StencilEnable = FALSE;

    if ( FAILED( device->CreateGraphicsPipelineState( &pso, Lines.WorldPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (world-space lines)." );
        return false;
    }

    // Overlay variant: world-space vertices over the scene, no depth target, for the editor's gizmos (an NPC's or
    // MOB's origin sits inside its body, where a depth-tested gizmo would vanish).
    pso.DSVFormat = DXGI_FORMAT_UNKNOWN;
    pso.DepthStencilState.DepthEnable = FALSE;
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, Lines.OverlayPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (overlay lines)." );
        return false;
    }

    // Screen-space variant: pre-transformed xyzrhw vertices, no depth target at all (D3D11 doesn't bind one
    // for VS_Lines_XYZRHW either — these are 2D overlays from zCRndD3D's hooked DrawLine/DrawLineZ).
    pso.VS = { Lines.ScreenVsBlob->GetBufferPointer(), Lines.ScreenVsBlob->GetBufferSize() };
    pso.DSVFormat = DXGI_FORMAT_UNKNOWN;
    pso.DepthStencilState.DepthEnable = FALSE;
    if ( FAILED( device->CreateGraphicsPipelineState( &pso, Lines.ScreenPSO.ReleaseAndGetAddressOf() ) ) ) {
        Logging::Wrn( "D3D12: CreateGraphicsPipelineState failed (screen-space lines)." );
        return false;
    }
    return true;
}

bool D3D12PipelineState::ReloadAll( bool hdrEncodeActive, bool sceneEnabled, std::vector<std::string>& failedFatal,
    std::vector<std::string>& failedOptional, unsigned threads ) {
    // "Fatal" mirrors exactly the Create*() calls D3D12GraphicsEngine::Init() treats as XR_FAILED-worthy
    // (world/UI/lighting-critical passes nothing else falls back for); "optional" mirrors the ones Init()
    // already logs-and-continues on. See the big comment block in Init() for the per-pass reasoning — kept
    // in that one place rather than duplicated here.
    //
    // Each Create*() touches only its own pass struct (plus the shared device/shader backend, which are thread-safe),
    // with one exception: CreateDepthPrepass/CreateVob build against World.RootSig through GetLayout, so World,
    // DepthPrepass and Vob are one task that runs in that order. Every other pass is a task of its own, so with
    // `threads` > 1 a pass starts as soon as its own shaders are compiled.
    struct Step {
        const char* Name;
        bool ( D3D12PipelineState::*Fn )();
        bool Fatal;
        bool WorldFamily;
    };
    std::vector<Step> steps;
    auto fatal = [&]( const char* name, bool ( D3D12PipelineState::*fn )(), bool world = false ) { steps.push_back( { name, fn, true, world } ); };
    auto optional = [&]( const char* name, bool ( D3D12PipelineState::*fn )() ) { steps.push_back( { name, fn, false, false } ); };

    // Caches of lazily built PSOs: their entries were built from blobs this reload replaces.
    UI.Pipelines.clear();
    World.QuadMarkPipelines.clear();
    Particle.Pipelines.clear();
    Decal.BlendPipelines.clear();
    Fx.BlendPipelines.clear();

    if ( hdrEncodeActive ) fatal( "HdrEncode", &D3D12PipelineState::CreateHdrEncode );
    fatal( "UI", &D3D12PipelineState::CreateUI );
    optional( "UI2D", &D3D12PipelineState::CreateUI2D );
    if ( !sceneEnabled ) {
        // Display-only mode (Vulkan until the scene passes are lowered): what Init() created.
        optional( "Preview", &D3D12PipelineState::CreatePreview );
        optional( "PreviewSkeletal", &D3D12PipelineState::CreatePreviewSkeletal );
        optional( "InventoryItem", &D3D12PipelineState::CreateInventoryItem );
        optional( "Video", &D3D12PipelineState::CreateVideo );
        optional( "GammaCorrect", &D3D12PipelineState::CreateGammaCorrect );
        optional( "Lines", &D3D12PipelineState::CreateLines );
    } else {
        fatal( "World", &D3D12PipelineState::CreateWorld, true );
        fatal( "DepthPrepass", &D3D12PipelineState::CreateDepthPrepass, true );
        optional( "WorldTransparency", &D3D12PipelineState::CreateWorldTransparency );   // clears its own cache
        fatal( "LightCull", &D3D12PipelineState::CreateLightCull );
        fatal( "Vob", &D3D12PipelineState::CreateVob, true );
        optional( "Cull", &D3D12PipelineState::CreateCull );
        // Reloadable, but a reload cannot flip MorphGpu::IsActive() (it is frozen for the session — the morph
        // vertex buffers already exist in one usage or the other), so this only refreshes the shader.
        optional( "MorphFold", &D3D12PipelineState::CreateMorphFold );
        optional( "Ocean", &D3D12PipelineState::CreateOcean );
        optional( "WaterRipples", &D3D12PipelineState::CreateWaterRipples );
        optional( "SnowTracks", &D3D12PipelineState::CreateSnowTracks );
        fatal( "Skeletal", &D3D12PipelineState::CreateSkeletal );
        fatal( "Skinning", &D3D12PipelineState::CreateSkinning );
        fatal( "PointShadow", &D3D12PipelineState::CreatePointShadow );
        fatal( "Water", &D3D12PipelineState::CreateWater );
        optional( "WaterRT", &D3D12PipelineState::CreateWaterRT );
        optional( "RtShadows", &D3D12PipelineState::CreateRtShadows );
        optional( "RtScene", &D3D12PipelineState::CreateRtScene );
        fatal( "Particle", &D3D12PipelineState::CreateParticle );
        fatal( "Decal", &D3D12PipelineState::CreateDecal );
        fatal( "Tonemap", &D3D12PipelineState::CreateTonemap );
        fatal( "LumAdapt", &D3D12PipelineState::CreateLumAdapt );
        fatal( "Preview", &D3D12PipelineState::CreatePreview );
        optional( "PreviewSkeletal", &D3D12PipelineState::CreatePreviewSkeletal );
        optional( "InventoryItem", &D3D12PipelineState::CreateInventoryItem );
        optional( "Bloom", &D3D12PipelineState::CreateBloom );
        optional( "Ghost", &D3D12PipelineState::CreateGhost );
        optional( "GhostSkeletal", &D3D12PipelineState::CreateGhostSkeletal );
        optional( "Grass", &D3D12PipelineState::CreateGrass );
        optional( "Video", &D3D12PipelineState::CreateVideo );
        optional( "Smaa", &D3D12PipelineState::CreateSmaa );
        optional( "Sharpen", &D3D12PipelineState::CreateSharpen );
        optional( "GammaCorrect", &D3D12PipelineState::CreateGammaCorrect );
        optional( "AO", &D3D12PipelineState::CreateAO );
        optional( "Gtao", &D3D12PipelineState::CreateGtao );
        optional( "Motion", &D3D12PipelineState::CreateMotion );
        optional( "Taa", &D3D12PipelineState::CreateTaa );
        optional( "DoF", &D3D12PipelineState::CreateDoF );
        optional( "SkyIbl", &D3D12PipelineState::CreateSkyIbl );
        optional( "Sky", &D3D12PipelineState::CreateSky );
        optional( "Fog", &D3D12PipelineState::CreateFog );
        optional( "LowClouds", &D3D12PipelineState::CreateLowClouds );
        optional( "FogZones", &D3D12PipelineState::CreateFogZones );
        optional( "AdvanceRain", &D3D12PipelineState::CreateAdvanceRain );
        optional( "RainDraw", &D3D12PipelineState::CreateRainDraw );
        optional( "Lines", &D3D12PipelineState::CreateLines );
        optional( "Fx", &D3D12PipelineState::CreateFx );
    }

    // Tasks: the World family first (it is the long chain), then one per remaining step in Init order.
    std::vector<std::vector<size_t>> tasks( 1 );
    for ( size_t i = 0; i < steps.size(); ++i ) {
        if ( steps[i].WorldFamily ) tasks[0].push_back( i );
        else tasks.push_back( { i } );
    }
    if ( tasks[0].empty() ) tasks.erase( tasks.begin() );

    std::vector<char> failed( steps.size(), 0 );
    std::atomic<size_t> next{ 0 };
    auto work = [&] {
        for ( ;; ) {
            const size_t t = next.fetch_add( 1 );
            if ( t >= tasks.size() ) return;
            for ( const size_t i : tasks[t] ) {
                failed[i] = ( this->*steps[i].Fn )() ? 0 : 1;   // each task owns its own slots
                D3D12ShaderBackend::PipelineBuildStep();
            }
        }
    };

    std::vector<std::thread> pool;
    const unsigned extra = static_cast<unsigned>( std::min<size_t>( threads > 1 ? threads - 1 : 0, tasks.size() > 0 ? tasks.size() - 1 : 0 ) );
    try {
        for ( unsigned i = 0; i < extra; ++i ) pool.emplace_back( work );
    } catch ( const std::system_error& ) {
        // Fewer threads than asked: the calling thread still drains every remaining task below.
    }
    work();
    for ( std::thread& t : pool ) t.join();

    for ( size_t i = 0; i < steps.size(); ++i ) {
        if ( !failed[i] ) continue;
        ( steps[i].Fatal ? failedFatal : failedOptional ).push_back( steps[i].Name );
    }
    return failedFatal.empty();
}
