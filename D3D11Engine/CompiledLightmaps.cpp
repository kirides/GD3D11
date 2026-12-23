#include "pch.h"
#include "CompiledLightmaps.h"
#include "Logger.h"
#include "zCBspTree.h"
#include "zCPolygon.h"
#include "zFILE_VDFS.h"

namespace {
    constexpr uint16_t kChunkLightmaps = 0xB026, kChunkMeshEnd = 0xB060, kChunkBspHeader = 0xC000;
    constexpr uint32_t kFormatR5G6B5 = 8;   // zRND_TEX_FORMAT
    constexpr uint32_t kSmallSize = CompiledLightmaps::kLayerSize / 2;

    struct Lightmap {
        XMFLOAT3 Origin, Up, Right;
        uint32_t Texture;
    };
    static_assert( sizeof( Lightmap ) == 40 );

    struct Data {
        std::vector<Lightmap> Lightmaps;
        std::vector<XMFLOAT2> TextureScale;   // the texture's share of its layer
        std::vector<uint16_t> Texels;
        std::vector<uint16_t> Small;          // half resolution, stays for Sample
        gtl::flat_hash_map<const zCPolygon*, uint16_t> Polygons;
    };
    Data g_Pending, g_Current;
    uint32_t g_Generation = 0;

    template<typename T> bool ReadValue( zFILE_VDFS* f, T& v ) { return f->Read( &v, sizeof( T ) ) == sizeof( T ); }

    /** Walks from the lightmap chunk's end to the BSP header behind the mesh. */
    bool IsIndoorWorld( zFILE_VDFS* f, long pos ) {
        for ( int i = 0; i < 16; ++i ) {
            uint16_t id = 0;
            uint32_t length = 0;
            f->Seek( pos );
            if ( !ReadValue( f, id ) || !ReadValue( f, length ) ) return false;
            if ( id == kChunkBspHeader ) {
                uint16_t version = 0;
                uint32_t mode = 0;
                return ReadValue( f, version ) && ReadValue( f, mode ) && mode == zBSP_MODE_INDOOR;
            }
            if ( id < 0xB000 || id > kChunkMeshEnd ) return false;
            pos += 6 + static_cast<long>( length );
        }
        return false;
    }

    bool Parse( const std::vector<uint8_t>& d, Data& out ) {
        size_t p = 0;
        const auto u32 = [&]( size_t at ) { uint32_t v; memcpy( &v, &d[at], 4 ); return v; };
        if ( d.size() < 4 ) return false;
        const uint32_t textures = u32( 0 );
        p = 4;
        if ( textures == 0 || textures > CompiledLightmaps::kMaxLayers ) {
            Logging::Wrn( "Compiled lightmaps: {} textures, at most {} are supported", textures, CompiledLightmaps::kMaxLayers );
            return false;
        }
        constexpr uint32_t size = CompiledLightmaps::kLayerSize;
        out.Texels.resize( static_cast<size_t>( textures ) * size * size );
        for ( uint32_t t = 0; t < textures; ++t ) {
            if ( p + 36 > d.size() || memcmp( &d[p], "ZTEX", 4 ) != 0 ) return false;
            const uint32_t format = u32( p + 8 ), w = u32( p + 12 ), h = u32( p + 16 ), mips = u32( p + 20 );
            p += 36;
            if ( format != kFormatR5G6B5 || !w || !h || w > size || h > size || mips != 1 || p + w * h * 2 > d.size() ) {
                Logging::Wrn( "Compiled lightmaps: texture {} has format {}, {}x{}, {} mips", t, format, w, h, mips );
                return false;
            }
            uint16_t* layer = &out.Texels[static_cast<size_t>( t ) * size * size];
            for ( uint32_t y = 0; y < size; ++y ) {
                const uint8_t* row = &d[p + static_cast<size_t>( std::min( y, h - 1 ) ) * w * 2];
                memcpy( layer + y * size, row, w * 2 );
                std::fill( layer + y * size + w, layer + ( y + 1 ) * size, layer[y * size + w - 1] );   // clamped edge
            }
            out.TextureScale.emplace_back( static_cast<float>( w ) / size, static_cast<float>( h ) / size );
            p += static_cast<size_t>( w ) * h * 2;
        }
        if ( p + 4 > d.size() ) return false;
        const uint32_t count = u32( p );
        p += 4;
        if ( count > 0x7FFF || p + count * sizeof( Lightmap ) > d.size() ) return false;
        out.Lightmaps.resize( count );
        if ( count ) memcpy( out.Lightmaps.data(), &d[p], count * sizeof( Lightmap ) );

        out.Small.resize( static_cast<size_t>( textures ) * kSmallSize * kSmallSize );
        for ( uint32_t t = 0; t < textures; ++t ) {
            const uint16_t* src = &out.Texels[static_cast<size_t>( t ) * size * size];
            uint16_t* dst = &out.Small[static_cast<size_t>( t ) * kSmallSize * kSmallSize];
            for ( uint32_t y = 0; y < kSmallSize; ++y ) {
                for ( uint32_t x = 0; x < kSmallSize; ++x ) {
                    const uint16_t* q = src + y * 2 * size + x * 2;
                    uint32_t r = 0, g = 0, b = 0;
                    for ( const uint16_t c : { q[0], q[1], q[size], q[size + 1] } ) {
                        r += c >> 11;
                        g += ( c >> 5 ) & 63;
                        b += c & 31;
                    }
                    dst[y * kSmallSize + x] = static_cast<uint16_t>( ( ( r + 2 ) / 4 ) << 11 | ( ( g + 2 ) / 4 ) << 5 | ( b + 2 ) / 4 );
                }
            }
        }
        return true;
    }
}

