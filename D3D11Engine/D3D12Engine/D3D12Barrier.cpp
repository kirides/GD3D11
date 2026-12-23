#include "../pch.h"
#include "D3D12Barrier.h"
#include "../Logger.h"
#include "../RHI/GpuDebug.h"
#include <d3dx12_barriers.h>
#include <algorithm>
#include <mutex>

// Call sites think only in legacy D3D12_RESOURCE_STATES; enhanced-barrier translation and
// buffer-vs-texture dispatch happen here. Where a legacy state doesn't map cleanly onto one
// enhanced-barrier concept, the mapping below is deliberately conservative (broad sync/access) --
// a barrier that's too broad is merely slower, never wrong.

namespace {

    struct StateMapEntry {
        D3D12_RESOURCE_STATES Bit;
        D3D12_BARRIER_SYNC Sync;
        D3D12_BARRIER_ACCESS Access;
        D3D12_BARRIER_LAYOUT Layout;   // ignored when the resource is a buffer
    };

    // One row per legacy state bit this backend actually uses. Multi-bit inputs (e.g.
    // PIXEL_SHADER_RESOURCE | NON_PIXEL_SHADER_RESOURCE) OR every matching row's sync/access
    // together; SHADER_RESOURCE is the layout for all shader-read rows so a combined mask never
    // produces a layout conflict.
    constexpr StateMapEntry kStateMap[] = {
        { D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_BARRIER_SYNC_ALL_SHADING,
            D3D12_BARRIER_ACCESS_VERTEX_BUFFER | D3D12_BARRIER_ACCESS_CONSTANT_BUFFER, D3D12_BARRIER_LAYOUT_GENERIC_READ },
        { D3D12_RESOURCE_STATE_INDEX_BUFFER, D3D12_BARRIER_SYNC_INDEX_INPUT,
            D3D12_BARRIER_ACCESS_INDEX_BUFFER, D3D12_BARRIER_LAYOUT_GENERIC_READ },
        { D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_BARRIER_SYNC_RENDER_TARGET,
            D3D12_BARRIER_ACCESS_RENDER_TARGET, D3D12_BARRIER_LAYOUT_RENDER_TARGET },
        { D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_BARRIER_SYNC_ALL_SHADING,
            D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS },
        { D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_BARRIER_SYNC_DEPTH_STENCIL,
            D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE, D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE },
        { D3D12_RESOURCE_STATE_DEPTH_READ, D3D12_BARRIER_SYNC_DEPTH_STENCIL,
            D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ, D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_READ },
        { D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_BARRIER_SYNC_NON_PIXEL_SHADING,
            D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE },
        { D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_BARRIER_SYNC_PIXEL_SHADING,
            D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE },
        { D3D12_RESOURCE_STATE_STREAM_OUT, D3D12_BARRIER_SYNC_VERTEX_SHADING,
            D3D12_BARRIER_ACCESS_STREAM_OUTPUT, D3D12_BARRIER_LAYOUT_COMMON },
        { D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_BARRIER_SYNC_EXECUTE_INDIRECT,
            D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT, D3D12_BARRIER_LAYOUT_GENERIC_READ },
        { D3D12_RESOURCE_STATE_COPY_DEST, D3D12_BARRIER_SYNC_COPY,
            D3D12_BARRIER_ACCESS_COPY_DEST, D3D12_BARRIER_LAYOUT_COPY_DEST },
        { D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_BARRIER_SYNC_COPY,
            D3D12_BARRIER_ACCESS_COPY_SOURCE, D3D12_BARRIER_LAYOUT_COPY_SOURCE },
        { D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_BARRIER_SYNC_RESOLVE,
            D3D12_BARRIER_ACCESS_RESOLVE_DEST, D3D12_BARRIER_LAYOUT_RESOLVE_DEST },
        { D3D12_RESOURCE_STATE_RESOLVE_SOURCE, D3D12_BARRIER_SYNC_RESOLVE,
            D3D12_BARRIER_ACCESS_RESOLVE_SOURCE, D3D12_BARRIER_LAYOUT_RESOLVE_SOURCE },
    };

