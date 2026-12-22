#pragma once
#include "../RHI/Rhi.h"
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
#include "D3D12RenderTarget.h"
#include "D3D12PooledDescriptorHeap.h"

class D3D12GraphicsEngine;
namespace Rhi { class CmdList; }
using D3D12CmdList = Rhi::CmdList;

/** Backing store for D3D12RenderGraph's transient textures: ONE DEFAULT-heap ID3D12Heap that multiple,
    non-overlapping-lifetime resources are placed into at different byte offsets via CreatePlacedResource
    — the thing D3D11 fundamentally cannot do (D3D11 has no placed-resource / heap-aliasing API; every
    texture in D3D11's TexturePool, and D3D12's own D3D12TexturePool, gets its own dedicated memory).

    D3D12RenderGraph::Compile() runs a simple interval-coloring pass over the already-computed
    firstPass/lastPass lifetimes (AssignSlots) to decide WHICH byte offset each transient resource is
    given; this class only does the mechanical part — turning (offset, desc) into a live ID3D12Resource,
    including the mandatory ALIASING BARRIER between whatever resource previously occupied that offset
    (from earlier in the same frame, or held over from last frame) and the new one. Callers never need to
    barrier manually; see Acquire().

    On enhanced-barrier devices resources are created layout-tracked (CreatePlacedResource2) and aliased via
    UNDEFINED+DISCARD; otherwise legacy CreatePlacedResource + aliasing barrier + DiscardResource. */
class D3D12AliasedTextureArena {
public:
    // Arena capacity. Fixed rather than growable — see D3D12PooledDescriptorHeap for the same reasoning
    // (CLAUDE.md's per-frame-allocation rule: size once, log+fail past the cap rather than reallocating
    // a live heap mid-session). 256 MB comfortably covers a Forward+ scratch set (a handful of full-res
    // R8/RG16F/RGBA16F targets, sized generously below the peak they'd need even WITHOUT aliasing) with
    // headroom; overflow just means a slot's resource creation fails and that pass' output is skipped,
    // exactly like today's DoF/Motion resource-creation-failure paths.
    static constexpr UINT64 kArenaCapacityBytes = 256ull * 1024 * 1024;
    // The cap is reached in heaps of this size, created as names first need them: the transient set is ~20 MB at
    // 1440p, so one fixed 256 MB heap left most of it unused (GD3D11_vkmem / the reservation log show it).
    static constexpr UINT64 kChunkBytes = 16ull * 1024 * 1024;
    // RTV heap sized like D3D12TexturePool's — a handful of transient targets per graph in practice.
    static constexpr UINT kMaxSlots = 64;

    /** aliasing=false: no heap; every name gets its own committed texture (FeatureSet.UseTransientAliasing). */
    bool Attach( D3D12GraphicsEngine& engine, bool aliasing );

    /** {size, alignment} D3D12 would need for a texture matching this description, WITHOUT creating it
        — what D3D12RenderGraph's interval colorer sizes its packing against. */
    void GetAllocationInfo( UINT width, UINT height, DXGI_FORMAT format, bool needsUav, UINT64& outSize, UINT64& outAlignment ) const;

    /** Returns the byte offset permanently reserved for `name`, bump-allocating a fresh one on first sight.
        STABLE for the life of the current epoch (until the next Clear()): a name's offset never moves once
        assigned, regardless of which OTHER passes happen to run (or not) in any given frame.

        This used to be a plain per-frame bump cursor (ReserveBumpRange, reset every frame in BeginFrame()),
        which fixed the original cross-graph-collision bug (independent per-function local graphs — DoF's,
        the god-ray pass's, SMAA's — all restarting their own cursor at 0 and stomping on each other) but
        left a subtler one: several of these passes are CONDITIONALLY active (god rays only with the sun up
        and outdoors, DoF only if EnableDoF, SMAA only in AA_SMAA, underwater only while submerged), so the
        cumulative bump total at the point any given pass runs varies frame to frame — toggling ANY earlier
        effect shifts every LATER one's offset, forcing a spurious aliasing barrier + resource recreation
        for a pass whose own state didn't change at all.

        Keying by name instead of "whatever the running total happens to be right now" removes that drift
        entirely: each logical resource (RGTextureDesc::name, e.g. L"DoFHalf") permanently owns its own
        range once first requested. The tradeoff is real: two DIFFERENT names never share memory this way
        (no more cross-effect aliasing), only a given name's own steady-state reuse — but at the current
        scale (a handful of few-MB scratch textures against a 256 MB arena) that memory saving was never
        the point; proving the placed-resource + aliasing-barrier mechanism works was. Revisit if a much
        larger transient set (e.g. a real Forward+ pass graph) makes actual cross-effect packing worth the
        complexity of tracking "did this specific other name's lifetime end before this one's started" per
        frame rather than once. Returns UINT64_MAX if the request would exceed kArenaCapacityBytes (caller
        logs and skips the resource). */
    UINT64 ReserveNamedRange( const std::wstring& name, UINT64 size, UINT64 alignment );

    /** Places (or reuses) a texture at the given byte offset for THIS pass, as decided by
        D3D12RenderGraph::Compile()'s interval coloring. If a different resource previously occupied
        this offset (a different Description at the same offset, either from earlier this exact frame
        or held over from last frame) a fresh placed resource is created and an aliasing barrier against
        the previous occupant is recorded on cmdList before returning. If the same Description already
        occupies the offset, the existing resource is returned untouched — no barrier, no new views,
        exactly like D3D12TexturePool's steady-state case. Returns nullptr (logged once) on failure
        (arena exhausted, format+size rejected by the driver, ...). */
    D3D12RenderTarget* Acquire( UINT64 slotOffset, UINT width, UINT height, DXGI_FORMAT format, bool needsUav, D3D12CmdList& cmdList );

    /** Drops every placed resource + their SRV/RTV slots AND every name's reserved offset, starting a fresh
        allocation epoch — call on resize (the only time a name's requested size legitimately changes, since
        every one of these textures is sized off m_Resolution/m_BackbufferResolution). Keeps the heap itself. */
    void Clear();

private:
    struct Slot {
        UINT64 Offset = 0;
        std::unique_ptr<D3D12RenderTarget> Texture;   // created once at first use; ReplaceResource() thereafter
        UINT Width = 0, Height = 0;
        DXGI_FORMAT Format = DXGI_FORMAT_UNKNOWN;
        bool NeedsUav = false;
    };

    Slot* FindOrCreateSlot( UINT64 offset );

    Rhi::Device* m_Device = nullptr;
    D3D12GraphicsEngine* m_Engine = nullptr;
    // Offsets are virtual: chunk i covers [Base, Base + Size). A name never straddles two chunks.
    struct Chunk { Microsoft::WRL::ComPtr<Rhi::Heap> Heap; UINT64 Base = 0, Size = 0; };
    std::vector<Chunk> m_Chunks;
    const Chunk* ChunkAt( UINT64 offset ) const;
    bool AddChunk( UINT64 minSize );
    D3D12PooledDescriptorHeap m_RtvHeap;

    std::vector<std::unique_ptr<Slot>> m_Slots;
    bool m_LoggedExhaustion = false;
    bool m_Aliasing = true;
    UINT64 m_BumpOffset = 0;                            // next never-yet-claimed byte, for a NEW name only
    struct NamedRange { UINT64 Offset, Size; };
    std::unordered_map<std::wstring, NamedRange> m_NamedRanges;   // name -> reserved range (this epoch)
};
