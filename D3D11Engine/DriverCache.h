#pragma once
#include <cstdint>
#include <filesystem>
#include <string>

/** The graphics driver keeps compiled shaders in cache files, and AMD's driver maps all of a game's files into the
    process. That cache only ever grows, and in a 32-bit game its size is missing from the 4 GB of address space. */
namespace DriverCache {

    struct Usage {
        uint64_t MappedBytes = 0;          // address space the driver's cache files take in this process
        unsigned Files = 0;
        const char* Vendor = nullptr;      // "AMD", "NVIDIA", "Intel", "Windows"; nullptr when no cache file is mapped
        std::filesystem::path Folder;      // empty when unknown
        std::string FilePrefix;            // what the names of this game's files start with, empty when they differ
    };

    /** More than this is worth a warning: a full set of our pipelines takes 12 to 24 MiB. */
    constexpr uint64_t kLargeBytes = 256ull << 20;

    /** The largest cache in this process. Asks Windows for the file behind every mapping, a few milliseconds at most:
        not for every frame. */
    Usage Query();
    void Log( const char* stage );
}
