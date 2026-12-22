/*  ArchiveNameLookup: the save archiver finds entry names by hash instead of walking 97 long chains.

    What: zCArchiverBinSafe (SAVEDAT.SAV) numbers every entry name through a GETStringMap with 97 buckets. The map's
    GetElement and SetAt (writing, G2 2.6 0x00521A20 and 0x00521400, G1 1.08k 0x00511690 and 0x00510FE0) and Lookup
    (reading, 0x00521800 / 0x00511460) are detoured to a gtl::flat_hash_map from the name's FNV-1a hash to the
    engine's own entries. New entries are made with the engine's allocator and linked where SetAt links them.
    InsertChunkInList and ResolveAndPosEntry look like the place for this, but nothing in either exe calls them.

    Why it is exact: the engine's table stays the only store, with the same entries, numbers and chain order, so the
    file is the same byte for byte and any game reads it. The index only follows it: entries are always added at a
    chain's head, so whatever is in front of the last seen head is new (ReadHeader fills the table on its own).
    It is dropped whenever the engine empties the table (Close, ReadHeader, RemoveAll).
    -GARCHIVENAMEVERIFY asks the engine's code before every lookup and logs mismatches.

    Why it helps: three or more names per script variable. A Gothic2NB save has 48191 names, up to 524 per chain,
    and two of three samples of a save were in this table. Loading a savegame reads through the same table.  */
#include "NameLookup.h"

#include <array>

namespace Gdx::Fixes {
    namespace {
        using namespace NameLookup;

        constexpr Code kFunctions_G2[] = {
            { 0x00521A20, "\x53\x56\x57\x8B\x7C\x24\x10"sv },       // GETStringMap<unsigned long>::GetElement
            { 0x00521400, "\x64\xA1\x00\x00\x00\x00"sv },           // GETStringMap<unsigned long>::SetAt
            { 0x00521800, "\x53\x56\x57\x8B\x7C\x24\x10"sv },       // GETStringMap<unsigned long>::Lookup
            { 0x00521700, "\x83\xEC\x08\x53\x56\x8B\xF1"sv },       // GETStringMap<unsigned long>::RemoveAll
            { 0x0051C440, "\x64\xA1\x00\x00\x00\x00"sv },           // zCArchiverBinSafe::Close
            { 0x0051EB20, "\x64\xA1\x00\x00\x00\x00"sv },           // zCArchiverBinSafe::ReadHeader
        };
        constexpr Code kFunctions_G1[] = {
            { 0x00511690, "\x53\x56\x57\x8B\x7C\x24\x10"sv },
            { 0x00510FE0, "\x64\xA1\x00\x00\x00\x00"sv },
            { 0x00511460, "\x53\x56\x57\x8B\x7C\x24\x10"sv },
            { 0x00511360, "\x83\xEC\x08\x53\x56\x8B\xF1"sv },
            { 0x0050C320, "\x64\xA1\x00\x00\x00\x00"sv },
            { 0x0050E7D0, "\x64\xA1\x00\x00\x00\x00"sv },
        };
        // Called, not hooked
        constexpr Code kCalled_G2[] = {
            { 0x00565F50, "\xE9\x0B\xE5\x24\x00"sv },               // operator new
            { 0x00565F70, "\xE9\xEB\xE4\x24\x00"sv },               // operator new[]
        };
        constexpr Code kCalled_G1[] = {
            { 0x0054EBA0, "\xE9\xBB\xC1\x20\x00"sv },
            { 0x0054EBC0, "\xE9\x9B\xC1\x20\x00"sv },
        };

        struct Entry {                    // GETStringMap::GESNextEntry
            Entry* Next;
            uint32_t Bucket;
            uint32_t Number;
            char** Key;                   // GECString*: one char*
            void* Object;
        };
        struct Map {                      // GETStringMap<unsigned long>
            Entry* EnumElement;
            Entry** Table;
            uint32_t Buckets;
            int32_t Count;
        };
        static_assert( sizeof( Entry ) == 0x14 && sizeof( Map ) == 0x10 );

        Map* MapOf( void* archiver ) { return *reinterpret_cast<Map**>( static_cast<char*>( archiver ) + 0x98 ); }
        const char* KeyOf( const Entry* e ) { return e->Key ? *e->Key : nullptr; }

