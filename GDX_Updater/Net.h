#pragma once

namespace Net {
    /** Downloads `url` into memory. Throws std::runtime_error on any failure or when the body exceeds `maxBytes`. */
    std::vector<uint8_t> Get( const std::wstring& url, size_t maxBytes );

    /** Lower-case hex SHA-256. */
    std::string Sha256( std::span<const uint8_t> data );
}
