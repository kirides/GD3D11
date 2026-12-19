#pragma once
#include "../GdxCore.h"

/** zCResourceManager / zCClassCache / zCResource, the fields the two resource manager fixes need. The layout is
    the same in G1 1.08k and G2 2.6; only the function addresses differ. */
namespace Gdx::ResMan {
    /** The hooked functions and their original prologues: InsertRes, TouchRes, RemoveRes, PurgeCaches. */
    enum { InsertRes, TouchRes, RemoveRes, PurgeCaches };
    inline constexpr Code kFunctions_G2[] = {
        { 0x005DE390, "\x56\x8B\xF1\x8B\x4E\x18"sv },
        { 0x005DE460, "\x8B\x44\x24\x04\x8B\x50"sv },
        { 0x005DE3F0, "\x56\x8B\xF1\x8B\x4C\x24"sv },
        { 0x005DCA30, "\x6A\xFF\x68\x90\x7D\x80"sv },
    };
    inline constexpr Code kFunctions_G1[] = {
        { 0x005B6E40, "\x56\x8B\xF1\x8B\x4E\x18"sv },
        { 0x005B6F10, "\x8B\x44\x24\x04\x8B\x50"sv },
        { 0x005B6EA0, "\x56\x8B\xF1\x8B\x4C\x24"sv },
        { 0x005B5720, "\x64\xA1\x00\x00\x00\x00"sv },
    };
    inline const Code* Functions( Game game ) { return game == GameG2_26 ? kFunctions_G2 : kFunctions_G1; }

    // zCResource: nextRes +0x24, stateChangeGuard (zCCriticalSection) +0x30, bitfield +0x4C (bits 0-1 cacheState,
    // bit 2 cacheOutLock), +0x4E bit 0 managedByResMan.
    inline void* NextRes( void* res ) { return *reinterpret_cast<void**>( static_cast<char*>( res ) + 0x24 ); }
    inline uint8_t& Flags( void* res ) { return *reinterpret_cast<uint8_t*>( static_cast<char*>( res ) + 0x4C ); }
    inline bool CacheOutLock( void* res ) { return ( Flags( res ) & 0x4 ) != 0; }
    inline void SetCacheOutLock( void* res, bool on ) { Flags( res ) = static_cast<uint8_t>( on ? Flags( res ) | 0x4 : Flags( res ) & ~0x4 ); }
    /** CacheOut unlinks only CACHED_IN (3) resources with managedByResMan: RemoveRes is a no-op otherwise. */
    inline bool RemovableFromClassCache( void* res ) {
        return ( Flags( res ) & 0x3 ) == 3 && ( *( static_cast<uint8_t*>( res ) + 0x4E ) & 0x1 ) != 0;
    }

    /** zCResource::LockStateChange/UnlockStateChange: zCSyncObject vtable { dtor, Lock(timeout), Unlock() }. */
    class StateLock {
    public:
        explicit StateLock( void* res ) : m_guard( static_cast<char*>( res ) + 0x30 ) {
            reinterpret_cast<int( __thiscall* )( void*, unsigned )>( Vtbl()[1] )( m_guard, INFINITE );
        }
        ~StateLock() { reinterpret_cast<int( __thiscall* )( void* )>( Vtbl()[2] )( m_guard ); }
        StateLock( const StateLock& ) = delete;
        StateLock& operator=( const StateLock& ) = delete;
    private:
        void** Vtbl() const { return *reinterpret_cast<void***>( m_guard ); }
        void* m_guard;
    };

    // zCResourceManager (derives from zCThread): suspendCount +0x0C, classCacheList zCArray +0x18 (array, numAlloc,
    // numInArray), goToSuspend +0x60, vtable slot 3 IsThreadRunning. zCClassCache: 0x1C bytes, resClassDef +0, head +4.
    inline int NumClassCaches( void* mgr ) { return *reinterpret_cast<int*>( static_cast<char*>( mgr ) + 0x20 ); }
    inline char* ClassCache( void* mgr, int i ) {
        char* caches = *reinterpret_cast<char**>( static_cast<char*>( mgr ) + 0x18 );
        return caches ? caches + i * 0x1C : nullptr;
    }
    inline uintptr_t ClassDefOf( char* cache ) { return *reinterpret_cast<uintptr_t*>( cache ); }
    inline void* ListHead( char* cache ) { return *reinterpret_cast<void**>( cache + 4 ); }
    inline void SetGoToSuspend( void* mgr, bool on ) { *reinterpret_cast<volatile int*>( static_cast<char*>( mgr ) + 0x60 ) = on ? 1 : 0; }
    inline int SuspendCount( void* mgr ) { return *reinterpret_cast<volatile int*>( static_cast<char*>( mgr ) + 0x0C ); }
    inline bool IsThreadRunning( void* mgr ) {
        void** vtbl = *static_cast<void***>( mgr );
        return reinterpret_cast<int( __thiscall* )( void* )>( vtbl[3] )( mgr ) != 0;
    }
    /** zCClassDef::className, a zSTRING (text pointer +8, length +0xC); for log lines. */
    inline std::string ClassName( uintptr_t classDef ) {
        if ( !classDef ) return "<null>";
        const char* text = *reinterpret_cast<const char**>( classDef + 8 );
        const size_t length = *reinterpret_cast<const size_t*>( classDef + 0xC );
        return text ? std::string( text, length ) : std::string();
    }
}
