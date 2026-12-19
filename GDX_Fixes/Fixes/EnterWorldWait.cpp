/*  EnterWorldWait: the world is shown on the first frame after entering it instead of after 2.5 s.

    What: oCGame::Render (G2 2.6 0x006C8748) adds the frame time to m_fEnterWorldTimer and returns without
    rendering while it is below PRECACHING_TIME (2500 ms). The JNE that keeps waiting becomes six NOPs, so the
    "world entered" phase ends on the first frame. G1 1.08k has no such wait.

    Why it is safe: both branches only return from Render; the patch just clears m_bWorldEntered and the timer on
    the first pass instead of 2.5 s later. World advance, MoveVobs, resource manager and NPC spawn work all still
    run that frame. Tested on ZenGin's own DX7 renderer: the save loads and renders normally.

    Why it helps: every world change, load and new game skips 2.5 s of black screen. Textures not yet cached may
    stream in during the first frames, and NPCs may settle onto the ground visibly.  */
#include "../Fixes.h"

namespace Gdx::Fixes {
    namespace {
        // JNE rel32 (m_fEnterWorldTimer < PRECACHING_TIME) -> NOP x6
        constexpr BytePatch kPatches_G2[] = {
            { 0x006C8748, "\x0F\x85\x64\x03\x00\x00"sv, "\x90\x90\x90\x90\x90\x90"sv },
        };

        FixResult Install( Game ) {
            return ApplyBytePatches( std::span( kPatches_G2 ) );
        }
    }

    extern const FixDef EnterWorldWait = {
        "EnterWorldWait", "Show the world right after entering it instead of waiting 2.5 s",
        true, GameG2_26, &Install, nullptr };
}
