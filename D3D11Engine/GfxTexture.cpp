#include "pch.h"
#include "GfxTexture.h"
#include "DDSFormat.h"

XRESULT GfxTexture::InitFromRows( INT2 size, ETextureFormat format, unsigned int mipMapCount, const TextureRowSource& rows, const std::string& fileName ) {
    const DXGI_FORMAT f = static_cast<DXGI_FORMAT>( format );
    const uint32_t mips = std::max( 1u, mipMapCount );
    auto dim = []( int v, uint32_t m ) { return static_cast<uint32_t>( std::max( 1, v >> m ) ); };
    std::vector<size_t> offsets( mips );
    size_t total = 0;
    for ( uint32_t m = 0; m < mips; ++m ) {
        offsets[m] = total;
        total += DDS::SurfaceBytes( f, dim( size.x, m ), dim( size.y, m ) );
    }
    const auto chain = std::make_unique_for_overwrite<uint8_t[]>( total );
    for ( uint32_t i = 0; i < mips; ++i ) {
        const uint32_t m = rows.SmallestFirst ? mips - 1 - i : i;
        if ( !rows.Read( m, 0, DDS::RowCount( f, dim( size.y, m ) ), chain.get() + offsets[m] ) ) return XR_FAILED;
    }
    return Init( size, format, mips, chain.get(), fileName );
}
