#pragma once

/** Unpacks a release zip and swaps its files into the game folder. */
namespace Package {
    /** Extracts into `staging` and returns the files, relative to it. Throws when the zip isn't a renderer package. */
    std::vector<std::filesystem::path> Extract( std::span<const uint8_t> zip, const std::filesystem::path& staging );

    /** True while a game of that folder runs: Windows doesn't open a loaded DLL for writing. */
    bool IsGameRunning( const std::filesystem::path& game );

    /** Moves `files` from `staging` to `game`; what they replace goes to `backup`. Undoes everything and throws on failure. */
    void Install( const std::vector<std::filesystem::path>& files, const std::filesystem::path& staging,
        const std::filesystem::path& game, const std::filesystem::path& backup );
}
