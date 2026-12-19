// zCObject::SetObjectName hook shared by the hashed name lookups.
#include "NameLookup.h"

namespace Gdx::Fixes::NameLookup {
    namespace {
        // PUSH -1 / PUSH <SEH handler>
        constexpr Code kSetObjectName_G2[] = {
            { 0x005A9CE0, "\x6A\xFF\x68\x48\x5B\x80\x00"sv },
        };
        constexpr Code kSetObjectName_G1[] = {
            { 0x0058A170, "\x6A\xFF\x68\xB8\xA6\x7A\x00"sv },
        };

        using SetObjectNameFn = int( __thiscall* )( void* object, const void* name );
        SetObjectNameFn g_setObjectName;
        RenameListener g_listeners[2];
        int g_listenerCount = 0;
        bool g_hooked = false;
        const DWORD g_gameThread = GetCurrentThreadId();   // GDX installs on the exe's entry thread

        int __fastcall HookedSetObjectName( void* object, void*, const void* name ) {
            if ( !OnGameThread() ) {   // not expected; the listeners then drop their indexes
                for ( int i = 0; i < g_listenerCount; ++i ) g_listeners[i].Before( nullptr );
                return g_setObjectName( object, name );
            }
            for ( int i = 0; i < g_listenerCount; ++i ) g_listeners[i].Before( object );
            const int result = g_setObjectName( object, name );
            for ( int i = 0; i < g_listenerCount; ++i ) g_listeners[i].After( object );
            return result;
        }
    }

    bool OnGameThread() { return GetCurrentThreadId() == g_gameThread; }

    double TicksToMs( int64_t ticks ) {
        static const double msPerTick = [] { LARGE_INTEGER f; QueryPerformanceFrequency( &f ); return 1000.0 / f.QuadPart; }();
        return ticks * msPerTick;
    }

    FixResult ListenToRenames( Game game, RenameListener listener ) {
        if ( !g_hooked ) {
            const auto code = PerGame( game, kSetObjectName_G2, kSetObjectName_G1 );
            g_setObjectName = reinterpret_cast<SetObjectNameFn>( code[0].Address );
            HookTransaction tx( "SetObjectName (name lookups)" );
            tx.Attach( reinterpret_cast<void**>( &g_setObjectName ), reinterpret_cast<void*>( &HookedSetObjectName ), code[0].Bytes );
            if ( FixResult r = tx.Commit(); !r.Applied ) return r;
            g_hooked = true;
        }
        if ( g_listenerCount == static_cast<int>( std::size( g_listeners ) ) ) return FixResult::Skip( "too many rename listeners" );
        g_listeners[g_listenerCount++] = listener;
        return FixResult::Ok();
    }
}
