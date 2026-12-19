/*  VobNameLookup: oCWorld::SearchVobByName answers from a hash index instead of walking the vob list.

    What: oCWorld::SearchVobByName (G2 2.6 0x00780610, G1 1.08k 0x006D7400, the same code) first asks
    zCWorld::SearchVobByName (the world's own CRC hash table), and if that has nothing walks oCWorld's list of all
    oCVobs, comparing every name. Names that exist nowhere (scripts probe for optional vobs) walk all of it. It is
    detoured: the zCWorld table is still asked first, then a gtl::flat_hash_map from the case-insensitive FNV-1a key
    (as CIStringID) to the list's vobs in list order, built from the list; a hit is confirmed with the engine's
    exact compare. No names are copied.

    Why it is exact: the index is built in list order, so among vobs of one name it returns the first, as the walk
    does. Afterwards every vob inserted (oCWorld::InsertInLists), removed (oCWorld::RemoveVob) or renamed
    (zCObject::SetObjectName) marks its names "unsure": those names are answered by walking the list exactly like
    the engine until the index is rebuilt (after 4 such walks). Disposing the world, ~oCWorld and
    oCGame::LoadWorldDyn drop the index.
    -GVOBNAMEVERIFY runs the engine's code next to every lookup and logs mismatches and the time of both.

    Why it helps: save loads spend 10-12% of Gothic2.exe's own time in this walk (Khorinis: ~6000 vobs in the
    list); every miss costs the engine a full walk.  */
#include "NameLookup.h"

namespace Gdx::Fixes {
    namespace {
        using namespace NameLookup;

        constexpr Code kFunctions_G2[] = {
            { 0x00780610, "\x51\x53\x55\x56\x57"sv },                       // oCWorld::SearchVobByName
            { 0x007808B0, "\x56\x8B\xF2\x85\xF6"sv },                       // oCWorld::InsertInLists (fastcall)
            { 0x007800C0, "\x6A\xFF\x68\x13\x92\x82\x00"sv },               // oCWorld::RemoveVob
            { 0x00780BD0, "\x53\x55\x8B\xE9\x8B\x85\x84\x62\x00\x00"sv },   // oCWorld::DisposeVobs
            { 0x0077EFE0, "\x6A\xFF\x68\x4B\x8F\x82\x00"sv },               // oCWorld::~oCWorld
            { 0x006CA280, "\x6A\xFF\x68\x3B\xA7\x81\x00"sv },               // oCGame::LoadWorldDyn
            { 0x00623FB0, "\x83\xEC\x08\x53\x55"sv },                       // zCWorld::SearchVobByName (called, not hooked)
        };
        constexpr Code kFunctions_G1[] = {
            { 0x006D7400, "\x51\x53\x55\x56\x57"sv },
            { 0x006D7670, "\x56\x8B\xF2\x85\xF6"sv },
            { 0x006D6EF0, "\x6A\xFF\x68\xC3\x36\x7C\x00"sv },
            { 0x006D7990, "\x53\x55\x8B\xE9\x8B\x85\x6C\x62\x00\x00"sv },
            { 0x006D5F30, "\x6A\xFF\x68\x2B\x34\x7C\x00"sv },
            { 0x0063F800, "\x6A\xFF\x68\xDB\x6A\x7B\x00"sv },
            { 0x005F5A80, "\x83\xEC\x08\x53\x55"sv },
        };
        constexpr uint32_t kVobList_G2 = 0x6280, kVobList_G1 = 0x6268;   // oCWorld::voblist (zCListSort<zCVob>*)

        using SearchFn = void*( __thiscall* )( void* world, const void* name );
        using InsertInListsFn = void( __fastcall* )( void* world, void* vob );
        using WorldVobFn = void( __thiscall* )( void* world, void* vob );
        using WorldFn = void( __thiscall* )( void* world );
        using LoadWorldDynFn = void( __thiscall* )( void* game, const void* name );
        SearchFn g_search, g_zWorldSearch;
        InsertInListsFn g_insertInLists;
        WorldVobFn g_removeVob;
        WorldFn g_disposeVobs, g_destroyWorld;
        LoadWorldDynFn g_loadWorldDyn;
        uint32_t g_vobListOffset;

        const void* ListHead( const void* world ) { return *reinterpret_cast<const void* const*>( static_cast<const char*>( world ) + g_vobListOffset ); }
        const void* NodeData( const void* node ) { return *reinterpret_cast<const void* const*>( static_cast<const char*>( node ) + 4 ); }
        const void* NodeNext( const void* node ) { return *reinterpret_cast<const void* const*>( static_cast<const char*>( node ) + 8 ); }

        /** The engine's walk: the first vob in list order whose name equals, byte for byte. */
        void* Walk( const void* world, std::string_view name ) {
            for ( const void* node = ListHead( world ); node; node = NodeNext( node ) ) {
                const void* vob = NodeData( node );
                if ( vob && ObjectName( vob ) == name ) return const_cast<void*>( vob );
            }
            return nullptr;
        }

