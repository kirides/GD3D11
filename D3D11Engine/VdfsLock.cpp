#include "pch.h"
#include "VdfsLock.h"

#include "GothicMemoryLocations.h"

#include <atomic>

#if !defined(BUILD_SPACER) && !defined(BUILD_SPACER_NET) && !defined(BUILD_1_12F)
#define GD3D11_VDFS_LOCK 1
#endif

namespace VdfsLock {
#ifdef GD3D11_VDFS_LOCK
    namespace {
        /** Same vtable as the engine's zCCriticalSection: deleting dtor(flags), Lock(timeout) ret 4, Unlock(). */
        class EngineLock final {
        public:
            EngineLock() { InitializeCriticalSection( &Cs ); }
            // DeinitFileSystem deletes through slot 0 at shutdown, while threads may still lock: keep the CS alive
            virtual ~EngineLock() {}
            virtual int Lock( unsigned long ) {
                EnterCriticalSection( &Cs );
                if ( Depth++ == 0 ) Owner.store( GetCurrentThreadId(), std::memory_order_relaxed );
                return TRUE;
            }
            // A thread that found no lock at Lock and ours at Unlock (installed in between) owns nothing: skip it
            virtual int Unlock() {
                if ( Owner.load( std::memory_order_relaxed ) != GetCurrentThreadId() ) return TRUE;
                if ( --Depth == 0 ) Owner.store( 0, std::memory_order_relaxed );
                LeaveCriticalSection( &Cs );
                return TRUE;
            }
            static void operator delete( void* ) {}

            CRITICAL_SECTION Cs;
            std::atomic<DWORD> Owner{ 0 };
            int Depth = 0;
        };

        EngineLock* g_Ours = nullptr;

        EngineLock*& EnginePointer() {
            return *reinterpret_cast<EngineLock**>( GothicMemoryLocations::zFILE_VDFS::s_criticalSection );
        }
    }

    void Install() {
        if ( EnginePointer() ) return;
        const bool again = g_Ours != nullptr;
        if ( !g_Ours ) g_Ours = new EngineLock();
        EnginePointer() = g_Ours;
        if ( again ) Logging::Wrn( "VDFS lock: the engine's was gone, GD3D11's put back" );
    }

    bool Supported() { return true; }

    // By vtable slot: the lock may be the engine's own zCCriticalSection
    Scope::Scope() : m_Held( EnginePointer() ) {
        if ( m_Held ) ( *reinterpret_cast<int( __thiscall*** )( void*, unsigned long )>( m_Held ) )[1]( m_Held, INFINITE );
    }

    Scope::~Scope() {
        if ( m_Held ) ( *reinterpret_cast<int( __thiscall*** )( void* )>( m_Held ) )[2]( m_Held );
    }

    void LogState() {
        const EngineLock* current = EnginePointer();
        if ( !g_Ours ) Logging::Inf( "VDFS lock: the engine's own" );
        else if ( current == g_Ours ) Logging::Inf( "VDFS lock: GD3D11's (the engine created none)" );
        else if ( current ) Logging::Inf( "VDFS lock: the engine's own (replaced GD3D11's)" );
        else Logging::Wrn( "VDFS lock: none, zFILE_VDFS is unserialized across threads" );
    }
#else
    void Install() {}
    bool Supported() { return false; }
    Scope::Scope() {}
    Scope::~Scope() {}
    void LogState() {}
#endif
}
