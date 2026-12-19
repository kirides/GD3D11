/*  ZSpyBroadcast: zERROR sends its zSpy control messages to the zSpy window only, not to every window.

    What: the PUSH HWND_BROADCAST (0xFFFF) of the three SendMessage(WM_LOGCOMMAND) calls in zERROR::Init ("START"),
    zERROR::~zERROR (inlined ShowSpy(FALSE), "HIDE") and zERROR::ShowSpy becomes the zSpy window handle,
    FindWindowA(NULL, "[zSpy]"), taken once at install. It is 0 when zSpy is not running. G2 2.6 and G1 1.08k.

    Why it is safe: zSpy is the only receiver of WM_LOGCOMMAND, and the engine finds it the same way
    (zERROR::SearchForSpy). SendMessage to window 0 fails at once and does nothing. The atom is still added and
    deleted. Log lines are unaffected: they go to zSpy over WM_COPYDATA. Patched only while all three pushes are
    the original ones.

    Why it helps: a broadcast SendMessage waits until every top-level window in the session has handled it, so
    one hung window of another program stalls game start and exit. If zSpy is started only after the game, it
    misses these three control messages (as before when the handle was 0).  */
#include "../Fixes.h"

#include <cstring>
#include <vector>

namespace Gdx::Fixes {
    namespace {
        // PUSH HWND_BROADCAST (0xFFFF) of the three zSpy SendMessage calls
        constexpr Code kTargets_G2[] = {
            { 0x0044C5DA, "\xFF\xFF\x00\x00"sv },
            { 0x0044D9A0, "\xFF\xFF\x00\x00"sv },
            { 0x0044C72F, "\xFF\xFF\x00\x00"sv },
        };
        constexpr Code kTargets_G1[] = {
            { 0x00447F5A, "\xFF\xFF\x00\x00"sv },
            { 0x00449280, "\xFF\xFF\x00\x00"sv },
            { 0x004480AF, "\xFF\xFF\x00\x00"sv },
        };

        FixResult Install( Game game ) {
            const auto hwnd = reinterpret_cast<uintptr_t>( FindWindowA( nullptr, "[zSpy]" ) );
            static char s_hwnd[4];
            memcpy( s_hwnd, &hwnd, 4 );
            std::vector<BytePatch> patches;
            for ( const Code& c : PerGame( game, kTargets_G2, kTargets_G1 ) )
                patches.push_back( { c.Address, c.Bytes, std::string_view( s_hwnd, 4 ) } );
            return ApplyBytePatches( patches );
        }
    }

    extern const FixDef ZSpyBroadcast = {
        "ZSpyBroadcast", "zSpy: control messages go to the zSpy window only, not to every window",
        true, GameG2_26 | GameG1_108k, &Install, nullptr };
}
