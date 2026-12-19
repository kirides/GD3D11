/*  ProgressThrottle: the loading bar is updated every 32 vobs instead of every 8 while a world is read or saved.

    What: zCWorld::UnarcTraverseVobs (G2 2.6 0x006265AE, G1 1.08k 0x005F7F7C) and zCWorld::ArcTraverseVobs
    (G2 0x006274E6, G1 0x005F8D40) test (arcNumChildCtr & 7) before updating the progress bar. The mask
    becomes 0x1F.

    Why it is safe: only how often the bar is redrawn changes; the percentage it shows is computed from the same
    counter, and no other code reads the result of that test. Patched only while all masks are the original 7.

    Why it helps: each update redraws the loading screen (a full frame with present). With tens of thousands of
    vobs per world that is thousands of frames per load or save; a quarter of them keeps the bar moving smoothly
    and saves that time.  */
#include "../Fixes.h"

namespace Gdx::Fixes {
    namespace {
        // TEST byte [arcNumChildCtr], 7: the immediate
        constexpr BytePatch kPatches_G2[] = {
            { 0x006265AE, "\x07"sv, "\x1F"sv },
            { 0x006274E6, "\x07"sv, "\x1F"sv },
        };
        constexpr BytePatch kPatches_G1[] = {
            { 0x005F7F7C, "\x07"sv, "\x1F"sv },
            { 0x005F8D40, "\x07"sv, "\x1F"sv },
        };

        FixResult Install( Game game ) {
            return ApplyBytePatches( PerGame( game, kPatches_G2, kPatches_G1 ) );
        }
    }

    extern const FixDef ProgressThrottle = {
        "ProgressThrottle", "World load/save: update the loading bar every 32 vobs instead of every 8",
        true, GameG2_26 | GameG1_108k, &Install, nullptr };
}
