/*  TextureCacheState: released texture-tile slices are marked cached-out instead of cached-in.

    What: zCTexture::ReleaseResourceData (G2 2.6 0x005F5573, G1 1.08k 0x005CA683) sets each slice's cache state
    with AND AL,0FCh / XOR AL,3 (= zRES_CACHED_IN). The XOR becomes two NOPs, leaving zRES_CACHED_OUT (0).

    Why it is safe: the loop has just freed each slice's data with ReleaseData, so cached-out is the true state.
    A later use caches the texture in again through the normal path. Patched only while the XOR is the original.

    Why it helps: tile textures (fonts, UI and view backgrounds larger than the device limit) are split into
    slices. After the resource manager evicts one, its slices claimed to be cached in while their data was gone:
    missing or garbage UI textures, or a crash.  */
#include "../Fixes.h"

namespace Gdx::Fixes {
    namespace {
        constexpr BytePatch kPatches_G2[] = {
            { 0x005F5573, "\x34\x03"sv, "\x90\x90"sv },
        };
        constexpr BytePatch kPatches_G1[] = {
            { 0x005CA683, "\x34\x03"sv, "\x90\x90"sv },
        };

        FixResult Install( Game game ) {
            return ApplyBytePatches( PerGame( game, kPatches_G2, kPatches_G1 ) );
        }
    }

    extern const FixDef TextureCacheState = {
        "TextureCacheState", "Textures: released tile slices are cached-out, not cached-in",
        true, GameG2_26 | GameG1_108k, &Install, nullptr };
}
