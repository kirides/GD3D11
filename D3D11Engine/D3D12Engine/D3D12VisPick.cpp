#include "../pch.h"
#include "D3D12VisPick.h"
#include "D3D12GraphicsEngine.h"
#include "D3D12EngineCommon.h"
#include "D3D12GpuScene.h"
#include "D3D12GpuWorld.h"
#include "D3D12RootLayout.h"
#include "D3D12ShaderBackend.h"
#include "D3D12VertexBuffer.h"
#include "D3D12VobArena.h"
#include "../WorldMeshSection.h"
#include "../GothicAPI.h"
#include "../GVegetationBox.h"
#include "../zCVob.h"

using Microsoft::WRL::ComPtr;

namespace {
    constexpr UINT kResultBytes = 48;
    // The editor calls Pick every frame it traces (automation a few times a second); half a second of silence
    // and the recording stops.
    constexpr ULONGLONG kRequestTimeoutMs = 500;

    // Root parameters of the pick signature.
    enum : UINT { kRootConsts, kRootMotion, kRootSrv0, kRootUav = kRootSrv0 + 8 };

    // Bits of VisPick.hlsl's PickCB::Flags.
    constexpr uint32_t kFlagEarly = 1u, kFlagLate = 2u, kFlagVobs = 4u, kFlagScene = 8u;

    // A hit point inside the visual's bbox of one of these instances wins; otherwise the nearest box.
    const zCVob* NearestInstance( const zTBBox3D& localBox, const zCVob* const* vobs, size_t count, const DirectX::XMFLOAT3& p ) {
        using namespace DirectX;
        const zCVob* best = nullptr;
        float bestDist = FLT_MAX;
        for ( size_t i = 0; i < count; ++i ) {
            const zCVob* vob = vobs[i];
            if ( !vob ) continue;
            const XMMATRIX world = XMMatrixTranspose( XMLoadFloat4x4( const_cast<zCVob*>( vob )->GetWorldMatrixPtr() ) );
            XMFLOAT3 local;
            XMStoreFloat3( &local, XMVector3TransformCoord( XMLoadFloat3( &p ), XMMatrixInverse( nullptr, world ) ) );
            const float dx = std::max( std::max( localBox.Min.x - local.x, local.x - localBox.Max.x ), 0.0f );
            const float dy = std::max( std::max( localBox.Min.y - local.y, local.y - localBox.Max.y ), 0.0f );
            const float dz = std::max( std::max( localBox.Min.z - local.z, local.z - localBox.Max.z ), 0.0f );
            const float d = dx * dx + dy * dy + dz * dz;
            if ( d < bestDist ) { bestDist = d; best = vob; }
        }
        return best;
    }
}

bool D3D12VisPick::Pick( int x, int y, VisPickHit& out ) {
    if ( !E.m_VisBuffer ) return false;
    m_RequestX = x;
    m_RequestY = y;
    m_RequestTime = GetTickCount64();
    out = m_Latest;
    return true;
}

void D3D12VisPick::BeginFrame() {
    Frame& f = m_Frames[E.m_FrameIndex % m_Frames.size()];
    if ( f.Pending && f.Readback ) {
        // The slot's fence was just waited on, so the copy this frame slot recorded last time round is done.
        uint32_t raw[12] = {};
        void* mapped = nullptr;
        const D3D12_RANGE range = { 0, kResultBytes };
        if ( SUCCEEDED( f.Readback->Map( 0, &range, &mapped ) ) && mapped ) {
            memcpy( raw, mapped, sizeof( raw ) );
            const D3D12_RANGE none = { 0, 0 };
            f.Readback->Unmap( 0, &none );
            Resolve( f, raw );
        }
    }
    f.Pending = false;
    f.Skel.clear();
    f.Attach.clear();
    f.AttachOwners.clear();
    f.Vobs.clear();
    f.VobInstances.clear();
    f.Grass.clear();

    m_Recording = m_RequestTime && GetTickCount64() - m_RequestTime <= kRequestTimeoutMs && E.m_VisBuffer && !m_PipelineFailed;
    if ( !m_Recording ) m_Latest = VisPickHit{};   // stale once nobody asks
}

