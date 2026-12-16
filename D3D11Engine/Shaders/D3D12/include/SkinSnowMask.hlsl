#ifndef SKIN_SNOW_MASK_HLSL
#define SKIN_SNOW_MASK_HLSL
// The snow mask of a posed skinned vertex (SkinVertices.hlsl decides it from the rest pose), riding in the lowest bit
// of each half of the R16G16_SNORM octahedral normal: 2 bits, 0..3 -> 0, 1/3, 2/3, 1. The normal moves by at most
// 1/32767. Read back from the decoded snorm (input assembler or LoadPosedOct), so both paths see the same bits.

uint SkinSnowMaskEncode( uint packedOct, uint bits )
{
    uint lo = ( packedOct & 0xFFFEu ) | ( bits & 1u );
    uint hi = ( ( packedOct >> 16 ) & 0xFFFEu ) | ( ( bits >> 1 ) & 1u );
    if ( lo == 0x8000u ) lo = 0x8002u;   // -32768 decodes like -32767 (clamped, bit 1): one step in, bit 0
    if ( hi == 0x8000u ) hi = 0x8002u;
    return lo | ( hi << 16 );
}

float SkinSnowMaskDecode( float2 octSnorm )
{
    const int2 q = int2( round( octSnorm * 32767.0 ) );
    return float( ( uint( q.x ) & 1u ) | ( ( uint( q.y ) & 1u ) << 1 ) ) * ( 1.0 / 3.0 );
}

#endif
