#pragma once
#include <cstdint>
#include <string>
#include <string_view>

/** Finds the replacement maps ("<texture>_NORMAL.DDS" and so on) of a texture. The loose folders are listed once per
    launch, as name hashes only; with -GLIVETEXTURES every candidate is checked on disk each time instead. */
namespace ReplacementTextures {
    enum class Kind : uint8_t { Normal, Orm, OcclusionRoughness, Roughness, Fx, Height, Count };

    /** Main thread, once the game name and the worker pool exist: starts listing the folders on a worker. */
    void StartListing( const std::string& gameDirectory, const std::string& gameName );

    /** One texture's lookups. On a worker: may wait for the listing, and probes the files it names. */
    class Lookup {
    public:
        Lookup( std::string_view textureName, std::string_view gameName, bool zstd );

        /** VDFS path of the first existing file, or empty: _WORK before Normalmaps_<game>, .ZTX before .DDS. */
        std::string Find( Kind kind ) const;

    private:
        std::string m_Name, m_SystemDir;
        uint32_t m_Hash = 0;
        bool m_Zstd = false;
        bool m_Listed = false;
    };
}