void D3D12VisPick::RecordVobs() {
    // The instance blocks of this frame's VOB ring and whose instances they are. Taken right after the command
    // build: the visuals' InstanceVobs lists are cleared again before the frame ends.
    Frame& f = m_Frames[E.m_FrameIndex % m_Frames.size()];
    for ( const FrameVobUpload& u : g_FrameVobUploads ) {
        if ( !u.visual ) continue;
        f.Vobs.push_back( { u.instanceBase, u.numInstances, u.visual, static_cast<uint32_t>( f.VobInstances.size() ) } );
        f.VobInstances.insert( f.VobInstances.end(), u.visual->InstanceVobs.begin(), u.visual->InstanceVobs.end() );
        f.VobInstances.resize( f.Vobs.back().VobFirst + u.numInstances, nullptr );
    }
}

void D3D12VisPick::RecordSkeletal( SkeletalVobInfo* vob, zCMaterial* material, bool alpha ) {
    m_Frames[E.m_FrameIndex % m_Frames.size()].Skel.push_back( { vob, material, alpha } );
}

void D3D12VisPick::FinishSkeletal() {
    auto& v = m_Frames[E.m_FrameIndex % m_Frames.size()].Skel;
    std::stable_partition( v.begin(), v.end(), []( const SkelRec& r ) { return !r.Alpha; } );
}

void D3D12VisPick::RecordAttach( MeshInfo* mesh, zCMaterial* material, bool alpha, const zCVob* const* owners, size_t count ) {
    Frame& f = m_Frames[E.m_FrameIndex % m_Frames.size()];
    f.Attach.push_back( { mesh, material, static_cast<uint32_t>( f.AttachOwners.size() ), static_cast<uint32_t>( count ), alpha } );
    f.AttachOwners.insert( f.AttachOwners.end(), owners, owners + count );
}

void D3D12VisPick::FinishAttach() {
    auto& v = m_Frames[E.m_FrameIndex % m_Frames.size()].Attach;
    std::stable_partition( v.begin(), v.end(), []( const AttachRec& r ) { return !r.Alpha; } );
}

bool D3D12VisPick::EnsurePipeline() {
    if ( m_Pso ) return true;
    if ( m_PipelineFailed ) return false;
    m_PipelineFailed = true;   // until everything below succeeded

    Rhi::Device* device = E.GetRhi();
    D3D12RootLayout layout;
    layout.Reset( "VisPick" );
    layout.AddConstants( 0, 8, D3D12_SHADER_VISIBILITY_ALL );   // b0 PickCB
    layout.AddCBV( 1, D3D12_SHADER_VISIBILITY_ALL );            // b1 MotionCB (InvUnjitteredViewProj)
    for ( UINT t = 0; t < 8; ++t ) layout.AddSRV( t, D3D12_SHADER_VISIBILITY_ALL );   // t0..t7
    layout.AddUAV( 0, D3D12_SHADER_VISIBILITY_ALL );            // u0 result
    if ( !layout.Build( device, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ) ) {
        Logging::Wrn( "D3D12 visibility-buffer picking: root signature failed; the editor falls back to ray casts." );
        return false;
    }

    ComPtr<ID3DBlob> cs;
    if ( !E.m_ShaderBackend.CompileFromFile( "VisPick.hlsl", "CSPick", "cs_6_6", cs.GetAddressOf() ) ) {
        Logging::Wrn( "D3D12 visibility-buffer picking: VisPick.hlsl failed to compile; the editor falls back to ray casts." );
        return false;
    }
    layout.ValidateShaders( { { cs.Get(), "VisPick.hlsl:CSPick", D3D12_SHADER_VISIBILITY_ALL } } );
    Rhi::ComputePipelineStateDesc desc = {};
    desc.pRootSignature = layout.Get();
    desc.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
    if ( FAILED( device->CreateComputePipelineState( &desc, m_Pso.ReleaseAndGetAddressOf() ) ) ) return false;
    m_RootSig = layout.RootSig();

    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = kResultBytes;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if ( FAILED( device->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
            m_Result.ReleaseAndGetAddressOf() ) ) ) { m_Pso.Reset(); return false; }
    m_Result->SetName( L"VisPickResult" );
    bd.Flags = D3D12_RESOURCE_FLAG_NONE;
    for ( Frame& f : m_Frames ) {
        if ( FAILED( device->CreateResource( D3D12_HEAP_TYPE_READBACK, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                f.Readback.ReleaseAndGetAddressOf() ) ) ) { m_Pso.Reset(); return false; }
    }
    m_PipelineFailed = false;
    return true;
}

