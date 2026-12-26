#pragma once
// Wire format between the 32-bit game (RenderHostClient.cpp) and the 64-bit render host (RenderHost/). Both compile this
// file, so only fixed-width fields: D3D12 structs cross as they are only where the asserts below hold for both.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <atomic>
#include <cstdint>
#include "../RHI/Rhi.h"
#include "../D3D12Engine/DirectStorageQueue.h"

namespace RenderHostWire {
    constexpr uint32_t kMagic = 0x34364852;   // "RH64"
    constexpr uint32_t kVersion = 2;   // the fields up to State never move; BuildId covers the rest
    constexpr uint32_t kRingBytes = 16u << 20;
    constexpr uint32_t kMaxMessage = 480u << 10;   // the largest single stream message
    constexpr uint32_t kCallSlots = 16;
    constexpr uint32_t kCallBytes = 16u << 10;
    constexpr uint32_t kMaxFences = 256;
    constexpr uint32_t kRtvPool = 32768;
    constexpr uint32_t kDsvPool = 8192;

    // Plain data in both processes: no pointers, no SIZE_T, UINT64 aligned to 8 on x86 and x64 alike.
    static_assert( sizeof( D3D12_RESOURCE_DESC ) == 56 );
    static_assert( sizeof( D3D12_CLEAR_VALUE ) == 20 );
    static_assert( sizeof( D3D12_HEAP_DESC ) == 48 );
    static_assert( sizeof( D3D12_DESCRIPTOR_HEAP_DESC ) == 16 );
    static_assert( sizeof( D3D12_SHADER_RESOURCE_VIEW_DESC ) == 40 );
    static_assert( sizeof( D3D12_UNORDERED_ACCESS_VIEW_DESC ) == 48 );
    static_assert( sizeof( D3D12_RENDER_TARGET_VIEW_DESC ) == 24 );
    static_assert( sizeof( D3D12_DEPTH_STENCIL_VIEW_DESC ) == 24 );
    static_assert( sizeof( D3D12_CONSTANT_BUFFER_VIEW_DESC ) == 16 );
    static_assert( sizeof( D3D12_INDEX_BUFFER_VIEW ) == 16 );
    static_assert( sizeof( D3D12_VERTEX_BUFFER_VIEW ) == 16 );
    static_assert( sizeof( D3D12_PLACED_SUBRESOURCE_FOOTPRINT ) == 32 );
    static_assert( sizeof( D3D12_VIEWPORT ) == 24 && sizeof( D3D12_RECT ) == 16 && sizeof( D3D12_BOX ) == 24 );
    static_assert( sizeof( D3D12_BLEND_DESC ) == 328 );
    static_assert( sizeof( D3D12_RASTERIZER_DESC ) == 44 );
    static_assert( sizeof( D3D12_DEPTH_STENCIL_DESC ) == 52 );
    static_assert( sizeof( D3D12_STATIC_SAMPLER_DESC ) == 52 );
    static_assert( sizeof( D3D12_DESCRIPTOR_RANGE1 ) == 24 );
    static_assert( sizeof( D3D12_INDIRECT_ARGUMENT_DESC ) == 16 );
    static_assert( sizeof( D3D12_RESOURCE_ALLOCATION_INFO ) == 16 );
    static_assert( sizeof( DXGI_HDR_METADATA_HDR10 ) == 28 );
    static_assert( sizeof( D3D12_RAYTRACING_GEOMETRY_DESC ) == 56 );   // GPU addresses only, no pointers
    static_assert( sizeof( D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC ) == 16 );
    static_assert( sizeof( D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO ) == 24 );
    static_assert( sizeof( D3D12_TILED_RESOURCE_COORDINATE ) == 16 && sizeof( D3D12_TILE_REGION_SIZE ) == 16 );
    static_assert( sizeof( D3D12_SUBRESOURCE_TILING ) == 12 && sizeof( D3D12_PACKED_MIP_INFO ) == 12 && sizeof( D3D12_TILE_SHAPE ) == 12 );
    static_assert( sizeof( Rhi::Caps ) == 64 );
    static_assert( std::atomic<uint64_t>::is_always_lock_free );

