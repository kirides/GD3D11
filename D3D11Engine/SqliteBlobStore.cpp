#include "pch.h"
#include "SqliteBlobStore.h"
#include "Toolbox.h"
#include "Logger.h"

#include <sqlite3.h>
#include <algorithm>
#include <ctime>
#include <thread>
#include <chrono>
#include <filesystem>
#include <vector>

namespace {
    /** The file itself is broken, as opposed to busy, read-only, out of space, ... */
    bool IsDamage( int rc ) {
        return ( rc & 0xff ) == SQLITE_CORRUPT || ( rc & 0xff ) == SQLITE_NOTADB;
    }

    bool Exec( sqlite3* db, const char* sql ) {
        char* errMsg = nullptr;
        const int rc = sqlite3_exec( db, sql, nullptr, nullptr, &errMsg );
        if ( rc != SQLITE_OK ) {
            Logging::Wrn( "SqliteBlobStore: {}", ( errMsg ? errMsg : sqlite3_errstr( rc ) ) );
            sqlite3_free( errMsg );
            return false;
        }
        return true;
    }

    // Every live SqliteBlobStore registers itself here so CloseAll() can find it - see the .h comment on
    // why this can't just be "let them destruct as function-local statics".
    std::mutex g_RegistryMutex;
    std::vector<SqliteBlobStore*> g_Instances;

    int64_t QueryInt( sqlite3* db, const char* sql, int64_t fallback, bool* damaged = nullptr ) {
        sqlite3_stmt* st = nullptr;
        int64_t value = fallback;
        if ( sqlite3_prepare_v2( db, sql, -1, &st, nullptr ) == SQLITE_OK && sqlite3_step( st ) == SQLITE_ROW
            && sqlite3_column_type( st, 0 ) != SQLITE_NULL ) {
            value = sqlite3_column_int64( st, 0 );
        }
        if ( damaged && IsDamage( sqlite3_errcode( db ) ) ) *damaged = true;
        sqlite3_finalize( st );
        return value;
    }

    void SetMeta( sqlite3* db, const char* name, int64_t value ) {
        sqlite3_stmt* st = nullptr;
        if ( sqlite3_prepare_v2( db, "INSERT INTO meta(name, value) VALUES(?1, ?2) ON CONFLICT(name) DO UPDATE SET value=?2;", -1, &st, nullptr ) == SQLITE_OK ) {
            sqlite3_bind_text( st, 1, name, -1, SQLITE_STATIC );
            sqlite3_bind_int64( st, 2, value );
            sqlite3_step( st );
        }
        sqlite3_finalize( st );
    }
}

SqliteBlobStore::SqliteBlobStore( const std::string& path, uint64_t maxBytes ) : m_path( path ), m_maxBytes( maxBytes ) {
    {
        std::scoped_lock lock( g_RegistryMutex );
        g_Instances.push_back( this );
    }

    const std::filesystem::path p( path );
    if ( p.has_parent_path() ) {
        Toolbox::CreateDirectoryRecursive( p.parent_path().string() );
    }
    // A compact copy left by a crash during the prune (the original was never replaced)
    std::error_code ec;
    std::filesystem::remove( path + ".compact", ec );
    std::filesystem::remove( path + ".compact-journal", ec );

    std::scoped_lock lock( m_mutex );
    if ( OpenLocked() ) StartSessionLocked();
    if ( m_damaged ) RepairLocked();
}

void SqliteBlobStore::StartSessionLocked() {
    sqlite3* db = m_db;

    // Launch counter of this store; rows from before usage tracking count as used when it started
    m_day = static_cast<int64_t>( std::time( nullptr ) / 86400 );
    m_launch = QueryInt( db, "SELECT value FROM meta WHERE name='launches';", 0, &m_damaged ) + 1;
    SetMeta( db, "launches", m_launch );
    if ( QueryInt( db, "SELECT value FROM meta WHERE name='tracked_launch';", -1 ) < 0 ) {
        SetMeta( db, "tracked_launch", m_launch );
        SetMeta( db, "tracked_day", m_day );
    }
    if ( m_maxBytes ) m_bytes = static_cast<uint64_t>( QueryInt( db, "SELECT SUM(length(data)) FROM blobs;", 0, &m_damaged ) );
}

