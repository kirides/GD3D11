// Static-light far field (StaticLightFarField.h): the static point lights' baked, occluded irradiance beyond
// FarFieldNear. Included by PBRLighting.hlsl, so ShadowCB (FarFieldNear/InvFade/Enabled) and FogCB are declared.
#ifndef D3D12_FARFIELD_HLSL
#define D3D12_FARFIELD_HLSL

static const uint kFarFieldVertexSlot = 65532;   // D3D12GraphicsEngine::kFarFieldVertexSlot
static const float kVobFarFieldMax = 4.0;        // StaticLightFarField.cpp kVobFarMax

float3 DecodeRGB9E5( uint v )
{
    const float scale = exp2( (float)( v >> 27 ) - 24.0 );
    return float3( v & 511u, ( v >> 9 ) & 511u, ( v >> 18 ) & 511u ) * scale;
}


// FarFieldEnabled: 0 = no bake, 1 = bake, 2 = indoor world: the bake is all the static light, darkness included. The
// SRV slot of its compiled lightmaps sits above those two bits.
bool FarFieldIsAllLight() { return ( FarFieldEnabled & 3u ) == 2u; }

// PS: a place on a compiled lightmap (w = 2 + layer, see LoadWorldFarField) becomes the light there
float4 ResolveLightmap( float4 farField, SamplerState samp )
{
    [branch] if ( farField.w > 1.5 )
    {
        if ( ( FarFieldEnabled >> 2 ) == 0u ) return 0.0;   // its texture failed: not baked
        Texture2DArray<float4> maps = GD_HEAP( FarFieldEnabled >> 2 );
        return float4( maps.SampleLevel( samp, float3( farField.xy, round( farField.w - 2.0 ) ), 0.0 ).rgb, 1.0 );
    }
    return farField;
}

// VS: one wrapped world vertex's baked irradiance, w = 1 while a bake is bound (the placeholder has one element)
float4 LoadWorldFarField( uint vertexId )
{
    StructuredBuffer<uint> buf = GD_HEAP( kFarFieldVertexSlot );
    uint count, stride;
    buf.GetDimensions( count, stride );
    if ( count <= 1u || vertexId >= count ) return 0.0;
    const uint v = buf[vertexId];
    if ( ( v >> 30 ) == 3u )   // CompiledLightmaps::PackVertex
        return float4( float2( ( v >> 11 ) & 2047u, v & 2047u ) / 2047.0, 0.0, 2.0 + ( ( v >> 22 ) & 255u ) );
    return float4( DecodeRGB9E5( v ), 1.0 );
}

// The instance color's spare bytes (StaticLightFarField PackVob): .b = red, .r = blue, .a = 0b10 tag + 6-bit green
float4 DecodeVobFarField( float4 c )
{
    const uint a = (uint)round( c.a * 255.0 );
    if ( ( a >> 6 ) != 1u && ( a >> 6 ) != 2u ) return 0.0;   // 1 = compiled light, .g its direction, 2 = baked
    const float3 s = float3( c.b, ( a & 63u ) / 63.0, c.r );
    return float4( s * s * kVobFarFieldMax, 1.0 );
}

// 0 near the camera (real lights), 1 where only the bake lights the static point lights
float FarFieldWeight( float3 wpos, float valid )
{
    if ( FarFieldEnabled == 0u || valid <= 0.0 ) return 0.0;
    return saturate( ( distance( wpos, CamPosWS ) - FarFieldNear ) * FarFieldInvFade );
}

// An indoor world's compiled light on a VOB (StaticLightFarField::MoverLight): ZenGin's one directional light plus
// ambient. dir = octahedral 4+4 bits towards the light.
float EngineVobShade( uint dir, float3 N )
{
    float3 d;
    d.xy = float2( dir & 15u, ( dir >> 4 ) & 15u ) / 7.5 - 1.0;
    d.z = 1.0 - abs( d.x ) - abs( d.y );
    if ( d.z < 0.0 ) d.xy = ( 1.0 - abs( d.yx ) ) * select( d.xy >= 0.0, 1.0, -1.0 );
    return 0.4 + saturate( dot( N, normalize( d ) ) );
}

// The instance color's ground light: green, but compiled light keeps its direction there (kVobLightAverage of its luminance)
float VobGroundLight( float4 c )
{
    if ( ( (uint)round( c.a * 255.0 ) >> 6 ) != 1u ) return c.g;
    return saturate( pow( 0.65 * dot( DecodeVobFarField( c ).rgb, float3( 0.299, 0.587, 0.114 ) ), 2.2 ) * 4.0 );
}

// The bake's diffuse term, in PBR_DirectLighting's units (kD ~0.96, Lambert). An indoor world's compiled light is a
// display color instead: ZenGin multiplied it with the texture as stored, so do that and go back to linear.
float3 FarFieldDiffuse( float3 albedo, float metallic, float3 irradiance )
{
    if ( FarFieldIsAllLight() )
    {
        const float3 stored = select( albedo <= 0.0031308, albedo * 12.92, 1.055 * pow( max( albedo, 1e-6 ), 1.0 / 2.4 ) - 0.055 );
        return SrgbToLinear( saturate( stored * irradiance ) );
    }
    return albedo * ( 1.0 - saturate( metallic ) ) * irradiance * ( 0.96 / PBR_PI );
}

// Real lights in an indoor world: the sRGB toe swallows the dark channels of a product of linear colors
// (torches turned dark hair and clothes red). Same brightness, with the hue of the original's product of stored colors.
float3 PointLightsOverDark( float3 lit )
{
    if ( !FarFieldIsAllLight() ) return lit;
    const float3 stored = SrgbToLinear( pow( max( lit, 0.0 ), 1.0 / 2.2 ) );
    return stored * ( max( lit.r, max( lit.g, lit.b ) ) / max( max( stored.r, max( stored.g, stored.b ) ), 1e-7 ) );
}

// In a dark indoor world a faint blend must stay as faint as the original's, which blended stored colors, not linear ones
float BlendAlphaOverDark( float a ) { return FarFieldIsAllLight() ? pow( a, 2.2 ) : a; }

#endif // D3D12_FARFIELD_HLSL