    /** Sync scopes D3D12 accepts alongside one access bit (Enhanced Barriers spec, as in NVRHI). Errs narrow:
        a missing bit only widens a barrier to SYNC_ALL, an extra one would let an illegal barrier through. */
    constexpr UINT CompatibleSync( UINT accessBit ) {
        constexpr UINT kShading = D3D12_BARRIER_SYNC_VERTEX_SHADING | D3D12_BARRIER_SYNC_PIXEL_SHADING
            | D3D12_BARRIER_SYNC_NON_PIXEL_SHADING | D3D12_BARRIER_SYNC_COMPUTE_SHADING | D3D12_BARRIER_SYNC_ALL_SHADING
            | D3D12_BARRIER_SYNC_DRAW;
        constexpr UINT kAll = D3D12_BARRIER_SYNC_ALL;
        switch ( accessBit ) {
        case D3D12_BARRIER_ACCESS_VERTEX_BUFFER:
        case D3D12_BARRIER_ACCESS_STREAM_OUTPUT:
            return kAll | D3D12_BARRIER_SYNC_VERTEX_SHADING | D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_ALL_SHADING;
        case D3D12_BARRIER_ACCESS_CONSTANT_BUFFER:
            return kAll | kShading;
        case D3D12_BARRIER_ACCESS_INDEX_BUFFER:
            return kAll | D3D12_BARRIER_SYNC_INDEX_INPUT | D3D12_BARRIER_SYNC_DRAW;
        case D3D12_BARRIER_ACCESS_RENDER_TARGET:
            return kAll | D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_RENDER_TARGET;
        case D3D12_BARRIER_ACCESS_UNORDERED_ACCESS:
            return kAll | kShading | D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW | D3D12_BARRIER_SYNC_RAYTRACING
                | D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO;
        case D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE:
        case D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ:
            return kAll | D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_DEPTH_STENCIL;
        case D3D12_BARRIER_ACCESS_SHADER_RESOURCE:
            return kAll | kShading | D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE;
        case D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT:
            return kAll | D3D12_BARRIER_SYNC_EXECUTE_INDIRECT;
        case D3D12_BARRIER_ACCESS_COPY_DEST:
        case D3D12_BARRIER_ACCESS_COPY_SOURCE:
            return kAll | D3D12_BARRIER_SYNC_COPY;
        case D3D12_BARRIER_ACCESS_RESOLVE_DEST:
        case D3D12_BARRIER_ACCESS_RESOLVE_SOURCE:
            return kAll | D3D12_BARRIER_SYNC_RESOLVE;
        default:
            return kAll;
        }
    }

    /** True if each access bit has a sync bit that can perform it and each sync bit performs one of the accesses,
        which is what the debug layer checks: a combined read state such as INDIRECT_ARGUMENT | SHADER_RESOURCE with
        EXECUTE_INDIRECT | NON_PIXEL_SHADING is legal. NO_ACCESS pairs only with SYNC_NONE (COMMON). */
    constexpr bool SyncFitsAccess( D3D12_BARRIER_SYNC sync, D3D12_BARRIER_ACCESS access ) {
        if ( access == D3D12_BARRIER_ACCESS_NO_ACCESS ) return sync == D3D12_BARRIER_SYNC_NONE;
        if ( sync == D3D12_BARRIER_SYNC_NONE ) return false;
        UINT covered = 0;
        for ( UINT bits = static_cast<UINT>( access ); bits != 0; bits &= bits - 1 ) {
            const UINT fits = CompatibleSync( bits & ( 0u - bits ) );
            if ( ( static_cast<UINT>( sync ) & fits ) == 0 ) return false;
            covered |= fits;
        }
        return ( static_cast<UINT>( sync ) & ~covered ) == 0;
    }