void SqliteBlobStore::RepairLocked() {
    CloseLocked();
    m_damaged = false;
    m_used.clear();
    if ( !RemoveFiles() ) {   // e.g. another game has it open; the next launch tries again
        Logging::Wrn( "SqliteBlobStore: {} is damaged and could not be deleted - caching disabled for this store.", m_path );
        return;
    }
    Logging::Wrn( "SqliteBlobStore: {} was damaged, starting a new one", m_path );
    if ( OpenLocked() ) StartSessionLocked();
}

bool SqliteBlobStore::RemoveFiles() const {
    std::error_code ec;
    std::filesystem::remove( m_path, ec );
    if ( ec ) return false;   // in use: leave its -wal alone too
    std::filesystem::remove( m_path + "-wal", ec );
    std::filesystem::remove( m_path + "-shm", ec );
    return true;
}

bool SqliteBlobStore::OpenLocked() {
    sqlite3* db = nullptr;
    if ( sqlite3_open_v2( m_path.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr ) != SQLITE_OK ) {
        Logging::Wrn( "SqliteBlobStore: failed to open {} - caching disabled for this store.", m_path );
        if ( db ) sqlite3_close( db );
        return false;
    }

    // WAL+NORMAL: readers never block on an in-progress writer, and losing the last few writes to a
    // power cut is fine for a cache. mmap_size=0: pin this explicitly - SQLITE_MAX_MMAP_SIZE is ~2GiB
    // on Windows, too large to risk in a 32-bit process's address space.
    if ( !Exec( db, "PRAGMA journal_mode=WAL;" ) ||
        !Exec( db, "PRAGMA synchronous=NORMAL;" ) ||
        !Exec( db, "PRAGMA mmap_size=0;" ) ||
        !Exec( db, "CREATE TABLE IF NOT EXISTS blobs (key INTEGER PRIMARY KEY, data BLOB NOT NULL);" ) ||
        !Exec( db, "CREATE TABLE IF NOT EXISTS used (key INTEGER PRIMARY KEY, launch INTEGER NOT NULL, day INTEGER NOT NULL);" ) ||
        !Exec( db, "CREATE TABLE IF NOT EXISTS meta (name TEXT PRIMARY KEY, value INTEGER NOT NULL);" ) ) {
        m_damaged = IsDamage( sqlite3_errcode( db ) );
        sqlite3_close( db );
        return false;
    }

    // Upsert pre-sizes the row's blob with zeroblob() so Put() can then open it for incremental WRITE by
    // rowid - `key` IS the rowid (INTEGER PRIMARY KEY), so no SELECT is needed to find it afterward.
    sqlite3_stmt* upsertStmt = nullptr;
    sqlite3_stmt* deleteStmt = nullptr;
    if ( sqlite3_prepare_v2( db,
            "INSERT INTO blobs(key, data) VALUES(?1, zeroblob(?2)) "
            "ON CONFLICT(key) DO UPDATE SET data=zeroblob(?2);",
            -1, &upsertStmt, nullptr ) != SQLITE_OK ||
        sqlite3_prepare_v2( db, "DELETE FROM blobs WHERE key=?1;", -1, &deleteStmt, nullptr ) != SQLITE_OK ) {
        m_damaged = IsDamage( sqlite3_errcode( db ) );
        if ( upsertStmt ) sqlite3_finalize( upsertStmt );
        if ( deleteStmt ) sqlite3_finalize( deleteStmt );
        sqlite3_close( db );
        return false;
    }

    m_db = db;
    m_upsertStmt = upsertStmt;
    m_deleteStmt = deleteStmt;
    return true;
}

void SqliteBlobStore::CloseLocked() {
    if ( m_upsertStmt ) { sqlite3_finalize( m_upsertStmt ); m_upsertStmt = nullptr; }
    if ( m_deleteStmt ) { sqlite3_finalize( m_deleteStmt ); m_deleteStmt = nullptr; }
    if ( m_db ) { sqlite3_close( m_db ); m_db = nullptr; }
}

SqliteBlobStore::~SqliteBlobStore() {
    {
        std::scoped_lock lock( g_RegistryMutex );
        g_Instances.erase( std::remove( g_Instances.begin(), g_Instances.end(), this ), g_Instances.end() );
    }
    Close();
}

