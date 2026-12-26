#include "pch.h"
#include "TextureZstdLoader.h"
#include "ZTexGztxHooks.h"
#include "Engine.h"
#include "BaseGraphicsEngine.h"
#include "GfxTexture.h"
#include "zFILE_VDFS.h"
#include "RHI/GpuDebug.h"
#include "../Shared/TextureZstd.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <mutex>
#include <shared_mutex>

namespace TextureZstdLoader {
    namespace {
        std::atomic<int> g_Mode{ static_cast<int>( Mode::DirectStorage ) };
        std::shared_mutex g_GpuMutex;   // shared while a load uses g_Gpu, exclusive to change it
        GpuLoadFn g_Gpu = nullptr;

        struct PathStats {
            std::atomic<uint32_t> Count{ 0 };
            std::atomic<uint64_t> Read{ 0 }, Decoded{ 0 }, Micros{ 0 };
        };
        PathStats g_Cpu, g_Ds;
        std::atomic<uint32_t> g_Failed{ 0 }, g_DsFallbacks{ 0 };

        struct Totals { uint32_t Count; uint64_t Read, Decoded, Micros; };
        Totals g_LastCpu{}, g_LastDs{};

        uint64_t MicrosSince( std::chrono::steady_clock::time_point t0 ) {
            return static_cast<uint64_t>( std::chrono::duration_cast<std::chrono::microseconds>( std::chrono::steady_clock::now() - t0 ).count() );
        }

        /** Game root (the folder above System) + a VDFS-style path ("\SYSTEM\GD3D11\..."), if that file exists loose. */
        bool PhysicalPath( const std::string& vdfsPath, std::wstring& out ) {
            static const std::wstring s_root = [] {
                wchar_t exe[MAX_PATH] = {};
                GetModuleFileNameW( nullptr, exe, MAX_PATH );
                std::filesystem::path p( exe );
                return p.parent_path().parent_path().wstring();
            }();
            const int n = MultiByteToWideChar( CP_ACP, 0, vdfsPath.c_str(), static_cast<int>( vdfsPath.size() ), nullptr, 0 );
            std::wstring rel( n, L'\0' );
            MultiByteToWideChar( CP_ACP, 0, vdfsPath.c_str(), static_cast<int>( vdfsPath.size() ), rel.data(), n );
            out = s_root + ( !rel.empty() && rel[0] != L'\\' ? L"\\" : L"" ) + rel;
            const DWORD attr = GetFileAttributesW( out.c_str() );
            return attr != INVALID_FILE_ATTRIBUTES && !( attr & FILE_ATTRIBUTE_DIRECTORY );
        }

        /** DDS header (DX10 extension) for a 2D texture, so every backend's DDS loader takes the decoded chain. */
        constexpr size_t kDdsHeaderBytes = 148;
        void WriteDdsHeader( uint8_t* p, DXGI_FORMAT fmt, uint32_t w, uint32_t h, uint32_t mips ) {
            memset( p, 0, kDdsHeaderBytes );
            auto put = [&]( size_t off, uint32_t v ) { memcpy( p + off, &v, 4 ); };
            put( 0, 0x20534444u );                             // "DDS "
            put( 4, 124 );                                     // header size
            put( 8, 0x1u | 0x2u | 0x4u | 0x1000u | 0x20000u ); // CAPS | HEIGHT | WIDTH | PIXELFORMAT | MIPMAPCOUNT
            put( 12, h );
            put( 16, w );
            put( 28, mips );
            put( 76, 32 );                                     // pixel format size
            put( 80, 0x4u );                                   // DDPF_FOURCC
            put( 84, 0x30315844u );                            // "DX10"
            put( 108, 0x1000u | ( mips > 1 ? 0x400008u : 0u ) );   // TEXTURE (| MIPMAP | COMPLEX)
            put( 128, static_cast<uint32_t>( fmt ) );
            put( 132, 3 );                                     // D3D10_RESOURCE_DIMENSION_TEXTURE2D
            put( 140, 1 );                                     // array size
        }

        void LogOnce( std::atomic<bool>& flag, const std::string& text ) {
            if ( !flag.exchange( true ) ) Logging::Wrn( "ZstdTextures: {}", text );
        }
    }

    void SetMode( int setting ) {
        static const bool s_noZtx = GpuDebug::CommandLineHas( "-NOZTX" );
        static const bool s_noDs = GpuDebug::CommandLineHas( "-NODSTORAGE" );
        int mode = std::clamp( setting, 0, 2 );
        if ( s_noZtx ) mode = 0;
        if ( s_noDs && mode > 1 ) mode = 1;
        g_Mode.store( mode, std::memory_order_relaxed );
    }

    Mode GetMode() { return static_cast<Mode>( g_Mode.load( std::memory_order_relaxed ) ); }

    void SetGpuLoader( GpuLoadFn fn ) {
        std::unique_lock lock( g_GpuMutex );
        g_Gpu = fn;
    }