    // ---- Stream messages: replayed strictly in the order they were written ------------------------

    enum class Op : uint32_t {
        Pad, ListChunk, ListReset, ListClose, AllocatorReset, Execute, Signal, Wait, SetEvent,
        Srv, Uav, Rtv, Dsv, Cbv, Destroy, Name, Present, Call, Bye, TileMappings, Written, RenderStart,   // RenderStart: only the header, for Reflex
    };

    struct MsgHeader {
        uint32_t Bytes;   // whole message, a multiple of 8
        Op       Id;
    };
    struct MsgList { MsgHeader H; uint32_t List, Allocator, Pso, Pad; };   // ListChunk: the recorded commands follow
    struct MsgAllocator { MsgHeader H; uint32_t Allocator, Pad; };
    struct MsgExecute { MsgHeader H; uint32_t Queue, Fence; uint64_t Value; uint32_t Count, Lists[17]; };
    /** Bytes of mirrored buffers written since the last Execute on the direct queue, sent right before it; WireRange follow. */
    struct MsgWritten { MsgHeader H; uint32_t Count, Pad; };
    struct WireRange { uint32_t Resource, Offset, Bytes; };
    struct MsgFence { MsgHeader H; uint32_t Queue, Fence; uint64_t Value; uint32_t Event, Pad; };
    struct MsgSrv { MsgHeader H; uint32_t Dest, Resource, HasDesc, Pad; D3D12_SHADER_RESOURCE_VIEW_DESC Desc; };
    struct MsgUav { MsgHeader H; uint32_t Dest, Resource, HasDesc, Counter; D3D12_UNORDERED_ACCESS_VIEW_DESC Desc; };
    struct MsgRtv { MsgHeader H; uint32_t View, Resource, HasDesc, Pad; D3D12_RENDER_TARGET_VIEW_DESC Desc; };
    struct MsgDsv { MsgHeader H; uint32_t View, Resource, HasDesc, Pad; D3D12_DEPTH_STENCIL_VIEW_DESC Desc; };
    struct MsgCbv { MsgHeader H; uint32_t Dest, HasDesc; D3D12_CONSTANT_BUFFER_VIEW_DESC Desc; };
    struct MsgObject { MsgHeader H; uint32_t Object, Length; };   // Name: UTF-16 text follows
    struct MsgPresent { MsgHeader H; uint32_t Swapchain, SyncInterval, Flags, ExpectedNext; int64_t Qpc, InputQpc; };   // InputQpc: when the game read its input, 0 = unknown
    /** Coordinates, sizes, flags, heap offsets and tile counts follow, in this order. */
    struct MsgTileMappings { MsgHeader H; uint32_t Queue, Resource, Heap, Regions, Ranges, HasSizes, HasFlags, HasOffsets; };
    struct MsgCall { MsgHeader H; uint32_t Slot, Pad; };

    // ---- Commands inside a ListChunk --------------------------------------------------------------