void SqliteBlobStore::Close() {
    std::scoped_lock lock( m_mutex );
    if ( m_upsertStmt ) { sqlite3_finalize( m_upsertStmt ); m_upsertStmt = nullptr; }
    if ( m_deleteStmt ) { sqlite3_finalize( m_deleteStmt ); m_deleteStmt = nullptr; }
    if ( m_db ) {
        FlushUsageLocked();
        // The last connection to a WAL-mode database closing cleanly is what makes SQLite checkpoint
        // and delete its -wal/-shm files - see the .h comment on CloseAll(). If some other handle to
        // the same file is still open (shouldn't happen - one SqliteBlobStore per db path, one
        // connection per instance) that checkpoint is simply skipped; sqlite3_close() itself still
        // succeeds either way.
        sqlite3_close( m_db );
        m_db = nullptr;
        if ( m_damaged ) RemoveFiles();   // the next launch starts a new one
    }
}

void SqliteBlobStore::CloseAll() {
    std::vector<SqliteBlobStore*> instances;
    {
        std::scoped_lock lock( g_RegistryMutex );
        instances = g_Instances;   // snapshot - Close() below never touches g_Instances itself
    }
    for ( SqliteBlobStore* store : instances ) {
        store->Close();
    }
}

void SqliteBlobStore::FlushAllUsage() {
    static bool s_pruneStarted = false;
    // The prune thread holds the registry lock while it works (a VACUUM INTO can take half a minute): don't wait
    // for it on a world load, the keys stay queued for the next flush.
    std::unique_lock lock( g_RegistryMutex, std::try_to_lock );
    if ( !lock ) return;
    for ( SqliteBlobStore* store : g_Instances ) {
        store->FlushUsage();
    }
    if ( s_pruneStarted ) return;
    s_pruneStarted = true;
    // Holding the registry lock keeps a store's destructor (which unregisters first) from running meanwhile
    std::thread( [] {
        std::scoped_lock registryLock( g_RegistryMutex );
        for ( SqliteBlobStore* store : g_Instances ) {
            store->Maintain();
        }
    } ).detach();
}

void SqliteBlobStore::FlushUsage() {
    std::scoped_lock lock( m_mutex );
    FlushUsageLocked();
    if ( m_damaged ) RepairLocked();
}

void SqliteBlobStore::FlushUsageLocked() {
    if ( !m_db || m_used.empty() ) return;
    std::sort( m_used.begin(), m_used.end() );
    m_used.erase( std::unique( m_used.begin(), m_used.end() ), m_used.end() );
    sqlite3_stmt* st = nullptr;
    if ( Exec( m_db, "BEGIN;" ) ) {
        if ( sqlite3_prepare_v2( m_db, "INSERT INTO used(key, launch, day) VALUES(?1, ?2, ?3) "
                "ON CONFLICT(key) DO UPDATE SET launch=?2, day=?3;", -1, &st, nullptr ) == SQLITE_OK ) {
            sqlite3_bind_int64( st, 2, m_launch );
            sqlite3_bind_int64( st, 3, m_day );
            for ( uint64_t key : m_used ) {
                sqlite3_bind_int64( st, 1, static_cast<sqlite3_int64>( key ) );
                sqlite3_step( st );
                NoteResult( sqlite3_reset( st ) );
            }
        }
        sqlite3_finalize( st );
        Exec( m_db, "COMMIT;" );
    }
    m_used.clear();
}

