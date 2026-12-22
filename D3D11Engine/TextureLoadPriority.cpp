#include "pch.h"
#include "TextureLoadPriority.h"
#include "Engine.h"
#include "GothicAPI.h"
#include "oCGame.h"
#include "RHI/GpuDebug.h"

using namespace DirectX;

namespace TextureLoadPriority {
namespace {
    constexpr float kNoLimit = 3.4e38f;

    thread_local float t_Key = kNeutralKey;
    thread_local bool t_MipFeedback = false;

    XMFLOAT3 s_Camera = {};
    bool s_CameraValid = false;
    float s_Threshold = kNoLimit;        // this frame loads keys up to this (from last frame's deferred keys)
    std::vector<float> s_Deferred;       // this frame's deferred keys
    std::vector<float> s_LastDeferred;
    double s_Spent = 0.0;
    double s_AvgMs = 2.0;                // running average of one load, sizes the next frame's share
    uint32_t s_Loaded = 0;
    float s_LoadedMinKey = kNoLimit, s_LoadedMaxKey = 0.0f;
    double s_LoadedKeySum = 0.0;
    uint64_t s_LoadedTotal = 0, s_DeferredFrames = 0;
    uint32_t s_Frame = 0;

    float BudgetMs() {
        if ( !Engine::GAPI ) return 0.0f;
        // A save/load screen is up: nobody watches, load everything at once.
        if ( Engine::GAPI->IsInSavingLoadingState() ) return 0.0f;
        return Engine::GAPI->GetRendererState().RendererSettings.TextureLoadBudgetMs;
    }

    float Meters( float key ) { return key >= kNoLimit ? -1.0f : std::sqrt( key ) * 0.01f; }
}

bool LogEnabled() {
    static const bool s = GpuDebug::CommandLineHas( "-TEXPRIOLOG" );
    return s;
}

void BeginFrame() {
    ++s_Frame;
    if ( LogEnabled() && ( s_Loaded || !s_Deferred.empty() ) ) {
        constexpr float kNear = 2000.0f * 2000.0f;   // 20 m
        float nearest = kNoLimit;
        size_t nearWaiting = 0;
        for ( float k : s_Deferred ) { nearest = std::min( nearest, k ); nearWaiting += k < kNear; }
        Logging::Inf( "TexPrio f{} loaded {} in {:.1f} ms (dist min {:.1f} avg {:.1f} max {:.1f} m), waiting {} ({} within 20 m, nearest {:.1f} m), limit {:.1f} m, avg load {:.2f} ms",
            s_Frame - 1, s_Loaded, s_Spent, Meters( s_LoadedMinKey ), s_Loaded ? std::sqrt( static_cast<float>( s_LoadedKeySum / s_Loaded ) ) * 0.01f : 0.0f,
            Meters( s_LoadedMaxKey ), s_Deferred.size(), nearWaiting, Meters( nearest ), Meters( s_Threshold ), s_AvgMs );
    }
    if ( !s_Deferred.empty() ) ++s_DeferredFrames;

    s_LastDeferred.swap( s_Deferred );
    s_Deferred.clear();
    s_Threshold = kNoLimit;
    const float budget = BudgetMs();
    if ( budget > 0.0f && !s_LastDeferred.empty() ) {
        // What waited last frame decides how far this frame reaches: as many of the nearest as the budget is
        // expected to cover. Whatever turns up nearer this frame comes in under the same limit.
        const size_t n = s_LastDeferred.size();
        const size_t k = std::clamp<size_t>( static_cast<size_t>( budget / std::max( 0.05, s_AvgMs ) ), 1, n );
        std::nth_element( s_LastDeferred.begin(), s_LastDeferred.begin() + ( k - 1 ), s_LastDeferred.end() );
        s_Threshold = s_LastDeferred[k - 1];
    }
    s_Spent = 0.0;
    s_Loaded = 0;
    s_LoadedMinKey = kNoLimit;
    s_LoadedMaxKey = 0.0f;
    s_LoadedKeySum = 0.0;
    s_CameraValid = false;
}

XMFLOAT3 Camera() {
    if ( !s_CameraValid ) {
        s_CameraValid = true;
        s_Camera = ( Engine::GAPI && oCGame::GetGame() ) ? Engine::GAPI->GetCameraPosition() : XMFLOAT3( 0, 0, 0 );
    }
    return s_Camera;
}

float KeyForBox( const XMFLOAT3& min, const XMFLOAT3& max ) {
    const XMFLOAT3 c = Camera();
    const float dx = std::max( { min.x - c.x, 0.0f, c.x - max.x } );
    const float dy = std::max( { min.y - c.y, 0.0f, c.y - max.y } );
    const float dz = std::max( { min.z - c.z, 0.0f, c.z - max.z } );
    return dx * dx + dy * dy + dz * dz;
}

float KeyForSphere( const XMFLOAT3& center, float radius ) {
    const XMFLOAT3 c = Camera();
    const float dx = center.x - c.x, dy = center.y - c.y, dz = center.z - c.z;
    const float d = std::max( 0.0f, std::sqrt( dx * dx + dy * dy + dz * dz ) - std::max( 0.0f, radius ) );
    return d * d;
}

bool MayLoad( float key ) {
    const float budget = BudgetMs();
    if ( budget <= 0.0f ) return true;
    return s_Spent < budget && key <= s_Threshold;
}

void Defer( float key ) {
    s_Deferred.push_back( key );
}

void Charge( float key, double ms ) {
    s_Spent += ms;
    // One stalled load (a cold file, a GPU wait) must not starve the next frames: cap its weight.
    s_AvgMs = s_AvgMs * 0.9 + std::min( ms, 4.0 * s_AvgMs + 1.0 ) * 0.1;
    ++s_Loaded;
    ++s_LoadedTotal;
    if ( key < kNoLimit ) {
        s_LoadedMinKey = std::min( s_LoadedMinKey, key );
        s_LoadedMaxKey = std::max( s_LoadedMaxKey, key );
        s_LoadedKeySum += key;
    }
}

float CurrentKey() { return t_Key; }

bool CurrentHasMipFeedback() { return t_MipFeedback; }

Scope::Scope( float key, bool mipFeedback ) : Previous( t_Key ), PreviousFeedback( t_MipFeedback ) {
    t_Key = key;
    t_MipFeedback = mipFeedback;
}
Scope::~Scope() {
    t_Key = Previous;
    t_MipFeedback = PreviousFeedback;
}

Stats GetStats() {
    Stats s;
    s.LoadedFrame = s_Loaded;
    s.DeferredFrame = static_cast<uint32_t>( s_LastDeferred.size() );
    s.LoadedTotal = s_LoadedTotal;
    s.DeferredFrames = s_DeferredFrames;
    s.SpentMs = s_Spent;
    s.AvgLoadMs = s_AvgMs;
    return s;
}
}