    enum class Cmd : uint16_t {
        SetPipelineState, SetGraphicsRootSignature, SetComputeRootSignature, SetDescriptorHeaps, Topology, Viewports, Scissors,
        RenderTargets, IndexBuffer, VertexBuffers, GraphicsConstants, ComputeConstants, GraphicsTable, ComputeTable,
        GraphicsCbv, ComputeCbv, GraphicsSrv, ComputeSrv, ComputeUav, Transitions, UavBarriers, Aliasing,
        BeginTransitions, FinishTransitions, Draw, DrawIndexed, Dispatch, ExecuteIndirect, ClearRtv, ClearDsv,
        ClearBoundRtvs, ClearBoundDsv, Discard, CopyResource, CopyBuffer, CopyTexture, BeginEvent, EndEvent,
        Timestamp, ResolveTimestamps, BuildAs, CopyAs, AsBarrier, Fsr, FrameGen,
    };
    struct CmdHeader {
        Cmd      Id;
        uint16_t Units;   // whole command in 8-byte units
        uint32_t A;       // first argument, saves a padding word
    };
    struct CmdSmall { CmdHeader H; uint32_t B, C, D, E; };
    struct CmdResolveTimestamps { CmdHeader H; uint32_t First, Count, Dst, Pad; uint64_t Offset; };   // A = heap
    /** Geometries (bottom level) and the postbuild requests follow. */
    struct WireAsInputs { uint32_t Type, Flags, NumDescs, Pad; uint64_t InstanceDescs; };
    struct CmdBuildAs { CmdHeader H; WireAsInputs Inputs; uint64_t Dest, Source, Scratch; };   // A = number of postbuild requests
    struct CmdCopyAs { CmdHeader H; uint64_t Dest, Source; };   // A = mode
    struct CmdFsr {   // A = context
        CmdHeader H;
        uint32_t Color, Depth, Velocity, Reactive, Output, Pad;
        uint32_t RenderWidth, RenderHeight, UpscaleWidth, UpscaleHeight, Sharpen, Reset;
        float JitterX, JitterY, Sharpness, FrameTimeDelta, CameraFar, FovY;
        Rhi::CameraView Camera;
    };
    struct CmdFrameGen { CmdHeader H; uint32_t Depth, Velocity, Hudless, Pad; Rhi::FrameGenerationView View; };   // A = swapchain
    struct CmdAddress { CmdHeader H; uint64_t Address; };
    struct CmdRenderTargets { CmdHeader H; uint32_t Dsv, Rtvs[9]; };   // A = count; view ids, 0 = none
    struct WireTransition { uint32_t Resource, Before, After, Subresource, SyncBefore, SyncAfter; };
    struct CmdIndirect { CmdHeader H; uint32_t MaxCount, Args, Count, Pad; uint64_t ArgOffset, CountOffset; };
    struct CmdClearRtv { CmdHeader H; float Color[4]; uint32_t NumRects, Pad; };   // rects follow
    struct CmdClearDsv { CmdHeader H; uint32_t Flags; float Depth; uint32_t Stencil, Count, Target, Pad; };   // rects or boxes follow
    struct WireBoundClear { uint32_t Slot, Target, View, Integer; float Color[4]; };
    struct CmdCopyBuffer { CmdHeader H; uint32_t Src, Pad; uint64_t DstOffset, SrcOffset, Bytes; };
    struct WireLocation { uint32_t Resource, Type, Subresource, Pad; D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprint; };
    struct CmdCopyTexture { CmdHeader H; uint32_t X, Y, Z, HasBox; WireLocation Dst, Src; D3D12_BOX Box; };

    // ---- Calls: the game waits for the answer -----------------------------------------------------

    enum class CallKind : uint32_t {
        CreateResource, CreateSharedBuffer, CreateHeap, CreatePlacedRenderTarget, AllocationInfo, Footprints, CreateDescriptorHeap,
        CreateRootSignature, CreateGraphicsPipeline, CreateComputePipeline, CreateCommandSignature, CreateAllocator, CreateFence,
        SampleCounts, HdrOutput, CreateTimestampHeap, CreateReservedResource, ResourceTiling, PrebuildInfo, StorageInit, StorageLoad, StorageSubmit, StoragePoll, MemoryReport,
        // Ordered with the stream (sent as Op::Call):
        CreateCommandList, CreateSwapchain, SwapchainBuffer, SwapchainResize, SwapchainLatency, SwapchainHdr, SwapchainOutputHdr, Drain, CreateFsr, MaterialSampler,
    };