        // The map's methods are thiscall
        using GetElementFn = Entry*( __fastcall* )( const Map*, void* edx, const char* name, uint32_t& bucket, uint32_t number );
        using SetAtFn = uint32_t( __fastcall* )( Map*, void* edx, const char* name, void* object );
        using LookupFn = uint32_t( __fastcall* )( const Map*, void* edx, const char* name, void*& object, uint32_t number );
        using RemoveAllFn = void( __fastcall* )( Map*, void* edx, bool deleteObjects );
        using ArchiverFn = void( __fastcall* )( void* archiver );
        using NewFn = void*( __cdecl* )( size_t );
        GetElementFn g_getElement;
        SetAtFn g_setAt;
        LookupFn g_lookup;
        RemoveAllFn g_removeAll;
        ArchiverFn g_close, g_readHeader;
        NewFn g_new, g_newArray;
        bool g_verify = false;

        constexpr uint32_t kBuckets = 97;       // GETStringMap's fixed size
        constexpr uint32_t kNotFound = ~0u;       // as a number argument: search by name

        /** GETStringMap::HashKey, then its bucket. */
        uint32_t BucketOf( std::string_view name ) {
            uint32_t hash = 0;
            for ( const char c : name ) hash = hash * 33 + static_cast<uint32_t>( static_cast<int>( c ) );
            return hash % kBuckets;
        }

        struct NameHash {
            size_t operator()( std::string_view name ) const { return StringHash::Fnv1a( name ); }
        };

        /** Follows one archiver's table. The keys are views of the engine's own copies of the names. */
        struct Index {
            const Map* Owner = nullptr;
            int32_t Count = 0;
            std::array<Entry*, kBuckets> Heads = {};   // the chain heads the index has seen
            gtl::flat_hash_map<std::string_view, Entry*, NameHash> Entries;

            void Drop() {
                Owner = nullptr;
                Count = 0;
                Heads = {};
                Entries.clear();
            }

            void Sync( const Map* map ) {
                if ( Owner != map || map->Count < Count ) { Drop(); Owner = map; }
                if ( Count == map->Count ) return;
                Entries.reserve( map->Count );
                std::vector<Entry*> added;
                for ( uint32_t b = 0; b < kBuckets; ++b ) {
                    added.clear();
                    for ( Entry* e = map->Table[b]; e && e != Heads[b]; e = e->Next ) added.push_back( e );
                    // Oldest first: of two entries with one name the engine finds the one nearer the head
                    for ( size_t i = added.size(); i-- > 0; ) {
                        const char* key = KeyOf( added[i] );
                        if ( key && BucketOf( key ) == b ) Entries.insert_or_assign( std::string_view( key ), added[i] );
                    }
                    Heads[b] = map->Table[b];
                }
                Count = map->Count;
            }

            Entry* Find( std::string_view name ) const {
                const auto it = Entries.find( name );
                return it == Entries.end() ? nullptr : it->second;
            }
        };
        Index g_index;                          // one archiver at a time writes or reads names
        struct { uint32_t Lookups = 0, Added = 0, Mismatches = 0; } g_stats;

        bool Usable( const Map* map ) {
            return OnGameThread() && map && map->Table && map->Buckets == kBuckets && map->Count > 0;
        }

        /** Links a new entry as GETStringMap::SetAt does. */
        Entry* Append( Map* map, std::string_view name, void* object ) {
            auto* e = static_cast<Entry*>( g_new( sizeof( Entry ) ) );
            e->Key = static_cast<char**>( g_new( sizeof( char* ) ) );
            *e->Key = static_cast<char*>( g_newArray( name.size() + 1 ) );
            memcpy( *e->Key, name.data(), name.size() );
            ( *e->Key )[name.size()] = 0;
            const uint32_t bucket = BucketOf( name );
            e->Number = static_cast<uint32_t>( map->Count++ );
            e->Bucket = bucket;
            e->Object = object;
            e->Next = map->Table[bucket];
            map->Table[bucket] = e;
            g_index.Heads[bucket] = e;
            g_index.Count = map->Count;
            g_index.Entries.insert_or_assign( std::string_view( *e->Key, name.size() ), e );
            return e;
        }