    std::string ZtxSuffix( const char* ddsSuffix ) {
        std::string s( ddsSuffix );
        if ( const size_t dot = s.rfind( '.' ); dot != std::string::npos ) s.resize( dot );
        return s + TextureZstd::kExtension;
    }

    bool Load( const std::string& vdfsPath, const std::string& name, std::vector<uint8_t>& storage, GfxTexture** ppTexture,
        uint32_t skipMips, uint64_t* bytes, uint32_t* skipped ) {
        using namespace TextureZstd;
        static std::atomic<bool> s_loggedShape{ false }, s_loggedBroken{ false };
        const auto t0 = std::chrono::steady_clock::now();
        *ppTexture = nullptr;

        auto file = zFILE_VDFS::Create( vdfsPath );
        if ( !file || !file->Exists() || file->Open( false ) != zERROR_NONE ) return false;
        struct Closer { zFILE_VDFS* f; ~Closer() { (void)f->Close(); } } closer{ file.get() };
        const long fileSize = file->Size();

        thread_local std::vector<uint8_t> t_Tables;
        t_Tables.resize( sizeof( FileHeader ) );
        if ( fileSize < static_cast<long>( sizeof( FileHeader ) ) || file->Read( t_Tables.data(), sizeof( FileHeader ) ) != sizeof( FileHeader ) ) return false;
        const size_t need = TablesBytes( t_Tables.data(), t_Tables.size() );
        if ( !need || static_cast<long>( need ) > fileSize ) {
            LogOnce( s_loggedBroken, "not a valid GZTX file: " + vdfsPath );
            ++g_Failed;
            return false;
        }
        t_Tables.resize( need );
        if ( file->Read( t_Tables.data() + sizeof( FileHeader ), static_cast<long>( need - sizeof( FileHeader ) ) ) !=
             static_cast<long>( need - sizeof( FileHeader ) ) )
            return false;
        View v;
        if ( !Parse( t_Tables.data(), t_Tables.size(), static_cast<uint64_t>( fileSize ), v ) ) {
            LogOnce( s_loggedBroken, "GZTX tables do not validate: " + vdfsPath );
            ++g_Failed;
            return false;
        }
        const FileHeader& h = *v.Header;
        if ( h.ArraySize != 1 || h.Depth != 1 || ( h.Flags & ( FlagCube | FlagVolume ) ) ) {
            LogOnce( s_loggedShape, "only plain 2D textures load as replacement maps (first other: " + vdfsPath + ")" );
            return false;
        }

        // Same rule as the DDS path: a block-compressed top mip stays a multiple of 4 on both sides.
        const uint32_t mips = h.MipCount;
        uint32_t skip = skipMips;
        const bool bc = BlockBytes( v.Format ) != 0;
        while ( skip > 0 && ( skip >= mips || ( bc && ( MipDim( h.Width, skip ) % 4 || MipDim( h.Height, skip ) % 4 ) ) ) ) --skip;

        // DirectStorage: loose files only (a VDF entry has no file of its own).
        if ( GetMode() == Mode::DirectStorage ) {
            std::shared_lock lock( g_GpuMutex );
            std::wstring physical;
            if ( g_Gpu && PhysicalPath( vdfsPath, physical ) ) {
                GpuLoadArgs args{ &physical, 0, &v, skip, &name };
                if ( GfxTexture* tex = g_Gpu( args ) ) {
                    skip = args.FirstMip;
                    uint64_t read = 0;
                    for ( uint32_t i = 0; i < h.FrameCount; ++i ) {
                        const Frame& f = v.Frames[i];
                        if ( f.FirstSubresource + ( f.Dest == DestRows ? 1 : f.SubresourceCount ) > skip ) read += f.CompressedBytes;
                    }
                    *ppTexture = tex;
                    *bytes = TightOffset( v, skip, mips );
                    *skipped = skip;
                    ++g_Ds.Count;
                    g_Ds.Read += read + need;
                    g_Ds.Decoded += *bytes;
                    g_Ds.Micros += MicrosSince( t0 );
                    return true;
                }
                ++g_DsFallbacks;
            }
        }

        thread_local DecodeBuffers t_Buf;
        Engine::GraphicsEngine->CreateTexture( ppTexture );
        if ( *ppTexture && ( *ppTexture )->StreamsRows() ) {
            uint64_t read = 0;
            RowDecoder decoder( v, t_Buf, [&]( uint64_t offset, uint8_t* dst, uint32_t n ) {
                const long pos = static_cast<long>( offset ), count = static_cast<long>( n );
                read += n;
                return ( file->Pos() == pos || file->Seek( pos ) == zERROR_NONE ) && file->Read( dst, count ) == count;
            } );
            const TextureRowSource rows{ [&]( uint32_t mip, uint32_t firstRow, uint32_t rowCount, uint8_t* dst ) {
                return decoder.Read( skip + mip, firstRow, rowCount, dst ); }, true };
            const INT2 size( static_cast<int>( MipDim( h.Width, skip ) ), static_cast<int>( MipDim( h.Height, skip ) ) );
            if ( XR_SUCCESS != ( *ppTexture )->InitFromRows( size, static_cast<GfxTexture::ETextureFormat>( v.Format ), mips - skip, rows, name ) ) {
                SAFE_DELETE( *ppTexture );
                Logging::Wrn( "ZstdTextures: decode or upload failed for {}", name );
                ++g_Failed;
                return false;
            }
            *bytes = TightOffset( v, skip, mips );
            *skipped = skip;
            ++g_Cpu.Count;
            g_Cpu.Read += read + need;
            g_Cpu.Decoded += *bytes;
            g_Cpu.Micros += MicrosSince( t0 );
            return true;
        }
        SAFE_DELETE( *ppTexture );

        // D3D11: one read of the span of frames we need (smallest mips come first in the file, so it is one range).
        uint64_t lo = UINT64_MAX, hi = 0;
        for ( uint32_t i = 0; i < h.FrameCount; ++i ) {
            const Frame& f = v.Frames[i];
            if ( f.FirstSubresource + ( f.Dest == DestRows ? 1 : f.SubresourceCount ) <= skip ) continue;
            lo = std::min( lo, f.FileOffset );
            hi = std::max( hi, f.FileOffset + f.CompressedBytes );
        }
        if ( lo >= hi ) return false;
        thread_local std::vector<uint8_t> t_Packed;
        t_Packed.resize( static_cast<size_t>( hi - lo ) );
        if ( file->Seek( static_cast<long>( lo ) ) != zERROR_NONE || file->Read( t_Packed.data(), static_cast<long>( hi - lo ) ) != static_cast<long>( hi - lo ) )
            return false;
        auto readFrame = [&]( const Frame& f, std::vector<uint8_t>& ) -> const uint8_t* { return t_Packed.data() + ( f.FileOffset - lo ); };
        if ( !DecodeTight( v, skip, mips - skip, storage, kDdsHeaderBytes, readFrame, t_Buf ) ) {
            LogOnce( s_loggedBroken, "zstd decode failed: " + vdfsPath );
            ++g_Failed;
            return false;
        }
        WriteDdsHeader( storage.data(), v.Format, MipDim( h.Width, skip ), MipDim( h.Height, skip ), mips - skip );

        // The packed span is at most one texture; keep it for the next load unless it is an outlier.
        if ( t_Packed.capacity() > ( 32u << 20 ) ) std::vector<uint8_t>().swap( t_Packed );

        Engine::GraphicsEngine->CreateTexture( ppTexture );
        if ( !*ppTexture || XR_SUCCESS != ( *ppTexture )->Init( storage.data(), storage.size(), name ) ) {
            SAFE_DELETE( *ppTexture );
            Logging::Wrn( "ZstdTextures: texture creation failed for {}", name );
            ++g_Failed;
            return false;
        }
        *bytes = storage.size() - kDdsHeaderBytes;
        *skipped = skip;
        ++g_Cpu.Count;
        g_Cpu.Read += ( hi - lo ) + need;
        g_Cpu.Decoded += *bytes;
        g_Cpu.Micros += MicrosSince( t0 );
        return true;
    }

