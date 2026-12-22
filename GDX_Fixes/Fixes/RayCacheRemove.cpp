/*  RayCacheRemove: a ray cache leaves the global list of ray caches without walking that list.

    What: ~zCRayCache (G2 2.6 0x005D3170, G1 1.08k 0x005ADF70) unlinks the cache from the singly linked list at
    zCRayCache::s_anchor by walking all of it, and goes on to the end after it found the cache. It is detoured: the
    predecessor of every listed cache is kept in a gtl::flat_hash_map, the cache is unlinked with that, and the
    engine's destructor then runs with an empty stand-in list, so it does everything else itself.

    Why it is exact: caches enter the list only at its head (every constructor is inlined and does that) and leave it
    only here, so the known caches are always the tail of the list. New ones are learned by walking from the head to
    the first known one. A cache that isn't found, or whose removal empties the list (the engine then frees its
    element pools), takes the engine's own path. -GRAYCACHEVERIFY walks the list before each removal and compares.

    Why it helps: every NPC with a collision object owns six caches, and a savegame load destroys all of them: 330 ms
    of a load in Archolos.  */
#include "NameLookup.h"

namespace Gdx::Fixes {
    namespace {
        using namespace NameLookup;

        // MOV EAX, [s_lastCheck] / PUSH ESI / MOV ESI, ECX
        constexpr Code kFunctions_G2[] = { { 0x005D3170, "\xA1\x9C\x2E\x98\x00\x56\x8B\xF1"sv } };
        constexpr Code kFunctions_G1[] = { { 0x005ADF70, "\xA1\x64\x5E\x8C\x00\x56\x8B\xF1"sv } };
        constexpr uintptr_t kAnchor_G2 = 0x00982E78, kAnchor_G1 = 0x008C5E40;

        struct RayCache {          // zCRayCache
            void* First;
            RayCache* Next;
        };
        static_assert( sizeof( RayCache ) == 8 );

        using DtorFn = void( __fastcall* )( RayCache* );
        DtorFn g_dtor;
        RayCache** g_anchor;
        gtl::flat_hash_map<const RayCache*, RayCache*> g_previous;   // null: was the head when it was learned
        RayCache g_standIn{};
        bool g_verify = false;
        uint32_t g_removals = 0, g_mismatches = 0;

        /** Learns the caches added since the last call: from the head to the first known one. */
        void LearnNew() {
            RayCache* previous = nullptr;
            for ( RayCache* cache = *g_anchor; cache; previous = cache, cache = cache->Next ) {
                const auto [it, added] = g_previous.try_emplace( cache, previous );
                if ( added ) continue;
                it->second = previous;
                return;
            }
        }

        /** Takes the cache out of the list. False: not listed, or the last one. */
        bool Unlink( RayCache* cache ) {
            auto it = g_previous.find( cache );
            if ( it == g_previous.end() || ( !it->second && *g_anchor != cache ) ) {
                LearnNew();
                it = g_previous.find( cache );
                if ( it == g_previous.end() ) return false;
            }
            RayCache* previous = it->second;
            g_previous.erase( it );
            RayCache** link = previous ? &previous->Next : g_anchor;
            if ( g_verify ) {
                RayCache** walked = g_anchor;
                while ( *walked && *walked != cache ) walked = &( *walked )->Next;
                if ( walked != link && ++g_mismatches <= 20 ) Wrn( "RayCacheRemove verify: wrong predecessor of {}", static_cast<const void*>( cache ) );
                if ( ++g_removals; ( g_removals & ( g_removals - 1 ) ) == 0 ) Inf( "RayCacheRemove verify: {} removals, {} mismatches", g_removals, g_mismatches );
            }
            if ( cache->Next ) g_previous[cache->Next] = previous;
            if ( !previous && !cache->Next ) return false;
            *link = cache->Next;
            return true;
        }

        void __fastcall HookedDtor( RayCache* cache ) {
            if ( !OnGameThread() || !Unlink( cache ) ) {
                if ( !OnGameThread() ) g_previous.clear();
                g_dtor( cache );
                return;
            }
            RayCache* const head = std::exchange( *g_anchor, &g_standIn );
            g_dtor( cache );
            *g_anchor = head;
        }

        FixResult Install( Game game ) {
            const auto functions = PerGame( game, kFunctions_G2, kFunctions_G1 );
            g_anchor = reinterpret_cast<RayCache**>( game == GameG2_26 ? kAnchor_G2 : kAnchor_G1 );
            g_dtor = reinterpret_cast<DtorFn>( functions[0].Address );
            g_verify = CommandLineHas( "-GRAYCACHEVERIFY" );
            HookTransaction tx( "RayCacheRemove" );
            tx.Attach( reinterpret_cast<void**>( &g_dtor ), reinterpret_cast<void*>( &HookedDtor ), functions[0].Bytes );
            return tx.Commit();
        }
    }

    extern const FixDef RayCacheRemove = {
        "RayCacheRemove", "Collision objects: ray caches leave their global list by a hash index instead of a walk over all of them (exact)",
        true, GameG2_26 | GameG1_108k, &Install, "-GNORAYCACHEREMOVE" };
}
