#include "Net.h"

#include <winhttp.h>
#include <bcrypt.h>

#pragma comment( lib, "winhttp.lib" )
#pragma comment( lib, "bcrypt.lib" )

namespace {
    struct CloseHttp {
        using pointer = HINTERNET;
        void operator()( HINTERNET h ) const { WinHttpCloseHandle( h ); }
    };
    using HttpHandle = std::unique_ptr<HINTERNET, CloseHttp>;

    void Check( bool ok, const char* what ) {
        if ( !ok ) throw std::runtime_error( std::string( what ) + " failed (error " + std::to_string( GetLastError() ) + ")" );
    }

    void CheckStatus( NTSTATUS status, const char* what ) {
        if ( status < 0 ) throw std::runtime_error( std::string( what ) + " failed" );
    }
}

std::vector<uint8_t> Net::Get( const std::wstring& url, size_t maxBytes ) {
    URL_COMPONENTS parts = {};
    parts.dwStructSize = sizeof( parts );
    parts.dwHostNameLength = static_cast<DWORD>( -1 );
    parts.dwUrlPathLength = static_cast<DWORD>( -1 );
    parts.dwExtraInfoLength = static_cast<DWORD>( -1 );
    Check( WinHttpCrackUrl( url.c_str(), 0, 0, &parts ), "Reading the address" );
    // These point into `url`; the query follows the path directly.
    const std::wstring host( parts.lpszHostName, parts.dwHostNameLength );
    const std::wstring path( parts.lpszUrlPath, parts.dwUrlPathLength + parts.dwExtraInfoLength );

    HttpHandle session( WinHttpOpen( L"GDX_Updater", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0 ) );
    Check( session != nullptr, "WinHttpOpen" );
    WinHttpSetTimeouts( session.get(), 10000, 10000, 15000, 30000 );

    // GitHub needs TLS 1.2, which Windows 7 and 8 don't offer by default.
    DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
    WinHttpSetOption( session.get(), WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof( protocols ) );

    HttpHandle connection( WinHttpConnect( session.get(), host.c_str(), parts.nPort, 0 ) );
    Check( connection != nullptr, "WinHttpConnect" );

    // Redirects are followed, but never from https to http (WinHTTP's default policy).
    const DWORD flags = parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;
    HttpHandle request( WinHttpOpenRequest( connection.get(), L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags ) );
    Check( request != nullptr, "WinHttpOpenRequest" );
    Check( WinHttpSendRequest( request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0 ), "Connecting" );
    Check( WinHttpReceiveResponse( request.get(), nullptr ), "Waiting for the server" );

    DWORD status = 0;
    DWORD statusSize = sizeof( status );
    Check( WinHttpQueryHeaders( request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
        &status, &statusSize, WINHTTP_NO_HEADER_INDEX ), "Reading the reply" );
    if ( status != 200 ) throw std::runtime_error( "The server replied with status " + std::to_string( status ) );

    std::vector<uint8_t> body;
    std::vector<uint8_t> chunk( 256 * 1024 );
    for ( ;; ) {
        DWORD read = 0;
        Check( WinHttpReadData( request.get(), chunk.data(), static_cast<DWORD>( chunk.size() ), &read ), "Downloading" );
        if ( read == 0 ) return body;
        if ( body.size() + read > maxBytes ) throw std::runtime_error( "The download is larger than expected" );
        body.insert( body.end(), chunk.begin(), chunk.begin() + read );
    }
}

std::string Net::Sha256( std::span<const uint8_t> data ) {
    // The one-shot BCryptHash needs Windows 10.
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    CheckStatus( BCryptOpenAlgorithmProvider( &algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0 ), "SHA-256" );
    const std::unique_ptr<void, void( * )( void* )> closeAlgorithm( algorithm, []( void* h ) { BCryptCloseAlgorithmProvider( h, 0 ); } );

    BCRYPT_HASH_HANDLE hash = nullptr;
    CheckStatus( BCryptCreateHash( algorithm, &hash, nullptr, 0, nullptr, 0, 0 ), "SHA-256" );
    const std::unique_ptr<void, void( * )( void* )> closeHash( hash, []( void* h ) { BCryptDestroyHash( h ); } );

    uint8_t digest[32] = {};
    CheckStatus( BCryptHashData( hash, const_cast<PUCHAR>( data.data() ), static_cast<ULONG>( data.size() ), 0 ), "SHA-256" );
    CheckStatus( BCryptFinishHash( hash, digest, sizeof( digest ), 0 ), "SHA-256" );

    std::string hex;
    for ( const uint8_t byte : digest ) {
        hex += "0123456789abcdef"[byte >> 4];
        hex += "0123456789abcdef"[byte & 15];
    }
    return hex;
}