    constexpr bool StateMapIsLegal() {
        for ( const StateMapEntry& entry : kStateMap )
            if ( !SyncFitsAccess( entry.Sync, entry.Access ) ) return false;
        return true;
    }
    static_assert( StateMapIsLegal(), "kStateMap pairs a sync scope with an access type D3D12 rejects" );

    /** Logs each distinct widened (sync, access) pair once, so a hint that can never be legal shows up. */
    void LogWidenedSync( D3D12_BARRIER_SYNC sync, D3D12_BARRIER_ACCESS access ) {
#ifdef DEBUG_D3D11
        static std::mutex mutex;
        static std::pair<UINT, UINT> seen[32];
        static UINT seenCount = 0;
        const std::pair<UINT, UINT> key( static_cast<UINT>( sync ), static_cast<UINT>( access ) );
        std::lock_guard<std::mutex> lock( mutex );
        if ( seenCount == std::size( seen ) || std::find( seen, seen + seenCount, key ) != seen + seenCount ) return;
        seen[seenCount++] = key;
        Logging::Inf( "D3D12Barrier: sync 0x{:x} is illegal with access 0x{:x}; widened to SYNC_ALL.", key.first, key.second );
#else
        (void)sync;
        (void)access;
#endif
    }

    /** The caller's hint, else the table's sync; SYNC_ALL when D3D12 would reject the pair. Combined legacy masks
        (VB + SRV, depth read + SRV, SRV + copy source) OR their rows, which keeps each access's own scope. */
    D3D12_BARRIER_SYNC LegalSync( D3D12_BARRIER_SYNC tableSync, D3D12_BARRIER_SYNC hint, D3D12_BARRIER_ACCESS access ) {
        if ( access == D3D12_BARRIER_ACCESS_NO_ACCESS ) return tableSync;   // COMMON: SYNC_NONE, never hinted
        const D3D12_BARRIER_SYNC sync = hint != kBarrierSyncUnspecified ? hint : tableSync;
        if ( access == D3D12_BARRIER_ACCESS_COMMON ) return sync;   // every access: fits any scope
        if ( SyncFitsAccess( sync, access ) ) return sync;
        LogWidenedSync( sync, access );
        return D3D12_BARRIER_SYNC_ALL;
    }

