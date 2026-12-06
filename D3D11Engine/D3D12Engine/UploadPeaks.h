#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <format>
#include <string>

/** Peak bytes per frame written into the big per-frame upload rings, read (and reset) by the 'uploadpeaks'
    automation command. Used to size the rings; one relaxed atomic max per ring and frame. */
namespace UploadPeaks {
    enum class Ring : uint8_t { UI, Lines, Fx, VobInstances, ShadowInstances, Skeletal, Particles, Decals, WorldDraws, VobDraws,
        VkRootConstants, Count };

    struct Slot {
        std::atomic<uint64_t> Peak{ 0 };
        std::atomic<uint64_t> Capacity{ 0 };
    };
    inline std::array<Slot, static_cast<size_t>( Ring::Count )> g_Slots;

    inline void Note( Ring r, uint64_t used, uint64_t capacity ) {
        Slot& s = g_Slots[static_cast<size_t>( r )];
        s.Capacity.store( capacity, std::memory_order_relaxed );
        uint64_t prev = s.Peak.load( std::memory_order_relaxed );
        while ( used > prev && !s.Peak.compare_exchange_weak( prev, used, std::memory_order_relaxed ) ) {}
    }

    /** "name=peakKiB/capKiB ..." since the previous call; then starts over. */
    inline std::string TakeReport() {
        static constexpr const char* kNames[] = { "ui", "lines", "fx", "vobinst", "shadowinst", "skeletal", "particles", "decals",
            "worlddraws", "vobdraws", "vkroot" };
        static_assert( std::size( kNames ) == static_cast<size_t>( Ring::Count ) );
        std::string out;
        for ( size_t i = 0; i < g_Slots.size(); ++i ) {
            const uint64_t cap = g_Slots[i].Capacity.load( std::memory_order_relaxed );
            const uint64_t peak = g_Slots[i].Peak.exchange( 0, std::memory_order_relaxed );
            out += std::format( "{}{}={}/{}", out.empty() ? "" : " ", kNames[i], ( peak + 1023 ) / 1024, cap / 1024 );
        }
        return out;
    }
}
