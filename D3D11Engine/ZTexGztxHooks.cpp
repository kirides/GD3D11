#include "pch.h"
#include "ZTexGztxHooks.h"
#include "HookedFunctions.h"
#include "../Shared/ZTexGztx.h"

#include <DirectXTex.h>

#include <atomic>

namespace ZTexGztxHooks {
    namespace {
        using ReadHeaderFn = int( __thiscall* )( void* self, void* file );
        using ReadDataFn = int( __thiscall* )( void* self, void* file, void* exchange, int skipUnreadBytes );
        using LoadTextureFn = int( __thiscall* )( void* self, void* file, void* exchange );

        // zCTextureFileFormatInternal (Union SDK name lists; LoadTexture(zFILE&, zCTextureExchange*) reads the
        // header inline, the code is the same in both exes)
#if defined( BUILD_GOTHIC_2_6_fix ) && !defined( BUILD_SPACER_NET )
        constexpr uintptr_t kReadHeader = 0x005F2560, kReadData = 0x005F25C0, kLoadTexture = 0x005F2840;
#elif defined( BUILD_GOTHIC_1_08k ) && !defined( BUILD_1_12F ) && !defined( BUILD_SPACER )
        constexpr uintptr_t kReadHeader = 0x005C7A30, kReadData = 0x005C7A90, kLoadTexture = 0x005C7D10;
#else
        constexpr uintptr_t kReadHeader = 0, kReadData = 0, kLoadTexture = 0;
#endif
        ReadHeaderFn g_ReadHeader = reinterpret_cast<ReadHeaderFn>( kReadHeader );
        ReadDataFn g_ReadData = reinterpret_cast<ReadDataFn>( kReadData );
        LoadTextureFn g_LoadTexture = reinterpret_cast<LoadTextureFn>( kLoadTexture );

        ZTexGztx::State g_State;
        std::atomic<uint32_t> g_Loaded{ 0 }, g_Decoded{ 0 }, g_Failed{ 0 }, g_Streamed{ 0 }, g_StreamFailed{ 0 };

        /** The zZstdTextures plugin handles format 90 itself; Union loads it after us, so asked at the first texture. */
        bool PluginActive() {
            static const bool active = [] {
                using ActiveFn = uint32_t( __cdecl* )();
                const HMODULE plugin = GetModuleHandleA( "zZstdTextures.dll" );
                const auto fn = plugin ? reinterpret_cast<ActiveFn>( GetProcAddress( plugin, "GzTex_Active" ) ) : nullptr;
                const bool on = fn && fn() != 0;
                Logging::Inf( "ZTEX format 90 (zstd -C.TEX): {}", on ? "zZstdTextures plugin loaded, it decodes them" : "decoded by GD3D11" );
                return on;
            }();
            return active;
        }

        bool DecodeTo16( DXGI_FORMAT format, const uint8_t* src, uint32_t w, uint32_t h, DXGI_FORMAT target, uint8_t* dst ) {
            size_t rowPitch = 0, slicePitch = 0;
            if ( FAILED( DirectX::ComputePitch( format, w, h, rowPitch, slicePitch ) ) ) return false;
            const DirectX::Image img{ w, h, format, rowPitch, slicePitch, const_cast<uint8_t*>( src ) };
            DirectX::ScratchImage rgba, out;
            const DirectX::Image* from = &img;
            if ( DirectX::IsCompressed( format ) ) {
                if ( FAILED( DirectX::Decompress( img, DXGI_FORMAT_R8G8B8A8_UNORM, rgba ) ) ) return false;
                from = rgba.GetImage( 0, 0, 0 );
            }
            if ( FAILED( DirectX::Convert( *from, target, DirectX::TEX_FILTER_DITHER, 0.5f, out ) ) ) return false;
            const DirectX::Image* d = out.GetImage( 0, 0, 0 );
            for ( uint32_t y = 0; y < h; ++y ) memcpy( dst + size_t( y ) * w * 2, d->pixels + y * d->rowPitch, size_t( w ) * 2 );
            return true;
        }

        int __fastcall ReadHeader_Hook( void* self, void*, void* file ) {
            const int ok = g_ReadHeader( self, file );
            if ( ok && !PluginActive() ) ZTexGztx::AfterReadHeader( g_State, self, file );
            return ok;
        }

        int __fastcall ReadData_Hook( void* self, void*, void* file, void* exchange, int skipUnreadBytes ) {
            const int r = ZTexGztx::ReadData( g_State, self, file, exchange, &DecodeTo16 );
            if ( r < 0 ) return g_ReadData( self, file, exchange, skipUnreadBytes );
            if ( r ) {
                ++g_Loaded;
                const int fmt = reinterpret_cast<ZTexGztx::TexInfo*>( static_cast<uint8_t*>( self ) + ZTexGztx::kTexInfoOffset )->Format;
                if ( fmt != ZTexGztx::ZenDXT1 && fmt != ZTexGztx::ZenDXT3 ) ++g_Decoded;
            } else {
                ++g_Failed;
            }
            return r;
        }

        int __fastcall LoadTexture_Hook( void* self, void*, void* file, void* exchange ) {
            if ( exchange && !PluginActive() && ZTexGztx::BeforeLoadTexture( g_State, self, file ) > 0 )
                return ReadData_Hook( self, nullptr, file, exchange, 0 );
            return g_LoadTexture( self, file, exchange );
        }
    }

    void Install() {
        if ( !kReadHeader ) return;
        DetourAttachTyped( &g_ReadHeader, ReadHeader_Hook );
        DetourAttachTyped( &g_ReadData, ReadData_Hook );
        DetourAttachTyped( &g_LoadTexture, LoadTexture_Hook );
    }

    void NoteStreamed( bool ok ) { ++( ok ? g_Streamed : g_StreamFailed ); }

    void LogSummary( const char* reason ) {
        const uint32_t loaded = g_Loaded.exchange( 0 ), decoded = g_Decoded.exchange( 0 ), failed = g_Failed.exchange( 0 );
        const uint32_t streamed = g_Streamed.exchange( 0 ), streamFailed = g_StreamFailed.exchange( 0 );
        if ( !loaded && !failed && !streamed && !streamFailed ) return;
        Logging::Inf( "ZTEX format 90 ({}): ZenGin path {} textures ({} decoded to 16 bit), {} failed; streamer {} textures, {} failed",
            reason, loaded, decoded, failed, streamed, streamFailed );
    }
}
