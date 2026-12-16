#include "pch.h"
#include "WaterWakes.h"
#include "Engine.h"
#include "GothicAPI.h"
#include "BaseGraphicsEngine.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <unordered_map>

namespace {
    // A character's extent around its vob position (the model centre) for the wading test. ZenGin has the real
    // feet/head heights in zCAIPlayer, out of reach from the collision object; these cover humans and most
    // monsters. The floor below the character is used for the feet where it is higher (standing in shallows).
    constexpr float kFeetBelowCentre = 150.0f;
    constexpr float kHeadAboveCentre = 90.0f;
    constexpr float kMinWaterAboveFeet = 5.0f;     // ankle-deep puddles stay calm
    constexpr float kTeleportDistance = 500.0f;    // 5 m in one sample: a teleport, not a stride
    constexpr float kMaxSampleGap = 0.25f;         // seconds; a longer gap restarts the velocity
    constexpr float kForgetAfter = 1.0f;           // seconds without a sample
    constexpr float kMinSpeed = 30.0f;             // world units / s before a character makes a wake
    constexpr float kFullSpeed = 450.0f;           // full strength at a run
    constexpr float kEntrySpeed = 300.0f;          // falling at least this fast into the water rings it
    constexpr float kVelocityResponse = 10.0f;     // 1/s, smoothing of the horizontal velocity

    struct Track {
        DirectX::XMFLOAT3 pos{};        // last sample used
        DirectX::XMFLOAT2 vel{};        // smoothed horizontal velocity
        float lastTime = 0.0f;          // g_Time of the last sample used
        bool valid = false;
        bool wet = false;               // water between feet and head at the last sample

        // Latest sample of the current frame, written by Record
        DirectX::XMFLOAT3 samplePos{};
        float sampleWaterY = 0.0f;
        float sampleFloorY = 0.0f;
        uint32_t sampleSerial = 0;
    };

    std::mutex g_Mutex;
    std::unordered_map<const void*, Track> g_Tracks;
    uint32_t g_Serial = 1;            // samples recorded with the current value belong to the next Update
    float g_Time = 0.0f;
    float g_LastSourceTime = -1.0e6f;
    uint32_t g_Generation = 0;
    std::vector<WaterWakes::Source> g_Sources;

    bool Wanted() {
        if ( !Engine::GAPI || !Engine::GraphicsEngine ) return false;
        if ( Engine::GraphicsEngine->GetBackendAPI() == EGraphicsEngineBackend::D3D11 ) return false;   // no consumer
        return Engine::GAPI->GetRendererState().RendererSettings.WaterWakes;
    }
}

void WaterWakes::Record( const void* collisionObject, const DirectX::XMFLOAT3& testLocation, float waterY, float floorY ) {
    if ( !collisionObject || !std::isfinite( testLocation.x ) || !std::isfinite( testLocation.y ) || !std::isfinite( testLocation.z )
        || !std::isfinite( waterY ) || !std::isfinite( floorY ) || !Wanted() )
        return;
    std::lock_guard<std::mutex> lock( g_Mutex );
    Track& t = g_Tracks[collisionObject];
    t.samplePos = testLocation;
    t.sampleWaterY = waterY;
    t.sampleFloorY = floorY;
    t.sampleSerial = g_Serial;
}

