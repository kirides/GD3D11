#include "pch.h"
#include "FogZones.h"
#include <cctype>
#include "GothicMemoryLocations.h"
#include "zCClassDef.h"
#include "zCObject.h"
#include "zCTree.h"
#include "zCVob.h"
#include "WorldMeshSection.h"
#include "WorldObjects.h"
#include "RHI/GpuDebug.h"

using namespace DirectX;

namespace FogZones {
namespace {
    std::vector<Zone> s_Zones;

    bool LogEnabled() { static const bool s = GpuDebug::CommandLineHas( "-FOGZONELOG" ); return s; }
    // Test switch: every mist zone darkens like a *_SUB50 zone
    bool SubTestEnabled() { static const bool s = GpuDebug::CommandLineHas( "-FOGZONESUBTEST" ); return s; }

#if !defined( BUILD_SPACER ) && !defined( BUILD_1_12F )
    constexpr bool kSupported = true;

    // zCZoneZFog or a subclass, but not the world's default fog zone (zCZoneZFogDefault)
    bool IsModifierFogZone( zCVob* vob ) {
        const zCClassDef* def = reinterpret_cast<zCObject*>( vob )->_GetClassDef();
        const auto* fog = reinterpret_cast<const zCClassDef*>( GothicMemoryLocations::zCClassDef::zCZoneZFog );
        const auto* fogDefault = reinterpret_cast<const zCClassDef*>( GothicMemoryLocations::zCClassDef::zCZoneZFogDefault );
        for ( ; def; def = def->baseClassDef ) {
            if ( def == fogDefault ) return false;
            if ( def == fog ) return true;
        }
        return false;
    }

    // "_SUB" followed by digits anywhere in the vob name: the percent of light removed (a bare _SUB is ignored)
    float ParseSubtractLight( const std::string& name ) {
        std::string upper = name;
        for ( char& c : upper ) c = static_cast<char>( std::toupper( static_cast<unsigned char>( c ) ) );
        for ( size_t at = upper.find( "_SUB" ); at != std::string::npos; at = upper.find( "_SUB", at + 1 ) ) {
            size_t i = at + 4;
            int percent = 0, digits = 0;
            for ( ; i < upper.size() && std::isdigit( static_cast<unsigned char>( upper[i] ) ) && digits < 3; ++i, ++digits )
                percent = percent * 10 + ( upper[i] - '0' );
            if ( digits ) return std::clamp( percent, 0, 95 ) / 100.0f;
        }
        return 0.0f;
    }

    bool ReadZone( zCVob* vob, Zone& z ) {
        auto* base = reinterpret_cast<const uint8_t*>( vob );
        using L = GothicMemoryLocations::zCZoneZFog;
        const zTBBox3D& box = vob->GetBBox();
        z.Min = box.Min;
        z.Max = box.Max;
        z.FogRange = *reinterpret_cast<const float*>( base + L::Offset_FogRangeCenter );
        z.InnerRange = *reinterpret_cast<const float*>( base + L::Offset_InnerRangePerc );
        z.SubtractLight = ParseSubtractLight( vob->GetName() );
        const zColor c = *reinterpret_cast<const zColor*>( base + L::Offset_FogColor );
        z.Color = XMFLOAT3( c.bgra.r / 255.0f, c.bgra.g / 255.0f, c.bgra.b / 255.0f );
#ifdef BUILD_GOTHIC_1_08k
        z.FadeOutSky = false;
        z.OverrideColor = true;   // G1 has no flag; its zones always carry their colour
#else
        z.FadeOutSky = *reinterpret_cast<const int*>( base + L::Offset_FadeOutSky ) != 0;
        z.OverrideColor = *reinterpret_cast<const int*>( base + L::Offset_OverrideColor ) != 0;
#endif
        // Field offsets are derived, not read from symbols: refuse values the engine could never hold
        const bool sane = std::isfinite( z.FogRange ) && z.FogRange > 0.0f && z.FogRange < 1e6f
            && std::isfinite( z.InnerRange ) && z.InnerRange >= 0.0f && z.InnerRange <= 1.0f
            && z.Max.x > z.Min.x && z.Max.y > z.Min.y && z.Max.z > z.Min.z;
        return sane;
    }
#else
    constexpr bool kSupported = false;
    bool IsModifierFogZone( zCVob* ) { return false; }
    bool ReadZone( zCVob*, Zone& ) { return false; }
#endif