void SqliteBlobStore::EvictLocked( uint64_t keep ) {
    FlushUsageLocked();   // this session's keys count as the newest
    std::vector<std::pair<int64_t, uint64_t>> rows;   // key, size; used longest ago first
    uint64_t total = 0;
    sqlite3_stmt* st = nullptr;
    if ( sqlite3_prepare_v2( m_db, "SELECT b.key, length(b.data) FROM blobs b LEFT JOIN used u ON u.key=b.key "
            "ORDER BY IFNULL(u.launch, 0);", -1, &st, nullptr ) == SQLITE_OK ) {
        while ( sqlite3_step( st ) == SQLITE_ROW ) {
            rows.emplace_back( sqlite3_column_int64( st, 0 ), static_cast<uint64_t>( sqlite3_column_int64( st, 1 ) ) );
            total += rows.back().second;
        }
    }
    NoteResult( sqlite3_errcode( m_db ) );
    sqlite3_finalize( st );

    const uint64_t target = m_maxBytes / 10 * 9;
    size_t dropped = 0;
    sqlite3_stmt* delUsed = nullptr;
    if ( total > m_maxBytes && Exec( m_db, "BEGIN;" ) ) {
        sqlite3_prepare_v2( m_db, "DELETE FROM used WHERE key=?1;", -1, &delUsed, nullptr );
        for ( const auto& [key, size] : rows ) {
            if ( total <= target ) break;
            if ( key == static_cast<int64_t>( keep ) ) continue;
            for ( sqlite3_stmt* del : { m_deleteStmt, delUsed } ) {
                sqlite3_reset( del );
                sqlite3_bind_int64( del, 1, key );
                sqlite3_step( del );
                sqlite3_reset( del );
            }
            total -= size;
            ++dropped;
        }
        sqlite3_finalize( delUsed );
        Exec( m_db, "COMMIT;" );
        Logging::Inf( "SqliteBlobStore: {} reached its {} MiB limit, dropped the {} entries used longest ago", m_path, m_maxBytes >> 20, dropped );
    }
    m_bytes = total;
}

void SqliteBlobStore::Maintain() {
    {
        std::scoped_lock lock( m_mutex );
        if ( !m_db ) return;
    }
    // Own connection: the store's lock stays free and its connection keeps reading (WAL readers don't wait
    // for a writer); the store's own writes during a prune batch fail fast (no busy timeout) and are dropped.
    sqlite3* db = nullptr;
    if ( sqlite3_open_v2( m_path.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr ) != SQLITE_OK ) {
        if ( db ) sqlite3_close( db );
        return;
    }
    sqlite3_busy_timeout( db, 2000 );
    Exec( db, "PRAGMA mmap_size=0;" );
    Exec( db, "PRAGMA cache_size=-8192;" );
    const bool pruned = Prune( db );
    if ( pruned ) {
        Compact( db );   // closes db
    } else {
        sqlite3_close( db );
    }
}

bool SqliteBlobStore::Prune( sqlite3* db ) {
    if ( QueryInt( db, "SELECT value FROM meta WHERE name='pruned_day';", -1 ) >= m_day ) return false;
    SetMeta( db, "pruned_day", m_day );

    const int64_t maxLaunch = m_launch - kPruneLaunches;
    const int64_t maxDay = m_day - kPruneDays;
    const bool untrackedStale = QueryInt( db, "SELECT value FROM meta WHERE name='tracked_launch';", m_launch ) <= maxLaunch
        && QueryInt( db, "SELECT value FROM meta WHERE name='tracked_day';", m_day ) <= maxDay;

    std::string where = "key IN (SELECT key FROM used WHERE launch <= " + std::to_string( maxLaunch ) + " AND day <= " + std::to_string( maxDay ) + ")";
    if ( untrackedStale ) where += " OR key NOT IN (SELECT key FROM used)";

    std::vector<int64_t> keys;
    int64_t bytes = 0;
    sqlite3_stmt* st = nullptr;
    if ( sqlite3_prepare_v2( db, ( "SELECT key, length(data) FROM blobs WHERE " + where + ";" ).c_str(), -1, &st, nullptr ) == SQLITE_OK ) {
        while ( sqlite3_step( st ) == SQLITE_ROW ) {
            keys.push_back( sqlite3_column_int64( st, 0 ) );
            bytes += sqlite3_column_int64( st, 1 );
        }
    }
    sqlite3_finalize( st );
    if ( keys.empty() ) return false;
    const auto start = std::chrono::steady_clock::now();

    // Short transactions: the store's own writes only ever wait for one batch
    sqlite3_stmt* delBlob = nullptr;
    sqlite3_stmt* delUsed = nullptr;
    if ( sqlite3_prepare_v2( db, "DELETE FROM blobs WHERE key=?1;", -1, &delBlob, nullptr ) == SQLITE_OK
        && sqlite3_prepare_v2( db, "DELETE FROM used WHERE key=?1;", -1, &delUsed, nullptr ) == SQLITE_OK ) {
        constexpr size_t kBatch = 2048;
        for ( size_t i = 0; i < keys.size(); i += kBatch ) {
            if ( !Exec( db, "BEGIN IMMEDIATE;" ) ) break;
            for ( size_t k = i; k < std::min( keys.size(), i + kBatch ); ++k ) {
                for ( sqlite3_stmt* del : { delBlob, delUsed } ) {
                    sqlite3_bind_int64( del, 1, keys[k] );
                    sqlite3_step( del );
                    sqlite3_reset( del );
                }
            }
            Exec( db, "COMMIT;" );
        }
    }
    sqlite3_finalize( delBlob );
    sqlite3_finalize( delUsed );
    Logging::Inf( "SqliteBlobStore: pruned {} entries ({} MiB) unused for {}+ launches and {}+ days from {} in {:.1f} s",
        keys.size(), bytes >> 20, kPruneLaunches, kPruneDays, m_path,
        std::chrono::duration<double>( std::chrono::steady_clock::now() - start ).count() );
    return true;
}

