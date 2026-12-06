#ifndef GD_HEAP_CHECK_HLSL
#define GD_HEAP_CHECK_HLSL
// Bindless heap access. D3D12ShaderBackend includes this ahead of every D3D12/Vulkan shader.
// GD_HEAP(i) = ResourceDescriptorHeap[i]; GD_HEAP_NONUNIFORM(i) adds NonUniformResourceIndex.
// With -GPUHEAPCHECK (GD_HEAP_CHECK) each index is checked against the live-slot bitmap; layout in D3D12HeapCheck.h.

#ifdef GD_HEAP_CHECK

static const uint kGdHeapSize = 65536;
static const uint kGdHeapReportSlot = 65533;   // RWByteAddressBuffer: count, pad, then { shader id, line, index }
static const uint kGdHeapLiveSlot = 65534;     // ByteAddressBuffer: one bit per heap slot
static const uint kGdHeapReportMax = 256;

uint GdHeapCheck( uint index, uint srcLine ) {
    bool live = false;
    if ( index < kGdHeapSize ) {
        ByteAddressBuffer bits = ResourceDescriptorHeap[kGdHeapLiveSlot];
        live = ( ( bits.Load( ( index >> 5 ) << 2 ) >> ( index & 31u ) ) & 1u ) != 0;
    }
    [branch] if ( !live ) {
        RWByteAddressBuffer report = ResourceDescriptorHeap[kGdHeapReportSlot];
        uint n;
        report.InterlockedAdd( 0, 1u, n );
        if ( n < kGdHeapReportMax ) report.Store3( 16u + n * 12u, uint3( GD_SHADER_ID, srcLine, index ) );
    }
    return index;   // reported, not redirected: a substitute slot could hold the wrong descriptor type
}

#define GD_HEAP( i ) ResourceDescriptorHeap[GdHeapCheck( (i), __LINE__ )]
#define GD_HEAP_NONUNIFORM( i ) ResourceDescriptorHeap[NonUniformResourceIndex( GdHeapCheck( (i), __LINE__ ) )]

#else

#define GD_HEAP( i ) ResourceDescriptorHeap[i]
#define GD_HEAP_NONUNIFORM( i ) ResourceDescriptorHeap[NonUniformResourceIndex( i )]

#endif

// Raw heap buffers that cross a function boundary. Native Vulkan descriptor heaps (GD_NATIVE_HEAP, DXC
// -fspv-use-descriptor-heap) lower heap buffers to pointers that cannot be passed to or returned from a function, so
// there GD_HEAP_BAB(i) is a slot handle whose Load* methods index the heap at each use. Elsewhere it is the
// ByteAddressBuffer itself. Helpers that take one are templates over the buffer type (template<typename B>), so the
// same helper also accepts register-bound buffers. GD_HEAP_BAB_T names the type for locals and return values.
#ifdef GD_NATIVE_HEAP

struct GdHeapBab {
    uint Slot;
    uint  Load( uint a )  { ByteAddressBuffer b = ResourceDescriptorHeap[Slot]; return b.Load( a ); }
    uint2 Load2( uint a ) { ByteAddressBuffer b = ResourceDescriptorHeap[Slot]; return b.Load2( a ); }
    uint3 Load3( uint a ) { ByteAddressBuffer b = ResourceDescriptorHeap[Slot]; return b.Load3( a ); }
    uint4 Load4( uint a ) { ByteAddressBuffer b = ResourceDescriptorHeap[Slot]; return b.Load4( a ); }
};
struct GdHeapBabNonUniform {
    uint Slot;
    uint  Load( uint a )  { ByteAddressBuffer b = ResourceDescriptorHeap[NonUniformResourceIndex( Slot )]; return b.Load( a ); }
    uint2 Load2( uint a ) { ByteAddressBuffer b = ResourceDescriptorHeap[NonUniformResourceIndex( Slot )]; return b.Load2( a ); }
    uint3 Load3( uint a ) { ByteAddressBuffer b = ResourceDescriptorHeap[NonUniformResourceIndex( Slot )]; return b.Load3( a ); }
    uint4 Load4( uint a ) { ByteAddressBuffer b = ResourceDescriptorHeap[NonUniformResourceIndex( Slot )]; return b.Load4( a ); }
};
GdHeapBab GdHeapBabAt( uint i ) { GdHeapBab r; r.Slot = i; return r; }
GdHeapBabNonUniform GdHeapBabNonUniformAt( uint i ) { GdHeapBabNonUniform r; r.Slot = i; return r; }

#ifdef GD_HEAP_CHECK
#define GD_HEAP_BAB( i ) GdHeapBabAt( GdHeapCheck( (i), __LINE__ ) )
#define GD_HEAP_BAB_NONUNIFORM( i ) GdHeapBabNonUniformAt( GdHeapCheck( (i), __LINE__ ) )
#else
#define GD_HEAP_BAB( i ) GdHeapBabAt( i )
#define GD_HEAP_BAB_NONUNIFORM( i ) GdHeapBabNonUniformAt( i )
#endif
#define GD_HEAP_BAB_T GdHeapBab
#define GD_HEAP_BAB_NONUNIFORM_T GdHeapBabNonUniform

#else

#define GD_HEAP_BAB( i ) ( (ByteAddressBuffer)GD_HEAP( i ) )
#define GD_HEAP_BAB_NONUNIFORM( i ) ( (ByteAddressBuffer)GD_HEAP_NONUNIFORM( i ) )
#define GD_HEAP_BAB_T ByteAddressBuffer
#define GD_HEAP_BAB_NONUNIFORM_T ByteAddressBuffer

#endif
#endif