        constexpr uint32_t kNone = ~0u;
        constexpr uint32_t kListedLater = ~0u;   // byVob: in the list, but not in the index
        struct Entry { const void* vob; uint32_t next; };
        struct Bucket { uint32_t first = kNone, last = kNone; bool unsure = false; };
        struct Index {
            const void* world = nullptr;
            const void* head = nullptr;
            uint32_t generation = 0;
            uint32_t unsureWalks = 0;
            std::vector<Entry> entries;                       // list order; vob = nullptr once removed
            gtl::flat_hash_map<uint32_t, Bucket> buckets;     // key -> entries, list order
            gtl::flat_hash_map<const void*, uint32_t> byVob;  // vob -> entry, or kListedLater
        } g_index;
        uint32_t g_generation = 1;
        const void* g_renaming = nullptr;

        struct Stats { uint32_t calls, worldHits, indexed, walks, engine, builds; int64_t buildTicks; } g_stats{};
        struct VerifyStats { uint32_t calls, mismatches; int64_t oursTicks, engineTicks; } g_verifyStats{};
        bool g_verify = false;

        void Build( const void* world ) {
            Timer timer;
            Index& ix = g_index;
            ix.world = world;
            ix.head = ListHead( world );
            ix.generation = g_generation;
            ix.unsureWalks = 0;
            ix.entries.clear();
            ix.buckets.clear();
            ix.byVob.clear();
            for ( const void* node = ix.head; node; node = NodeNext( node ) ) {
                if ( const void* vob = NodeData( node ) ) ix.entries.push_back( { vob, kNone } );
            }
            ix.buckets.reserve( ix.entries.size() );
            ix.byVob.reserve( ix.entries.size() + ix.entries.size() / 4 );
            for ( uint32_t i = 0; i < ix.entries.size(); ++i ) {
                const void* vob = ix.entries[i].vob;
                Bucket& b = ix.buckets[Key( ObjectName( vob ) )];
                if ( b.last == kNone ) b.first = i; else ix.entries[b.last].next = i;
                b.last = i;
                if ( !ix.byVob.try_emplace( vob, i ).second ) b.unsure = true;   // listed twice: let the walk answer
            }
            ++g_stats.builds;
            g_stats.buildTicks += timer.Ticks();
        }

        bool Current( const void* world ) {
            return g_index.world == world && g_index.generation == g_generation && g_index.head == ListHead( world );
        }

        void MarkUnsure( const void* vob ) { g_index.buckets[Key( ObjectName( vob ) )].unsure = true; }

        /** The list's answer (vob or nullptr); false if the engine's code has to answer. */
        bool FindInList( const void* world, const void* nameString, void*& result ) {
            if ( !OnGameThread() ) return false;
            if ( !Current( world ) ) Build( world );
            const std::string_view name = Text( nameString );
            result = nullptr;
            const auto it = g_index.buckets.find( Key( name ) );
            if ( it == g_index.buckets.end() ) { ++g_stats.indexed; return true; }
            if ( it->second.unsure ) {
                ++g_stats.walks;
                result = Walk( world, name );
                if ( ++g_index.unsureWalks >= 4 ) g_index.generation = 0;   // rebuild on the next lookup
                return true;
            }
            ++g_stats.indexed;
            for ( uint32_t i = it->second.first; i != kNone; i = g_index.entries[i].next ) {
                const void* vob = g_index.entries[i].vob;
                if ( vob && ObjectName( vob ) == name ) { result = const_cast<void*>( vob ); break; }
            }
            return true;
        }

        void* __fastcall HookedSearch( void* world, void*, const void* name ) {
            ++g_stats.calls;
            if ( void* vob = g_zWorldSearch( world, name ) ) { ++g_stats.worldHits; return vob; }
            void* result;
            if ( !FindInList( world, name, result ) ) { ++g_stats.engine; return g_search( world, name ); }
            return result;
        }

        void* __fastcall VerifySearch( void* world, void*, const void* name ) {
            const uint32_t n = ++g_verifyStats.calls;
            Timer engineTimer;
            void* theirs = g_search( world, name );
            g_verifyStats.engineTicks += engineTimer.Ticks();
            Timer oursTimer;
            ++g_stats.calls;
            void* ours = g_zWorldSearch( world, name );
            bool answered = true;
            if ( ours ) ++g_stats.worldHits;
            else if ( !( answered = FindInList( world, name, ours ) ) ) ++g_stats.engine;
            g_verifyStats.oursTicks += oursTimer.Ticks();
            if ( answered && ours != theirs && ++g_verifyStats.mismatches <= 20 )
                Wrn( "VobNameLookup verify: '{}' -> engine {}, index {}", Text( name ), theirs, ours );
            if ( ( n & 0x3FF ) == 0 )
                Inf( "VobNameLookup verify: {} calls, {} mismatches; engine {:.1f} us/call, ours {:.2f} us/call", n,
                    g_verifyStats.mismatches, TicksToMs( g_verifyStats.engineTicks ) * 1000 / n, TicksToMs( g_verifyStats.oursTicks ) * 1000 / n );
            return theirs;
        }

