#pragma once
// Shared by the hashed name lookups (WaypointLookup, VobNameLookup): name keys and the SetObjectName hook.
#include "../Fixes.h"

#include "Shared/StringHash.h"
#include <gtl/phmap.hpp>

namespace Gdx::Fixes::NameLookup {
    /** The text of a zSTRING (vtable, allocator, char*, length): an empty view for a null buffer. */
    inline std::string_view Text( const void* zstring ) {
        const char* p = *reinterpret_cast<const char* const*>( static_cast<const char*>( zstring ) + 8 );
        const uint32_t n = *reinterpret_cast<const uint32_t*>( static_cast<const char*>( zstring ) + 12 );
        return p ? std::string_view( p, n ) : std::string_view();
    }
    /** zCObject::objectName. */
    inline std::string_view ObjectName( const void* object ) { return Text( static_cast<const char*>( object ) + 0x10 ); }
    /** The key: case-insensitive FNV-1a, as CIStringID. A hit is always confirmed with the engine's exact compare. */
    inline uint32_t Key( std::string_view name ) { return StringHash::Fnv1aUpper( name ); }

    /** Called before and after zCObject::SetObjectName on the game thread. */
    struct RenameListener {
        void( *Before )( void* object );
        void( *After )( void* object );
    };
    /** Hooks zCObject::SetObjectName once (its own transaction), then adds the listener. */
    FixResult ListenToRenames( Game game, RenameListener listener );

    /** The thread the fixes were installed on: Gothic's main thread. Lookups elsewhere use the engine's code. */
    bool OnGameThread();

    struct Timer {
        LARGE_INTEGER start;
        Timer() { QueryPerformanceCounter( &start ); }
        int64_t Ticks() const { LARGE_INTEGER now; QueryPerformanceCounter( &now ); return now.QuadPart - start.QuadPart; }
    };
    double TicksToMs( int64_t ticks );
}