    struct CallResource {
        uint32_t Id, HeapType, InitialState, Flags, HasClear, Heap, Section, Pad;
        uint64_t HeapOffset, SectionBytes;
        D3D12_RESOURCE_DESC Desc;          // in/out: the runtime fills in mip count and alignment
        D3D12_CLEAR_VALUE Clear;
        uint32_t Mirror;                   // shared buffer: the GPU reads the host's own copy, filled at each Execute
        uint64_t GpuAddress;               // out
    };
    struct CallHeap { uint32_t Id, Pad; D3D12_HEAP_DESC Desc; };
    struct CallAllocationInfo { D3D12_RESOURCE_DESC Desc; D3D12_RESOURCE_ALLOCATION_INFO Info; };
    constexpr uint32_t kMaxFootprints = 256;
    struct CallFootprints {
        D3D12_RESOURCE_DESC Desc;
        uint32_t First, Count;
        uint64_t BaseOffset, TotalBytes;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT Layouts[kMaxFootprints];
        uint64_t RowSizes[kMaxFootprints];
        uint32_t NumRows[kMaxFootprints];
    };
    struct CallDescriptorHeap { uint32_t Id, ClientBase; D3D12_DESCRIPTOR_HEAP_DESC Desc; };
    struct WireRootParameter {
        uint32_t Type, Visibility;
        uint32_t A, B, C;                  // constants: register, space, dwords; descriptor: register, space, flags; table: first range, count
    };
    struct CallRootSignature {
        uint32_t Id, Flags, NumParameters, NumRanges, NumSamplers;
        char Name[108];
        WireRootParameter Parameters[64];
        D3D12_DESCRIPTOR_RANGE1 Ranges[128];
        D3D12_STATIC_SAMPLER_DESC Samplers[32];
    };
    struct WireBlob { uint32_t Address, Bytes; };   // in the waiting game's memory; the host reads it from there
    struct WireInputElement { char Semantic[28]; uint32_t SemanticIndex, Format, InputSlot, Offset, SlotClass, StepRate; };
    struct CallPrebuildInfo { WireAsInputs Inputs; D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO Info; WireBlob Geometries; };
    struct CallPipeline {
        uint32_t Id, RootSignature, NodeMask, Flags;
        WireBlob Shaders[5];               // VS PS DS HS GS; compute uses the first
        D3D12_BLEND_DESC Blend;
        uint32_t SampleMask;
        D3D12_RASTERIZER_DESC Rasterizer;
        D3D12_DEPTH_STENCIL_DESC DepthStencil;
        uint32_t NumElements, StripCut, TopologyType, NumRenderTargets, RtvFormats[8], DsvFormat, SampleCount, SampleQuality;
        WireInputElement Elements[32];
        char Name[160];
    };
    struct CallCommandSignature { uint32_t Id, RootSignature, ByteStride, NumArguments, NodeMask, Pad; D3D12_INDIRECT_ARGUMENT_DESC Arguments[16]; };
    struct CallList { uint32_t Id, Type, Allocator, Pso; };
    struct CallFence { uint32_t Id, Slot; uint64_t Initial; };
    struct CallTimestampHeap { uint32_t Id, Count; uint64_t Frequency; };
    constexpr uint32_t kMaxTilings = 256;
    struct CallTiling {
        uint32_t Resource, NumTiles, NumTilings;
        D3D12_PACKED_MIP_INFO Packed;
        D3D12_TILE_SHAPE Shape;
        D3D12_SUBRESOURCE_TILING Tilings[kMaxTilings];
    };
    struct CallMemoryReport { char Path[512]; char Result[256]; };
    struct CallStorageLoad { uint64_t Value; uint32_t Resource, Pad; WireBlob Requests; wchar_t Path[1024]; };
    struct CallStoragePoll { uint64_t Oldest; DirectStorageQueue::Status Status; };
    static_assert( sizeof( DirectStorageQueue::Status ) == 1040 );
    struct CallFsr { uint32_t Id, Version, RenderWidth, RenderHeight, UpscaleWidth, UpscaleHeight; };
    struct CallSampleCounts { uint32_t Format, DepthStencil, Mask; };
    struct CallHdr { uint32_t Swapchain, Ok; float MaxNits, MinNits, MaxFullFrameNits; uint32_t HasMetadata; DXGI_HDR_METADATA_HDR10 Metadata; };
    struct CallSwapchain {
        uint32_t Id, Window, Width, Height, BufferCount, Format, Flags;
        uint32_t OnWindow;                 // in: present on the window itself (debug) instead of a composition surface
        uint32_t Surface;                  // out: the DirectComposition surface handle, in the game
        uint32_t Waitable;                 // out: the frame latency waitable, in the game
        uint32_t Index, BufferId, MaxLatency, FrameGeneration;   // Index: in for SwapchainBuffer, else out. FrameGeneration: Rhi::FrameGen, in
        D3D12_RESOURCE_DESC Desc;
    };