    float SinusEase( float x ) { return 0.5f - 0.5f * std::cos( std::clamp( x, 0.0f, 1.0f ) * XM_PI ); }

    XMVECTOR Center( const Zone& z ) { return ( XMLoadFloat3( &z.Min ) + XMLoadFloat3( &z.Max ) ) * 0.5f; }
    XMVECTOR HalfExtent( const Zone& z ) { return ( XMLoadFloat3( &z.Max ) - XMLoadFloat3( &z.Min ) ) * 0.5f; }

    // Boxes often reach far below the terrain: the mist sits on the 30th percentile height of the world mesh inside
    // the zone's inner footprint (every 4th vertex), not on the box floor
    void EstimateGround( Zone& z, const std::map<int, std::map<int, WorldMeshSectionInfo>>& sections ) {
        const float cx = ( z.Min.x + z.Max.x ) * 0.5f, cz = ( z.Min.z + z.Max.z ) * 0.5f;
        const float rx = ( z.Max.x - z.Min.x ) * 0.5f, rz = ( z.Max.z - z.Min.z ) * 0.5f;
        std::vector<float> heights;
        for ( const auto& [sx, row] : sections ) {
            for ( const auto& [sz, section] : row ) {
                const zTBBox3D& b = section.BoundingBox;
                if ( b.Max.x < z.Min.x || b.Min.x > z.Max.x || b.Max.z < z.Min.z || b.Min.z > z.Max.z ) continue;
                for ( const auto& [key, mesh] : section.WorldMeshes ) {
                    if ( !mesh ) continue;
                    const std::vector<WorldVertexCPU>* cpu = mesh->GetCpuVertices();
                    const size_t count = cpu ? cpu->size() : mesh->Vertices.size();
                    for ( size_t i = 0; i < count; i += 4 ) {
                        const XMFLOAT3& p = cpu ? ( *cpu )[i].Position : mesh->Vertices[i].Position;
                        const float u = ( p.x - cx ) / rx, v = ( p.z - cz ) / rz;
                        if ( u * u + v * v > 0.64f || p.y < z.Min.y || p.y > z.Max.y ) continue;
                        heights.push_back( p.y );
                    }
                }
            }
        }
        if ( heights.empty() ) { z.GroundY = z.Min.y; return; }
        auto nth = heights.begin() + heights.size() * 3 / 10;
        std::nth_element( heights.begin(), nth, heights.end() );
        z.GroundY = *nth;
    }
}

namespace {
    bool s_Collected = false;   // Collect ran for this world: runtime changes may be picked up
    bool s_Dirty = false;
    std::chrono::steady_clock::time_point s_NextCheck;
    constexpr auto kCheckInterval = std::chrono::seconds( 1 );

    // Every modifier fog zone in the vob tree, in tree order; GroundY is left for the caller
    std::vector<Zone> ReadAll( zCTree<zCVob>* vobTree, uint32_t& rejected ) {
        std::vector<Zone> zones;
        rejected = 0;
        std::vector<zCTree<zCVob>*> stack = { vobTree };
        while ( !stack.empty() ) {
            zCTree<zCVob>* node = stack.back();
            stack.pop_back();
            if ( node->Next ) stack.push_back( node->Next );
            if ( node->FirstChild ) stack.push_back( node->FirstChild );
            if ( !node->Data || !IsModifierFogZone( node->Data ) ) continue;

            Zone z;
            if ( !ReadZone( node->Data, z ) ) {
                ++rejected;
                if ( LogEnabled() )
                    Logging::Wrn( "FogZones: rejected zone at ({:.0f}, {:.0f}, {:.0f}): range {} inner {}", node->Data->GetBBox().Min.x,
                        node->Data->GetBBox().Min.y, node->Data->GetBBox().Min.z, z.FogRange, z.InnerRange );
                continue;
            }
            z.Volume = z.OverrideColor || z.FogRange <= kVolumeMaxRange;
            if ( z.Volume && SubTestEnabled() && z.SubtractLight <= 0.0f ) z.SubtractLight = 0.5f;
            z.GroundY = z.Min.y;
            zones.push_back( z );
        }
        return zones;
    }

