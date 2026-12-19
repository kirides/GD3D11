#pragma once
// Header-only, renderer-neutral: shared by ddraw (StringID.h) and GDX_Fixes. Only <cstdint>/<string_view>.
#include <cstdint>
#include <string_view>

namespace StringHash {
    /** FNV-1a, 32 bit. */
    constexpr uint32_t Fnv1a( std::string_view str ) {
        uint32_t hash = 2166136261u;
        for ( char c : str ) {
            hash ^= static_cast<uint32_t>( static_cast<unsigned char>( c ) );
            hash *= 16777619u;
        }
        return hash;
    }

    constexpr char Upper( char c ) { return ( c >= 'a' && c <= 'z' ) ? static_cast<char>( c - ( 'a' - 'A' ) ) : c; }

    /** FNV-1a over the ASCII-uppercased bytes: equal for keys that differ only in case. */
    constexpr uint32_t Fnv1aUpper( std::string_view str ) {
        uint32_t hash = 2166136261u;
        for ( char c : str ) {
            hash ^= static_cast<uint32_t>( static_cast<unsigned char>( Upper( c ) ) );
            hash *= 16777619u;
        }
        return hash;
    }

    static_assert( Fnv1aUpper( "Pc_Hero" ) == Fnv1aUpper( "PC_HERO" ) );
    static_assert( Fnv1a( "" ) == 2166136261u && Fnv1a( "a" ) == 0xE40C292Cu );   // FNV-1a reference vectors
}