    /** Maps a legacy D3D12_RESOURCE_STATES mask to (sync, access, layout). D3D12_RESOURCE_STATE_COMMON
        (== PRESENT == 0) has no bits to look up and is special-cased. Returns false, leaving the
        out-params untouched, if `state` carries a bit this table doesn't recognize -- the caller
        must fall back to a legacy transition for that call rather than emit a wrong barrier. */
    bool MapResourceState( D3D12_RESOURCE_STATES state, D3D12_BARRIER_SYNC& sync, D3D12_BARRIER_ACCESS& access,
        D3D12_BARRIER_LAYOUT& layout ) {
        if ( state == D3D12_RESOURCE_STATE_COMMON ) {
            // Spec rule: ACCESS_NO_ACCESS may only pair with a non-UNDEFINED layout when Sync is
            // SYNC_NONE (debug layer: INCOMPATIBLE_BARRIER_VALUES otherwise).
            sync = D3D12_BARRIER_SYNC_NONE;
            access = D3D12_BARRIER_ACCESS_NO_ACCESS;
            layout = D3D12_BARRIER_LAYOUT_COMMON;
            return true;
        }

        D3D12_BARRIER_SYNC outSync = D3D12_BARRIER_SYNC_NONE;
        D3D12_BARRIER_ACCESS outAccess = D3D12_BARRIER_ACCESS_COMMON;
        D3D12_BARRIER_LAYOUT outLayout = D3D12_BARRIER_LAYOUT_UNDEFINED;
        D3D12_RESOURCE_STATES remaining = state;
        bool mixedLayouts = false;

        for ( const StateMapEntry& entry : kStateMap ) {
            if ( ( remaining & entry.Bit ) != entry.Bit ) continue;
            remaining &= ~entry.Bit;
            outSync |= entry.Sync;
            outAccess |= entry.Access;
            if ( outLayout != D3D12_BARRIER_LAYOUT_UNDEFINED && outLayout != entry.Layout ) mixedLayouts = true;
            outLayout = entry.Layout;
        }
        // Legacy masks only combine read states. Mixed ones (read-only depth + SRV + copy source) need the one
        // layout that admits them all; every resource that uses one lives on the direct queue.
        if ( mixedLayouts ) outLayout = D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_GENERIC_READ;

        if ( remaining != 0 ) {
#ifdef DEBUG_D3D11
            Logging::Wrn( "D3D12Barrier: unmapped D3D12_RESOURCE_STATES bit(s) 0x{:x}; falling back to a legacy transition.",
                      static_cast<UINT>( remaining ) );
#endif
            return false;
        }

        // A GPU-written command list that is also its draws' vertex stream (VobCmdStream.hlsl): every stage waits and every
        // read cache is refreshed, so both readers see the same list. -D3D12NARROWARGSYNC names just the two readers.
        constexpr D3D12_RESOURCE_STATES kStreamedArgs = static_cast<D3D12_RESOURCE_STATES>(
            D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER );
        static const bool s_narrowArgSync = GpuDebug::CommandLineHas( "-D3D12NARROWARGSYNC" );
        if ( ( state & kStreamedArgs ) == kStreamedArgs && !s_narrowArgSync ) {
            outSync = D3D12_BARRIER_SYNC_ALL;
            outAccess = D3D12_BARRIER_ACCESS_COMMON;
        }

        sync = outSync;
        access = outAccess;
        layout = outLayout;
        return true;
    }

    bool IsBufferResource( ID3D12Resource* resource ) {
        return resource->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
    }

    // `subresource` is a flat D3D12CalcSubresource-style index (MipSlice + ArraySlice*MipLevels +
    // PlaneSlice*MipLevels*ArraySize), not a mip level.
    CD3DX12_BARRIER_SUBRESOURCE_RANGE SubresourceRange( ID3D12Resource* resource, UINT subresource ) {
        const D3D12_RESOURCE_DESC desc = resource->GetDesc();
        const UINT mipLevels = desc.MipLevels;
        const UINT arraySize = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc.DepthOrArraySize;
        if ( subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ) {
            // NumMipLevels == 0 is not a wildcard for "all subresources" in CD3DX12_BARRIER_SUBRESOURCE_RANGE
            // -- it's the sentinel that makes IndexOrFirstMipLevel select a single subresource instead. The
            // real extents must be spelled out to cover every slice/mip. Plane count is hardcoded to 1: every
            // depth format this backend creates (D32_FLOAT, D16_UNORM) is single-plane.
            return CD3DX12_BARRIER_SUBRESOURCE_RANGE( 0, mipLevels, 0, arraySize, 0, 1 );
        }
        const UINT mipSlice = subresource % mipLevels;
        const UINT arraySlice = ( subresource / mipLevels ) % arraySize;
        const UINT planeSlice = subresource / ( mipLevels * arraySize );
        return CD3DX12_BARRIER_SUBRESOURCE_RANGE( mipSlice, 1, arraySlice, 1, planeSlice, 1 );
    }

    // Chunk size for TransitionBarriers()/UAVBarriers(); fixed-size stack storage to stay off the
    // per-frame allocation path. Batches larger than this (e.g. point-shadow slot transitions,
    // up to kMaxCubes*6 faces) are split into multiple grouped Barrier() calls rather than
    // degrading to one Barrier() per element -- that would defeat the point of batching.
    constexpr UINT kMaxBatchedBarriers = 64;

} // namespace

