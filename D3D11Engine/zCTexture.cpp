#include "pch.h"
#include "zCTexture.h"
#include "TextureStreamer.h"
#include "TextureHeaders.h"
#include "TextureMipCache.h"

namespace {
    // Main thread: queue the texture's load (the streamer on D3D12/Vulkan, ZenGin's resource manager otherwise)
    void RequestAniFrame( zCTexture* tex ) {
        TextureStreamer::Resident resident;
        if ( TextureStreamer::Request( tex, resident ) == TextureStreamer::Result::NotStreamed ) tex->CacheIn( 0.6f );
    }
}

void zCTexture::RequestMissingMips( MyDirectDrawSurface7* surface ) {
    const uint32_t missing = surface->MissingMips.exchange( 0 );
    if ( missing ) TextureMipCache::Request( std::string( TextureHeaders::KeyOf( this ) ), surface, missing - 1 );
}

bool zCTexture::IsReadyForDraw() {
    TextureStreamer::Resident resident;
    const TextureStreamer::Result streamed = TextureStreamer::Peek( this, resident );
    if ( streamed != TextureStreamer::Result::NotStreamed ) return streamed == TextureStreamer::Result::Ready;
    if ( GetCacheState() != zRES_CACHED_IN ) return false;
    MyDirectDrawSurface7* surface = GetSurface();
    return surface && surface->IsSurfaceReady();
}

zCTexture* zCTexture::ReadyAniFrame( zCTexture* current, int channel, bool looping ) {
    const int* numAniFrames = GetNumAniFrames();
    if ( channel < 0 || channel >= zTEX_MAX_ANIS || numAniFrames[channel] <= 1 ) return current;

    const bool mainThread = GetCurrentThreadId() == Engine::GAPI->GetMainThreadID();
    int frames[zTEX_MAX_ANIS];
    std::copy_n( GetActAniFrame(), zTEX_MAX_ANIS, frames );
    const int count = numAniFrames[channel];
    const int act = std::clamp( frames[channel], 0, count - 1 );

    if ( current->IsReadyForDraw() ) {
        if ( mainThread ) {
            frames[channel] = looping ? ( act + 1 ) % count : std::min( act + 1, count - 1 );
            if ( zCTexture* next = GetAniFrame( frames ); next && next != current ) RequestAniFrame( next );
        }
        return current;
    }

    if ( mainThread ) RequestAniFrame( current );
    // A one-shot (spell decal, trail) never steps back past its first frame into its end
    const int steps = looping ? count : act + 1;
    for ( int k = 1; k < steps; ++k ) {
        frames[channel] = ( act - k + count ) % count;
        zCTexture* frame = GetAniFrame( frames );
        if ( frame && frame != current && frame->IsReadyForDraw() ) return frame;
    }
    return current;
}
