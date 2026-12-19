/*  FreelookSettings: the free-look camera no longer warps the mouse cursor while the mouse device is off.

    What: in Freelook (G2 2.6 0x004806C2, G1 1.08k 0x00478FE2) the JE taken when the DirectInput mouse is
    disabled jumps to the function's epilogue instead of its GetCursorPos/SetCursorPos fallback (rel32 0x9E ->
    0x9A, the stack stays balanced).

    Why it is safe: Freelook runs only while the debug free camera (Marvin mode, F6) is on, and the DirectInput
    mouse path is untouched. With the mouse disabled in Gothic.ini the free camera can no longer be turned by
    mouse; it is a debug feature. Patched only while the JE is the original.

    Why it helps: whenever something else owns the mouse (a settings window, an overlay) the fallback set the
    cursor to a fixed point every frame, which made those windows unusable while the free camera was on.  */
#include "../Fixes.h"

namespace Gdx::Fixes {
    namespace {
        constexpr BytePatch kPatches_G2[] = {
            { 0x004806C2, "\x0F\x84\x9E\x00\x00\x00"sv, "\x0F\x84\x9A\x00\x00\x00"sv },
        };
        constexpr BytePatch kPatches_G1[] = {
            { 0x00478FE2, "\x0F\x84\x9E\x00\x00\x00"sv, "\x0F\x84\x9A\x00\x00\x00"sv },
        };

        FixResult Install( Game game ) {
            return ApplyBytePatches( PerGame( game, kPatches_G2, kPatches_G1 ) );
        }
    }

    extern const FixDef FreelookSettings = {
        "FreelookSettings", "Free look: don't warp the cursor every frame while the mouse device is off",
        true, GameG2_26 | GameG1_108k, &Install, nullptr };
}
