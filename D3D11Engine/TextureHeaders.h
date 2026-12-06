#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

class zCTexture;

/** What the compiled texture file (_COMPILED/<name>-C.TEX) says about a texture, read from its 36-byte header only.
    Answers "does this texture have alpha" before (or without) loading it: ZENGIN only sets zCTexture::hasAlpha in
    CacheInNamed, so code that sorts meshes into opaque / alpha-tested at load time otherwise sees "no alpha".
    Thread safe; each name is read once per process. */
namespace TextureHeaders {
    struct Info {
        bool Valid = false;     // a compiled file exists and we understand its format
        bool HasAlpha = false;  // what ZENGIN would set zCTexture::hasAlpha to
        uint32_t Format = 0;
        uint32_t Width = 0, Height = 0, MipCount = 0;
    };

    /** Name without path and extension, as the compiled file is named; empty if ZENGIN would not load one. */
    std::string_view KeyOf( zCTexture* tex );

    /** Reads the header on first use. Any thread. */
    Info Get( std::string_view key );

    /** hasAlpha if the texture is cached in, otherwise the header's answer. Any thread; never writes the texture. */
    bool HasAlpha( zCTexture* tex );

    /** Like HasAlpha, but false when nothing settles it yet (not cached in, no compiled file). Any thread. */
    bool KnownAlpha( zCTexture* tex, bool& alpha );

    /** Reads the headers of `keys` in parallel and waits. Main thread, during loading. Returns how many were read. */
    size_t Prefetch( std::vector<std::string> keys );

    /** Forgets everything (game files may have changed). */
    void Clear();
}
