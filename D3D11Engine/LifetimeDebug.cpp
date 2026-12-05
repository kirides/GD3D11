#include "pch.h"
#include "LifetimeDebug.h"
#include "RHI/GpuDebug.h"
#include <mutex>
#include <deque>

namespace LifetimeDebug {
    bool FailFast() { static const bool s = GpuDebug::CommandLineHas( "-GFAILFAST" ); return s; }
    bool QuarantineEnabled() { static const bool s = GpuDebug::CommandLineHas( "-GQUARANTINE" ); return s; }
    bool CheckEnabled() { static const bool s = GpuDebug::CommandLineHas( "-GLIFETIMECHECK" ); return s; }
    bool StressReAdd() { static const bool s = GpuDebug::CommandLineHas( "-GSTRESSREADD" ); return s; }
    bool StressTextures() { static const bool s = GpuDebug::CommandLineHas( "-GSTRESSTEX" ); return s; }

    void LogActiveSwitches() {
        if ( FailFast() ) Logging::Wrn( "LifetimeDebug: -GFAILFAST: hook faults go to the crash handler instead of being swallowed" );
        if ( QuarantineEnabled() ) Logging::Wrn( "LifetimeDebug: -GQUARANTINE: freed wrappers are poisoned (0xDD) and parked" );
        if ( CheckEnabled() ) Logging::Wrn( "LifetimeDebug: -GLIFETIMECHECK: per-frame container validation on" );
        if ( StressReAdd() ) Logging::Wrn( "LifetimeDebug: -GSTRESSREADD: random vobs and lights are removed and re-added every frame" );
        if ( StressTextures() ) Logging::Wrn( "LifetimeDebug: -GSTRESSTEX: every texture is cached out every 30 frames" );
    }

    namespace {
        constexpr unsigned char kPoison = 0xDD;
        constexpr size_t kMaxBlocks = 8192;
        constexpr size_t kMaxBytes = 48u << 20;   // 32-bit process: keep the parked memory bounded

        struct Parked { void* p; size_t size; };
        std::mutex s_Mutex;
        std::deque<Parked> s_Parked;
        size_t s_ParkedBytes = 0;
    }

    void Free( void* p, std::size_t size ) {
        if ( !p ) return;
        if ( !QuarantineEnabled() ) {
            ::operator delete( p );
            return;
        }
        memset( p, kPoison, size );
        std::scoped_lock lock( s_Mutex );
        s_Parked.push_back( { p, size } );
        s_ParkedBytes += size;
        while ( s_Parked.size() > kMaxBlocks || s_ParkedBytes > kMaxBytes ) {
            Parked oldest = s_Parked.front();
            s_Parked.pop_front();
            s_ParkedBytes -= oldest.size;
            // Still poisoned? Something wrote through a stale pointer while it was parked.
            const unsigned char* b = static_cast<const unsigned char*>( oldest.p );
            for ( size_t i = 0; i < oldest.size; ++i ) {
                if ( b[i] != kPoison ) {
                    Logging::Err( "LifetimeDebug: write-after-free into a {}-byte wrapper at {} (offset {})",
                        oldest.size, static_cast<const void*>( oldest.p ), i );
                    break;
                }
            }
            ::operator delete( oldest.p );
        }
    }

    bool IsPoisoned( const void* p ) {
        if ( !p ) return false;
        return *static_cast<const uint32_t*>( p ) == 0xDDDDDDDDu;
    }
}