    void LogSummary( const char* reason ) {
        static std::mutex s_m;
        std::scoped_lock lock( s_m );
        auto take = []( PathStats& s, Totals& last ) {
            const Totals now{ s.Count.load(), s.Read.load(), s.Decoded.load(), s.Micros.load() };
            const Totals d{ now.Count - last.Count, now.Read - last.Read, now.Decoded - last.Decoded, now.Micros - last.Micros };
            last = now;
            return d;
        };
        ZTexGztxHooks::LogSummary( reason );
        const Totals cpu = take( g_Cpu, g_LastCpu ), ds = take( g_Ds, g_LastDs );
        if ( !cpu.Count && !ds.Count ) return;
        Logging::Inf( "ZstdTextures ({}): CPU {} textures, {:.1f} MB read -> {:.1f} MB, {:.1f} ms worker time; DirectStorage {} textures, "
                      "{:.1f} MB read -> {:.1f} MB, {:.1f} ms; {} DirectStorage fallbacks, {} failed (mode {})",
            reason, cpu.Count, cpu.Read / 1048576.0, cpu.Decoded / 1048576.0, cpu.Micros / 1000.0, ds.Count, ds.Read / 1048576.0,
            ds.Decoded / 1048576.0, ds.Micros / 1000.0, g_DsFallbacks.load(), g_Failed.load(), static_cast<int>( GetMode() ) );
    }

    void Tick() {
        static auto s_next = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if ( now < s_next ) return;
        s_next = now + std::chrono::seconds( 10 );
        LogSummary( "periodic" );
    }
}
