/*  ReleaseVobLightRefsOnce: the dynamic vob-light cache is cleared once per world disposal, not once per vob.

    What: zCWorld::DisposeVobs (G2 2.6 0x00623960) recurses once per node of the vob tree and calls
    zCRenderLightContainer::S_ReleaseVobLightRefs (0x005D4A80) at the top of every call; G1 1.08k the same
    (0x005F55F0 calls 0x005AF790 first, recursing through the same vtable slot +0x24). Both are detoured:
    DisposeVobs only counts its nesting depth, and S_ReleaseVobLightRefs returns at once below the outermost
    call.

    Why it is safe: the cache holds light references for the engine's own vob rendering, and nothing refills it
    while vobs are being disposed, so clearing it once at the start of the disposal leaves it in the same state
    as clearing it at every node. Calls outside DisposeVobs are unaffected. Hooked only while both prologues are
    the original ones; other hooks on DisposeVobs (GD3D11's) chain with this one.

    Why it helps: a world has tens of thousands of vob tree nodes, and each clear walks the whole cache: about
    30-50 ms per world change or savegame load.  */
#include "../Fixes.h"

namespace Gdx::Fixes {
    namespace {
        // zCWorld::DisposeVobs: PUSH -1 / PUSH 80C39Bh; S_ReleaseVobLightRefs: MOV ECX, 982F30h
        constexpr Code kFunctions_G2[] = {
            { 0x00623960, "\x6A\xFF\x68\x9B\xC3\x80\x00"sv },
            { 0x005D4A80, "\xB9\x30\x2F\x98\x00"sv },
        };
        // zCWorld::DisposeVobs: PUSH -1 / PUSH 7B0A5Ch; S_ReleaseVobLightRefs: MOV ECX, 8C5EF8h
        constexpr Code kFunctions_G1[] = {
            { 0x005F55F0, "\x6A\xFF\x68\x5C\x0A\x7B\x00"sv },
            { 0x005AF790, "\xB9\xF8\x5E\x8C\x00"sv },
        };

        using DisposeVobsFn = int( __thiscall* )( void* world, void* tree );   // zBOOL: node deleted
        using ReleaseVobLightRefsFn = void( __cdecl* )();
        DisposeVobsFn g_disposeVobs;
        ReleaseVobLightRefsFn g_releaseVobLightRefs;
        int g_disposeDepth = 0;   // game thread only

        int g_auditOuter = 0, g_auditCalls = 0;   // -GDXFIXESAUDIT: matched against GD3D11's own count

        // Pass the zBOOL on: the engine restarts its child loop when the node was deleted.
        int __fastcall HookedDisposeVobs( void* world, void*, void* tree ) {
            ++g_disposeDepth;
            ++g_auditCalls;
            const int deleted = g_disposeVobs( world, tree );
            if ( --g_disposeDepth == 0 && AuditEnabled() )
                Inf( "Audit: DisposeVobs #{} done, {} calls through this hook", ++g_auditOuter, std::exchange( g_auditCalls, 0 ) );
            return deleted;
        }

        void __cdecl HookedReleaseVobLightRefs() {
            if ( g_disposeDepth > 1 ) return;
            g_releaseVobLightRefs();
        }

        FixResult Install( Game game ) {
            const auto functions = PerGame( game, kFunctions_G2, kFunctions_G1 );
            g_disposeVobs = reinterpret_cast<DisposeVobsFn>( functions[0].Address );
            g_releaseVobLightRefs = reinterpret_cast<ReleaseVobLightRefsFn>( functions[1].Address );
            HookTransaction tx( "ReleaseVobLightRefsOnce" );
            tx.Attach( reinterpret_cast<void**>( &g_disposeVobs ), reinterpret_cast<void*>( &HookedDisposeVobs ), functions[0].Bytes );
            tx.Attach( reinterpret_cast<void**>( &g_releaseVobLightRefs ), reinterpret_cast<void*>( &HookedReleaseVobLightRefs ), functions[1].Bytes );
            return tx.Commit();
        }
    }

    extern const FixDef ReleaseVobLightRefsOnce = {
        "ReleaseVobLightRefsOnce", "World disposal: clear the vob light cache once, not once per vob tree node",
        true, GameG2_26 | GameG1_108k, &Install, nullptr };
}
