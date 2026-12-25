// What the shared D3D12 sources need from the renderer: a log of our own (RenderHost.log next to the program).
#include "../D3D11Engine/pch.h"
#include "../D3D11Engine/Toolbox.h"
#include <cstdio>
#include <mutex>

namespace {
    std::mutex g_Mutex;
    FILE* g_File = nullptr;

    FILE* File() {
        if ( g_File ) return g_File;
        char path[MAX_PATH] = {};
        GetModuleFileNameA( nullptr, path, MAX_PATH );
        std::string log( path );
        log.erase( log.find_last_of( '\\' ) + 1 );
        g_File = _fsopen( ( log + "RenderHost.log" ).c_str(), "w", _SH_DENYWR );
        return g_File;
    }
}

namespace Logging {
    namespace Detail {
        std::atomic<Level> MinLevel{ Level::Info };
        void Write( Level level, const std::source_location&, std::string_view fmt, std::format_args args ) {
            const std::string text = std::vformat( fmt, args );
            SYSTEMTIME t;
            GetLocalTime( &t );
            std::lock_guard<std::mutex> lock( g_Mutex );
            FILE* file = File();
            if ( !file ) return;
            static constexpr const char* kLevels[] = { "Debug", "Info", "Warning", "Error" };
            fprintf( file, "[%02d:%02d:%02d.%03d] %s: %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, kLevels[std::min<int>( static_cast<int>( level ), 3 )], text.c_str() );
            fflush( file );
        }
        void WriteBox( Level level, const std::source_location& where, std::string_view fmt, std::format_args args ) { Write( level, where, fmt, args ); }
    }
    void SetMinLevel( Level level ) noexcept { Detail::MinLevel = level; }
    void ClearFile() { std::lock_guard<std::mutex> lock( g_Mutex ); File(); }
    void Flush() {}
    void Shutdown() {}
}

namespace Toolbox {
    std::string ToMultiByte( const std::wstring& str ) { return std::string( str.begin(), str.end() ); }
}
