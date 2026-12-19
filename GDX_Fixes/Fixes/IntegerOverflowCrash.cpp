/*  IntegerOverflowCrash: the game timer no longer crashes with an integer overflow after long uptimes.

    What: in the inlined sysInitTimer of HandledWinMain and initializeSystemMFC (G2 0x00502F94/0x00503343,
    G1 0x004F4024/0x004F43FC) the JB that selects the QueryPerformanceCounter timer becomes JMP, so the
    engine's timeGetTime path is always used. G2 2.6 and G1 1.08k.

    Why it is safe: timeGetTime is the engine's own fallback for machines without a usable performance counter,
    in the same units (ms, 1/70 s). Its 49.7-day wrap is harmless, the engine subtracts its start time unsigned.
    Patched only while both jumps are the original ones.

    Why it helps: the QPC path divides the whole 64-bit counter by freq/1000 with a 32-bit DIV. Once the result
    passes 2^32 (about 49.7 days of counter uptime, or a large counter base on VMs) the DIV raises an integer
    overflow in sysGetTime, which runs every frame: the game crashes at once.  */
#include "../Fixes.h"

namespace Gdx::Fixes {
    namespace {
        constexpr BytePatch kPatches_G2[] = {
            { 0x00502F94, "\x72"sv, "\xEB"sv },
            { 0x00503343, "\x72"sv, "\xEB"sv },
        };
        constexpr BytePatch kPatches_G1[] = {
            { 0x004F4024, "\x72"sv, "\xEB"sv },
            { 0x004F43FC, "\x72"sv, "\xEB"sv },
        };

        FixResult Install( Game game ) {
            return ApplyBytePatches( PerGame( game, kPatches_G2, kPatches_G1 ) );
        }
    }

    extern const FixDef IntegerOverflowCrash = {
        "IntegerOverflowCrash", "Timer: no integer overflow crash after long counter uptimes",
        true, GameG2_26 | GameG1_108k, &Install, nullptr };
}
