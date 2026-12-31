#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

class GfxTexture;
struct SharedAdditionalTexture;

/** The replacement maps (_NORMAL / _ORM-family / _HEIGHT) of a diffuse texture, shared by the DirectDraw surfaces
    and the texture streamer. Implemented in MyDirectDrawSurface7.cpp next to the shared cache. */
namespace AdditionalTextures {
    /** Captured on the main thread so a worker never reads settings or GothicAPI. */
    struct Context {
        std::string GameName;
        bool AllowNormalmaps = true;
        bool ModernBackend = false;
        bool Zstd = false;            // .ZTX files are preferred over .DDS (TextureZstdLoader)
    };

    struct Set {
        std::shared_ptr<SharedAdditionalTexture> Normal, Fx, Height;
        int FxMaterial = 0;           // EAdditionalMaterial of Fx
        const char* FxSuffix = "";
        bool Empty() const { return !Normal && !Fx && !Height; }
    };

    Context CaptureContext();

    /** File lookups (ReplacementTextures) plus shared-cache claims; no decoding. Thread safe, for workers. With `skipMips`,
        the maps leave out that many top mips (where the file allows it): the streamer sizes them like the diffuse texture. */
    Set Resolve( const std::string& textureName, const Context& ctx, uint32_t skipMips = 0 );

    /** Loads the entry once per process (later callers wait for the first); null if missing or broken. Thread safe. */
    GfxTexture* Load( const std::shared_ptr<SharedAdditionalTexture>& entry, const std::string& debugName, std::vector<uint8_t>& storage );

    /** True if the entry has finished loading (or is null). */
    bool IsResolved( const std::shared_ptr<SharedAdditionalTexture>& entry );
    GfxTexture* Peek( const std::shared_ptr<SharedAdditionalTexture>& entry );

    /** Pixel bytes of the loaded maps of a set. */
    uint64_t BytesOf( const Set& set );

    /** Live loaded replacement textures: how many, how many without their top mips, and their pixel bytes. */
    struct Stats {
        uint32_t Count = 0, Reduced = 0;
        uint64_t Bytes = 0;
    };
    Stats GetStats();
}
