// A width/height pair in one uint (width | height << 16), shared by the C++ fill sites and the shaders.
#ifndef PACKED_SIZE_H
#define PACKED_SIZE_H

#ifdef __cplusplus
constexpr uint32_t PackSize( uint32_t w, uint32_t h ) {
    return ( w < 0xFFFFu ? w : 0xFFFFu ) | ( ( h < 0xFFFFu ? h : 0xFFFFu ) << 16 );   // clamped to 16 bits each
}
#else
uint2 UnpackSize( uint s ) { return uint2( s & 0xFFFFu, s >> 16 ); }
#endif

#endif
