#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "CacheKey.h"

class MyDirectDrawSurface7;

/** Creates the mips that large single-mip world textures (-C.TEX, DXT1/3/5) lack, on one background thread, and keeps
    them in cache\texmips.db: only the smaller mips, keyed by a hash of the file's pixels, least recently used dropped
    first. Loads never wait for it: a texture draws as stored until its mips exist, then gets replaced.
    Users: ZENGIN's loader (ZTexGztxHooks, every backend) and TextureStreamer. */
namespace TextureMipCache {
    constexpr uint32_t kMinDim = 512;   // larger side; smaller textures gain too little

    /** The setting is on and this is a texture we create mips for. `format` is a DXGI_FORMAT. Any thread. */
    bool Wants( uint32_t format, uint32_t width, uint32_t height, uint32_t mipCount );

    /** Mips a completed chain has, the stored one included (the smallest is still at least 4x4). */
    uint32_t ChainMips( uint32_t width, uint32_t height );

    /** Reads the created mips (1..ChainMips-1, smallest first) of the texture with these mip 0 pixels. Any thread. */
    bool TryLoad( uint32_t format, uint32_t width, uint32_t height, const uint8_t* pixels, size_t bytes, std::vector<uint8_t>& mips );

    /** Same by texture name (TextureHeaders::KeyOf). `readNext` reads the next bytes of mip 0; only used until the
        name's hash is known. */
    bool TryLoad( const std::string& name, uint32_t format, uint32_t width, uint32_t height,
        const std::function<bool( uint8_t* dst, size_t bytes )>& readNext, std::vector<uint8_t>& mips );

    /** Main thread: create the mips of `name`, then tell TextureStreamer::OnMipsReady. */
    void Request( const std::string& name );

    /** Main thread: create the mips of `name`, then replace the surface's texture by one without its top `skip` mips. */
    void Request( const std::string& name, MyDirectDrawSurface7* surface, uint32_t skip );

    /** Main thread, once per frame before recording: puts finished textures in place. */
    void OnBeginFrame();

    /** Stops the thread and drops everything pending. Shutdown only. */
    void Shutdown();
}