namespace {
    void TransitionBarriersChunk( ID3D12GraphicsCommandList* list, ID3D12GraphicsCommandList7* list7,
        const D3D12NativeTransition* transitions, UINT count );
    void UAVBarriersChunk( ID3D12GraphicsCommandList* list, ID3D12GraphicsCommandList7* list7,
        ID3D12Resource* const* resources, UINT count, D3D12_BARRIER_SYNC syncHint );
}

void D3D12Barriers::Transition( ID3D12GraphicsCommandList* list, ID3D12GraphicsCommandList7* list7, ID3D12Resource* resource,
    D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after, UINT subresource,
    D3D12_BARRIER_SYNC syncBeforeHint, D3D12_BARRIER_SYNC syncAfterHint ) {
    if ( list7 ) {
        D3D12_BARRIER_SYNC syncBefore, syncAfter;
        D3D12_BARRIER_ACCESS accessBefore, accessAfter;
        D3D12_BARRIER_LAYOUT layoutBefore, layoutAfter;
        if ( MapResourceState( before, syncBefore, accessBefore, layoutBefore )
            && MapResourceState( after, syncAfter, accessAfter, layoutAfter ) ) {
            // A caller hint narrows the table's conservative default sync scope only; access/layout
            // describe the resource state itself, not which stage performs it.
            syncBefore = LegalSync( syncBefore, syncBeforeHint, accessBefore );
            syncAfter = LegalSync( syncAfter, syncAfterHint, accessAfter );
            if ( IsBufferResource( resource ) ) {
                CD3DX12_BUFFER_BARRIER bufferBarrier( syncBefore, syncAfter, accessBefore, accessAfter, resource );
                CD3DX12_BARRIER_GROUP group( 1u, static_cast<const D3D12_BUFFER_BARRIER*>( &bufferBarrier ) );
                list7->Barrier( 1, &group );
            } else {
                CD3DX12_TEXTURE_BARRIER textureBarrier( syncBefore, syncAfter, accessBefore, accessAfter,
                    layoutBefore, layoutAfter, resource, SubresourceRange( resource, subresource ) );
                CD3DX12_BARRIER_GROUP group( 1u, static_cast<const D3D12_TEXTURE_BARRIER*>( &textureBarrier ) );
                list7->Barrier( 1, &group );
            }
            return;
        }
    }
    CD3DX12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::Transition( resource, before, after, subresource );
    list->ResourceBarrier( 1, &barrier );
}

void D3D12Barriers::Transitions( ID3D12GraphicsCommandList* list, ID3D12GraphicsCommandList7* list7,
    const D3D12NativeTransition* transitions, UINT count ) {
    // Batches larger than kMaxBatchedBarriers are issued as multiple grouped Barrier() calls
    // (still far fewer than one call per element) rather than degrading to one Barrier() per
    // transition, which would defeat the point of batching for e.g. point-shadow slot updates.
    for ( UINT offset = 0; offset < count; offset += kMaxBatchedBarriers ) {
        const UINT chunk = std::min( count - offset, kMaxBatchedBarriers );
        TransitionBarriersChunk( list, list7, transitions + offset, chunk );
    }
}

