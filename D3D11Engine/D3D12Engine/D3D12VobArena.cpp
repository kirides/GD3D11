#include "../pch.h"
#include "D3D12VobArena.h"

#include "D3D12GraphicsEngine.h"
#include "../WorldObjects.h"
#include "../Logger.h"

const UINT D3D12VobArena::kVertexStride = static_cast<UINT>( sizeof( ExVertexStruct ) );

namespace {
    // Headroom on every (re)allocation. A world's static VOB geometry is fully registered before the first
    // frame, so the initial size is exact and the slack is only for what gets added afterwards (dropped
    // weapons, spawned mobs). Growth is correct but costs a full re-upload, so make it rare.
    constexpr float kGrowthHeadroom = 1.25f;
    // ...but never below this, so a world that starts nearly empty doesn't reallocate on every single item.
    constexpr UINT kMinSpareVertices = 64 * 1024;
    constexpr UINT kMinSpareIndices = 128 * 1024;

    D3D12_RESOURCE_DESC MakeBufferDesc( UINT64 bytes ) {
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = bytes;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return bd;
    }
}


void D3D12VobArena::Reset() {
    std::lock_guard<std::mutex> lock( m_PendingMutex );
    m_DroppedPending = 0;
    m_Pending.clear();
    m_NotYetReady.clear();
    m_Forgotten.clear();
    m_Ranges.clear();
    m_Resident.clear();
    m_Dynamic.clear();
    m_VertexCursor = 0;
    m_IndexCursor = 0;
    m_AllocFailed = false;
    // The buffers themselves are kept: the next world refills them from offset 0 and they are very likely
    // to be about the right size already. Reallocate() replaces them if it isn't.
}


void D3D12VobArena::QueueVisual( MeshVisualInfo* visual ) {
    if ( !visual ) return;
    std::lock_guard<std::mutex> lock( m_PendingMutex );
    QueueVisualLocked( visual );
}


void D3D12VobArena::QueueVisualLocked( MeshVisualInfo* visual ) {
    // A worker thread is still filling MeshesByTexture in (GothicAPI::OnAddVob's async
    // Extract3DSMeshFromVisual2Async). Remember it for RetryNotYetReady() instead of relying on another
    // vob sharing this visual to queue it again - a uniquely-referenced mesh (common during world load,
    // where OnAddVob fires once per vob while extraction is still in flight) would otherwise never make it
    // into the arena. ForgetVisual() takes it off this list again if the visual dies before it is ready.
    if ( !visual->GetIsReady() ) {
        if ( std::find( m_NotYetReady.begin(), m_NotYetReady.end(), visual ) == m_NotYetReady.end() )
            m_NotYetReady.push_back( visual );
        return;
    }

    // Animated static VOBs (.MMS): their vertices are rewritten every frame, so the arena copy is only the
    // conversion pose and has to be refreshed per frame — see ForEachDynamic(). Only the VISUAL knows this;
    // the MeshInfo looks static from here.
    const bool dynamic = visual->MorphMeshVisual != nullptr;

    for ( auto const& [meshKey, meshList] : visual->MeshesByTexture ) {
        for ( MeshInfo* mi : meshList ) {
            if ( !mi || mi->Vertices.empty() || mi->Indices.empty() ) continue;
            // A forgotten mesh's range lingers until Flush; a new mesh at its recycled address still needs queueing.
            if ( m_Ranges.find( mi ) != m_Ranges.end()
                && std::find( m_Forgotten.begin(), m_Forgotten.end(), mi ) == m_Forgotten.end() ) continue;
            // O(n) over the pending list, which only holds one frame's newly added vobs — the Ranges check
            // above is what keeps world load (where it holds everything once) from going quadratic.
            const auto same = [mi]( const PendingMesh& p ) { return p.Mesh == mi; };
            if ( std::find_if( m_Pending.begin(), m_Pending.end(), same ) != m_Pending.end() ) continue;
            m_Pending.push_back( { mi, dynamic } );
        }
    }
}


void D3D12VobArena::ForgetVisual( const MeshVisualInfo* visual ) {
    std::lock_guard<std::mutex> lock( m_PendingMutex );
    m_DroppedPending += std::erase( m_NotYetReady, visual );
}


void D3D12VobArena::RetryNotYetReady() {
    // Held for the whole walk: ForgetVisual() (from ~MeshVisualInfo, on any thread) must not be able to free a
    // visual between it leaving m_NotYetReady and QueueVisualLocked() reading it. With the lock held, every
    // entry is still alive here - ForgetVisual runs first in the destructor and blocks until this returns.
    std::lock_guard<std::mutex> lock( m_PendingMutex );
    if ( m_DroppedPending ) {
        // Each one would have been a read of a freed visual below before ForgetVisual existed.
        Logging::Inf( "D3D12VobArena: {} visual(s) destroyed before their extraction finished; dropped from the retry list",
            m_DroppedPending );
        m_DroppedPending = 0;
    }
    if ( m_NotYetReady.empty() ) return;
    std::vector<MeshVisualInfo*> retry;
    retry.swap( m_NotYetReady );
    // QueueVisualLocked re-adds anything still not ready, so this list only ever holds visuals that were
    // pending as of the LAST retry - no risk of looping on the same entry within one call.
    for ( MeshVisualInfo* visual : retry )
        QueueVisualLocked( visual );
}


