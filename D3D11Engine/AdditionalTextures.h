#pragma once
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
    };

    struct Set {
        std::shared_ptr<SharedAdditionalTexture> Normal, Fx, Height;
        int FxMaterial = 0;           // EAdditionalMaterial of Fx
        const char* FxSuffix = "";
        bool Empty() const { return !Normal && !Fx && !Height; }
    };

    Context CaptureContext();

    /** VDFS existence probes plus shared-cache claims; no decoding. Thread safe. */
    Set Resolve( const std::string& textureName, const Context& ctx );

    /** Loads the entry once per process (later callers wait for the first); null if missing or broken. Thread safe. */
    GfxTexture* Load( const std::shared_ptr<SharedAdditionalTexture>& entry, const std::string& debugName, std::vector<uint8_t>& storage );

    /** True if the entry has finished loading (or is null). */
    bool IsResolved( const std::shared_ptr<SharedAdditionalTexture>& entry );
    GfxTexture* Peek( const std::shared_ptr<SharedAdditionalTexture>& entry );
}
