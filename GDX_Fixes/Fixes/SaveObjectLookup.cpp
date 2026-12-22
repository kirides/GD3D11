/*  SaveObjectLookup: the save archiver looks up already written objects in a flat hash map.

    What: zCArchiverGeneric keeps every object it has written in a zCSparseArray<zCObject*, zTWriteObjectEntry>, asks
    it before each object (a second mention is saved as a reference) and adds the new ones. zCSparseArrayBase's
    Element, Insert, Clear and Destroy (G2 2.6 0x005EF560, 0x005EF5B0, 0x005EF930, 0x005EF430, G1 1.08k 0x005C4B80,
    0x005C4BD0, 0x005C4F50, 0x005C4A50) are detoured, and an array of that one type is kept in a gtl::flat_hash_map.
    All other sparse arrays (the caches) pass straight through.

    Why it is exact: the archiver only inserts, looks up by pointer and clears, never iterates, and never keeps a
    returned pointer, so the storage's order and layout can't reach the file. The game's array stays empty.
    One array at a time is ours; it is given up when the engine clears or destroys it. -GSAVEOBJECTVERIFY also fills
    the game's array and compares every lookup.

    Why it helps: the game's table hashes byte by byte with two divisions and needs 6 to 10 virtual calls per probe;
    Clear searches each entry again to delete it.  */
#include "NameLookup.h"

namespace Gdx::Fixes {
    namespace {
        using namespace NameLookup;

        constexpr Code kFunctions_G2[] = {
            { 0x005EF560, "\x56\x8B\xF1\x8B\x46\x1C"sv },           // zCSparseArrayBase::Element
            { 0x005EF5B0, "\x64\xA1\x00\x00\x00\x00"sv },           // zCSparseArrayBase::Insert
            { 0x005EF930, "\x56\x8B\xF1\x8B\x46\x14"sv },           // zCSparseArrayBase::Clear
            { 0x005EF430, "\x64\xA1\x00\x00\x00\x00"sv },           // zCSparseArrayBase::Destroy
        };
        constexpr Code kFunctions_G1[] = {
            { 0x005C4B80, "\x56\x8B\xF1\x8B\x46\x1C"sv },
            { 0x005C4BD0, "\x64\xA1\x00\x00\x00\x00"sv },
            { 0x005C4F50, "\x56\x8B\xF1\x8B\x46\x14"sv },
            { 0x005C4A50, "\x64\xA1\x00\x00\x00\x00"sv },
        };
        // zCSparseArray<zCObject*, zCArchiverGeneric::zTWriteObjectEntry>::`vftable'
        constexpr uintptr_t kVtable_G2 = 0x00831B50, kVtable_G1 = 0x007D3948;

        struct SparseArray {              // zCSparseArrayBase
            uintptr_t Vtable;
            uint32_t Iterators, Size, MinSize;
            void* Table;
            uint32_t Used, MaxRefCtr;
            int32_t RequestResize;
        };
        static_assert( sizeof( SparseArray ) == 0x20 );
        struct Entry { void* Object; int32_t Index; };     // zTWriteObjectEntry

        using FindFn = Entry*( __fastcall* )( SparseArray*, void* edx, void* const* object );
        using ClearFn = void( __fastcall* )( SparseArray* );
        FindFn g_element, g_insert;
        ClearFn g_clear, g_destroy;
        uintptr_t g_vtable = 0;
        bool g_verify = false;

        struct {
            const SparseArray* Owner = nullptr;
            gtl::flat_hash_map<const void*, Entry> Entries;
            // verify only: the entry the archiver fills in the game's array after Insert returned
            const void* PendingObject = nullptr;
            const Entry* Pending = nullptr;
            uint32_t Lookups = 0, Mismatches = 0;
        } g_written;

        void TakePending() {
            if ( !g_written.Pending ) return;
            g_written.Entries[g_written.PendingObject] = *g_written.Pending;
            g_written.Pending = nullptr;
        }

        bool Ours( const SparseArray* array ) { return array == g_written.Owner && OnGameThread(); }

        Entry* __fastcall HookedElement( SparseArray* array, void* edx, void* const* object ) {
            if ( !Ours( array ) ) return g_element( array, edx, object );
            const auto find = [&]() -> Entry* {
                const auto it = g_written.Entries.find( *object );
                return it == g_written.Entries.end() ? nullptr : &it->second;
            };
            if ( !g_verify ) return find();
            TakePending();
            ++g_written.Lookups;
            const Entry* ours = find();
            Entry* engine = g_element( array, edx, object );
            if ( ( !ours != !engine || ( ours && ( ours->Object != engine->Object || ours->Index != engine->Index ) ) )
                && ++g_written.Mismatches <= 20 ) {
                Wrn( "SaveObjectLookup verify: {} -> engine {}, map {}", *object, engine ? engine->Index : -1, ours ? ours->Index : -1 );
            }
            return engine;
        }

        Entry* __fastcall HookedInsert( SparseArray* array, void* edx, void* const* object ) {
            if ( !g_written.Owner && array->Vtable == g_vtable && array->Used == 0 && OnGameThread() ) g_written.Owner = array;
            if ( !Ours( array ) ) return g_insert( array, edx, object );
            if ( !g_verify ) return &g_written.Entries[*object];
            TakePending();
            g_written.PendingObject = *object;
            Entry* engine = g_insert( array, edx, object );
            g_written.Pending = engine;
            return engine;
        }

        void GiveUp( const SparseArray* array ) {
            if ( array != g_written.Owner ) return;
            if ( g_verify ) {
                TakePending();
                Inf( "SaveObjectLookup verify: {} objects, {} lookups, {} mismatches", g_written.Entries.size(), g_written.Lookups, g_written.Mismatches );
            }
            g_written.Owner = nullptr;
            g_written.Lookups = g_written.Mismatches = 0;
            g_written.Entries.clear();
        }

        void __fastcall HookedClear( SparseArray* array ) { GiveUp( array ); g_clear( array ); }
        void __fastcall HookedDestroy( SparseArray* array ) { GiveUp( array ); g_destroy( array ); }

        FixResult Install( Game game ) {
            const auto functions = PerGame( game, kFunctions_G2, kFunctions_G1 );
            g_vtable = game == GameG2_26 ? kVtable_G2 : kVtable_G1;
            g_verify = CommandLineHas( "-GSAVEOBJECTVERIFY" );
            HookTransaction tx( "SaveObjectLookup" );
            const auto attach = [&]( size_t i, auto& original, auto* hook ) {
                original = reinterpret_cast<std::remove_reference_t<decltype( original )>>( functions[i].Address );
                tx.Attach( reinterpret_cast<void**>( &original ), reinterpret_cast<void*>( hook ), functions[i].Bytes );
            };
            attach( 0, g_element, &HookedElement );
            attach( 1, g_insert, &HookedInsert );
            attach( 2, g_clear, &HookedClear );
            attach( 3, g_destroy, &HookedDestroy );
            return tx.Commit();
        }
    }

    extern const FixDef SaveObjectLookup = {
        "SaveObjectLookup", "Savegames: objects already written through a flat hash map instead of the engine's sparse array (exact)",
        true, GameG2_26 | GameG1_108k, &Install, "-GNOSAVEOBJECTLOOKUP" };
}
