#pragma once
// C API of zZstdTextures.dll, for renderers that want to know the plugin is active (GD3D11 then leaves the
// TEX reader hooks to it instead of installing its own). Resolve with GetProcAddress; the plugin may be absent.
#include <stdint.h>

#define GZTEX_API_VERSION 1u

#ifdef __cplusplus
extern "C" {
#endif
    /** GZTEX_API_VERSION, and nonzero only once the TEX reader hooks are installed for the running engine. */
    typedef uint32_t( __cdecl* GzTex_ActiveFn )( void );

    /** Counters since start: GZTX textures read, failed, decoded to 32/24 bit (not DXT pass-through). */
    typedef void( __cdecl* GzTex_StatsFn )( uint32_t* loaded, uint32_t* failed, uint32_t* decoded );
#ifdef __cplusplus
}
#endif