        void LogStats( const char* why ) {
            if ( !g_stats.calls ) return;
            Inf( "VobNameLookup: {} lookups ({} in the world's table, {} by index, {} unsure walks, {} by the engine), "
                "{} index builds ({:.1f} ms) [{}]", g_stats.calls, g_stats.worldHits, g_stats.indexed, g_stats.walks,
                g_stats.engine, g_stats.builds, TicksToMs( g_stats.buildTicks ), why );
            g_stats = {};
        }

        void __fastcall HookedInsertInLists( void* world, void* vob ) {
            g_insertInLists( world, vob );
            if ( !OnGameThread() ) { g_index.generation = 0; return; }
            if ( vob && g_index.world == world && g_index.byVob.try_emplace( vob, kListedLater ).second ) MarkUnsure( vob );
        }

        void __fastcall HookedRemoveVob( void* world, void*, void* vob ) {
            if ( !OnGameThread() ) g_index.generation = 0;
            else if ( vob && g_index.world == world ) {
                if ( const auto it = g_index.byVob.find( vob ); it != g_index.byVob.end() ) {
                    if ( it->second != kListedLater ) g_index.entries[it->second].vob = nullptr;
                    MarkUnsure( vob );   // whether RemoveVob takes it off the list is the engine's business
                    g_index.byVob.erase( it );
                }
            }
            g_removeVob( world, vob );
        }

        void __fastcall HookedDisposeVobs( void* world, void* ) {
            ++g_generation;
            LogStats( "world disposed" );
            g_disposeVobs( world );
            ++g_generation;
        }
        void __fastcall HookedDestroyWorld( void* world, void* ) {
            ++g_generation;
            g_destroyWorld( world );
            ++g_generation;
            g_index.world = nullptr;
        }
        void __fastcall HookedLoadWorldDyn( void* game, void*, const void* name ) {
            ++g_generation;
            g_loadWorldDyn( game, name );
            ++g_generation;
        }

        void RenameBefore( void* object ) {
            if ( !object ) { g_index.generation = 0; return; }
            g_renaming = nullptr;
            const auto it = g_index.byVob.find( object );
            if ( it == g_index.byVob.end() ) return;
            if ( it->second != kListedLater ) { g_index.entries[it->second].vob = nullptr; it->second = kListedLater; }
            MarkUnsure( object );
            g_renaming = object;
        }
        void RenameAfter( void* object ) {
            if ( object && object == g_renaming ) MarkUnsure( object );
            g_renaming = nullptr;
        }

        FixResult Install( Game game ) {
            const auto f = PerGame( game, kFunctions_G2, kFunctions_G1 );
            if ( FixResult check = CheckCode( f.subspan( 6 ) ); !check.Applied ) return check;   // the hooks: HookTransaction
            if ( FixResult r = ListenToRenames( game, { &RenameBefore, &RenameAfter } ); !r.Applied ) return r;
            g_vobListOffset = game == GameG2_26 ? kVobList_G2 : kVobList_G1;
            g_verify = CommandLineHas( "-GVOBNAMEVERIFY" );
            g_search = reinterpret_cast<SearchFn>( f[0].Address );
            g_insertInLists = reinterpret_cast<InsertInListsFn>( f[1].Address );
            g_removeVob = reinterpret_cast<WorldVobFn>( f[2].Address );
            g_disposeVobs = reinterpret_cast<WorldFn>( f[3].Address );
            g_destroyWorld = reinterpret_cast<WorldFn>( f[4].Address );
            g_loadWorldDyn = reinterpret_cast<LoadWorldDynFn>( f[5].Address );
            g_zWorldSearch = reinterpret_cast<SearchFn>( f[6].Address );
            HookTransaction tx( "VobNameLookup" );
            tx.Attach( reinterpret_cast<void**>( &g_search ), reinterpret_cast<void*>( g_verify ? &VerifySearch : &HookedSearch ), f[0].Bytes );
            tx.Attach( reinterpret_cast<void**>( &g_insertInLists ), reinterpret_cast<void*>( &HookedInsertInLists ), f[1].Bytes );
            tx.Attach( reinterpret_cast<void**>( &g_removeVob ), reinterpret_cast<void*>( &HookedRemoveVob ), f[2].Bytes );
            tx.Attach( reinterpret_cast<void**>( &g_disposeVobs ), reinterpret_cast<void*>( &HookedDisposeVobs ), f[3].Bytes );
            tx.Attach( reinterpret_cast<void**>( &g_destroyWorld ), reinterpret_cast<void*>( &HookedDestroyWorld ), f[4].Bytes );
            tx.Attach( reinterpret_cast<void**>( &g_loadWorldDyn ), reinterpret_cast<void*>( &HookedLoadWorldDyn ), f[5].Bytes );
            return tx.Commit();
        }
    }

    extern const FixDef VobNameLookup = {
        "VobNameLookup", "Vob lookups by name through a hash index instead of walking the world's vob list (exact)",
        true, GameG2_26 | GameG1_108k, &Install, nullptr };
}