    bool SameBox( const Zone& a, const Zone& b ) {
        return a.Min.x == b.Min.x && a.Min.y == b.Min.y && a.Min.z == b.Min.z && a.Max.x == b.Max.x && a.Max.y == b.Max.y && a.Max.z == b.Max.z;
    }

    bool SameZone( const Zone& a, const Zone& b ) {
        return SameBox( a, b ) && a.Color.x == b.Color.x && a.Color.y == b.Color.y && a.Color.z == b.Color.z && a.FogRange == b.FogRange
            && a.InnerRange == b.InnerRange && a.FadeOutSky == b.FadeOutSky && a.OverrideColor == b.OverrideColor && a.Volume == b.Volume
            && a.SubtractLight == b.SubtractLight;
    }

    void LogZones( const char* why, uint32_t rejected ) {
        const auto darkening = std::count_if( s_Zones.begin(), s_Zones.end(), []( const Zone& z ) { return z.SubtractLight > 0.0f; } );
        Logging::Inf( "FogZones: {} fog zones ({} darkening), {} rejected{}", s_Zones.size(), darkening, rejected, why );
        if ( !LogEnabled() ) return;
        for ( size_t i = 0; i < s_Zones.size(); ++i ) {
            const Zone& z = s_Zones[i];
            XMFLOAT3 c, e;
            XMStoreFloat3( &c, Center( z ) );
            XMStoreFloat3( &e, HalfExtent( z ) * 2.0f );
            Logging::Inf( "FogZones: #{} center ({:.0f}, {:.0f}, {:.0f}) size ({:.0f}, {:.0f}, {:.0f}) color ({:.2f}, {:.2f}, {:.2f}) "
                "range {:.0f} inner {:.2f} fadeOutSky {} overrideColor {} volume {} ground {:.0f} subtract {:.2f}", i, c.x, c.y, c.z,
                e.x, e.y, e.z, z.Color.x, z.Color.y, z.Color.z, z.FogRange, z.InnerRange, z.FadeOutSky ? 1 : 0, z.OverrideColor ? 1 : 0,
                z.Volume ? 1 : 0, z.GroundY, z.SubtractLight );
        }
    }
}

void Collect( zCTree<zCVob>* vobTree, const std::map<int, std::map<int, WorldMeshSectionInfo>>& sections ) {
    s_Zones.clear();
    s_Collected = false;
    if ( !kSupported || !vobTree ) return;

    uint32_t rejected = 0;
    s_Zones = ReadAll( vobTree, rejected );
    for ( Zone& z : s_Zones )
        if ( z.Volume ) EstimateGround( z, sections );
    s_Collected = true;
    s_Dirty = false;
    s_NextCheck = std::chrono::steady_clock::now() + kCheckInterval;
    LogZones( "", rejected );
}

void Update( zCTree<zCVob>* vobTree, const std::map<int, std::map<int, WorldMeshSectionInfo>>& sections ) {
    if ( !s_Collected || !vobTree ) return;
    const auto now = std::chrono::steady_clock::now();
    if ( !s_Dirty && now < s_NextCheck ) return;
    ZoneScopedN( "FogZones::Update" );
    s_Dirty = false;
    s_NextCheck = now + kCheckInterval;

    uint32_t rejected = 0;
    std::vector<Zone> zones = ReadAll( vobTree, rejected );
    if ( zones.size() == s_Zones.size() && std::equal( zones.begin(), zones.end(), s_Zones.begin(), SameZone ) ) return;
    // Ground heights of unmoved zones are kept: only new or moved ones scan the world mesh
    for ( Zone& z : zones ) {
        if ( !z.Volume ) continue;
        auto old = std::find_if( s_Zones.begin(), s_Zones.end(), [&]( const Zone& o ) { return o.Volume && SameBox( o, z ); } );
        if ( old != s_Zones.end() ) z.GroundY = old->GroundY;
        else EstimateGround( z, sections );
    }
    s_Zones = std::move( zones );
    LogZones( " (changed at runtime)", rejected );
}

void MarkDirty() { s_Dirty = true; }

bool IsFogZone( zCVob* vob ) { return kSupported && vob && IsModifierFogZone( vob ); }

void Reset() { s_Zones.clear(); s_Collected = false; s_Dirty = false; }

const std::vector<Zone>& All() { return s_Zones; }

float CamPosWeight( const Zone& z, const XMFLOAT3& camPos ) {
    const XMVECTOR half = HalfExtent( z );
    if ( XMVector3LessOrEqual( half, XMVectorZero() ) ) return 0.0f;   // as the engine does for a flat box
    const XMVECTOR rel = ( XMLoadFloat3( &camPos ) - Center( z ) ) / half;
    return std::min( 1.0f, XMVectorGetX( XMVector3Length( rel ) ) );
}

float OverrideEntryWeight( const XMFLOAT3& camPos ) {
    float best = -1.0f;
    for ( const Zone& z : s_Zones ) {
        if ( !z.OverrideColor ) continue;
        if ( camPos.x < z.Min.x || camPos.y < z.Min.y || camPos.z < z.Min.z
            || camPos.x > z.Max.x || camPos.y > z.Max.y || camPos.z > z.Max.z ) continue;
        // zCZoneZFog::GetSkyFadeWeight, then ProcessZoneList's colour weight 1 - w through zSinusEase
        float w = CamPosWeight( z, camPos );
        w = w < z.InnerRange ? 0.0f : ( w - z.InnerRange ) / std::max( 1e-4f, 1.0f - z.InnerRange );
        best = std::max( best, SinusEase( 1.0f - w ) );
    }
    return best;
}

uint32_t SelectNear( const XMFLOAT3& camPos, float maxDistance, uint32_t* outIndices, uint32_t maxCount, bool darkening ) {
    if ( !maxCount ) return 0;
    struct Candidate { float Distance; uint32_t Index; };
    Candidate best[32];
    const uint32_t cap = std::min<uint32_t>( maxCount, 32 );
    uint32_t count = 0;
    const XMVECTOR cam = XMLoadFloat3( &camPos );
    for ( uint32_t i = 0; i < s_Zones.size(); ++i ) {
        const Zone& z = s_Zones[i];
        if ( darkening ? z.SubtractLight <= 0.0f : !z.Volume ) continue;
        // Distance to the box: the ellipsoid lies inside it, close enough for culling
        const XMVECTOR nearest = XMVectorClamp( cam, XMLoadFloat3( &z.Min ), XMLoadFloat3( &z.Max ) );
        const float d = XMVectorGetX( XMVector3Length( cam - nearest ) );
        if ( d > maxDistance ) continue;
        uint32_t at = count < cap ? count++ : cap;
        if ( at == cap ) {
            if ( d >= best[cap - 1].Distance ) continue;
            at = cap - 1;
        }
        while ( at > 0 && best[at - 1].Distance > d ) { best[at] = best[at - 1]; --at; }
        best[at] = { d, i };
    }
    for ( uint32_t i = 0; i < count; ++i ) outIndices[i] = best[i].Index;
    return count;
}

float SubLightAt( const Zone& z, const XMFLOAT3& p ) {
    const XMVECTOR half = HalfExtent( z );
    if ( z.SubtractLight <= 0.0f || XMVector3LessOrEqual( half, XMVectorZero() ) ) return 1.0f;
    const float r = XMVectorGetX( XMVector3Length( ( XMLoadFloat3( &p ) - Center( z ) ) / half ) );
    const float inner = std::min( z.InnerRange, 0.9f );
    const float t = std::clamp( ( r - inner ) / ( 1.0f - inner ), 0.0f, 1.0f );
    return 1.0f - z.SubtractLight * ( 1.0f - t * t * ( 3.0f - 2.0f * t ) );
}
}
