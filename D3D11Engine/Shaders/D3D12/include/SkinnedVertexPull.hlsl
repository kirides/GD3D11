#ifndef SKINNED_VERTEX_PULL_HLSL
#define SKINNED_VERTEX_PULL_HLSL
// Vertex pulling of the skinned geometry (VERTEX_PULLING_PLAN.md phase 3): the posed streams SkinVertices.hlsl writes and the
// raw skeletal arena VB. `streamBase` is the stream-table base (D3D12GeometryStreams block start); the offsets mirror
// D3D12GeometryStreams::Stream (static_assert'ed in D3D12GeometryStreams.cpp). The vertex index is SV_VertexID + the draw's VertexBase.
#include "VertexFetch.hlsl"

static const uint kStreamSkelVB         = 6;
static const uint kStreamSkinnedPosUv   = 8;
static const uint kStreamSkinnedNrmPrev = 9;

GD_HEAP_BAB_T PosedPosUvVb( uint streamBase )   { return GD_HEAP_BAB( streamBase + kStreamSkinnedPosUv ); }
GD_HEAP_BAB_T PosedNrmPrevVb( uint streamBase ) { return GD_HEAP_BAB( streamBase + kStreamSkinnedNrmPrev ); }
GD_HEAP_BAB_T SkelArenaVb( uint streamBase )    { return GD_HEAP_BAB( streamBase + kStreamSkelVB ); }

#endif // SKINNED_VERTEX_PULL_HLSL