void SqliteBlobStore::Compact( sqlite3* db ) {
    // DELETE only puts pages on the free list; give them back to the file system once enough are free
    const int64_t pageSize = QueryInt( db, "PRAGMA page_size;", 4096 );
    const int64_t pages = QueryInt( db, "PRAGMA page_count;", 0 );
    const int64_t freePages = QueryInt( db, "PRAGMA freelist_count;", 0 );
    if ( freePages * pageSize < ( 64ll << 20 ) || freePages * 8 < pages ) {
        sqlite3_close( db );
        return;
    }
    const std::string copy = m_path + ".compact";
    const std::string dir = std::filesystem::path( m_path ).parent_path().string();
    ULARGE_INTEGER dirFree = {};
    if ( !GetDiskFreeSpaceExA( dir.c_str(), &dirFree, nullptr, nullptr )
        || dirFree.QuadPart < static_cast<uint64_t>( pages - freePages ) * pageSize + ( 256ull << 20 ) ) {
        Logging::Inf( "SqliteBlobStore: {} has {} MiB free inside but not enough disk space to compact it now", m_path,
            ( freePages * pageSize ) >> 20 );
        sqlite3_close( db );
        return;
    }

    const auto start = std::chrono::steady_clock::now();
    {
        std::scoped_lock lock( m_mutex );
        m_copying = true;
        m_written.clear();
    }
    std::error_code ec;
    std::filesystem::remove( copy, ec );
    char* sql = sqlite3_mprintf( "VACUUM INTO %Q;", copy.c_str() );
    const bool copied = Exec( db, sql );
    sqlite3_free( sql );
    sqlite3_close( db );

    std::scoped_lock lock( m_mutex );
    m_copying = false;
    bool swapped = false;
    if ( copied && m_db ) {
        FlushUsageLocked();
        // Carry over what was written during the copy, then replace the file while nothing can use it
        bool carried = true;
        if ( !m_written.empty() ) {
            char* attach = sqlite3_mprintf( "ATTACH %Q AS compact;", copy.c_str() );
            carried = Exec( m_db, attach ) && Exec( m_db, "BEGIN;" );
            sqlite3_free( attach );
            sqlite3_stmt* st = nullptr;
            if ( carried && sqlite3_prepare_v2( m_db, "INSERT OR REPLACE INTO compact.blobs SELECT * FROM main.blobs WHERE key=?1;", -1, &st, nullptr ) == SQLITE_OK ) {
                for ( uint64_t key : m_written ) {
                    sqlite3_bind_int64( st, 1, static_cast<sqlite3_int64>( key ) );
                    carried = carried && sqlite3_step( st ) == SQLITE_DONE;
                    sqlite3_reset( st );
                }
            } else {
                carried = false;
            }
            sqlite3_finalize( st );
            Exec( m_db, carried ? "COMMIT;" : "ROLLBACK;" );
            Exec( m_db, "DETACH compact;" );
            // usage rows of the carried keys are written again by the next FlushUsage
            m_used.insert( m_used.end(), m_written.begin(), m_written.end() );
        }
        if ( carried ) {
            Exec( m_db, "PRAGMA wal_checkpoint(TRUNCATE);" );
            CloseLocked();
            // The last connection closing checkpoints and deletes the -wal; a -wal left behind (another
            // process has the file open) would be replayed onto the new file, so don't swap then.
            const std::wstring path = std::filesystem::path( m_path ).wstring();
            const bool walGone = !std::filesystem::exists( path + L"-wal", ec );
            swapped = walGone && MoveFileExW( std::filesystem::path( copy ).wstring().c_str(), path.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH );
            if ( swapped ) std::filesystem::remove( path + L"-shm", ec );
            OpenLocked();
        }
    }
    m_written.clear();
    std::filesystem::remove( copy, ec );
    std::filesystem::remove( copy + "-journal", ec );
    const double seconds = std::chrono::duration<double>( std::chrono::steady_clock::now() - start ).count();
    if ( swapped ) {
        Logging::Inf( "SqliteBlobStore: compacted {} from {} to {} MiB in {:.1f} s", m_path, ( pages * pageSize ) >> 20,
            ( m_db ? QueryInt( m_db, "PRAGMA page_count;", 0 ) * pageSize : 0 ) >> 20, seconds );
    } else {
        Logging::Inf( "SqliteBlobStore: could not compact {} (in use by another process?), {} MiB stay free inside", m_path,
            ( freePages * pageSize ) >> 20 );
    }
}

