// The footprint map's window and passes for every renderer; see SnowTrackMap.h.
#include "pch.h"
#include "SnowTrackMap.h"
#include "SnowTracks.h"
#include "Engine.h"
#include "GothicAPI.h"
#include "GothicGraphicsState.h"

namespace {
    constexpr double kRebaseStep = 2.0;              // fill clock units moved into the base per rebase pass
    constexpr uint32_t kReleaseIdleFrames = 1800;    // ~30 s at 60 fps without any snow: give the 16 MiB back
}

const uint32_t SnowTrackMap::kItemFloat4s = static_cast<uint32_t>( SnowTracks::kMaxStamps ) * kStampFloat4s + static_cast<uint32_t>( SnowTracks::kMaxProbes );
const uint32_t SnowTrackMap::kProbeFirst = static_cast<uint32_t>( SnowTracks::kMaxStamps ) * kStampFloat4s;

SnowTrackMap::Action SnowTrackMap::Decide( const GothicRendererSettings& settings, bool haveMap, bool failed ) {
    if ( !settings.GroundSnow || !settings.SnowFootprints ) return haveMap ? Action::Release : Action::None;
    const bool active = SnowTracks::FootprintsActive();
    if ( !haveMap ) return ( !active || failed ) ? Action::None : Action::Create;   // created on the first frame with snow
    if ( !active && Engine::GAPI->GetSnowCover() <= 0.0f ) {
        if ( ++m_IdleFrames > kReleaseIdleFrames ) return Action::Release;
    } else {
        m_IdleFrames = 0;
    }
    return Action::Update;
}

bool SnowTrackMap::PlanFrame( Plan& out, float* items ) {
    out = Plan{};
    const DirectX::XMFLOAT3 camera = Engine::GAPI->GetCameraPosition();
    if ( !std::isfinite( camera.x ) || !std::isfinite( camera.z ) ) return false;
    const int32_t origin[2] = {
        static_cast<int32_t>( std::floor( camera.x / kTexel ) ) - kSize / 2,
        static_cast<int32_t>( std::floor( camera.z / kTexel ) ) - kSize / 2 };
    const double fillClock = SnowTracks::FillClock();
    bool fullClear = !m_Cleared;
    if ( SnowTracks::Generation() != m_Generation ) {   // another world, or the vobs were reset
        m_Generation = SnowTracks::Generation();
        fullClear = true;
    }
    if ( std::abs( origin[0] - m_Origin[0] ) >= kSize || std::abs( origin[1] - m_Origin[1] ) >= kSize ) fullClear = true;   // teleport
    const int32_t dx = fullClear ? 0 : origin[0] - m_Origin[0];
    const int32_t dz = fullClear ? 0 : origin[1] - m_Origin[1];
    if ( fullClear ) m_FillBase = fillClock;   // nothing stored is relative to the old base any more
    double rebase = 0.0;
    if ( fillClock - m_FillBase >= kRebaseStep ) rebase = std::floor( ( fillClock - m_FillBase ) / kRebaseStep ) * kRebaseStep;
    const std::vector<SnowTracks::Stamp>& stamps = SnowTracks::Stamps();

    if ( !fullClear && dx == 0 && dz == 0 && rebase == 0.0 && stamps.empty() ) {   // nothing changes on the map
        m_ShadeFill = static_cast<float>( fillClock - m_FillBase );
        return false;
    }

    auto clearRect = [&]( int32_t x0, int32_t z0, int32_t w, int32_t h ) {
        if ( w <= 0 || h <= 0 || out.clearCount >= 2 ) return;
        out.clears[out.clearCount++] = Rect{ x0, z0, w, h };
    };
    if ( fullClear ) {
        clearRect( origin[0], origin[1], kSize, kSize );
        m_Cleared = true;
    } else {
        // The columns and rows that came into the window hold prints from the other side of it (toroidal addressing)
        if ( dx > 0 ) clearRect( m_Origin[0] + kSize, origin[1], dx, kSize );
        else if ( dx < 0 ) clearRect( origin[0], origin[1], -dx, kSize );
        if ( dz > 0 ) clearRect( origin[0], m_Origin[1] + kSize, kSize, dz );
        else if ( dz < 0 ) clearRect( origin[0], origin[1], kSize, -dz );
    }
    if ( rebase > 0.0 ) {
        out.rebase = static_cast<float>( rebase );
        m_FillBase += rebase;
    }
    m_Origin[0] = origin[0];
    m_Origin[1] = origin[1];
    m_ShadeFill = static_cast<float>( fillClock - m_FillBase );
    out.origin[0] = origin[0];
    out.origin[1] = origin[1];
    out.fill = m_ShadeFill;

    if ( items ) {
        for ( const SnowTracks::Stamp& s : stamps ) {
            if ( out.stampCount >= SnowTracks::kMaxStamps ) break;
            float* d = items + out.stampCount * kStampFloat4s * 4;
            d[0] = s.x; d[1] = s.z; d[2] = s.floorY; d[3] = s.side;
            d[4] = s.dirX; d[5] = s.dirZ; d[6] = s.length; d[7] = s.width;
            d[8] = static_cast<float>( static_cast<uint32_t>( s.shape ) ); d[9] = s.depth; d[10] = s.roll; d[11] = 0.0f;
            ++out.stampCount;
        }
    }
    return true;
}

uint32_t SnowTrackMap::PackProbes( float* items, std::vector<uint64_t>& keys ) {
    float* out = items + kProbeFirst * 4;
    uint32_t count = 0;
    keys.clear();
    for ( const SnowTracks::Probe& p : SnowTracks::Probes() ) {
        if ( count >= SnowTracks::kMaxProbes ) break;
        out[count * 4 + 0] = p.x; out[count * 4 + 1] = p.y; out[count * 4 + 2] = p.z; out[count * 4 + 3] = p.radius;
        keys.push_back( p.key );
        ++count;
    }
    return count;
}

void SnowTrackMap::ReportProbes( std::vector<uint64_t>& keys, const float* values ) {
    if ( values ) {
        for ( size_t i = 0; i < keys.size() && i < SnowTracks::kMaxProbes; ++i ) SnowTracks::ReportExposure( keys[i], values[i] );
    }
    keys.clear();
}