bool D3D12VobArena::Reserve( MeshInfo* mesh, bool dynamic ) {
    // 16-bit indices are kept verbatim, so a sub-mesh must still fit the 0..65535 vertex window its own
    // indices address. Every VOB sub-mesh already satisfies this (its own IB was R16_UINT), but an
    // oversized one would silently wrap, so refuse it rather than draw garbage.
    if ( mesh->Vertices.size() > 65536 ) return false;

    Range r;
    r.BaseVertex = m_VertexCursor;
    r.IndexStart = m_IndexCursor;
    r.IndexCount = static_cast<UINT>( mesh->Indices.size() );
    m_IndexCursor += r.IndexCount;

    if ( !mesh->ShadowIndices.empty() ) {
        r.ShadowStart = m_IndexCursor;
        r.ShadowCount = static_cast<UINT>( mesh->ShadowIndices.size() );
        m_IndexCursor += r.ShadowCount;
    }
    if ( !mesh->LodIndices.empty() ) {
        r.LodStart = m_IndexCursor;
        r.LodCount = static_cast<UINT>( mesh->LodIndices.size() );
        m_IndexCursor += r.LodCount;
    }
    m_VertexCursor += static_cast<UINT>( mesh->Vertices.size() );

    m_Ranges.emplace( mesh, r );
    m_Resident.push_back( mesh );
    if ( dynamic && mesh->GetMeshVertexBuffer() ) m_Dynamic.push_back( mesh );
    return true;
}


bool D3D12VobArena::UploadMesh( D3D12GraphicsEngine* engine, MeshInfo* mesh, const Range& range ) {
    bool ok = engine->UploadBufferData( m_VertexBuffer.Get(),
        static_cast<UINT64>( range.BaseVertex ) * kVertexStride,
        mesh->Vertices.data(), static_cast<UINT64>( mesh->Vertices.size() ) * kVertexStride );
    ok = engine->UploadBufferData( m_IndexBuffer.Get(),
        static_cast<UINT64>( range.IndexStart ) * kIndexStride,
        mesh->Indices.data(), static_cast<UINT64>( range.IndexCount ) * kIndexStride ) && ok;
    if ( range.ShadowCount ) {
        ok = engine->UploadBufferData( m_IndexBuffer.Get(),
            static_cast<UINT64>( range.ShadowStart ) * kIndexStride,
            mesh->ShadowIndices.data(), static_cast<UINT64>( range.ShadowCount ) * kIndexStride ) && ok;
    }
    if ( range.LodCount ) {
        ok = engine->UploadBufferData( m_IndexBuffer.Get(),
            static_cast<UINT64>( range.LodStart ) * kIndexStride,
            mesh->LodIndices.data(), static_cast<UINT64>( range.LodCount ) * kIndexStride ) && ok;
    }
    return ok;
}


bool D3D12VobArena::Reallocate( D3D12GraphicsEngine* engine ) {
    Rhi::Device* rhi = engine->GetRhi();
    if ( !rhi ) return false;

    D3D12MA::ALLOCATION_DESC heapDefault = {};
    heapDefault.HeapType = D3D12_HEAP_TYPE_DEFAULT;

    Microsoft::WRL::ComPtr<Rhi::Resource>      vb, ib;

    // COMMON, with no barriers anywhere: a BUFFER always promotes implicitly out of COMMON (to COPY_DEST
    // for the uploads on the copy queue, to VERTEX_AND_CONSTANT_BUFFER / INDEX_BUFFER for the draws on the
    // direct queue) and decays back to COMMON at the end of each ExecuteCommandLists. The copy queue's
    // completion is ordered against the direct queue by the Wait FlushTextureUploads issues.
    D3D12_RESOURCE_DESC vbDesc = MakeBufferDesc( static_cast<UINT64>( m_VertexCapacity ) * kVertexStride );
    D3D12_RESOURCE_DESC ibDesc = MakeBufferDesc( static_cast<UINT64>( m_IndexCapacity ) * kIndexStride );
    if ( FAILED( rhi->CreateResource( heapDefault.HeapType, &vbDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, vb.ReleaseAndGetAddressOf() ) ) )
        return false;
    if ( FAILED( rhi->CreateResource( heapDefault.HeapType, &ibDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, ib.ReleaseAndGetAddressOf() ) ) )
        return false;

    vb->SetName( L"VobVertexArena" );
    ib->SetName( L"VobIndexArena" );

    // Frames already in flight may still be reading the old pair off the IA, so it cannot be dropped here —
    // hand it to the fence-deferred cleanup and let the ComPtrs die when the GPU has passed this frame.
    if ( m_VertexBuffer || m_IndexBuffer ) {
        engine->QueueCleanupJob( [oldVb = m_VertexBuffer, oldIb = m_IndexBuffer]() mutable {
                // Keeps the old arena alive until the calling frame's fence completes.
            } );
    }

    m_VertexBuffer = std::move( vb );
    m_IndexBuffer = std::move( ib );

    // Re-upload every resident sub-mesh at its EXISTING offsets, straight out of the CPU-side vectors
    // MeshInfo keeps — which is what makes previously handed-out ranges survive a reallocation untouched.
    bool ok = true;
    for ( MeshInfo* mi : m_Resident ) {
        auto it = m_Ranges.find( mi );
        if ( it == m_Ranges.end() ) continue;
        ok = UploadMesh( engine, mi, it->second ) && ok;
    }
    return ok;
}