bool SqliteBlobStore::TryGet( uint64_t key, std::vector<uint8_t>& outData ) const {
    std::scoped_lock lock( m_mutex );
    if ( !m_db ) return false;

    sqlite3_blob* blob = nullptr;
    if ( const int rc = sqlite3_blob_open( m_db, "main", "blobs", "data", static_cast<sqlite3_int64>( key ), 0, &blob ); rc != SQLITE_OK ) {
        NoteResult( rc );
        return false;   // no row for this key - a miss, not an error
    }

    const int size = sqlite3_blob_bytes( blob );
    outData.resize( static_cast<size_t>( size ) );
    const int rc = size == 0 ? SQLITE_OK : sqlite3_blob_read( blob, outData.data(), size, 0 );
    const bool ok = rc == SQLITE_OK;
    NoteResult( rc );
    sqlite3_blob_close( blob );
    if ( ok ) m_used.push_back( key );
    return ok;
}

void SqliteBlobStore::Put( uint64_t key, const void* data, size_t size ) {
    std::scoped_lock lock( m_mutex );
    if ( m_damaged ) RepairLocked();   // a lookup found it
    PutLocked( key, data, size );
    if ( m_damaged ) {
        RepairLocked();
        PutLocked( key, data, size );
    }
}

void SqliteBlobStore::NoteResult( int rc ) const {
    if ( IsDamage( rc ) ) m_damaged = true;
}

void SqliteBlobStore::PutLocked( uint64_t key, const void* data, size_t size ) {
    if ( !m_db || size == 0 ) return;

    sqlite3_reset( m_upsertStmt );
    sqlite3_bind_int64( m_upsertStmt, 1, static_cast<sqlite3_int64>( key ) );
    sqlite3_bind_int64( m_upsertStmt, 2, static_cast<sqlite3_int64>( size ) );
    if ( sqlite3_step( m_upsertStmt ) != SQLITE_DONE ) {
        NoteResult( sqlite3_reset( m_upsertStmt ) );
        return;
    }

    sqlite3_blob* blob = nullptr;
    if ( const int rc = sqlite3_blob_open( m_db, "main", "blobs", "data", static_cast<sqlite3_int64>( key ), 1, &blob ); rc != SQLITE_OK ) {
        NoteResult( rc );
        return;
    }
    NoteResult( sqlite3_blob_write( blob, data, static_cast<int>( size ), 0 ) );
    NoteResult( sqlite3_blob_close( blob ) );
    m_used.push_back( key );
    if ( m_copying ) m_written.push_back( key );
    m_bytes += size;
    if ( m_maxBytes && m_bytes > m_maxBytes ) EvictLocked( key );
}

void SqliteBlobStore::Erase( uint64_t key ) {
    std::scoped_lock lock( m_mutex );
    if ( !m_db ) return;
    sqlite3_reset( m_deleteStmt );
    sqlite3_bind_int64( m_deleteStmt, 1, static_cast<sqlite3_int64>( key ) );
    sqlite3_step( m_deleteStmt );
}