        const Entry* FindEntry( const Map* map, const char* name ) {
            ++g_stats.Lookups;
            g_index.Sync( map );
            const Entry* e = g_index.Find( name );
            if ( g_verify ) {
                uint32_t bucket;
                const Entry* engine = g_getElement( map, nullptr, name, bucket, kNotFound );
                if ( engine != e && ++g_stats.Mismatches <= 20 ) {
                    Wrn( "ArchiveNameLookup verify: '{}' -> engine {}, index {}", name,
                        engine ? static_cast<int32_t>( engine->Number ) : -1, e ? static_cast<int32_t>( e->Number ) : -1 );
                }
            }
            return e;
        }

        Entry* __fastcall HookedGetElement( const Map* map, void* edx, const char* name, uint32_t& bucket, uint32_t number ) {
            if ( number != kNotFound || !Usable( map ) ) return g_getElement( map, edx, name, bucket, number );
            const Entry* e = FindEntry( map, name );
            bucket = e ? e->Bucket : BucketOf( name );
            return const_cast<Entry*>( e );
        }

        uint32_t __fastcall HookedSetAt( Map* map, void* edx, const char* name, void* object ) {
            if ( !Usable( map ) ) return g_setAt( map, edx, name, object );   // also the first name: the engine makes the table
            const Entry* e = FindEntry( map, name );
            if ( !e ) {
                e = Append( map, name, object );
                ++g_stats.Added;
                if ( g_verify ) FindEntry( map, name );
            }
            return e->Number;
        }

        uint32_t __fastcall HookedLookup( const Map* map, void* edx, const char* name, void*& object, uint32_t number ) {
            if ( number != kNotFound || !Usable( map ) ) return g_lookup( map, edx, name, object, number );
            const Entry* e = FindEntry( map, name );
            if ( !e ) return kNotFound;
            object = e->Object;
            return e->Number;
        }

        void DropIndex( const Map* map ) {
            if ( !OnGameThread() || !g_index.Owner || g_index.Owner != map ) return;
            if ( g_verify ) {
                Inf( "ArchiveNameLookup verify: {} lookups, {} names added, {} mismatches", g_stats.Lookups, g_stats.Added, g_stats.Mismatches );
            }
            g_stats = {};
            g_index.Drop();
        }

        void __fastcall HookedRemoveAll( Map* map, void* edx, bool deleteObjects ) { DropIndex( map ); g_removeAll( map, edx, deleteObjects ); }
        void __fastcall HookedClose( void* archiver ) { DropIndex( MapOf( archiver ) ); g_close( archiver ); }
        void __fastcall HookedReadHeader( void* archiver ) { DropIndex( MapOf( archiver ) ); g_readHeader( archiver ); }

        FixResult Install( Game game ) {
            const auto functions = PerGame( game, kFunctions_G2, kFunctions_G1 );
            const auto calls = PerGame( game, kCalled_G2, kCalled_G1 );
            if ( FixResult check = CheckCode( calls ); !check.Applied ) return check;
            g_new = reinterpret_cast<NewFn>( calls[0].Address );
            g_newArray = reinterpret_cast<NewFn>( calls[1].Address );
            g_verify = CommandLineHas( "-GARCHIVENAMEVERIFY" );
            HookTransaction tx( "ArchiveNameLookup" );
            const auto attach = [&]( size_t i, auto& original, auto* hook ) {
                original = reinterpret_cast<std::remove_reference_t<decltype( original )>>( functions[i].Address );
                tx.Attach( reinterpret_cast<void**>( &original ), reinterpret_cast<void*>( hook ), functions[i].Bytes );
            };
            attach( 0, g_getElement, &HookedGetElement );
            attach( 1, g_setAt, &HookedSetAt );
            attach( 2, g_lookup, &HookedLookup );
            attach( 3, g_removeAll, &HookedRemoveAll );
            attach( 4, g_close, &HookedClose );
            attach( 5, g_readHeader, &HookedReadHeader );
            return tx.Commit();
        }
    }

    extern const FixDef ArchiveNameLookup = {
        "ArchiveNameLookup", "Savegames: names of script variables through a hash index instead of 97 long chains (exact)",
        true, GameG2_26 | GameG1_108k, &Install, "-GNOARCHIVENAMELOOKUP" };
}
