#pragma once
#include <d3d12.h>
#include <condition_variable>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include "../AddressSpace.h"

/** Keeps expensive shaders from compiling at the same time when the 32-bit game has little address space left. The
    driver compiles inside CreatePipelineState, in our process: a big lit shader takes about 100 MiB while it runs, one
    with an inline ray query up to 300 MiB. A settings change rebuilds the pipelines on up to 8 threads, and together
    they left an Archolos session with 85 MiB. Pipelines the driver has cached cost little, but we cannot tell which. */
class PipelineCompileGate {
public:
    /** Address space (MiB) the driver is likely to take for these DXIL stages: a generous fit over every D3D12 pipeline
        on an RDNA3 driver (about 1.2 MiB per KiB of DXIL; the traversal code of ray queries comes on top). */
    static unsigned EstimateDxil( std::initializer_list<D3D12_SHADER_BYTECODE> stages ) {
        size_t bytes = 0;
        bool rays = false;
        for ( const D3D12_SHADER_BYTECODE& s : stages ) {
            bytes += s.BytecodeLength;
            rays = rays || UsesRayQuery( s );
        }
        return FromKib( bytes / 1024 ) + ( rays ? 200u : 0u );
    }
    /** SPIR-V is about twice the size of the same shader's DXIL. Not measured on a Vulkan driver. */
    static unsigned EstimateSpirv( std::initializer_list<D3D12_SHADER_BYTECODE> stages ) {
        size_t bytes = 0;
        for ( const D3D12_SHADER_BYTECODE& s : stages ) bytes += s.BytecodeLength;
        return FromKib( bytes / 2048 );
    }

    /** Held around the driver's compile. Waits until the estimate fits next to the compiles already running, with
        kReserveMib to spare; a compile that is alone always starts, and small ones never wait. */
    class Turn {
    public:
        explicit Turn( unsigned mib ) : m_Mib( mib ) {
            State& s = Get();
            std::unique_lock<std::mutex> lock( s.Mutex );
            if ( mib > kSmallMib ) s.Freed.wait( lock, [&] { return s.RunningMib == 0 || Fits( s.RunningMib + mib ); } );
            s.RunningMib += mib;
        }
        ~Turn() {
            State& s = Get();
            {
                std::lock_guard<std::mutex> lock( s.Mutex );
                s.RunningMib -= m_Mib;
            }
            s.Freed.notify_all();
        }
        Turn( const Turn& ) = delete;
        Turn& operator=( const Turn& ) = delete;
    private:
        unsigned m_Mib;
    };

private:
    static constexpr unsigned kReserveMib = 400;   // for the game, which goes on running and loading meanwhile
    static constexpr unsigned kSmallMib = 60;      // the render thread builds small pipelines on demand

    struct State {
        std::mutex Mutex;
        std::condition_variable Freed;
        unsigned RunningMib = 0;   // sum of the running compiles' estimates
    };
    static State& Get() {
        static State s;
        return s;
    }

    static unsigned FromKib( size_t kib ) { return static_cast<unsigned>( 30 + kib * 12 / 10 ); }

    // What the running compiles have already taken counts twice here (free space and estimate), which errs on the safe side
    static bool Fits( unsigned mib ) { return AddressSpace::Mib( AddressSpace::FreeBytesCheap() ) >= mib + kReserveMib; }

    // The container's SFI0 part holds the shader feature flags (D3D_SHADER_REQUIRES_*)
    static bool UsesRayQuery( const D3D12_SHADER_BYTECODE& s ) {
        static constexpr uint64_t kRaytracingTier11 = 0x00100000;
        const auto* p = static_cast<const uint8_t*>( s.pShaderBytecode );
        if ( !p || s.BytecodeLength < 32 || memcmp( p, "DXBC", 4 ) != 0 ) return false;
        uint32_t parts = 0;
        memcpy( &parts, p + 28, 4 );
        for ( uint32_t i = 0; i < parts && 36 + size_t( i ) * 4 <= s.BytecodeLength; ++i ) {
            uint32_t at = 0;
            memcpy( &at, p + 32 + size_t( i ) * 4, 4 );
            if ( size_t( at ) + 16 > s.BytecodeLength ) return false;
            if ( memcmp( p + at, "SFI0", 4 ) != 0 ) continue;
            uint64_t flags = 0;
            memcpy( &flags, p + at + 8, 8 );
            return ( flags & kRaytracingTier11 ) != 0;
        }
        return false;
    }
};
