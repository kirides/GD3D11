#pragma once

/** Picks the build to offer from GitHub's release list. No I/O here. */
namespace Release {
    struct Build {
        std::string Version;     // "git-e44ddea4d" (nightly) or "v17.9" (release), as in the zip's name
        std::string Page;
        std::string Url;
        std::string Sha256;      // lower-case hex
        std::string Published;   // ISO 8601, UTC
        uint64_t Run = 0;        // the workflow run that built a nightly; an older run can be published later
    };

    /** Name of the package a renderer's VERSION_NUMBER came from. Empty for local builds, which are never updated. */
    std::string PackageVersion( std::string_view rendererVersion );
    bool IsNightly( std::string_view packageVersion );

    /** The GitHub API address that lists the nightlies or the latest release. */
    std::wstring ApiUrl( bool nightly );

    /** Builds in a reply of that address (one release or a list), newest first. Throws on malformed JSON. */
    std::vector<Build> Parse( std::string_view json, bool nightly );

    /** The build newer than the running one, if any; never an older one. `builtOn` (yyyy-mm-dd) decides when the running
        one isn't in the list, as for a release that isn't the latest or a nightly that looks for a release. */
    std::optional<Build> FindUpdate( const std::vector<Build>& builds, std::string_view packageVersion, std::string_view builtOn );

    /** True for this repository's release downloads only. */
    bool IsTrustedUrl( std::string_view url );
}