void CompiledLightmaps::OnMeshChunk( zFILE_VDFS* file ) {
    g_Pending = {};
    if ( !file ) return;
    const long start = file->Pos();
    uint16_t id = 0;
    uint32_t length = 0;
    file->Seek( start - 6 );
    if ( ReadValue( file, id ) && ReadValue( file, length ) && id == kChunkLightmaps
        && length < 256u * 1024 * 1024 && IsIndoorWorld( file, start + static_cast<long>( length ) ) ) {
        std::vector<uint8_t> data( length );
        file->Seek( start );
        if ( file->Read( data.data(), static_cast<long>( length ) ) != static_cast<long>( length ) || !Parse( data, g_Pending ) ) {
            Logging::Wrn( "Compiled lightmaps: could not be read, using the light at the vertices" );
            g_Pending = {};
        }
    }
    file->Seek( start );
}

void CompiledLightmaps::OnPolygon( const zCPolygon* polygon, int index ) {
    if ( index >= 0 && static_cast<size_t>( index ) < g_Pending.Lightmaps.size()
        && g_Pending.Lightmaps[index].Texture < g_Pending.TextureScale.size() )
        g_Pending.Polygons[polygon] = static_cast<uint16_t>( index );
}

void CompiledLightmaps::BeginWorld() {
    g_Current = std::move( g_Pending );
    g_Pending = {};
    ++g_Generation;
    if ( !g_Current.Lightmaps.empty() )
        Logging::Inf( "Compiled lightmaps: {} on {} textures, {} polygons", g_Current.Lightmaps.size(), g_Current.TextureScale.size(), g_Current.Polygons.size() );
}

void CompiledLightmaps::Reset() {
    if ( g_Current.Lightmaps.empty() ) return;
    g_Current = {};
    ++g_Generation;
}

bool CompiledLightmaps::GetUV( const zCPolygon* polygon, const XMFLOAT3& position, float2& uv ) {
    const auto it = g_Current.Polygons.find( polygon );
    if ( it == g_Current.Polygons.end() ) return false;
    const Lightmap& l = g_Current.Lightmaps[it->second];
    const XMFLOAT2& scale = g_Current.TextureScale[l.Texture];
    const XMVECTOR q = XMLoadFloat3( &position ) - XMLoadFloat3( &l.Origin );
    // Half a texel inside, so filtering never wraps around
    const auto inside = []( float v, float share ) {
        constexpr float half = 0.5f / kLayerSize;
        return std::clamp( v * share, half, share - half );
    };
    uv = float2( static_cast<float>( l.Texture + 1 ) + inside( XMVectorGetX( XMVector3Dot( q, XMLoadFloat3( &l.Right ) ) ), scale.x ),
        inside( XMVectorGetX( XMVector3Dot( q, XMLoadFloat3( &l.Up ) ) ), scale.y ) );
    return true;
}

bool CompiledLightmaps::Sample( const zCPolygon* polygon, const XMFLOAT3& position, XMFLOAT3& light ) {
    float2 uv;
    if ( !GetUV( polygon, position, uv ) ) return false;
    const uint32_t layer = static_cast<uint32_t>( uv.x ) - 1;
    const auto texel = []( float v ) { return std::min( static_cast<uint32_t>( v * kSmallSize ), kSmallSize - 1 ); };
    const uint16_t c = g_Current.Small[( static_cast<size_t>( layer ) * kSmallSize + texel( uv.y ) ) * kSmallSize + texel( uv.x - std::floor( uv.x ) )];
    light = XMFLOAT3( ( c >> 11 ) / 31.0f, ( ( c >> 5 ) & 63 ) / 63.0f, ( c & 31 ) / 31.0f );
    return true;
}

uint32_t CompiledLightmaps::PackVertex( const float2& uv ) {
    const uint32_t layer = static_cast<uint32_t>( uv.x ) - 1;
    const auto quantize = []( float v ) { return static_cast<uint32_t>( std::clamp( v, 0.0f, 1.0f ) * 2047.0f + 0.5f ); };
    return 0xC0000000u | ( layer & 0xFF ) << 22 | quantize( uv.x - std::floor( uv.x ) ) << 11 | quantize( uv.y );
}

uint32_t CompiledLightmaps::GetGeneration() { return g_Generation; }
uint32_t CompiledLightmaps::GetNumLayers() { return static_cast<uint32_t>( g_Current.TextureScale.size() ); }
std::vector<uint16_t> CompiledLightmaps::TakeTexels() { return std::exchange( g_Current.Texels, {} ); }