namespace {
void TransitionBarriersChunk( ID3D12GraphicsCommandList* list, ID3D12GraphicsCommandList7* list7,
    const D3D12NativeTransition* transitions, UINT count ) {
    if ( count == 0 ) return;

    if ( list7 ) {
        D3D12_TEXTURE_BARRIER textureBarriers[kMaxBatchedBarriers];
        D3D12_BUFFER_BARRIER bufferBarriers[kMaxBatchedBarriers];
        UINT numTexture = 0, numBuffer = 0;
        bool ok = true;
        for ( UINT i = 0; i < count; ++i ) {
            const D3D12NativeTransition& t = transitions[i];
            D3D12_BARRIER_SYNC syncBefore, syncAfter;
            D3D12_BARRIER_ACCESS accessBefore, accessAfter;
            D3D12_BARRIER_LAYOUT layoutBefore, layoutAfter;
            if ( !MapResourceState( t.Before, syncBefore, accessBefore, layoutBefore )
                || !MapResourceState( t.After, syncAfter, accessAfter, layoutAfter ) ) {
                ok = false;
                break;
            }
            syncBefore = LegalSync( syncBefore, t.SyncBefore, accessBefore );
            syncAfter = LegalSync( syncAfter, t.SyncAfter, accessAfter );
            if ( IsBufferResource( t.Resource ) ) {
                bufferBarriers[numBuffer++] = CD3DX12_BUFFER_BARRIER( syncBefore, syncAfter, accessBefore, accessAfter, t.Resource );
            } else {
                textureBarriers[numTexture++] = CD3DX12_TEXTURE_BARRIER( syncBefore, syncAfter, accessBefore, accessAfter,
                    layoutBefore, layoutAfter, t.Resource, SubresourceRange( t.Resource, t.Subresource ) );
            }
        }
        if ( ok ) {
            D3D12_BARRIER_GROUP groups[2];
            UINT numGroups = 0;
            if ( numTexture > 0 ) groups[numGroups++] = CD3DX12_BARRIER_GROUP( numTexture, textureBarriers );
            if ( numBuffer > 0 ) groups[numGroups++] = CD3DX12_BARRIER_GROUP( numBuffer, bufferBarriers );
            if ( numGroups > 0 ) list7->Barrier( numGroups, groups );
            return;
        }
        // A mapping failure partway through: fall through to the legacy batch below rather than
        // issuing the enhanced barriers already built and skipping the rest.
    }

    D3D12_RESOURCE_BARRIER legacyBarriers[kMaxBatchedBarriers];
    UINT numLegacy = 0;
    for ( UINT i = 0; i < count; ++i ) {
        const D3D12NativeTransition& t = transitions[i];
        legacyBarriers[numLegacy++] = CD3DX12_RESOURCE_BARRIER::Transition( t.Resource, t.Before, t.After, t.Subresource );
    }
    list->ResourceBarrier( numLegacy, legacyBarriers );
}
}   // namespace

void D3D12Barriers::UAV( ID3D12GraphicsCommandList* list, ID3D12GraphicsCommandList7* list7, ID3D12Resource* resource,
    D3D12_BARRIER_SYNC syncHint ) {
    if ( list7 ) {
        constexpr D3D12_BARRIER_ACCESS kAccess = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
        const D3D12_BARRIER_SYNC kSync = LegalSync( D3D12_BARRIER_SYNC_ALL_SHADING, syncHint, kAccess );
        if ( resource && IsBufferResource( resource ) ) {
            CD3DX12_BUFFER_BARRIER bufferBarrier( kSync, kSync, kAccess, kAccess, resource );
            CD3DX12_BARRIER_GROUP group( 1u, static_cast<const D3D12_BUFFER_BARRIER*>( &bufferBarrier ) );
            list7->Barrier( 1, &group );
        } else if ( resource ) {
            CD3DX12_TEXTURE_BARRIER textureBarrier( kSync, kSync, kAccess, kAccess,
                D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS, D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS, resource,
                SubresourceRange( resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ) );
            CD3DX12_BARRIER_GROUP group( 1u, static_cast<const D3D12_TEXTURE_BARRIER*>( &textureBarrier ) );
            list7->Barrier( 1, &group );
        } else {
            CD3DX12_GLOBAL_BARRIER globalBarrier( kSync, kSync, kAccess, kAccess );
            CD3DX12_BARRIER_GROUP group( 1u, static_cast<const D3D12_GLOBAL_BARRIER*>( &globalBarrier ) );
            list7->Barrier( 1, &group );
        }
        return;
    }
    CD3DX12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::UAV( resource );
    list->ResourceBarrier( 1, &barrier );
}