void D3D12VisPick::Dispatch() {
    if ( !m_Recording || !E.m_FrameOpen || !E.VisBufferActive() || E.m_VisBufferSrvSlot == UINT_MAX
        || E.m_DepthSrvSlot == UINT_MAX || !E.m_DepthBuffer ) return;
    const D3D12_GPU_VIRTUAL_ADDRESS motionCb = E.GetMotionCbAddress();
    MeshInfo* wm = Engine::GAPI->GetWrappedWorldMesh();
    D3D12VertexBuffer* wib = wm && wm->GetMeshIndexBuffer() ? D3D12VertexBuffer::From( wm->GetMeshIndexBuffer() ) : nullptr;
    Rhi::Resource* worldArgs = E.m_WorldDrawArgs[E.m_FrameIndex].Get();
    if ( !motionCb || !wib || !wib->GetResource() || !worldArgs ) return;
    if ( !EnsurePipeline() ) { m_Recording = false; return; }

    Frame& f = m_Frames[E.m_FrameIndex % m_Frames.size()];
    const INT2 bb = E.GetBackbufferResolution();
    f.X = m_RequestX;
    f.Y = m_RequestY;
    const UINT px = bb.x > 0 ? static_cast<UINT>( std::max( 0, m_RequestX ) * static_cast<long long>( E.m_Resolution.x ) / bb.x ) : 0u;
    const UINT py = bb.y > 0 ? static_cast<UINT>( std::max( 0, m_RequestY ) * static_cast<long long>( E.m_Resolution.y ) / bb.y ) : 0u;

    // What names the grass draws: the box list, in the order the prepass walked it.
    for ( GVegetationBox* box : Engine::GAPI->GetVegetationBoxes() ) f.Grass.push_back( box );
    f.SceneGeneration = E.m_GpuScene ? E.m_GpuScene->Generation() : 0u;

    // The command lists the shader may read, each only when this frame drew from it (otherwise it sits in
    // whatever state its producer left, and the world ring stands in so every root SRV is valid).
    const D3D12_GPU_VIRTUAL_ADDRESS fallback = worldArgs->GetGPUVirtualAddress();
    D3D12_GPU_VIRTUAL_ADDRESS srv[8] = { fallback, fallback, fallback, fallback, fallback,
        wib->GetGpuVirtualAddress(), wib->GetGpuVirtualAddress(), wib->GetGpuVirtualAddress() };
    uint32_t flags = 0;
    std::vector<Rhi::ResourceTransition> pre, post;
    auto readAlso = [&]( Rhi::Resource* r, D3D12_RESOURCE_STATES rest ) {
        pre.push_back( { r, rest, rest | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE } );
        post.push_back( { r, rest | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, rest } );
    };
    if ( E.m_GpuWorldActive && E.m_GpuWorld ) {
        const UINT views[2] = { D3D12GpuWorld::kViewMain, D3D12GpuWorld::kViewMainLate };
        for ( UINT i = 0; i < 2; ++i ) {
            if ( !E.m_GpuWorld->Drawable( views[i] ) || !E.m_GpuWorld->Args( views[i] ) ) continue;
            Rhi::Resource* args = E.m_GpuWorld->Args( views[i] );
            readAlso( args, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT );
            srv[1 + i] = args->GetGPUVirtualAddress();
            if ( Rhi::Resource* compact = E.m_GpuWorld->CompactIndices( views[i] ) ) {
                readAlso( compact, D3D12_RESOURCE_STATE_INDEX_BUFFER );
                srv[6 + i] = compact->GetGPUVirtualAddress();
            }
            flags |= i == 0 ? kFlagEarly : kFlagLate;
        }
    }
    if ( E.m_VobDrawArgs[E.m_FrameIndex] && E.m_VobDrawCount > 0 ) {   // UPLOAD ring: GENERIC_READ already reads
        srv[3] = E.m_VobDrawArgs[E.m_FrameIndex]->GetGPUVirtualAddress();
        flags |= kFlagVobs;
    }
    if ( E.m_GpuSceneActive && E.m_GpuScene && E.m_GpuScene->ArgsDrawable && E.m_GpuScene->Args() ) {
        readAlso( E.m_GpuScene->Args(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT );
        srv[4] = E.m_GpuScene->Args()->GetGPUVirtualAddress();
        flags |= kFlagScene;
    }

    D3D12CmdList& cmd = E.m_CmdList;
    DX_ZONE( cmd.Get(), "Visibility buffer pick" );
    E.TransitionSceneDepth( cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE );
    if ( !pre.empty() ) cmd->TransitionBarriers( pre.data(), static_cast<UINT>( pre.size() ) );

    const uint32_t consts[8] = { E.m_VisBufferSrvSlot, E.m_DepthSrvSlot, px, py,
        static_cast<uint32_t>( E.m_Resolution.x ), static_cast<uint32_t>( E.m_Resolution.y ), 0u, flags };
    cmd->SetPipelineState( m_Pso.Get() );
    cmd->SetComputeRootSignature( m_RootSig.Get() );
    cmd->SetComputeRoot32BitConstants( kRootConsts, 8, consts, 0 );
    cmd->SetComputeRootConstantBufferView( kRootMotion, motionCb );
    for ( UINT t = 0; t < 8; ++t ) cmd->SetComputeRootShaderResourceView( kRootSrv0 + t, srv[t] );
    cmd->SetComputeRootUnorderedAccessView( kRootUav, m_Result->GetGPUVirtualAddress() );
    cmd->Dispatch( 1, 1, 1 );

    post.push_back( { m_Result.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE } );
    cmd->TransitionBarriers( post.data(), static_cast<UINT>( post.size() ) );
    cmd->CopyBufferRegion( f.Readback.Get(), 0, m_Result.Get(), 0, kResultBytes );
    cmd->TransitionBarrier( m_Result.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS );
    f.Pending = true;
}

void D3D12VisPick::Resolve( Frame& f, const uint32_t raw[12] ) {
    VisPickHit hit;
    hit.Valid = true;
    hit.X = f.X;
    hit.Y = f.Y;
    if ( raw[7] ) {
        float p[3];
        memcpy( p, raw + 4, sizeof( p ) );
        hit.Position = DirectX::XMFLOAT3( p[0], p[1], p[2] );
    }
    const uint32_t key = raw[0], prim = raw[1];
    const EVisKind kind = static_cast<EVisKind>( key >> kVisDrawBits );
    const uint32_t index = key & kVisDrawMask;
    const uint32_t instance = prim >> 16;
    const uint32_t* extra = raw + 8;

    switch ( kind ) {
    case EVisKind::World: case EVisKind::WorldGpu: case EVisKind::WorldGpuLate:
        ResolveWorld( extra, hit );
        break;
    case EVisKind::Vob:
        // extra = StartIndexLocation, InstanceBase: the block that InstanceBase falls in is the visual.
        for ( const VobBlock& b : f.Vobs ) {
            if ( extra[1] < b.InstanceBase || extra[1] >= b.InstanceBase + b.InstanceCount ) continue;
            ResolveVob( b.Visual, f.VobInstances.data() + b.VobFirst, b.InstanceCount, extra[0], hit );
            break;
        }
        break;
    case EVisKind::VobScene:
        if ( E.m_GpuScene && E.m_GpuScene->Generation() == f.SceneGeneration ) ResolveSceneVob( extra[2], extra[0], hit );
        break;
    case EVisKind::Skeletal:
        if ( index < f.Skel.size() ) {
            hit.Kind = VisPickHit::EKind::Skeletal;
            hit.SkeletalVob = f.Skel[index].Vob;
            hit.Material = f.Skel[index].Material;
        }
        break;
    case EVisKind::Attach:
        if ( index < f.Attach.size() ) {
            const AttachRec& a = f.Attach[index];
            const zCVob* owner = instance < a.OwnerCount ? f.AttachOwners[a.OwnerFirst + instance] : nullptr;
            if ( SkeletalVobInfo* skel = owner ? Engine::GAPI->GetSkeletalVobByVob( const_cast<zCVob*>( owner ) ) : nullptr ) {
                hit.Kind = VisPickHit::EKind::Skeletal;
                hit.SkeletalVob = skel;
                hit.Mesh = a.Mesh;
                hit.Material = a.Material;
            }
        }
        break;
    case EVisKind::Grass:
        if ( index < f.Grass.size() ) {
            // Only if the box still exists: the editor may have deleted it since.
            for ( GVegetationBox* box : Engine::GAPI->GetVegetationBoxes() ) {
                if ( box != f.Grass[index] ) continue;
                hit.Kind = VisPickHit::EKind::Vegetation;
                hit.VegetationBox = box;
                break;
            }
        }
        break;
    default:
        break;
    }
    m_Latest = hit;
}

void D3D12VisPick::ResolveWorld( const uint32_t v[3], VisPickHit& hit ) const {
    // The three wrapped-world vertex indices; the mesh owning the first one owns the triangle.
    for ( auto& [x, row] : Engine::GAPI->GetWorldSections() ) {
        for ( auto& [y, section] : row ) {
            for ( auto& [key, mesh] : section.WorldMeshes ) {
                if ( !mesh || v[0] < mesh->BaseVertexLocation ) continue;
                const std::vector<WorldVertexCPU>& verts = mesh->CpuVertices;
                const uint32_t local[3] = { v[0] - mesh->BaseVertexLocation, v[1] - mesh->BaseVertexLocation, v[2] - mesh->BaseVertexLocation };
                if ( local[0] >= verts.size() ) continue;
                hit.Kind = VisPickHit::EKind::WorldMesh;
                hit.Mesh = mesh;
                hit.Material = key.Material;
                if ( local[1] < verts.size() && local[2] < verts.size() ) {
                    hit.HasTriangle = true;
                    for ( int k = 0; k < 3; ++k ) hit.Triangle[k] = verts[local[k]].Position;
                }
                return;
            }
        }
    }
}

void D3D12VisPick::ResolveVob( MeshVisualInfo* visual, const zCVob* const* candidates, size_t count,
    uint32_t startIndex, VisPickHit& hit ) const {
    if ( !visual ) return;
    const zCVob* vob = NearestInstance( visual->BBox, candidates, count, hit.Position );
    VobInfo* info = vob ? Engine::GAPI->GetVobByVob( const_cast<zCVob*>( vob ) ) : nullptr;
    if ( !info ) return;
    hit.Kind = VisPickHit::EKind::Vob;
    hit.Vob = info;
    // The material: the sub-mesh whose arena range holds the command's first index.
    for ( auto& [material, meshes] : visual->Meshes ) {
        for ( auto& mesh : meshes ) {
            const D3D12VobArena::Range* r = E.m_VobArena ? E.m_VobArena->Find( mesh.get() ) : nullptr;
            if ( !r ) continue;
            const bool inFull = startIndex >= r->IndexStart && startIndex < r->IndexStart + r->IndexCount;
            const bool inLod = r->LodCount && startIndex >= r->LodStart && startIndex < r->LodStart + r->LodCount;
            if ( !inFull && !inLod ) continue;
            hit.Material = material;
            hit.Mesh = mesh.get();
            return;
        }
    }
}

void D3D12VisPick::ResolveSceneVob( uint32_t visual, uint32_t startIndex, VisPickHit& hit ) const {
    if ( visual >= E.m_GpuScene->VisualCount() ) return;
    static std::vector<VobInfo*> slots;
    E.m_GpuScene->SlotVobs( visual, slots );
    static std::vector<const zCVob*> vobs;
    vobs.clear();
    for ( VobInfo* vi : slots ) vobs.push_back( vi->Vob );
    ResolveVob( E.m_GpuScene->VisualInfo( visual ), vobs.data(), vobs.size(), startIndex, hit );
}