bool D3D12VobArena::Flush( D3D12GraphicsEngine* engine ) {
    if ( !engine ) return false;

    RetryNotYetReady();

    // Held to the end: Forget() must not free a mesh while this re-uploads from its vectors.
    std::lock_guard<std::mutex> lock( m_PendingMutex );
    for ( const MeshInfo* mesh : m_Forgotten ) {
        m_Ranges.erase( mesh );
        std::erase( m_Resident, mesh );
    }
    m_Forgotten.clear();

    // A world swap that skipped Reset() leaves every range forgotten but the cursors high; with nothing live the
    // whole arena is dead space, so refill it from 0 instead of growing it by a world per load.
    if ( m_Ranges.empty() && ( m_VertexCursor || m_IndexCursor ) ) {
        Logging::Inf( "D3D12: VOB arena has no live sub-meshes; reclaiming {} vertices and {} indices of dead space",
            m_VertexCursor, m_IndexCursor );
        m_VertexCursor = 0;
        m_IndexCursor = 0;
        m_Resident.clear();
        m_Dynamic.clear();
    }

    std::vector<PendingMesh> pending;
    pending.swap( m_Pending );

    if ( pending.empty() )
        return m_VertexBuffer != nullptr && !m_AllocFailed;
    if ( m_AllocFailed )
        return false;

    // RefreshDynamicVobArena writes the vertex arena on the direct queue; those in-flight writes must land
    // before the copy queue writes the same buffer (debug layer #1047).
    engine->CopyQueueWaitForDirectQueue();

    // Reserve first (pure bookkeeping), so the growth decision below sees the exact final cursors instead
    // of a per-mesh estimate.
    std::vector<MeshInfo*> reserved;
    reserved.reserve( pending.size() );
    for ( const PendingMesh& p : pending ) {
        if ( m_Ranges.find( p.Mesh ) != m_Ranges.end() ) continue;   // queued twice before the first flush
        if ( !Reserve( p.Mesh, p.Dynamic ) ) continue;
        reserved.push_back( p.Mesh );
    }

    const bool grow = !m_VertexBuffer || !m_IndexBuffer
        || m_VertexCursor > m_VertexCapacity || m_IndexCursor > m_IndexCapacity;

    if ( grow ) {
        m_VertexCapacity = std::max( static_cast<UINT>( m_VertexCursor * kGrowthHeadroom ),
            m_VertexCursor + kMinSpareVertices );
        m_IndexCapacity = std::max( static_cast<UINT>( m_IndexCursor * kGrowthHeadroom ),
            m_IndexCursor + kMinSpareIndices );
        if ( !Reallocate( engine ) ) {
            // Roll the whole batch back rather than leave half-registered ranges pointing into a buffer that
            // doesn't exist: Ready() goes false and the VOB path draws nothing this frame.
            Logging::Wrn( "D3D12: VOB arena allocation failed ({} MB verts + {} MB indices). Instanced VOBs will not render.",
                ( static_cast<UINT64>( m_VertexCapacity ) * kVertexStride / ( 1024 * 1024 ) ), ( static_cast<UINT64>( m_IndexCapacity ) * kIndexStride / ( 1024 * 1024 ) ) );
            m_AllocFailed = true;
            return false;
        }
        Logging::Inf( "D3D12: VOB arena now {} sub-meshes, {} MB ({} MB verts + {} MB indices)",
            m_Ranges.size(), ( GetBytes() / ( 1024 * 1024 ) ), ( GetVertexBytes() / ( 1024 * 1024 ) ), ( GetIndexBytes() / ( 1024 * 1024 ) ) );
        // Reallocate() already re-uploaded everything, including what was just reserved.
        engine->FlushTextureUploads();
        return true;
    }

    for ( MeshInfo* mi : reserved ) {
        auto it = m_Ranges.find( mi );
        if ( it != m_Ranges.end() ) UploadMesh( engine, mi, it->second );
    }
    // UploadBufferData only RECORDS into the shared copy-queue batch; the flush is what submits it and issues
    // the direct queue's Wait on the copy fence. Without it this frame's VOB passes could read vertices that
    // have not landed yet. Same reason DispatchMorphFold flushes after uploading its prototype tables.
    if ( !reserved.empty() ) engine->FlushTextureUploads();
    return true;
}