void D3D12Barriers::UAVs( ID3D12GraphicsCommandList* list, ID3D12GraphicsCommandList7* list7,
    ID3D12Resource* const* resources, UINT count, D3D12_BARRIER_SYNC syncHint ) {
    // See TransitionBarriers() -- chunk rather than degrade to one Barrier() per element.
    for ( UINT offset = 0; offset < count; offset += kMaxBatchedBarriers ) {
        const UINT chunk = std::min( count - offset, kMaxBatchedBarriers );
        UAVBarriersChunk( list, list7, resources + offset, chunk, syncHint );
    }
}

namespace {
void UAVBarriersChunk( ID3D12GraphicsCommandList* list, ID3D12GraphicsCommandList7* list7,
    ID3D12Resource* const* resources, UINT count, D3D12_BARRIER_SYNC syncHint ) {
    if ( count == 0 ) return;

    if ( list7 ) {
        constexpr D3D12_BARRIER_ACCESS kAccess = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
        const D3D12_BARRIER_SYNC kSync = LegalSync( D3D12_BARRIER_SYNC_ALL_SHADING, syncHint, kAccess );
        D3D12_TEXTURE_BARRIER textureBarriers[kMaxBatchedBarriers];
        D3D12_BUFFER_BARRIER bufferBarriers[kMaxBatchedBarriers];
        D3D12_GLOBAL_BARRIER globalBarriers[kMaxBatchedBarriers];
        UINT numTexture = 0, numBuffer = 0, numGlobal = 0;
        for ( UINT i = 0; i < count; ++i ) {
            ID3D12Resource* resource = resources[i];
            if ( !resource ) {
                globalBarriers[numGlobal++] = CD3DX12_GLOBAL_BARRIER( kSync, kSync, kAccess, kAccess );
            } else if ( IsBufferResource( resource ) ) {
                bufferBarriers[numBuffer++] = CD3DX12_BUFFER_BARRIER( kSync, kSync, kAccess, kAccess, resource );
            } else {
                textureBarriers[numTexture++] = CD3DX12_TEXTURE_BARRIER( kSync, kSync, kAccess, kAccess,
                    D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS, D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS, resource,
                    SubresourceRange( resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ) );
            }
        }
        D3D12_BARRIER_GROUP groups[3];
        UINT numGroups = 0;
        if ( numTexture > 0 ) groups[numGroups++] = CD3DX12_BARRIER_GROUP( numTexture, textureBarriers );
        if ( numBuffer > 0 ) groups[numGroups++] = CD3DX12_BARRIER_GROUP( numBuffer, bufferBarriers );
        if ( numGlobal > 0 ) groups[numGroups++] = CD3DX12_BARRIER_GROUP( numGlobal, globalBarriers );
        if ( numGroups > 0 ) list7->Barrier( numGroups, groups );
        return;
    }

    D3D12_RESOURCE_BARRIER legacyBarriers[kMaxBatchedBarriers];
    UINT numLegacy = 0;
    for ( UINT i = 0; i < count; ++i ) {
        legacyBarriers[numLegacy++] = CD3DX12_RESOURCE_BARRIER::UAV( resources[i] );
    }
    list->ResourceBarrier( numLegacy, legacyBarriers );
}
}   // namespace

