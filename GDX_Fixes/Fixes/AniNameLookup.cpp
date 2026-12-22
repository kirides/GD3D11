/*  AniNameLookup: zCModelPrototype::SearchAniIndex starts at the position the name had last time.

    What: SearchAniIndex (G2 2.6 0x00589FC0, G1 1.08k 0x0056F850, the same code) binary-searches the model's
    animations, sorted by name. It is detoured: a hash table remembers, per model and name, where the last search
    ended. If the name still belongs exactly there, that is the answer, else the engine's search runs.

    Why it is exact: a remembered position is only a hint and is proven on every call against the live array: for a
    hit the animation there has the name and its neighbours sort strictly before and after it, for a miss the name
    sorts strictly between two neighbours. In a sorted array the engine's search can't answer anything else.
    -GANINAMEVERIFY runs the engine's search next to every lookup and compares.

    Why it helps: every NPC looks up some 100 animations when it is created or unshrunk, in models with more than
    1000 animations: 10 probes with 3 cache misses each. Savegame loads spend 3-5% of their time here.  */
#include "NameLookup.h"

namespace Gdx::Fixes {
    namespace {
        using namespace NameLookup;

        constexpr Code kFunctions_G2[] = { { 0x00589FC0, "\x83\xEC\x10\x8B\x41\x50"sv } };
        constexpr Code kFunctions_G1[] = { { 0x0056F850, "\x83\xEC\x10\x8B\x41\x50"sv } };

        using SearchFn = int( __fastcall* )( const char* prototype, const void* name );
        SearchFn g_search;
        bool g_verify = false;
        gtl::flat_hash_map<uint64_t, int> g_positions;   // hit: index, miss: -1 - index of the next name
        constexpr size_t kMaxPositions = 1u << 16;
        uint32_t g_lookups = 0, g_proven = 0, g_mismatches = 0;

        struct Anis {
            const char* const* Array;
            int Count;
            explicit Anis( const char* prototype )
                : Array( *reinterpret_cast<const char* const* const*>( prototype + 0x48 ) )
                , Count( *reinterpret_cast<const int*>( prototype + 0x50 ) ) {}
            std::string_view Name( int i ) const { return Text( Array[i] + 0x24 ); }
            bool Before( int i, std::string_view name ) const { return i < 0 || ( i < Count && Name( i ) < name ); }
            bool After( int i, std::string_view name ) const { return i >= Count || ( i >= 0 && name < Name( i ) ); }
        };

        /** True if the position answers the search; the answer is in index. */
        bool Prove( const Anis& anis, std::string_view name, int position, int& index ) {
            if ( position >= 0 ) {
                index = position;
                return position < anis.Count && anis.Name( position ) == name
                    && anis.Before( position - 1, name ) && anis.After( position + 1, name );
            }
            index = -1;
            const int next = -1 - position;
            return next <= anis.Count && anis.Before( next - 1, name ) && anis.After( next, name );
        }

        int __fastcall HookedSearch( const char* prototype, const void* zname ) {
            if ( !OnGameThread() ) return g_search( prototype, zname );
            const Anis anis( prototype );
            const std::string_view name = Text( zname );
            if ( anis.Count <= 0 || !anis.Array ) return g_search( prototype, zname );

            const uint64_t key = uint64_t( reinterpret_cast<uintptr_t>( prototype ) ) << 32 | Key( name );
            const auto it = g_positions.find( key );
            int index = -1;
            const bool proven = it != g_positions.end() && Prove( anis, name, it->second, index );
            if ( g_verify ) {
                ++g_lookups;
                if ( proven ) {
                    ++g_proven;
                    if ( const int engine = g_search( prototype, zname ); engine != index && ++g_mismatches <= 20 )
                        Wrn( "AniNameLookup verify: {} -> engine {}, hint {}", name, engine, index );
                }
                if ( ( g_lookups & ( g_lookups - 1 ) ) == 0 ) Inf( "AniNameLookup verify: {} lookups, {} by hint, {} mismatches", g_lookups, g_proven, g_mismatches );
            }
            if ( proven ) return index;

            index = g_search( prototype, zname );
            int position = index;
            if ( index < 0 ) {
                int low = 0, high = anis.Count;
                while ( low < high ) {
                    const int middle = ( low + high ) / 2;
                    if ( anis.Name( middle ) < name ) low = middle + 1; else high = middle;
                }
                position = -1 - low;
            }
            if ( g_positions.size() >= kMaxPositions ) g_positions.clear();
            g_positions[key] = position;
            return index;
        }

        FixResult Install( Game game ) {
            const auto functions = PerGame( game, kFunctions_G2, kFunctions_G1 );
            g_search = reinterpret_cast<SearchFn>( functions[0].Address );
            g_verify = CommandLineHas( "-GANINAMEVERIFY" );
            HookTransaction tx( "AniNameLookup" );
            tx.Attach( reinterpret_cast<void**>( &g_search ), reinterpret_cast<void*>( &HookedSearch ), functions[0].Bytes );
            return tx.Commit();
        }
    }

    extern const FixDef AniNameLookup = {
        "AniNameLookup", "Models: animation names are found at the position remembered from the last search, proven on each call (exact)",
        true, GameG2_26 | GameG1_108k, &Install, "-GNOANINAMELOOKUP" };
}
