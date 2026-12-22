#pragma once

/** Generic key -> blob cache backed by one SQLite database file, using SQLite's incremental BLOB I/O API
    (sqlite3_blob_open/read/write, sqlite3.org/c3ref/blob_open.html) so a lookup or store never needs a
    full row copied through bound parameters. Consumers never see SQLite: this is a plain
    uint64-key -> bytes store (TryGet/Put/Erase) - no schema, no SQL, nothing sqlite-shaped leaks into the
    header or the call sites that use it.

    One instance IS one database file/connection. Every call is internally serialized (see .cpp): this
    exists to back the mesh-optimize and shader on-disk caches, which are all load-time-only work (never
    the frame path), so a single mutex per store costs nothing that matters here and keeps correctness
    independent of how the vendored SQLite was built (threading mode etc). Safe to call from multiple
    threads - callers on GD3D11's worker pool do exactly that.

    Usage: every hit and every Put records the key with the launch number and day (table `used`, written
    in one transaction per FlushUsage, not per lookup). At most once a day, the first FlushAllUsage of a
    session starts a background prune per store: rows unused for at least kPruneLaunches launches of the
    store AND kPruneDays days are deleted and logged. (Not at exit: the game's exit often never reaches
    CloseAll.)
    Rows from before usage tracking count as last used when tracking started. The prune runs on its own
    connection in short batched transactions, so lookups (WAL readers) never wait for it. Freed pages are
    reused by later writes; when at least 64 MiB and 1/8 of the file is free afterwards, VACUUM INTO writes
    a compact copy next to the file (a read snapshot: lookups and writes go on meanwhile, ~5 s/GB), writes
    made during the copy are carried over, and the copy replaces the file under the store's lock (a few ms).
    A crash before the replace leaves the old file untouched; the leftover copy is deleted on the next open.

    If the database can't be opened or created (read-only install, locked file, first run before the
    directory exists, ...) the store silently becomes a no-op: every TryGet is a miss, every Put/Erase
    does nothing. A broken cache degrades to "no caching", not a failed world/shader load.
    A damaged file (truncated, overwritten) is deleted and started anew once a call runs into the damage. */

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

class SqliteBlobStore {
public:
    /** Opens (creating if needed, including the parent directory) the database at `path`. With `maxBytes`, a Put
        that takes the blobs over it drops the ones used longest ago (by launch) until 90% remain. */
    explicit SqliteBlobStore( const std::string& path, uint64_t maxBytes = 0 );
    ~SqliteBlobStore();

    SqliteBlobStore( const SqliteBlobStore& ) = delete;
    SqliteBlobStore& operator=( const SqliteBlobStore& ) = delete;

    bool IsOpen() const { return m_db != nullptr; }

    /** Reads the blob stored under `key` into `outData` and returns true, or leaves `outData` untouched
        and returns false if absent (or the store failed to open). */
    bool TryGet( uint64_t key, std::vector<uint8_t>& outData ) const;

    /** Stores, or overwrites, the blob under `key`. No-op if the store failed to open. */
    void Put( uint64_t key, const void* data, size_t size );

    /** Removes `key` if present. No-op if the store failed to open or the key is absent. */
    void Erase( uint64_t key );

    /** Writes the keys used since the last flush to the `used` table. */
    void FlushUsage();

    /** FlushUsage on every live store; called once a world load is done. The first call also starts the
        background prune (see above). */
    static void FlushAllUsage();

    static constexpr int64_t kPruneLaunches = 20;
    static constexpr int64_t kPruneDays = 30;

    /** Finalizes the prepared statements and closes the connection. Idempotent, and safe to call even
        though every TryGet/Put/Erase already null-checks - after this, the instance is just a permanent
        no-op store (matches what "failed to open" already looks like) rather than a dangling handle.
        Closing the LAST connection to a WAL-mode database is what makes SQLite checkpoint and delete its
        -wal/-shm files; see CloseAll(). */
    void Close();

    /** Closes every SqliteBlobStore instance currently alive (every on-disk cache: mesh, D3D11 shader,
        D3D12 shader). Called from Engine's shutdown, so the -wal/-shm cleanup doesn't depend on static
        destructor order or on the process exiting cleanly. */
    static void CloseAll();

private:
    struct sqlite3* m_db = nullptr;
    struct sqlite3_stmt* m_upsertStmt = nullptr;
    struct sqlite3_stmt* m_deleteStmt = nullptr;
    mutable std::mutex m_mutex;
    std::string m_path;
    int64_t m_launch = 0;
    int64_t m_day = 0;
    uint64_t m_maxBytes = 0;                // 0 = no limit
    uint64_t m_bytes = 0;                   // upper estimate of the blobs' size, kept with a limit only
    mutable std::vector<uint64_t> m_used;   // keys hit or written since the last FlushUsage
    bool m_copying = false;                 // VACUUM INTO runs: Put also records its key in m_written
    std::vector<uint64_t> m_written;        // keys written during the copy, carried over before the swap

    mutable bool m_damaged = false;         // SQLite reported a broken file; RepairLocked replaces it

    void NoteResult( int rc ) const;
    void StartSessionLocked();
    void RepairLocked();
    bool RemoveFiles() const;
    void PutLocked( uint64_t key, const void* data, size_t size );
    bool OpenLocked();
    void CloseLocked();
    void FlushUsageLocked();
    void EvictLocked( uint64_t keep );
    void Maintain();
    bool Prune( struct sqlite3* db );
    void Compact( struct sqlite3* db );
};
