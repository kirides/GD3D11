#include "Release.h"

#include "contrib/rapidjson/include/rapidjson/document.h"

#include <charconv>
#include <tuple>

namespace {
    constexpr std::string_view kDownloads = "https://github.com/kirides/GD3D11/releases/download/";
    constexpr std::wstring_view kApi = L"https://api.github.com/repos/kirides/GD3D11/releases";
    constexpr std::string_view kNightlyPrefix = "git-";
    constexpr std::string_view kNightlyTag = "nightly-";   // followed by the workflow run's id
    constexpr size_t kHashLength = 9;   // see .github/actions/build-configuration

    bool IsHex( std::string_view text ) {
        return !text.empty() && text.find_first_not_of( "0123456789abcdef" ) == std::string_view::npos;
    }

    std::string Text( const rapidjson::Value& object, const char* key ) {
        const auto it = object.FindMember( key );
        if ( it == object.MemberEnd() || !it->value.IsString() ) return {};
        return std::string( it->value.GetString(), it->value.GetStringLength() );
    }

    bool Flag( const rapidjson::Value& object, const char* key ) {
        const auto it = object.FindMember( key );
        return it != object.MemberEnd() && it->value.IsBool() && it->value.GetBool();
    }
}

bool Release::IsNightly( std::string_view packageVersion ) {
    return packageVersion.size() == kNightlyPrefix.size() + kHashLength && packageVersion.starts_with( kNightlyPrefix )
        && IsHex( packageVersion.substr( kNightlyPrefix.size() ) );
}

std::string Release::PackageVersion( std::string_view rendererVersion ) {
    if ( IsNightly( rendererVersion ) ) return std::string( rendererVersion );

    // Tagged builds are "<tag>-<hash>", their package only has the tag.
    if ( rendererVersion.size() <= kHashLength + 1 || rendererVersion[0] != 'v' ) return {};
    const size_t dash = rendererVersion.size() - kHashLength - 1;
    if ( rendererVersion[dash] != '-' || !IsHex( rendererVersion.substr( dash + 1 ) ) ) return {};
    return std::string( rendererVersion.substr( 0, dash ) );
}

std::wstring Release::ApiUrl( bool nightly ) {
    return std::wstring( kApi ) + ( nightly ? L"?per_page=30" : L"/latest" );
}

std::vector<Release::Build> Release::Parse( std::string_view json, bool nightly ) {
    rapidjson::Document document;
    document.Parse( json.data(), json.size() );
    if ( document.HasParseError() || !( document.IsArray() || document.IsObject() ) ) {
        throw std::runtime_error( "GitHub's reply could not be read" );
    }

    std::vector<Build> builds;
    const auto add = [&]( const rapidjson::Value& release ) {
        if ( !release.IsObject() || Flag( release, "draft" ) ) return;
        const std::string tag = Text( release, "tag_name" );
        if ( nightly != tag.starts_with( kNightlyTag ) ) return;
        uint64_t run = 0;
        if ( nightly ) std::from_chars( tag.data() + kNightlyTag.size(), tag.data() + tag.size(), run );

        const auto assets = release.FindMember( "assets" );
        if ( assets == release.MemberEnd() || !assets->value.IsArray() ) return;
        for ( const auto& asset : assets->value.GetArray() ) {
            if ( !asset.IsObject() ) continue;
            constexpr std::string_view prefix = "GD3D11-";
            constexpr std::string_view suffix = ".zip";
            const std::string name = Text( asset, "name" );
            if ( name.size() <= prefix.size() + suffix.size() || !name.starts_with( prefix ) || !name.ends_with( suffix ) ) continue;

            // Leaves out the "-debug" package.
            const std::string version = name.substr( prefix.size(), name.size() - prefix.size() - suffix.size() );
            if ( nightly ? !IsNightly( version ) : version != tag ) continue;

            constexpr std::string_view algorithm = "sha256:";
            const std::string digest = Text( asset, "digest" );
            const std::string url = Text( asset, "browser_download_url" );
            if ( digest.size() != algorithm.size() + 64 || !digest.starts_with( algorithm ) || !IsTrustedUrl( url ) ) continue;

            builds.push_back( { version, Text( release, "html_url" ), url,
                digest.substr( algorithm.size() ), Text( release, "published_at" ), run } );
        }
    };
    if ( document.IsArray() ) {
        for ( const auto& release : document.GetArray() ) add( release );
    } else {
        add( document );
    }

    std::ranges::stable_sort( builds, std::greater{}, []( const Build& build ) { return std::tie( build.Run, build.Published ); } );
    return builds;
}

std::optional<Release::Build> Release::FindUpdate( const std::vector<Build>& builds, std::string_view packageVersion, std::string_view builtOn ) {
    if ( builds.empty() ) return {};
    const Build& newest = builds.front();
    const auto running = std::ranges::find( builds, packageVersion, &Build::Version );
    if ( running == builds.begin() ) return {};
    if ( running != builds.end() ) return newest;

    // Not listed: an older release, or from the other channel, a branch or a fork. Only something from a later day
    // replaces it, except that a release also replaces another one from the same day (a hotfix).
    const std::string day = newest.Published.substr( 0, builtOn.size() );
    const bool bothReleases = !IsNightly( packageVersion ) && !IsNightly( newest.Version );
    if ( day > builtOn || ( bothReleases && day == builtOn ) ) return newest;
    return {};
}

bool Release::IsTrustedUrl( std::string_view url ) {
    return url.starts_with( kDownloads ) && url.find( ".." ) == std::string_view::npos;
}
