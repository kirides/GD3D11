#ifndef D3D12_MATERIALFETCH_HLSL
#define D3D12_MATERIALFETCH_HLSL
// The material texture fetches of the lit World/Vob/Skeletal shading, gathered ahead of the lighting, for the
// visibility-buffer resolves built with VIS_MATERIAL_LOOP=1 (D3D12VisResolve.cpp). A resolve wave shades several
// materials, so its heap indices are not wave-uniform. With NonUniformResourceIndex (GD_HEAP_MAT) the compiler puts a
// waterfall loop around every single fetch. FetchMaterialTexels loops once over the distinct materials of the wave
// instead (WaveReadLaneFirst) and fetches all of a material's textures inside that loop with wave-uniform indices, so
// the descriptor loads are scalar and issued together; the lighting after it runs once for the whole wave.
// Needs MaterialCB.hlsl (MATERIALCB_STATIC), MaterialFx.hlsl, PBRLighting.hlsl and the shader's `smp` sampler.

#ifndef VIS_MATERIAL_LOOP
#define VIS_MATERIAL_LOOP 0
#endif

#if VIS_MATERIAL_LOOP

struct MaterialTexels
{
    float4 diffuse;
    float4 normal;       // when MatNormalIndex != 0xFFFFFFFF
    float4 orm;          // raw texel: DecodeOrm( MatOrmIndex, orm )
    float3 detail;       // when the material has a detail texture and the caller asked for it
    float3 diffuseAvg;   // the diffuse's last mip, when FoliageBends( BacklitClassOf( MatOrmIndex ) )
};

// Every fetch of one material. The indices must be the same in every active lane: no NonUniformResourceIndex.
MaterialTexels FetchMaterialTexelsUniform( uint diffuseIndex, uint normalIndex, uint ormIndex, bool withDetail, float2 uv, SurfGrad g )
{
    MaterialTexels m = (MaterialTexels)0;
    Texture2D difTex = GD_HEAP( DiffuseSlot( diffuseIndex ) );
    m.diffuse = difTex.SampleGrad( smp, uv, g.uvDx, g.uvDy );
    [branch] if ( FoliageBends( BacklitClassOf( ormIndex ) ) )
        m.diffuseAvg = difTex.SampleLevel( smp, float2( 0.5, 0.5 ), 16.0 ).rgb;
    [branch] if ( normalIndex != 0xffffffffu )
    {
        Texture2D nrmTex = GD_HEAP( normalIndex );
        m.normal = nrmTex.SampleGrad( smp, uv, g.uvDx, g.uvDy );
    }
    Texture2D ormTex = GD_HEAP( ormIndex & ORM_INDEX_MASK );
    m.orm = ormTex.SampleGrad( smp, uv, g.uvDx, g.uvDy );
    [branch] if ( withDetail )
    {
        const MaterialFxEntry fx = LoadMaterialFx( diffuseIndex );   // uniform index: scalar loads
        [branch] if ( fx.DetailScale > 0.0 )
        {
            Texture2D detail = GD_HEAP( fx.DetailSlot );
            const SurfGrad dg = SurfGradScaleUv( g, fx.DetailScale );
            m.detail = detail.SampleGrad( smp, uv * fx.DetailScale, dg.uvDx, dg.uvDy ).rgb;
        }
    }
    return m;
}

// This lane's material textures (MatDiffuseIndex, MatNormalIndex, MatOrmIndex), one loop iteration per distinct
// material in the wave. `withDetail`: also the MaterialFx detail texture (VOB and skeletal shading; the world has none).
MaterialTexels FetchMaterialTexels( float2 uv, SurfGrad g, bool withDetail )
{
    MaterialTexels m = (MaterialTexels)0;
    // Helper lanes take no part in wave ops: in the loop they would never come first. Nothing reads their texels
    // (every fetch here takes explicit gradients).
    if ( IsHelperLane() ) return m;
    const uint3 key = uint3( MatDiffuseIndex, MatNormalIndex, MatOrmIndex );
    // Bounded by the widest wave (128 lanes) so a lane the wave ops never pick can't hang the GPU.
    // A `done` flag, not `break`: with break, AMD's Vulkan compiler sank the fetches below the loop, where every lane
    // is active again, and sampled the first lane's material in every lane of a mixed wave (wrong textures).
    bool done = false;
    [loop] for ( uint n = 0u; n < 128u && !done; ++n )
    {
        const uint3 first = WaveReadLaneFirst( key );
        [branch] if ( all( key == first ) )
        {
            m = FetchMaterialTexelsUniform( first.x, first.y, first.z, withDetail, uv, g );
            done = true;
        }
    }
    return m;
}

#endif
#endif
