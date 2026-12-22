// Soft edges of alpha-tested geometry (SoftAlphaEdges): the depth prepass and the lit passes keep the texels at or above
// the cutoff; the rim pass draws the same geometry again, keeps only the texels below it and blends them.
#ifndef D3D12_ALPHARIM_HLSL
#define D3D12_ALPHARIM_HLSL

static const float kAlphaCutoff = 0.5;
static const float kAlphaRimMin = 1.0 / 16.0;   // DXT3's alpha step; fainter texels are not worth shading

static bool g_AlphaRim = false;      // set by the rim pixel shaders before they shade
static float g_CutoutAlpha = 1.0;    // the alpha CutoutClip saw

void CutoutClip( float a )
{
    g_CutoutAlpha = a;
#ifndef GD_MSAA   // MSAA: the prepass wrote the coverage, see include/MsaaCoverage.hlsl
    if ( g_AlphaRim ) clip( a < kAlphaCutoff ? a - kAlphaRimMin : -1.0 );
    else clip( a - kAlphaCutoff );
#endif
}

// Reaches 1 at the cutoff, where the solid part starts; squared so the leaf does not grow visibly.
float AlphaRimOpacity( float a )
{
    const float x = saturate( a / kAlphaCutoff );
    return x * x;
}

#endif // D3D12_ALPHARIM_HLSL