void WaterWakes::Update( float dt, const DirectX::XMFLOAT3& camera ) {
    std::lock_guard<std::mutex> lock( g_Mutex );
    g_Sources.clear();
    dt = std::isfinite( dt ) ? std::clamp( dt, 0.0f, 0.25f ) : 0.0f;
    g_Time += dt;
    const uint32_t serial = g_Serial++;
    if ( !Wanted() ) {
        g_Tracks.clear();
        return;
    }

    struct Candidate { WaterWakes::Source s; float dist2; };
    std::vector<Candidate> candidates;
    for ( auto it = g_Tracks.begin(); it != g_Tracks.end(); ) {
        Track& t = it->second;
        if ( t.sampleSerial != serial ) {
            // No water under this character this frame (or it did not move): forget it after a while
            if ( g_Time - t.lastTime > kForgetAfter ) { it = g_Tracks.erase( it ); continue; }
            ++it;
            continue;
        }
        const DirectX::XMFLOAT3 p = t.samplePos;
        const float feet = std::max( t.sampleFloorY, p.y - kFeetBelowCentre );
        const bool wet = t.sampleWaterY > feet + kMinWaterAboveFeet && t.sampleWaterY < p.y + kHeadAboveCentre;

        const float gap = g_Time - t.lastTime;
        const float dx = p.x - t.pos.x, dz = p.z - t.pos.z, dy = p.y - t.pos.y;
        if ( !t.valid || gap > kMaxSampleGap || gap <= 0.0f || dx * dx + dz * dz + dy * dy > kTeleportDistance * kTeleportDistance ) {
            // First sample, a long pause or a teleport: start over here without a disturbance
            t.pos = p;
            t.vel = DirectX::XMFLOAT2( 0.0f, 0.0f );
            t.lastTime = g_Time;
            t.valid = true;
            t.wet = wet;
            ++it;
            continue;
        }
        const float a = 1.0f - std::exp( -kVelocityResponse * gap );
        t.vel.x += ( dx / gap - t.vel.x ) * a;
        t.vel.y += ( dz / gap - t.vel.y ) * a;
        const float fallSpeed = -dy / gap;
        const bool entered = wet && !t.wet && fallSpeed > kEntrySpeed;
        t.pos = p;
        t.lastTime = g_Time;
        t.wet = wet;
        ++it;

        if ( !wet ) continue;
        const float cx = p.x - camera.x, cz = p.z - camera.z;
        const float dist2 = cx * cx + cz * cz;
        if ( dist2 > kMaxDistance * kMaxDistance ) continue;
        const float speed = std::sqrt( t.vel.x * t.vel.x + t.vel.y * t.vel.y );
        if ( speed < kMinSpeed && !entered ) continue;

        WaterWakes::Source s;
        s.x = p.x;
        s.z = p.z;
        s.waterY = t.sampleWaterY;
        // Deeper in the water a wider body cuts the surface (chest and shoulders instead of legs)
        const float submerged = std::clamp( ( t.sampleWaterY - feet ) / ( kFeetBelowCentre + kHeadAboveCentre ), 0.0f, 1.0f );
        s.radius = 30.0f + 25.0f * submerged;
        s.strength = std::clamp( ( speed - kMinSpeed ) / ( kFullSpeed - kMinSpeed ), 0.0f, 1.0f );
        s.pulse = entered ? std::clamp( fallSpeed / 1200.0f, 0.25f, 1.0f ) : 0.0f;
        candidates.push_back( { s, dist2 } );
    }

    if ( candidates.size() > kMaxSources ) {
        std::nth_element( candidates.begin(), candidates.begin() + kMaxSources, candidates.end(),
            []( const Candidate& a, const Candidate& b ) { return a.dist2 < b.dist2; } );
        candidates.resize( kMaxSources );
    }
    std::sort( candidates.begin(), candidates.end(), []( const Candidate& a, const Candidate& b ) { return a.dist2 < b.dist2; } );
    for ( const Candidate& c : candidates ) g_Sources.push_back( c.s );
    if ( !g_Sources.empty() ) g_LastSourceTime = g_Time;
}

const std::vector<WaterWakes::Source>& WaterWakes::Sources() { return g_Sources; }

float WaterWakes::SecondsSinceLastSource() {
    std::lock_guard<std::mutex> lock( g_Mutex );
    return g_Time - g_LastSourceTime;
}

uint32_t WaterWakes::Generation() {
    std::lock_guard<std::mutex> lock( g_Mutex );
    return g_Generation;
}

void WaterWakes::Clear() {
    std::lock_guard<std::mutex> lock( g_Mutex );
    g_Tracks.clear();
    g_Sources.clear();
    g_LastSourceTime = -1.0e6f;
    ++g_Generation;
}
