// Per-sample depth of the multisampled scene (opaque and water), for fullscreen passes over the resolved picture (GD_MSAA = samples).
#ifndef D3D12_MSAAEDGE_HLSL
#define D3D12_MSAAEDGE_HLSL

// Weight of a sample in the resolve: a bright sky sample must not swallow the dark samples of an edge.
float MsaaResolveWeight( float3 rgb ) { return 1.0 / ( 1.0 + max( rgb.r, max( rgb.g, rgb.b ) ) ); }

// The sample depths (reversed-Z) of a pixel that sees more than one surface; false for the others and for pixels a later
// single-sample draw (decals) covers, whose own depth `pixelDepth` then lies outside the samples' range.
bool MsaaEdgeDepths( uint depthIndex, int2 px, float pixelDepth, out float d[GD_MSAA] )
{
    Texture2DMS<float> depthTex = GD_HEAP( depthIndex );
    float lo = 1.0, hi = 0.0;
    [unroll]
    for ( uint s = 0; s < GD_MSAA; ++s )
    {
        d[s] = depthTex.Load( px, s );
        lo = min( lo, d[s] );
        hi = max( hi, d[s] );
    }
    return hi - lo > hi * 0.05 && pixelDepth >= lo * 0.98 && pixelDepth <= hi * 1.02;
}

#endif // D3D12_MSAAEDGE_HLSL