    enum CallState : uint32_t { CALL_IDLE = 0, CALL_REQUESTED = 1, CALL_DONE = 2 };
    struct CallSlot {
        std::atomic<uint32_t> State;
        std::atomic<uint32_t> HostSleeping, GameSleeping;
        CallKind Kind;
        int32_t  Result;
        uint32_t RequestEvent, DoneEvent;  // handles in the game
        uint32_t Pad;
        alignas( 16 ) uint8_t Payload[kCallBytes];
    };
    static_assert( sizeof( CallFootprints ) <= kCallBytes && sizeof( CallRootSignature ) <= kCallBytes && sizeof( CallPipeline ) <= kCallBytes );

    // ---- The shared block -------------------------------------------------------------------------

    enum HostState : uint32_t { HOST_STARTING = 0, HOST_READY = 1, HOST_FAILED = 2, HOST_WRONG_BUILD = 3 };
    struct Shared {
        uint32_t Magic, Version, Bytes;
        std::atomic<uint32_t> State;
        char BuildId[64];                  // RENDER_HOST_BUILD_ID of ddraw.dll
        uint32_t RingEvent;                // handle in the game: wakes the replay thread
        std::atomic<int32_t> FsrResult;    // FFX error of the last dispatch
        Rhi::Caps Caps;
        char Description[128];
        std::atomic<int32_t> RemovedReason, PresentResult;

        alignas( 64 ) std::atomic<uint64_t> Head;   // bytes written by the game
        std::atomic<uint32_t> HostSleeping;
        alignas( 64 ) std::atomic<uint64_t> Tail;   // bytes replayed by the host

        // Measurements, written by the host.
        alignas( 64 ) std::atomic<uint64_t> ReplayTicks, PresentLagTicks, Presents, Wakes, IndexMismatches, GpuBusyTicks, MirrorBytes, MirrorTicks;
        alignas( 64 ) std::atomic<uint64_t> Fences[kMaxFences];   // completed values

        // Anti-Lag 2 or Reflex: its own thread in the host, since it blocks until the best moment to read input.
        alignas( 64 ) std::atomic<uint32_t> AntiLagAsked, AntiLagDone, LowLatency;   // LowLatency: 0 off, 1 on, 2 Reflex with boost
        std::atomic<uint32_t> InputFrame;   // the frame that input is for: 1 + Presents so far
        std::atomic<uint32_t> DlssFgMax, DlssFgDynamic;   // what the card can do: generated pictures per rendered one; 0 = not known yet
        std::atomic<uint32_t> ShownPictures;   // with frame generation: all that reached the screen so far, rendered and generated
        uint32_t AntiLagAskEvent, AntiLagDoneEvent;   // handles in the game
        std::atomic<uint64_t> InputLagTicks, InputLagFrames;   // from reading the input to the end of that frame on the GPU

        CallSlot Slots[kCallSlots];
        alignas( 64 ) uint8_t Ring[kRingBytes];
    };
    static_assert( offsetof( Shared, Head ) == 320 && offsetof( Shared, Fences ) == 960 );
}
