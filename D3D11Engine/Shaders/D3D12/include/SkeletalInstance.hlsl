#ifndef SKELETAL_INSTANCE_HLSL
#define SKELETAL_INSTANCE_HLSL
// Per-frame skeletal data: every instance record and bone palette of the frame in one float4 buffer (the
// skeletal ring, bound once per pass), addressed by row. SkelInstanceRow, a per-draw root constant, selects the
// draw's instance record, so a skeletal ExecuteIndirect command is root constants + a draw and nothing else.
//
// Record layout (SkeletalInstanceGPU in D3D12Scene.cpp): rows 0-3 World, 4-7 PrevWorld, 8 ModelColor,
// 9 { Fatness, BoneRow, PrevBoneRow, ActorWeather }. A bone is 4 rows at BoneRow + 4 * index. Matrices are applied as
// mul(M, v) with row k = stored row k; the fourth row is never needed, since only .xyz of the result is used, so World's
// fourth row (3) carries { RestBoneRow, rest-pose node height min, max, - }: the rest-pose palette (0 = none) that the
// snow on characters is decided with (SkinVertices.hlsl SkinSnowMask).
#ifndef SKELDATA_REGISTER
#define SKELDATA_REGISTER t3
#endif
#ifndef SKELDRAWCB_REGISTER
#define SKELDRAWCB_REGISTER b10
#endif
StructuredBuffer<float4> SkelData : register(SKELDATA_REGISTER);
// SkelVertexBase: the draw's first vertex in the pulled stream (SV_VertexID excludes BaseVertexLocation); unused by the IA variants.
// SkelDrawKey: the visibility-buffer draw key, read only by the G-buffer prepass VS.
// A layout header may declare it (SKELDRAWCB_DECL: include/RootLayout_Skeletal.hlsli).
#ifdef SKELDRAWCB_DECL
SKELDRAWCB_DECL
#else
cbuffer SkelDrawCB : register(SKELDRAWCB_REGISTER) { uint SkelInstanceRow; uint SkelVertexBase; uint SkelDrawKey; };
#endif

struct SkeletalInstance
{
    float3x4 World;
    float3x4 PrevWorld;
    float4   ModelColor;
    float    Fatness;
    uint     BoneRow;
    uint     PrevBoneRow;   // == BoneRow's pose copy when the vob has no history
    uint     ActorWeather;  // snow | wetness << 16 as halves (SnowTracks::ActorWeather), SKEL_NO_ACTOR_WEATHER = none
    uint     RestBoneRow;   // rest-pose palette, 0 = none
    float2   RestHeight;    // model-space y range of the rest pose's nodes (feet .. head)
};
#define SKEL_NO_ACTOR_WEATHER 0xffffffffu

float3x4 SkelMatrix( uint row )
{
    return float3x4( SkelData[row], SkelData[row + 1], SkelData[row + 2] );
}

SkeletalInstance LoadSkelInstanceAt( uint r )
{
    const float4 misc = SkelData[r + 9];
    SkeletalInstance s;
    s.World       = SkelMatrix( r );
    s.PrevWorld   = SkelMatrix( r + 4 );
    s.ModelColor  = SkelData[r + 8];
    s.Fatness     = misc.x;
    s.BoneRow     = asuint( misc.y );
    s.PrevBoneRow = asuint( misc.z );
    s.ActorWeather = asuint( misc.w );
    const float4 rest = SkelData[r + 3];
    s.RestBoneRow = asuint( rest.x );
    s.RestHeight  = rest.yz;
    return s;
}

SkeletalInstance LoadSkelInstance() { return LoadSkelInstanceAt( SkelInstanceRow ); }

// Matrix-palette skin of one vertex in model space; pos[b] is the vertex baked into bone b's space.
void SkinVertex( float4 pos[4], float3 normal, uint4 bones, float4 weights, uint boneRow,
                 out float3 skinnedPos, out float3 skinnedNormal )
{
    skinnedPos    = float3( 0, 0, 0 );
    skinnedNormal = float3( 0, 0, 0 );
    [unroll]
    for ( int b = 0; b < 4; ++b )
    {
        const float3x4 bone = SkelMatrix( boneRow + bones[b] * 4 );
        skinnedPos    += weights[b] * mul( bone, float4( pos[b].xyz, 1.0 ) );
    }
    // The softskin normal list is stored in the local space of the vertex's FIRST bone only (checked against the bind-pose
    // wedge normals of all 135 G2 softskins). Rotating it by bones 1..3 applies other bones' rotations (they differ by
    // 90-125 degrees in bind pose), so the weighted blend was >25 degrees off on ~16% of multi-bone vertices.
    skinnedNormal = mul( (float3x3)SkelMatrix( boneRow + bones.x * 4 ), normal );
}

// Model space -> world; Fatness inflates along the skinned normal (D3D11's PI_ModelFatness).
float3 SkelToWorld( float3x4 world, float3 skinnedPos, float3 skinnedNormal, float fatness )
{
    return mul( world, float4( skinnedPos + fatness * skinnedNormal, 1.0 ) );
}
#endif