void D3D12Barriers::Aliasing( ID3D12GraphicsCommandList* list, ID3D12GraphicsCommandList7* list7, ID3D12Resource* before,
    D3D12_RESOURCE_STATES beforeState, ID3D12Resource* after ) {
    if ( list7 ) {
        // Mixing a legacy aliasing barrier into enhanced-tracked textures is invalid (debug layer #1350), so
        // aliasing uses the spec's model: deactivate `before`, then activate `after` from UNDEFINED + DISCARD.
        D3D12_BARRIER_SYNC sync;
        D3D12_BARRIER_ACCESS access;
        D3D12_BARRIER_LAYOUT layout;
        if ( before && MapResourceState( beforeState, sync, access, layout ) && sync != D3D12_BARRIER_SYNC_NONE ) {
            CD3DX12_TEXTURE_BARRIER deactivate( sync, D3D12_BARRIER_SYNC_NONE, access, D3D12_BARRIER_ACCESS_NO_ACCESS,
                layout, layout, before, SubresourceRange( before, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ) );
            CD3DX12_BARRIER_GROUP group( 1u, static_cast<const D3D12_TEXTURE_BARRIER*>( &deactivate ) );
            list7->Barrier( 1, &group );
        }
        CD3DX12_TEXTURE_BARRIER activate( before ? D3D12_BARRIER_SYNC_ALL : D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_SYNC_RENDER_TARGET,
            D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_RENDER_TARGET,
            D3D12_BARRIER_LAYOUT_UNDEFINED, D3D12_BARRIER_LAYOUT_RENDER_TARGET, after,
            SubresourceRange( after, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ), D3D12_TEXTURE_BARRIER_FLAG_DISCARD );
        CD3DX12_BARRIER_GROUP group( 1u, static_cast<const D3D12_TEXTURE_BARRIER*>( &activate ) );
        list7->Barrier( 1, &group );
        return;
    }
    if ( before ) {
        CD3DX12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::Aliasing( before, after );
        list->ResourceBarrier( 1, &barrier );
    }
    // Placed RT textures must be initialized by a Clear/Copy/Discard before first use (debug layer #1422).
    list->DiscardResource( after, nullptr );
}

bool D3D12Barriers::BuildSplit( const D3D12NativeTransition* transitions, UINT count,
    D3D12_TEXTURE_BARRIER* signalTex, D3D12_TEXTURE_BARRIER* waitTex, UINT& numTex,
    D3D12_BUFFER_BARRIER* signalBuf, D3D12_BUFFER_BARRIER* waitBuf, UINT& numBuf ) {
    numTex = numBuf = 0;
    for ( UINT i = 0; i < count; ++i ) {
        const D3D12NativeTransition& t = transitions[i];
        D3D12_BARRIER_SYNC syncBefore, syncAfter;
        D3D12_BARRIER_ACCESS accessBefore, accessAfter;
        D3D12_BARRIER_LAYOUT layoutBefore, layoutAfter;
        if ( !MapResourceState( t.Before, syncBefore, accessBefore, layoutBefore )
            || !MapResourceState( t.After, syncAfter, accessAfter, layoutAfter ) )
            return false;
        syncBefore = LegalSync( syncBefore, t.SyncBefore, accessBefore );
        syncAfter = LegalSync( syncAfter, t.SyncAfter, accessAfter );
        // Signal: the transition itself, blocking nothing after it. Wait: same accesses, no layout change, gates the readers.
        if ( IsBufferResource( t.Resource ) ) {
            signalBuf[numBuf] = CD3DX12_BUFFER_BARRIER( syncBefore, D3D12_BARRIER_SYNC_NONE, accessBefore, accessAfter, t.Resource );
            waitBuf[numBuf++] = CD3DX12_BUFFER_BARRIER( D3D12_BARRIER_SYNC_NONE, syncAfter, accessBefore, accessAfter, t.Resource );
        } else {
            const CD3DX12_BARRIER_SUBRESOURCE_RANGE range = SubresourceRange( t.Resource, t.Subresource );
            signalTex[numTex] = CD3DX12_TEXTURE_BARRIER( syncBefore, D3D12_BARRIER_SYNC_NONE, accessBefore, accessAfter,
                layoutBefore, layoutAfter, t.Resource, range );
            waitTex[numTex++] = CD3DX12_TEXTURE_BARRIER( D3D12_BARRIER_SYNC_NONE, syncAfter, accessBefore, accessAfter,
                D3D12_BARRIER_LAYOUT_UNDEFINED, D3D12_BARRIER_LAYOUT_UNDEFINED, t.Resource, range );
        }
    }
    return true;
}
