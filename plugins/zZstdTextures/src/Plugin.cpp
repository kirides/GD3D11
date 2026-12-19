// zZstdTextures: ZenGin -C.TEX files holding GZTX (zstd, optional GACL shuffle) textures, for the original renderer.
// Hooks zCTextureFileFormatInternal ReadHeader/ReadData/LoadTexture; the logic is in Shared/ZTexGztx.h.
#include "UnionMin.h"

#include <DirectXTex.h>

#include <atomic>

#include "../../../Shared/ZTexGztx.h"
#include "GzTex.h"

namespace {
    using ReadHeaderFn = int( __thiscall* )( void* self, void* file );
    using ReadDataFn = int( __thiscall* )( void* self, void* file, void* exchange, int skipUnreadBytes );
    using LoadTextureFn = int( __thiscall* )( void* self, void* file, void* exchange );

    ZTexGztx::State g_State;
    std::atomic<uint32_t> g_Loaded{ 0 }, g_Failed{ 0 }, g_Decoded{ 0 };

    /** Any GZTX format (BCn or uncompressed) to B4G4R4A4 / B5G6R5, dithered, tight rows. */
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

    int __fastcall ReadHeader_Hook( void* self, void* edx, void* file );
    int __fastcall ReadData_Hook( void* self, void* edx, void* file, void* exchange, int skipUnreadBytes );
    int __fastcall LoadTexture_Hook( void* self, void* edx, void* file, void* exchange );

    // Addresses from the Union SDK name lists (Names_G1.hpp / Names_G2A.hpp); member offsets checked in both exes.
    CInvoke<ReadHeaderFn> Ivk_ReadHeader_G1( 0x005C7A30, &ReadHeader_Hook, IvkEnabled( Engine_G1 ) );
    CInvoke<ReadDataFn> Ivk_ReadData_G1( 0x005C7A90, &ReadData_Hook, IvkEnabled( Engine_G1 ) );
    CInvoke<ReadHeaderFn> Ivk_ReadHeader_G2A( 0x005F2560, &ReadHeader_Hook, IvkEnabled( Engine_G2A ) );
    CInvoke<ReadDataFn> Ivk_ReadData_G2A( 0x005F25C0, &ReadData_Hook, IvkEnabled( Engine_G2A ) );
    // LoadTexture(zFILE&, zCTextureExchange*) reads the header inline; same code in both exes.
    CInvoke<LoadTextureFn> Ivk_LoadTexture_G1( 0x005C7D10, &LoadTexture_Hook, IvkEnabled( Engine_G1 ) );
    CInvoke<LoadTextureFn> Ivk_LoadTexture_G2A( 0x005F2840, &LoadTexture_Hook, IvkEnabled( Engine_G2A ) );

    bool IsG1() { return Union.GetEngineVersion() == Engine_G1; }

    int __fastcall ReadHeader_Hook( void* self, void*, void* file ) {
        const ReadHeaderFn original = IsG1() ? static_cast<ReadHeaderFn>( Ivk_ReadHeader_G1 ) : static_cast<ReadHeaderFn>( Ivk_ReadHeader_G2A );
        const int ok = original( self, file );
        if ( ok ) ZTexGztx::AfterReadHeader( g_State, self, file );
        return ok;
    }

    int __fastcall ReadData_Hook( void* self, void*, void* file, void* exchange, int skipUnreadBytes ) {
        const int r = ZTexGztx::ReadData( g_State, self, file, exchange, &DecodeTo16 );
        if ( r < 0 ) {
            const ReadDataFn original = IsG1() ? static_cast<ReadDataFn>( Ivk_ReadData_G1 ) : static_cast<ReadDataFn>( Ivk_ReadData_G2A );
            return original( self, file, exchange, skipUnreadBytes );
        }
        if ( r ) {
            ++g_Loaded;
            const int fmt = reinterpret_cast<ZTexGztx::TexInfo*>( static_cast<uint8_t*>( self ) + ZTexGztx::kTexInfoOffset )->Format;
            if ( fmt == ZTexGztx::ZenARGB4444 || fmt == ZTexGztx::ZenRGB565 ) ++g_Decoded;
        } else {
            ++g_Failed;
        }
        return r;
    }

    int __fastcall LoadTexture_Hook( void* self, void*, void* file, void* exchange ) {
        if ( exchange && ZTexGztx::BeforeLoadTexture( g_State, self, file ) > 0 ) return ReadData_Hook( self, nullptr, file, exchange, 0 );
        const LoadTextureFn original = IsG1() ? static_cast<LoadTextureFn>( Ivk_LoadTexture_G1 ) : static_cast<LoadTextureFn>( Ivk_LoadTexture_G2A );
        return original( self, file, exchange );
    }
}

extern "C" {
    __declspec( dllexport ) uint32_t __cdecl GzTex_Active() {
        const TEngineVersion v = Union.GetEngineVersion();
        return v == Engine_G1 || v == Engine_G2A ? GZTEX_API_VERSION : 0u;
    }

    __declspec( dllexport ) void __cdecl GzTex_Stats( uint32_t* loaded, uint32_t* failed, uint32_t* decoded ) {
        if ( loaded ) *loaded = g_Loaded;
        if ( failed ) *failed = g_Failed;
        if ( decoded ) *decoded = g_Decoded;
    }
}
