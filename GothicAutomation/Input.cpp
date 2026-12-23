#include "Automation.h"
#define DIRECTINPUT_VERSION 0x0700
#include <dinput.h>
#include <thread>

namespace Input {
    using Automation::g_Keys;
    namespace {
        using Device = IDirectInputDevice7A;
        using AcquireFn = HRESULT( WINAPI* )( Device* );
        using GetStateFn = HRESULT( WINAPI* )( Device*, DWORD, LPVOID );
        using GetDataFn = HRESULT( WINAPI* )( Device*, DWORD, LPDIDEVICEOBJECTDATA, LPDWORD, DWORD );
        AcquireFn g_OrigAcquire = nullptr, g_OrigUnacquire = nullptr;
        GetStateFn g_OrigState = nullptr;
        GetDataFn g_OrigData = nullptr;
        BYTE g_LastSent[256] = {};   // what GetDeviceData has already reported as events

        // Gothic's keyboard and mouse share one vtable with every other DirectInput device, so the hooks look at which
        // device they were called on. Those two never touch the real hardware: Acquire does nothing (no exclusive mouse,
        // works without focus), the keyboard reads auto_keys.bin and the mouse stands still. Others pass through.
        bool IsKeyboard( Device* d ) { return d == Global<Device*>( g_Engine->Keyboard ); }
        bool IsMouse( Device* d ) { return d == Global<Device*>( g_Engine->Mouse ); }

        HRESULT WINAPI Acquire( Device* self ) { return IsKeyboard( self ) || IsMouse( self ) ? DI_OK : g_OrigAcquire( self ); }
        HRESULT WINAPI Unacquire( Device* self ) { return IsKeyboard( self ) || IsMouse( self ) ? DI_OK : g_OrigUnacquire( self ); }

        HRESULT WINAPI GetDeviceState( Device* self, DWORD cb, LPVOID data ) {
            if ( !IsKeyboard( self ) && !IsMouse( self ) ) return g_OrigState( self, cb, data );
            if ( !data ) return DIERR_INVALIDPARAM;
            memset( data, 0, cb );
            if ( IsKeyboard( self ) && cb == 256 )   // from 1: DIK 0 carries the handshake
                for ( int i = 1; i < 256; i++ ) static_cast<BYTE*>( data )[i] = g_Keys[i];
            return DI_OK;
        }

        HRESULT WINAPI GetDeviceData( Device* self, DWORD cb, LPDIDEVICEOBJECTDATA events, LPDWORD inOut, DWORD flags ) {
            if ( !IsKeyboard( self ) && !IsMouse( self ) ) return g_OrigData( self, cb, events, inOut, flags );
            if ( !inOut ) return DIERR_INVALIDPARAM;
            const DWORD capacity = *inOut;
            *inOut = 0;
            if ( IsMouse( self ) ) return DI_OK;
            const bool consume = !( flags & DIGDD_PEEK );
            if ( !events ) {   // a flush or a count query
                if ( consume ) for ( int i = 1; i < 256; i++ ) g_LastSent[i] = g_Keys[i] & 0x80;
                return DI_OK;
            }
            if ( cb != sizeof( DIDEVICEOBJECTDATA ) ) return DIERR_INVALIDPARAM;
            for ( int i = 1; i < 256 && *inOut < capacity; i++ ) {   // key transitions as buffered events
                const BYTE now = g_Keys[i] & 0x80;
                if ( now == g_LastSent[i] ) continue;
                DIDEVICEOBJECTDATA& e = events[( *inOut )++];
                e = {};
                e.dwOfs = i;
                e.dwData = now;
                e.dwTimeStamp = GetTickCount();
                if ( consume ) g_LastSent[i] = now;
            }
            return DI_OK;
        }

        WORD g_MenuKey = 0;
        int g_MenuKeyReads = 0;
        using GetKeyFn = WORD( __fastcall* )( void*, void*, int, int );
        GetKeyFn g_OrigGetKey = nullptr;
        WORD __fastcall GetKey( void* input, void* edx, int repeat, int delayed ) {
            return g_MenuKeyReads > 0 ? ( --g_MenuKeyReads, g_MenuKey ) : g_OrigGetKey( input, edx, repeat, delayed );
        }
    }

    void Install() {
        // The game creates its devices after our DLL is loaded.
        std::thread( [] {
            for ( int tries = 0; tries < 600; tries++ ) {
                Sleep( 100 );
                Device* keyboard = Global<Device*>( g_Engine->Keyboard );
                if ( !keyboard ) continue;
                void** vtable = *reinterpret_cast<void***>( keyboard );
                auto patch = [vtable]( int index, void* fn, auto& orig ) { Automation::PatchVtable( vtable, index, fn, reinterpret_cast<void**>( &orig ) ); };
                patch( 7, &Acquire, g_OrigAcquire );
                patch( 8, &Unacquire, g_OrigUnacquire );
                patch( 9, &GetDeviceState, g_OrigState );
                patch( 10, &GetDeviceData, g_OrigData );
                // Let go of the real devices in case Gothic acquired them before the hooks (an exclusive mouse).
                g_OrigUnacquire( keyboard );
                if ( Device* mouse = Global<Device*>( g_Engine->Mouse ) ) g_OrigUnacquire( mouse );
                Automation::Inf( "DirectInput keyboard and mouse replaced (no real input)" );
                return;
            }
            Automation::Err( "keyboard device never appeared" );
        } ).detach();
    }

    void QueueMenuKey( WORD dik, int reads ) {
        if ( !g_OrigGetKey ) {
            constexpr int kGetKey = 0x2C / 4;
            Automation::PatchVtable( *Global<void***>( g_Engine->Input ), kGetKey, &GetKey, reinterpret_cast<void**>( &g_OrigGetKey ) );
        }
        g_MenuKey = dik;
        g_MenuKeyReads = reads;
    }
}
