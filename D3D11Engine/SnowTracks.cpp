#include "pch.h"
#include "SnowTracks.h"
#include "Engine.h"
#include "GothicAPI.h"
#include "BaseGraphicsEngine.h"
#include "WorldObjects.h"
#include "zCVob.h"
#include "zCModel.h"
#include "zCPolygon.h"
#include "zCMaterial.h"
#include "zCVisual.h"
#include "zCVobLight.h"
#include "zCSoundSystem.h"
#include "zSTRING.h"

#include <DirectXPackedVector.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <unordered_map>

using namespace DirectX;

namespace {
    // Footprints
    constexpr int kMaxLimbs = 4;                  // rear left/right, front left/right
    constexpr float kLowRelax = 4.0f;             // world units / s: the remembered lowest foot height creeps up this fast
    constexpr float kTeleportDistance = 500.0f;   // body moved this far in one frame: a teleport, not a stride
    constexpr float kFillSeconds = 120.0f;        // heavy snowfall fills a print in this time (light snow: slower)
    constexpr float kMeltFill = 1.5f;             // print lifetimes per unit of cover that melts

    // Actor weather
    constexpr float kActorBuildSeconds = 120.0f;  // full snowfall, open sky: bare to full cover
    constexpr float kActorHoldSeconds = 60.0f;    // after the last snow landed the cover holds this long ...
    constexpr float kActorMeltOpen = 300.0f;      // ... then melts in this time outdoors
    constexpr float kActorMeltCovered = 480.0f;   // ... or under a roof
    constexpr float kActorRainMelt = 30.0f;       // full rain on open sky washes full cover off in this time
    constexpr float kActorWetSeconds = 40.0f;     // full rain, open sky: dry to soaked
    constexpr float kActorDrySeconds = 240.0f;    // soaked to dry once nothing wets them any more
    constexpr float kActorDryHold = 20.0f;
    constexpr uint32_t kForgetFrames = 120;       // a character not seen for this many updates is dropped

    // Sinking into the snow
    constexpr float kSinkRate = 8.0f;             // 1/s: how fast the sink follows its target (stepping onto or off snow)

    // Footstep crunch (SnowTracks::StepSound): ground snow 0..1 and speed per character this update, keyed by the vob
    // pointer the engine's footstep event hands us (compared only, never dereferenced)
    struct StepGround { float snow; float speed; };
    struct StepActor { const void* vob; StepGround ground; };
    std::vector<StepActor> g_StepGround;   // a few dozen: a linear search, and clear() keeps the capacity

    struct Limb {
        const void* node = nullptr;   // identity of the node instance (compared only, never dereferenced)
        int index = -1;               // into the model's node list
        float side = 0.0f;            // -1 left, +1 right
        bool front = false;           // a front foot (HAND node) of a four-legged body
        bool contact = false;
        bool havePos = false;
        float lowH = 1.0e9f;          // lowest height above the floor lately
        float lastX = 0.0f, lastZ = 0.0f;
        float contactX = 0.0f, contactZ = 0.0f;
        bool dragging = false;        // the sole is down in the snow between prints: a furrow from dragX/Z
        float dragX = 0.0f, dragZ = 0.0f;
    };

    // What a creature's feet press into the snow. Length = footLen (0.15 x body height, see UpdateFootprints) x
    // lengthScale; width = length x widthRatio (front feet of four-legged bodies: frontScale x the rear length).
    struct PrintProfile {
        SnowTracks::PrintShape shape = SnowTracks::PrintShape::Boot;
        float lengthScale = 1.0f;
        float widthRatio = 0.40f;
        float depth = 1.0f;            // its weight: 1 = as deep as the snow lets a print go
        float frontScale = 0.55f;
        bool prints = true;            // false: flies or floats (bloodflies, harpies), never stamps
    };

    struct Actor {
        uint32_t lastSeen = 0;
        // Footprints
        const void* model = nullptr;  // identity of the model the limbs were searched in (compared only)
        PrintProfile profile;
        bool searched = false;
        int limbCount = 0;
        Limb limbs[kMaxLimbs];
        bool haveBody = false;
        float bodyX = 0.0f, bodyY = 0.0f, bodyZ = 0.0f;
        float speed = 0.0f;           // smoothed horizontal body speed
        bool trenching = false;       // ploughing a trench through the snow shell; from trenchX, trenchZ
        float trenchX = 0.0f, trenchZ = 0.0f;
        // Weather
        bool weatherInit = false;
        uint32_t epoch = 0;
        float snow = 0.0f, wet = 0.0f;
        float exposure = -1.0f;       // < 0: no GPU answer yet
        float sinceSnow = 1.0e9f;     // seconds since snow last landed on them
        float sinceWet = 1.0e9f;
        bool inRange = false;         // simulated this frame (within kActorRange)
        // Sinking
        float footH = 1.0e9f;         // lowest foot node above the floor this frame (1e9: no foot on a usable floor)
        float sink = 0.0f;            // world units, eased
        uint32_t sinkSerial = 0;      // the update that set `sink`
    };

    // Fires melting the snow (SnowTracks::HeatSources)
    struct Heat {
        float x = 0.0f, y = 0.0f, z = 0.0f;
        float target = 0.0f;          // radius while it burns, world units
        float radius = 0.0f;          // melted radius now, eased toward `lit ? target : 0`
        bool lit = false;
        bool moved = false;           // ever moved: carried or flying, never a fire
        uint32_t lastScan = 0;
    };
    constexpr float kHeatScanSeconds = 0.5f;   // the light list is walked this often
    std::unordered_map<uint64_t, Heat> g_Heat;   // by the light's EngineLifetime handle (ActorKey)
    XMFLOAT4 g_HeatOut[SnowTracks::kMaxHeat] = {};
    float g_HeatScanIn = 0.0f;
    uint32_t g_HeatScan = 0;

    // A flame's colour: red over green over blue, bright enough (excludes white, blue and green magic lights)
    bool WarmLight( DWORD c ) {
        const float r = static_cast<float>( ( c >> 16 ) & 0xFF ), g = static_cast<float>( ( c >> 8 ) & 0xFF ), b = static_cast<float>( c & 0xFF );
        return r >= 110.0f && g >= 35.0f && r >= g * 1.03f && g >= b * 1.12f && r >= b * 1.45f;
    }

    // Particle effects near the camera: a warm light melts snow only right next to one (a fire's flames; lanterns have none)
    constexpr float kFireNear = 80.0f;
    std::vector<XMFLOAT3> g_Fires;

    void ScanFires( const XMFLOAT3& cam ) {
        g_Fires.clear();
        const float reach = SnowTracks::kHeatRange + kFireNear;
        for ( const TrackedVobRef& ref : Engine::GAPI->GetParticleEffectVobs() ) {
            zCVob* vob = ref.Get();
            if ( !vob || !vob->GetVisual() ) continue;
            const XMFLOAT3 p = vob->GetPositionWorld();
            const float dx = p.x - cam.x, dz = p.z - cam.z;
            if ( !( dx * dx + dz * dz <= reach * reach ) ) continue;
            g_Fires.push_back( p );
        }
    }

    bool NearFire( const XMFLOAT3& p ) {
        for ( const XMFLOAT3& f : g_Fires ) {
            const float dx = f.x - p.x, dy = f.y - p.y, dz = f.z - p.z;
            if ( dx * dx + dz * dz <= kFireNear * kFireNear && std::abs( dy ) <= 2.0f * kFireNear ) return true;
        }
        return false;
    }

    void ScanHeat( const XMFLOAT3& cam ) {
        ++g_HeatScan;
        ScanFires( cam );
        for ( auto& [vob, info] : Engine::GAPI->GetVobLightMap() ) {
            if ( !vob || !info || !info->InWorld || info->IsPFXVobLight || info->IsStaticVobLight || info->IsIndoorVob || !info->IsVobAlive() ) continue;
            const XMFLOAT3 p = vob->GetPositionWorld();
            const float dx = p.x - cam.x, dz = p.z - cam.z;
            if ( !( dx * dx + dz * dz <= SnowTracks::kHeatRange * SnowTracks::kHeatRange ) ) continue;
            const float range = vob->GetLightRange();
            if ( range <= 1.0f || vob->IsRangeTooLarge() || !WarmLight( vob->GetLightColor() ) || !NearFire( p ) ) continue;
            Heat& h = g_Heat[SnowTracks::ActorKey( info->VobHandle )];
            const bool fresh = h.lastScan == 0;
            if ( !fresh && ( std::abs( p.x - h.x ) + std::abs( p.y - h.y ) + std::abs( p.z - h.z ) ) > 2.0f ) h.moved = true;
            h.x = p.x; h.y = p.y; h.z = p.z;
            h.target = std::clamp( range * 0.22f, 60.0f, 350.0f );
            h.lit = vob->IsEnabled() && !h.moved;
            if ( fresh && h.lit ) h.radius = h.target;   // found burning: it has been for a while
            h.lastScan = g_HeatScan;
        }
        for ( auto it = g_Heat.begin(); it != g_Heat.end(); ) {   // gone or out of range: forget (back at full radius when seen burning again)
            if ( it->second.lastScan != g_HeatScan ) it = g_Heat.erase( it );
            else ++it;
        }
    }

    void UpdateHeat( bool wanted, float dt, const XMFLOAT3& cam ) {
        for ( XMFLOAT4& o : g_HeatOut ) o = XMFLOAT4( 0.0f, 0.0f, 0.0f, 0.0f );
        if ( !wanted ) {
            if ( !g_Heat.empty() ) g_Heat.clear();
            g_HeatScanIn = 0.0f;
            return;
        }
        g_HeatScanIn -= dt;
        if ( g_HeatScanIn <= 0.0f ) {
            g_HeatScanIn = kHeatScanSeconds;
            ScanHeat( cam );
        }
        struct Pick { const Heat* h; float d2; };
        Pick best[SnowTracks::kMaxHeat];
        size_t n = 0;
        size_t dropped = 0;
        for ( auto& [key, h] : g_Heat ) {
            if ( dt > 0.0f ) {
                const float goal = h.lit ? h.target : 0.0f;
                const float rate = h.target / ( h.lit ? SnowTracks::kHeatMeltSeconds : SnowTracks::kHeatReturnSeconds );
                h.radius = h.radius < goal ? std::min( goal, h.radius + rate * dt ) : std::max( goal, h.radius - rate * dt );
            }
            if ( h.radius < 1.0f ) continue;
            const float dx = h.x - cam.x, dy = h.y - cam.y, dz = h.z - cam.z;
            const Pick p{ &h, dx * dx + dy * dy + dz * dz };
            if ( n < SnowTracks::kMaxHeat ) { best[n++] = p; continue; }
            ++dropped;
            size_t farthest = 0;
            for ( size_t i = 1; i < n; ++i ) if ( best[i].d2 > best[farthest].d2 ) farthest = i;
            if ( p.d2 < best[farthest].d2 ) best[farthest] = p;
        }
        static size_t s_LoggedDrops = 0;
        if ( dropped > 0 && s_LoggedDrops < 5 ) {
            ++s_LoggedDrops;
            Logging::Inf( "SnowTracks: {} melting fires beyond the nearest {} are not shaded", dropped, SnowTracks::kMaxHeat );
        }
        for ( size_t i = 0; i < n; ++i ) g_HeatOut[i] = XMFLOAT4( best[i].h->x, best[i].h->y, best[i].h->z, best[i].h->radius );
    }

    std::unordered_map<uint64_t, Actor> g_Actors;
    std::vector<SnowTracks::Stamp> g_Stamps;
    bool g_Trenches = false;   // snow as geometry: bodies plough a trench (Trench), see Update
    std::vector<SnowTracks::Probe> g_Probes;
    double g_Fill = 0.0;
    float g_LastCover = 0.0f;
    uint32_t g_Serial = 0;
    uint32_t g_Generation = 0;
    bool g_FootprintsActive = false;

    bool Wanted( const GothicRendererSettings& s, bool& prints, bool& weather ) {
        prints = weather = false;
        if ( !Engine::GAPI || !Engine::GraphicsEngine ) return false;
        prints = s.GroundSnow && s.SnowFootprints;
        weather = s.ActorSnow;
        return prints || weather;
    }

    std::string UpperName( const zCModelNodeInst* node ) {
        std::string name;
        if ( !node || !node->ProtoNode ) return name;
        const char* raw = node->ProtoNode->NodeName.ToChar();
        if ( !raw ) return name;
        name = raw;
        for ( char& c : name ) c = static_cast<char>( std::toupper( static_cast<unsigned char>( c ) ) );
        return name;
    }

    // include/SnowNoise.hlsl on the CPU: the drift noise the ground snow is broken into patches with
    float Frac( float x ) { return x - std::floor( x ); }
    float SnowHash( float px, float py ) {
        float x = Frac( px * 0.1031f ), y = Frac( py * 0.1031f ), z = Frac( px * 0.1031f );
        const float d = x * ( y + 33.33f ) + y * ( z + 33.33f ) + z * ( x + 33.33f );
        x += d; y += d; z += d;
        return Frac( ( x + y ) * z );
    }
    float SnowValueNoise( float px, float py ) {
        const float ix = std::floor( px ), iy = std::floor( py );
        const float fx = px - ix, fy = py - iy;
        const float ux = fx * fx * ( 3.0f - 2.0f * fx ), uy = fy * fy * ( 3.0f - 2.0f * fy );
        const float a = SnowHash( ix, iy ), b = SnowHash( ix + 1.0f, iy );
        const float c = SnowHash( ix, iy + 1.0f ), d = SnowHash( ix + 1.0f, iy + 1.0f );
        const float ab = a + ( b - a ) * ux, cd = c + ( d - c ) * ux;
        return ab + ( cd - ab ) * uy;
    }
    float SnowPatchNoise( float x, float y, float z, const XMFLOAT3& cam ) {
        const float coarse = SnowValueNoise( x / 420.0f, z / 420.0f );
        float detail = SnowValueNoise( x / 95.0f + 17.0f, z / 95.0f + 17.0f );
        const float dx = x - cam.x, dy = y - cam.y, dz = z - cam.z;
        const float t = std::clamp( std::sqrt( dx * dx + dy * dy + dz * dz ) / 6000.0f, 0.0f, 1.0f );
        detail += ( 0.5f - detail ) * t;
        return coarse * 0.65f + detail * 0.35f;
    }
    float SmoothStep( float a, float b, float x ) {
        const float t = std::clamp( ( x - a ) / ( b - a ), 0.0f, 1.0f );
        return t * t * ( 3.0f - 2.0f * t );
    }

    // -1 left, +1 right, 0 neither or both ("BIP01 L FOOT", "L_FOOT", "FOOT_L", "LEFT FOOT")
    float SideOf( const std::string& n ) {
        const bool l = n.find( " L " ) != std::string::npos || n.rfind( "L ", 0 ) == 0 || n.find( "L_" ) != std::string::npos
            || n.find( "_L" ) != std::string::npos || n.find( "LEFT" ) != std::string::npos;
        const bool r = n.find( " R " ) != std::string::npos || n.rfind( "R ", 0 ) == 0 || n.find( "R_" ) != std::string::npos
            || n.find( "_R" ) != std::string::npos || n.find( "RIGHT" ) != std::string::npos;
        return l == r ? 0.0f : ( l ? -1.0f : 1.0f );
    }

    std::string Upper( std::string_view s ) {
        std::string u( s );
        for ( char& c : u ) c = static_cast<char>( std::toupper( static_cast<unsigned char>( c ) ) );
        return u;
    }

    /** The print profile for a model, from its prototype (.MDS) name and its body mesh: Gothic's creature models
        (G1 and G2). First match wins, so the more specific names come first. */
    PrintProfile PrintProfileFor( zCModel* model, bool fourLegged ) {
        using S = SnowTracks::PrintShape;
        const std::string proto = Upper( model->GetModelName() );
        const std::string body = Upper( model->GetVisualName() );
        const auto has = [&]( const char* n ) { return proto.find( n ) != std::string::npos; };
        PrintProfile p;
        if ( has( "HUMAN" ) ) {
            if ( body.rfind( "SKE_", 0 ) == 0 || body.find( "SKELETON" ) != std::string::npos ) {
                p.shape = S::Bones; p.lengthScale = 0.95f; p.widthRatio = 0.32f; p.depth = 0.55f;
            } else if ( body.rfind( "ZOM_", 0 ) == 0 ) {
                p.shape = S::BareFoot; p.widthRatio = 0.42f; p.depth = 0.9f;
            }
            return p;   // the boot
        }
        struct Entry { const char* name; S shape; float length, width, depth, front; };
        static constexpr Entry kEntries[] = {
            // biped and big
            { "DRACONIAN",    S::Claw,     1.10f, 0.65f, 1.00f, 1.00f },   // lizard men
            { "ORCBITER",     S::Claw,     1.00f, 0.75f, 0.70f, 1.00f },   // G1 biter: before ORC
            { "STONEGUARDIAN", S::Round,   1.00f, 0.80f, 1.00f, 1.00f },
            { "ORC",          S::BareFoot, 1.30f, 0.52f, 1.00f, 1.00f },   // ~1.5-1.8x a human's print, broader
            { "GOBBO",        S::BareFoot, 1.00f, 0.46f, 0.55f, 1.00f },
            { "TROLL",        S::Round,    1.10f, 0.88f, 1.00f, 1.00f },
            { "GOLEM",        S::Round,    1.00f, 0.85f, 1.00f, 1.00f },
            { "DEMON",        S::Claw,     1.10f, 0.70f, 1.00f, 1.00f },
            // two-legged runners
            { "SNAPPER",      S::Claw,     1.00f, 0.75f, 0.80f, 1.00f },   // also DRAGONSNAPPER
            { "RAZOR",        S::Claw,     1.00f, 0.75f, 0.80f, 1.00f },
            { "SCAVENGER",    S::Claw,     1.00f, 0.80f, 0.60f, 1.00f },
            { "DRAGON",       S::Claw,     0.90f, 0.85f, 1.00f, 0.90f },
            // four-legged
            { "SHADOW",       S::Paw,      1.00f, 0.95f, 1.00f, 0.95f },   // Shadowbeast
            { "WARG",         S::Paw,      0.90f, 0.95f, 0.80f, 0.95f },
            { "WOLF",         S::Paw,      0.90f, 0.95f, 0.60f, 0.95f },
            { "HOUND",        S::Paw,      0.90f, 0.95f, 0.65f, 0.95f },   // Bloodhound
            { "LURKER",       S::Paw,      1.00f, 0.95f, 0.70f, 0.90f },
            { "WARAN",        S::Paw,      0.90f, 0.95f, 0.60f, 0.90f },   // also FIREWARAN
            { "ALLIGATOR",    S::Paw,      1.00f, 0.95f, 0.70f, 0.90f },
            { "MOLERAT",      S::Paw,      0.80f, 0.95f, 0.45f, 0.90f },
            { "RAT",          S::Paw,      0.80f, 0.95f, 0.35f, 0.90f },   // Giant_Rat
            { "BEAR",         S::Paw,      1.10f, 0.90f, 1.00f, 1.00f },
            { "KEILER",       S::Hoof,     0.80f, 0.70f, 0.70f, 1.00f },
            { "SHEEP",        S::Hoof,     0.75f, 0.70f, 0.55f, 1.00f },
        };
        // No feet in the snow: fliers and things that float or crawl on many legs
        for ( const char* n : { "BLOODFLY", "HARPIE", "MEATBUG", "SWAMPDRONE", "SWAMPSHARK", "MINECRAWLER", "GIANT_BUG", "WISP", "STONEGUARDIAN_F" } ) {
            if ( has( n ) ) { p.prints = false; return p; }
        }
        for ( const Entry& e : kEntries ) {
            if ( has( e.name ) ) {
                p.shape = e.shape; p.lengthScale = e.length; p.widthRatio = e.width; p.depth = e.depth; p.frontScale = e.front;
                return p;
            }
        }
        if ( fourLegged ) { p.shape = S::Paw; p.widthRatio = 0.95f; p.depth = 0.7f; p.frontScale = 0.95f; }
        return p;
    }

    void SearchLimbs( Actor& a, zCModel* model, bool fourLegged ) {
        a.searched = true;
        a.limbCount = 0;
        a.profile = PrintProfileFor( model, fourLegged );
        zCArray<zCModelNodeInst*>* nodes = model->GetNodeList();
        if ( !nodes || !nodes->Array ) return;
        int best[kMaxLimbs] = { -1, -1, -1, -1 };   // rear L, rear R, front L, front R
        for ( int i = 0; i < nodes->NumInArray; ++i ) {
            const std::string n = UpperName( nodes->Array[i] );
            if ( n.empty() || n.rfind( "ZS_", 0 ) == 0 ) continue;   // slots carry attachments, not bones
            const float side = SideOf( n );
            if ( side == 0.0f ) continue;
            const int s = side < 0.0f ? 0 : 1;
            if ( n.find( "FOOT" ) != std::string::npos ) {
                if ( best[s] < 0 ) best[s] = i;
            } else if ( fourLegged && n.find( "HAND" ) != std::string::npos ) {
                if ( best[2 + s] < 0 ) best[2 + s] = i;
            }
        }
        for ( int k = 0; k < kMaxLimbs; ++k ) {
            if ( best[k] < 0 ) continue;
            Limb& l = a.limbs[a.limbCount++];
            l = Limb{};
            l.index = best[k];
            l.node = nodes->Array[best[k]];
            l.side = ( k & 1 ) ? 1.0f : -1.0f;
            l.front = k >= 2;
        }
    }

    // World position of a node: vob world x model scale x the node chain (zCModel::CalcNodeListBBoxWorld)
    bool NodeWorldPos( zCModelNodeInst* node, const XMMATRIX& world, XMFLOAT3& out ) {
        const zCModelNodeInst* chain[48];
        int depth = 0;
        for ( const zCModelNodeInst* n = node; n && depth < 48; n = n->ParentNode ) chain[depth++] = n;
        if ( depth == 48 ) return false;   // a cycle or a broken list: not a skeleton we understand
        XMMATRIX m = world;
        for ( int k = depth - 1; k >= 0; --k ) m = XMMatrixMultiply( m, XMLoadFloat4x4( &chain[k]->Trafo ) );
        XMFLOAT4X4 f;
        XMStoreFloat4x4( &f, m );
        out = XMFLOAT3( f._14, f._24, f._34 );   // ZenGin matrices keep the translation in the last column
        return std::isfinite( out.x ) && std::isfinite( out.y ) && std::isfinite( out.z );
    }

    // A foot swinging low through deep snow ploughs a furrow: one Drag stamp per stretch of about a third of a foot,
    // shallower the higher the sole is above the floor. Starts and stops where the sole enters and leaves the snow.
    void Drag( Actor& a, Limb& l, const XMFLOAT3& p, float h, float floorY, float snowDepth, float footLen, float printLen, float maxWidth ) {
        const float clearance = h - l.lowH;   // the sole's height above where it stands
        const float inSnow = snowDepth * 0.6f - clearance;
        if ( snowDepth < 6.0f || inSnow <= 0.0f || a.speed < 30.0f || SnowTracks::HeatMelt( p.x, p.y, p.z ) > 0.5f ) { l.dragging = false; return; }
        if ( !l.dragging ) { l.dragging = true; l.dragX = p.x; l.dragZ = p.z; return; }
        const float dx = p.x - l.dragX, dz = p.z - l.dragZ;
        const float len = std::sqrt( dx * dx + dz * dz );
        if ( len < 0.35f * footLen ) return;
        if ( len > 2.0f * footLen || g_Stamps.size() >= SnowTracks::kMaxStamps * 4 ) { l.dragX = p.x; l.dragZ = p.z; return; }   // a jump: start over
        SnowTracks::Stamp s;
        s.width = std::min( printLen * a.profile.widthRatio, maxWidth ) * 0.7f;
        s.x = l.dragX + dx * 0.5f;
        s.z = l.dragZ + dz * 0.5f;
        s.floorY = floorY;
        s.dirX = dx / len;
        s.dirZ = dz / len;
        s.length = len + s.width;   // round ends reach past both points
        s.side = l.side;
        s.shape = SnowTracks::PrintShape::Drag;
        s.depth = a.profile.depth * 0.6f * std::clamp( inSnow / ( snowDepth * 0.6f ), 0.0f, 1.0f );
        g_Stamps.push_back( s );
        l.dragX = p.x;
        l.dragZ = p.z;
    }

    // Snow as geometry: the body ploughs a trench as wide as its legs, one Drag stamp per stretch of a third of that
    // width, full depth; the shell (World.hlsl SnowShellSurface) presses down to near the ground along it.
    void Trench( Actor& a, float x, float z, float floorY, float bodyWidth, bool onFloor ) {
        const float width = std::clamp( 0.55f * bodyWidth, 20.0f, 70.0f );   // CSStamp's window holds length <= ~104 cm
        if ( !onFloor || SnowTracks::HeatMelt( x, floorY, z ) > 0.5f ) { a.trenching = false; return; }
        if ( !a.trenching ) { a.trenching = true; a.trenchX = x; a.trenchZ = z; return; }
        const float dx = x - a.trenchX, dz = z - a.trenchZ;
        const float len = std::sqrt( dx * dx + dz * dz );
        if ( len < width / 3.0f ) return;
        if ( len > width || g_Stamps.size() >= SnowTracks::kMaxStamps * 4 ) { a.trenchX = x; a.trenchZ = z; return; }   // a jump: start over
        SnowTracks::Stamp s;
        s.x = a.trenchX + dx * 0.5f;
        s.z = a.trenchZ + dz * 0.5f;
        s.floorY = floorY;
        s.dirX = dx / len;
        s.dirZ = dz / len;
        s.width = width;
        s.length = len + width;   // round ends reach past both points
        s.side = 1.0f;
        s.shape = SnowTracks::PrintShape::Drag;
        s.depth = 1.0f;
        g_Stamps.push_back( s );
        a.trenchX = x;
        a.trenchZ = z;
    }

    // Follows the feet: touch-downs become stamps (when `stamp`), and a.footH gets the lowest foot above the floor.
    void UpdateFootprints( Actor& a, zCVob* vob, zCModel* model, const zTBBox3D& box, float dt, bool teleported, bool open, bool stamp ) {
        a.footH = 1.0e9f;
        const float height = std::max( box.Max.y - box.Min.y, 1.0f );
        const float lengthXZ = std::max( box.Max.x - box.Min.x, box.Max.z - box.Min.z );
        if ( a.model != model || !a.searched ) {
            a.model = model;
            SearchLimbs( a, model, lengthXZ > 1.1f * height );
        }
        zCArray<zCModelNodeInst*>* nodes = model->GetNodeList();
        if ( !nodes || !nodes->Array || a.limbCount == 0 ) return;
        for ( int k = 0; k < a.limbCount; ++k ) {
            const Limb& l = a.limbs[k];
            if ( l.index >= nodes->NumInArray || nodes->Array[l.index] != l.node ) {   // the node list changed
                a.searched = false;
                return;
            }
        }

        // Floor: the plane of the static-world poly under the vob. None, steep or water: no prints this frame.
        zCPolygon* ground = vob->GetGroundPoly();
        if ( !ground ) { for ( int k = 0; k < a.limbCount; ++k ) a.limbs[k].contact = false; return; }
        const zTPlane& plane = ground->GetPolyPlane();
        zCMaterial* mat = ground->GetMaterial();
        const bool usable = plane.Normal.y > 0.35f && std::isfinite( plane.Distance ) && !( mat && mat->GetMatGroup() == zMAT_GROUP_WATER );

        const XMFLOAT4X4& wm = *vob->GetWorldMatrixPtr();
        float fx = wm._13, fz = wm._33;   // ZenGin's at-vector: where the body faces (feet point that way, also when
        const float fl = std::sqrt( fx * fx + fz * fz );   // strafing or stepping back)
        if ( fl < 1e-3f ) return;
        fx /= fl; fz /= fl;

        const XMMATRIX world = vob->GetWorldMatrixXM() * XMMatrixScalingFromVector( model->GetModelScaleXM() );
        const float footLen = std::clamp( 0.15f * height, 12.0f, 70.0f );   // contact detection scale
        const PrintProfile& pr = a.profile;
        const float printLen = std::clamp( 0.15f * height * pr.lengthScale, 10.0f, 90.0f );
        // A foot is never wider than ~45 % of the body's narrower horizontal extent (bounding box, any heading)
        const float maxWidth = std::max( 0.45f * std::min( box.Max.x - box.Min.x, box.Max.z - box.Min.z ), 6.0f );
        const float margin = std::max( 3.0f, 0.02f * height );
        const float hysteresis = std::max( 4.0f, 0.03f * height );
        const float cover = Engine::GAPI->GetSnowCover();
        const float snowDepth = cover * Engine::GAPI->GetRendererState().RendererSettings.GroundSnowDepth;   // world units

        // Where the weight lands: toward the toe when running or climbing, toward the heel when walking or going down
        const float run = SmoothStep( 220.0f, 420.0f, a.speed );
        const float walk = SmoothStep( 40.0f, 120.0f, a.speed ) * ( 1.0f - run );
        const float uphill = -( plane.Normal.x * fx + plane.Normal.z * fz ) / std::max( plane.Normal.y, 0.35f );   // rise along the heading
        const float roll = std::clamp( 0.8f * run - 0.25f * walk + std::clamp( uphill * 1.5f, -0.6f, 0.6f ), -1.0f, 1.0f );

        for ( int k = 0; k < a.limbCount; ++k ) {
            Limb& l = a.limbs[k];
            XMFLOAT3 p;
            if ( !NodeWorldPos( nodes->Array[l.index], world, p ) ) { l.contact = false; l.havePos = false; continue; }
            const float footSpeed = ( l.havePos && dt > 0.0f )
                ? std::sqrt( ( p.x - l.lastX ) * ( p.x - l.lastX ) + ( p.z - l.lastZ ) * ( p.z - l.lastZ ) ) / dt : 0.0f;
            l.lastX = p.x; l.lastZ = p.z;
            const bool hadPos = l.havePos;
            l.havePos = true;
            if ( teleported || !hadPos || !usable ) { l.contact = false; l.lowH = 1.0e9f; continue; }

            const float floorY = ( plane.Distance - plane.Normal.x * p.x - plane.Normal.z * p.z ) / plane.Normal.y;
            const float h = p.y - floorY;
            if ( !std::isfinite( h ) || h > 0.25f * height || h < -0.25f * height ) {   // not this floor (a bridge, a vob)
                l.contact = false;
                continue;
            }
            a.footH = std::min( a.footH, h );
            l.lowH = std::min( h, std::min( l.lowH + kLowRelax * dt, 0.25f * height ) );

            if ( l.contact ) {
                const float dx = p.x - l.contactX, dz = p.z - l.contactZ;
                if ( h > l.lowH + margin + hysteresis || dx * dx + dz * dz > 0.25f * footLen * footLen ) l.contact = false;
                continue;
            }
            if ( h > l.lowH + margin || footSpeed > std::max( 80.0f, 0.4f * a.speed ) ) {
                if ( stamp && open && pr.prints && !l.front ) Drag( a, l, p, h, floorY, snowDepth, footLen, printLen, maxWidth );
                continue;
            }

            // Touch-down
            l.contact = true;
            l.contactX = p.x;
            l.contactZ = p.z;
            l.dragging = false;
            if ( !stamp || !open || !pr.prints || cover < SnowTracks::kMinCover || g_Stamps.size() >= SnowTracks::kMaxStamps * 4
                || SnowTracks::HeatMelt( p.x, p.y, p.z ) > 0.5f ) continue;
            SnowTracks::Stamp s;
            const float len = l.front ? printLen * pr.frontScale : printLen;
            // The foot node sits at the ankle, above the heel: the print's centre is a bit ahead of it
            s.x = p.x + fx * len * ( l.front ? 0.0f : 0.25f );
            s.z = p.z + fz * len * ( l.front ? 0.0f : 0.25f );
            s.floorY = ( plane.Distance - plane.Normal.x * s.x - plane.Normal.z * s.z ) / plane.Normal.y;
            s.dirX = fx;
            s.dirZ = fz;
            // Deep snow: the foot ploughs a wider, longer hole, so a walk's prints run together into a trough
            const float deep = std::clamp( SnowTracks::kDeepPrintScale * cover * Engine::GAPI->GetRendererState().RendererSettings.GroundSnowDepth, 0.0f, 1.0f );
            s.length = len * ( 1.0f + 0.35f * deep );
            s.width = std::min( len * pr.widthRatio, maxWidth ) * ( 1.0f + 0.6f * deep );
            // CSStamp's 1.6 m window holds a print whose larger extent is at most ~104 cm (the rim reaches 0.75x past it)
            const float fit = 104.0f / std::max( std::max( s.length, s.width ), 1.0f );
            if ( fit < 1.0f ) { s.length *= fit; s.width *= fit; }
            s.side = l.side;
            s.shape = pr.shape;
            s.depth = pr.depth;
            s.roll = roll;
            g_Stamps.push_back( s );
        }

        if ( g_Trenches && stamp && open && pr.prints && usable && cover >= SnowTracks::kMinCover && !teleported ) {
            const float bx = wm._14, bz = wm._34;
            const float floorY = ( plane.Distance - plane.Normal.x * bx - plane.Normal.z * bz ) / plane.Normal.y;
            Trench( a, bx, bz, floorY, std::min( box.Max.x - box.Min.x, box.Max.z - box.Min.z ), a.footH < 0.10f * height + 10.0f );
        } else {
            a.trenching = false;
        }
    }

    void UpdateWeather( Actor& a, uint32_t epoch, bool indoorGround, float dt ) {
        GothicAPI* api = Engine::GAPI;
        const float snowing = api->GetSnowFall(), raining = api->GetRainFall();
        if ( !a.weatherInit || a.epoch != epoch ) {
            // First sight, another world or a time jump: take what the weather implies, as the ground does
            a.weatherInit = true;
            a.epoch = epoch;
            const float open = a.exposure >= 0.0f ? a.exposure : ( indoorGround ? 0.0f : 1.0f );
            a.snow = std::clamp( api->GetSnowCover() * 0.6f * open, 0.0f, 1.0f );
            a.wet = std::clamp( api->GetSceneWetness() * 0.6f * open, 0.0f, 1.0f );
            a.sinceSnow = a.snow > 0.0f && snowing > 0.0f ? 0.0f : kActorHoldSeconds;
            a.sinceWet = 0.0f;
            return;
        }
        if ( dt <= 0.0f ) return;
        // Until the GPU answered: a ground poly with a lightmap is inside a building (zCVob::CalcLightSampleAtOrigin)
        const float e = a.exposure >= 0.0f ? a.exposure : ( indoorGround ? 0.0f : 1.0f );
        const float covered = 1.0f - e;

        float melted = 0.0f;
        const float gain = e * snowing * ( 0.3f + 0.7f * snowing );
        if ( gain > 0.01f ) {
            a.snow = std::min( 1.0f, a.snow + dt * gain / kActorBuildSeconds );
            a.sinceSnow = 0.0f;
        } else {
            a.sinceSnow += dt;
            if ( a.sinceSnow > kActorHoldSeconds && a.snow > 0.0f ) {
                const float rate = 1.0f / ( kActorMeltOpen + ( kActorMeltCovered - kActorMeltOpen ) * covered );
                melted += std::min( a.snow, dt * rate );
            }
        }
        if ( raining > 0.0f && a.snow > 0.0f )
            melted += std::min( a.snow - melted, dt * e * raining / kActorRainMelt );
        a.snow = std::max( 0.0f, a.snow - melted );
        if ( a.snow < 1e-4f ) a.snow = 0.0f;

        const float wetGain = dt * e * raining * ( 0.4f + 0.6f * raining ) / kActorWetSeconds + melted * 0.6f;
        if ( wetGain > 0.0f ) {
            a.wet = std::min( 1.0f, a.wet + wetGain );
            a.sinceWet = 0.0f;
        } else {
            a.sinceWet += dt;
            if ( a.sinceWet > kActorDryHold ) a.wet = std::max( 0.0f, a.wet - dt / kActorDrySeconds );
        }
    }
}

void SnowTracks::Update() {
    g_Stamps.clear();
    g_Probes.clear();
    g_FootprintsActive = false;
    g_StepGround.clear();
    ++g_Serial;
    GothicAPI* api = Engine::GAPI;
    if ( !api ) return;
    const GothicRendererSettings& rs = api->GetRendererState().RendererSettings;
    bool prints = false, weather = false;
    // With snow as geometry (D3D12/Vulkan; D3D11 at feature level 11 with the deferred renderer, D3D11SnowShell)
    // characters stand in the shell instead of sinking into the ground
    const bool geometry = rs.SnowGeometry && Engine::GraphicsEngine
        && ( Engine::GraphicsEngine->GetBackendAPI() != EGraphicsEngineBackend::D3D11
            || ( !FeatureLevel10Compatibility && rs.RendererMode == GothicRendererSettings::RM_Deferred ) );
    const bool sinking = rs.GroundSnow && rs.GroundSnowDepth > 0.0f && !geometry;
#if defined(BUILD_GOTHIC_2_6_fix) && !defined(BUILD_SPACER)
    const bool steps = rs.GroundSnow && rs.SnowFootsteps;
#else
    const bool steps = false;   // no footstep hook (SnowTracks::HookStepSounds)
#endif
    g_Trenches = geometry;
    {
        const bool worldReady = Engine::GraphicsEngine && api->GetLoadedWorldInfo() && api->GetLoadedWorldInfo()->MainWorld
            && !api->IsInSavingLoadingState() && !api->IsIndoorWorld();
        const float heatDt = api->IsGamePaused() ? 0.0f : std::clamp( api->GetPreviousFrameTimeSec(), 0.0f, 0.25f );
        UpdateHeat( rs.GroundSnow && worldReady, std::isfinite( heatDt ) ? heatDt : 0.0f, api->GetCameraPosition() );
    }
    if ( !( Wanted( rs, prints, weather ) || ( ( sinking || steps ) && Engine::GraphicsEngine ) ) || !api->GetLoadedWorldInfo() || !api->GetLoadedWorldInfo()->MainWorld
        || api->IsInSavingLoadingState() ) {
        if ( !g_Actors.empty() ) g_Actors.clear();
        return;
    }

    const bool paused = api->IsGamePaused();
    const float dtRaw = api->GetPreviousFrameTimeSec();
    const float dt = paused || !std::isfinite( dtRaw ) ? 0.0f : std::clamp( dtRaw, 0.0f, 0.25f );
    const float cover = api->GetSnowCover();   // also updates GetSnowFall/GetRainFall/GetSnowEpoch for this frame
    const uint32_t epoch = api->GetSnowEpoch();

    // Fill clock: snowfall fills prints, melting takes them with the cover
    if ( dt > 0.0f ) {
        const float fall = api->GetSnowFall();
        g_Fill += dt * fall * ( 0.3f + 0.7f * fall ) / kFillSeconds;
        if ( cover < g_LastCover ) g_Fill += ( g_LastCover - cover ) * kMeltFill;
    }
    g_LastCover = cover;
    g_FootprintsActive = prints && cover >= kMinCover;

    const XMFLOAT3 cam = api->GetCameraPosition();
    struct Near { SkeletalVobInfo* vi; float d2; };
    static std::vector<Near> nearList;
    nearList.clear();
    for ( SkeletalVobInfo* vi : api->GetNpcSkeletalVobs() ) {
        if ( !vi || !vi->Vob || !vi->VisualInfo || vi->Retired || !vi->VobHandle ) continue;
        const XMFLOAT3 p = vi->Vob->GetPositionWorld();
        const float dx = p.x - cam.x, dz = p.z - cam.z;
        const float d2 = dx * dx + dz * dz;
        if ( d2 > kActorRange * kActorRange || !std::isfinite( d2 ) ) continue;
        nearList.push_back( { vi, d2 } );
    }
    std::sort( nearList.begin(), nearList.end(), []( const Near& a, const Near& b ) { return a.d2 < b.d2; } );

    for ( const Near& n : nearList ) {
        zCVob* vob = n.vi->Vob;
        const uint64_t key = ActorKey( n.vi->VobHandle );
        Actor& a = g_Actors[key];
        a.lastSeen = g_Serial;
        a.inRange = weather;
        const zTBBox3D& box = vob->GetBBox();
        if ( !std::isfinite( box.Min.y ) || !std::isfinite( box.Max.y ) || box.Max.y <= box.Min.y ) continue;

        // Body motion; a long jump is a teleport (no prints, no smear)
        const XMFLOAT3 p = vob->GetPositionWorld();
        bool teleported = false;
        if ( a.haveBody ) {
            const float dx = p.x - a.bodyX, dy = p.y - a.bodyY, dz = p.z - a.bodyZ;
            teleported = dx * dx + dy * dy + dz * dz > kTeleportDistance * kTeleportDistance;
            if ( dt > 0.0f && !teleported ) {
                const float v = std::sqrt( dx * dx + dz * dz ) / dt;
                a.speed += ( v - a.speed ) * ( 1.0f - std::exp( -10.0f * dt ) );
            }
            if ( teleported ) a.speed = 0.0f;
        }
        a.haveBody = true;
        a.bodyX = p.x; a.bodyY = p.y; a.bodyZ = p.z;

        zCPolygon* ground = vob->GetGroundPoly();
        const bool indoorGround = ground && ground->GetLightmap();
        if ( !weather ) a.exposure = -1.0f;   // no probes run: an old answer would go stale
        // Under a roof no snow lies: no prints. The rain-map answer when there is one, else the lightmapped-floor guess.
        const bool open = a.exposure >= 0.0f ? a.exposure > 0.5f : !indoorGround;

        a.footH = 1.0e9f;
        if ( ( prints || sinking ) && n.d2 <= kTrackRange * kTrackRange && vob->GetShowVisual() ) {
            zCModel* model = static_cast<zCModel*>( vob->GetVisual() );
            if ( model && ( a.model == model || model->GetVisualType() == zCVisual::VT_MODEL ) )
                UpdateFootprints( a, vob, model, box, dt, teleported, open, prints );
        }

        // The ground shader's snow at the body, 0..1: what the character sinks into and what its steps crunch in
        float underfoot = 0.0f;
        {
            const float snowCover = std::clamp( cover * rs.GroundSnowStrength, 0.0f, 1.0f );
            if ( ( sinking || steps ) && snowCover > 0.0f && ground ) {
                const zTPlane& plane = ground->GetPolyPlane();
                const float reach = a.exposure >= 0.0f ? a.exposure : ( indoorGround ? 0.0f : 1.0f );
                const float base = snowCover * reach * SmoothStep( 0.50f, 0.85f, plane.Normal.y ) * ( 1.0f - SnowTracks::HeatMelt( p.x, p.y, p.z ) );
                underfoot = std::clamp( ( base * 1.2f - SnowPatchNoise( p.x, p.y, p.z, cam ) * 0.9f ) / 0.30f, 0.0f, 1.0f );
            }
        }
        if ( steps && underfoot > 0.0f ) g_StepGround.push_back( { vob, { underfoot, a.speed } } );

        // Sinking: as deep as that snow, while a foot is on the floor
        {
            float target = 0.0f;
            if ( sinking && underfoot > 0.0f && a.footH < 1.0e8f ) {
                const float height = box.Max.y - box.Min.y;
                const float onFloor = 1.0f - SmoothStep( 0.10f * height, 0.10f * height + 25.0f, a.footH );
                target = rs.GroundSnowDepth * underfoot * onFloor;
            }
            if ( teleported || a.sinkSerial + 1 != g_Serial ) a.sink = target;   // first sight or a gap: no easing from stale
            else a.sink += ( target - a.sink ) * ( 1.0f - std::exp( -kSinkRate * dt ) );
            if ( a.sink < 0.05f ) a.sink = 0.0f;
            a.sinkSerial = g_Serial;
        }

        if ( weather ) {
            UpdateWeather( a, epoch, indoorGround, dt );
            if ( g_Probes.size() < kMaxProbes ) {
                const float r = 0.5f * std::min( box.Max.x - box.Min.x, box.Max.z - box.Min.z );
                g_Probes.push_back( { key, 0.5f * ( box.Min.x + box.Max.x ), box.Max.y + 10.0f, 0.5f * ( box.Min.z + box.Max.z ),
                    std::clamp( r, 5.0f, 150.0f ) } );
            }
        }
    }
    if ( g_Stamps.size() > kMaxStamps ) g_Stamps.resize( kMaxStamps );   // nearest characters stamped first

    // Forget whom we no longer see; a character that left the range starts over when it comes back
    for ( auto it = g_Actors.begin(); it != g_Actors.end(); ) {
        if ( it->second.lastSeen != g_Serial ) {
            if ( g_Serial - it->second.lastSeen > kForgetFrames ) { it = g_Actors.erase( it ); continue; }
            it->second.inRange = false;
        }
        ++it;
    }
}

const std::vector<SnowTracks::Stamp>& SnowTracks::Stamps() { return g_Stamps; }
double SnowTracks::FillClock() { return g_Fill; }
uint32_t SnowTracks::Generation() { return g_Generation; }
bool SnowTracks::FootprintsActive() { return g_FootprintsActive; }
const std::vector<SnowTracks::Probe>& SnowTracks::Probes() { return g_Probes; }

void SnowTracks::ReportExposure( uint64_t key, float exposure ) {
    auto it = g_Actors.find( key );
    if ( it == g_Actors.end() || !std::isfinite( exposure ) ) return;
    Actor& a = it->second;
    const float e = std::clamp( exposure, 0.0f, 1.0f );
    a.exposure = a.exposure < 0.0f ? e : a.exposure + ( e - a.exposure ) * 0.5f;   // a little smoothing against flicker
}

uint32_t SnowTracks::ActorWeather( const EngineLifetime::Handle& vob ) {
    if ( !vob ) return kNoActorWeather;
    auto it = g_Actors.find( ActorKey( vob ) );
    if ( it == g_Actors.end() || !it->second.inRange || !it->second.weatherInit ) return kNoActorWeather;
    const GothicRendererSettings& rs = Engine::GAPI->GetRendererState().RendererSettings;
    const float snow = rs.GroundSnow ? it->second.snow * rs.GroundSnowStrength : 0.0f;
    using namespace DirectX::PackedVector;
    return static_cast<uint32_t>( XMConvertFloatToHalf( std::clamp( snow, 0.0f, 1.0f ) ) )
        | ( static_cast<uint32_t>( XMConvertFloatToHalf( std::clamp( it->second.wet, 0.0f, 1.0f ) ) ) << 16 );
}

bool SnowTracks::AnyActorWeather() {
    const GothicRendererSettings& rs = Engine::GAPI->GetRendererState().RendererSettings;
    const bool snow = rs.GroundSnow && rs.GroundSnowStrength > 0.0f;   // as ActorWeather
    for ( const auto& [key, a] : g_Actors )
        if ( a.inRange && a.weatherInit && ( ( snow && a.snow > 0.0f ) || a.wet > 0.0f ) ) return true;
    return false;
}

float SnowTracks::ActorSink( const EngineLifetime::Handle& vob ) {
    if ( !vob ) return 0.0f;
    auto it = g_Actors.find( ActorKey( vob ) );
    if ( it == g_Actors.end() || it->second.sinkSerial != g_Serial ) return 0.0f;
    return it->second.sink;
}

void SnowTracks::RestPose( zCModel* model, uint32_t count, DirectX::XMFLOAT4X4* out, float& minY, float& maxY ) {
    using namespace DirectX;
    zCArray<zCModelNodeInst*>* nodes = model->GetNodeList();
    minY = FLT_MAX;
    maxY = -FLT_MAX;
    for ( uint32_t n = 0; n < count; ++n ) {
        XMMATRIX m = XMMatrixIdentity();
        int depth = 0;
        for ( const zCModelNodeInst* c = nodes && n < static_cast<uint32_t>( nodes->NumInArray ) ? nodes->Array[n] : nullptr;
              c && depth < 64; c = c->ParentNode, ++depth )
            if ( c->ProtoNode ) m = XMMatrixMultiply( XMLoadFloat4x4( &c->ProtoNode->Transform ), m );
        XMStoreFloat4x4( &out[n], m );
        minY = std::min( minY, out[n]._24 );
        maxY = std::max( maxY, out[n]._24 );
    }
    if ( count == 0 ) minY = maxY = 0.0f;
}

XMMATRIX SnowTracks::SkeletalWorld( const SkeletalVobInfo* vi, zCModel* model ) {
    return SinkWorld( vi->Vob->GetWorldMatrixXM() * XMMatrixScalingFromVector( model->GetModelScaleXM() ), ActorSink( vi->VobHandle ) );
}

float SnowTracks::ShadedCover() {
    const auto& rs = Engine::GAPI->GetRendererState().RendererSettings;
    return rs.GroundSnow ? std::clamp( Engine::GAPI->GetSnowCover() * rs.GroundSnowStrength, 0.0f, 1.0f ) : 0.0f;
}

const XMFLOAT4* SnowTracks::HeatSources() { return g_HeatOut; }

float SnowTracks::HeatMelt( float x, float y, float z ) {
    float m = 0.0f;
    for ( const XMFLOAT4& h : g_HeatOut ) {
        if ( h.w <= 0.0f ) continue;
        const float dx = x - h.x, dy = ( y - h.y ) * 0.5f, dz = z - h.z;
        m = std::max( m, 1.0f - SmoothStep( 0.45f, 1.0f, std::sqrt( dx * dx + dy * dy + dz * dz ) / h.w ) );
    }
    return m;
}

void SnowTracks::Clear() {
    g_Actors.clear();
    g_Heat.clear();
    g_Fires.clear();
    for ( XMFLOAT4& o : g_HeatOut ) o = XMFLOAT4( 0.0f, 0.0f, 0.0f, 0.0f );
    g_Stamps.clear();
    g_Probes.clear();
    g_LastCover = 0.0f;
    ++g_Generation;
}

// Footstep crunch ------------------------------------------------------------------------------------------------------

#if defined(BUILD_GOTHIC_2_6_fix) && !defined(BUILD_SPACER)
namespace {
    using Mem = GothicMemoryLocations::zCSndFX_MSS;
    constexpr int kWalkCount = 16, kRunCount = 12;
    constexpr int kMatGroupWater = 5;              // zTMat_Group: UNDEF, METAL, STONE, WOOD, EARTH, WATER, SNOW
    constexpr float kStepPitchVariance = 0.68f;    // halftones: +-4 % playback rate, drawn by the engine per play
    constexpr float kStepGainJitter = 0.12f;
    constexpr float kSoftGain = 0.6f;

    zCSoundFX* g_Walk[kWalkCount] = {};
    zCSoundFX* g_Run[kRunCount] = {};
    int g_LastWalk = -1, g_LastRun = -1;
    int g_StepLoad = 0;                            // 0 not tried, 1 loaded, -1 missing (logged once)
    uint32_t g_StepRng = 0x9a71c83du;
    uint32_t g_StepCount = 0, g_StepHero = 0, g_StepRun = 0;
    uintptr_t g_StepResume = 0;

    uint32_t StepRandom() { g_StepRng ^= g_StepRng << 13; g_StepRng ^= g_StepRng >> 17; g_StepRng ^= g_StepRng << 5; return g_StepRng; }
    float StepRandom01() { return static_cast<float>( StepRandom() % 10001u ) / 10000.0f; }

    /** The first frame (zCSndFrame) of a Miles sound (zCSndFX_MSS), or null: a plugin's own sound system has its own
        classes, whose sounds still play, just without our pitch and volume variation. */
    uint8_t* FirstFrame( zCSoundFX* fx ) {
        if ( !fx || *reinterpret_cast<const uintptr_t*>( fx ) != Mem::VTable ) return nullptr;
        uint8_t* b = reinterpret_cast<uint8_t*>( fx );
        uint8_t** channels = *reinterpret_cast<uint8_t***>( b + Mem::Offset_ChannelList );
        if ( !channels || *reinterpret_cast<int*>( b + Mem::Offset_NumChannels ) < 1 || !channels[0] ) return nullptr;
        uint8_t** frames = *reinterpret_cast<uint8_t***>( channels[0] + Mem::Channel_Offset_FrameList );
        if ( !frames || *reinterpret_cast<int*>( channels[0] + Mem::Channel_Offset_NumFrames ) < 1 ) return nullptr;
        return frames[0];
    }

    /** Loads the 28 crunches once: only when every file is there (the engine plays a stand-in for a missing WAV). */
    bool LoadStepSounds() {
        if ( g_StepLoad != 0 ) return g_StepLoad > 0;
        zCSoundSystem* sound = zCSoundSystem::GetSoundSystem();
        if ( !sound ) return false;
        using ExistsFn = long( __cdecl* )( const char*, long );
        HMODULE vdfs = GetModuleHandleA( "vdfs32g.dll" );
        const ExistsFn exists = vdfs ? reinterpret_cast<ExistsFn>( GetProcAddress( vdfs, "vdf_fexists" ) ) : nullptr;
        auto name = []( bool run, int i ) {
            char n[32];
            snprintf( n, sizeof( n ), "SNOW_%s_%02d.WAV", run ? "RUN" : "WALK", i + 1 );
            return std::string( n );
        };
        for ( int r = 0; r < 2; ++r )
            for ( int i = 0; i < ( r ? kRunCount : kWalkCount ); ++i ) {
                const std::string path = "\\_WORK\\DATA\\SOUND\\SFX\\GD3D11\\" + name( r != 0, i );
                if ( !exists || exists( path.c_str(), 3 /* VDF_VIRTUAL | VDF_PHYSICAL */ ) <= 0 ) {
                    Logging::Wrn( "Snow footsteps off: {} not found (Data\\GD3D11_Snow.vdf missing?)", path );
                    g_StepLoad = -1;
                    return false;
                }
            }
        for ( int r = 0; r < 2; ++r )
            for ( int i = 0; i < ( r ? kRunCount : kWalkCount ); ++i ) {
                // Through the engine's sound interface (zsound's vtable): a reference we keep for the session
                zCSoundFX* fx = sound->LoadSoundFX( zSTRING( name( r != 0, i ).c_str() ) );
                if ( !fx ) {
                    Logging::Wrn( "Snow footsteps off: could not load {}", name( r != 0, i ) );
                    g_StepLoad = -1;
                    return false;
                }
                if ( uint8_t* frame = FirstFrame( fx ) )
                    *reinterpret_cast<float*>( frame + Mem::Frame_Offset_PitchVariance ) = kStepPitchVariance;
                ( r ? g_Run : g_Walk )[i] = fx;
            }
        Logging::Inf( "Snow footsteps: {} walk and {} run crunches loaded", kWalkCount, kRunCount );
        g_StepLoad = 1;
        return true;
    }

    /** Sneak and turn steps (SNEAK_*, TURN_* instances) are the soft ones. */
    bool IsSoftStep( zCSoundFX* original ) {
        const char* c = reinterpret_cast<zSTRING&( __fastcall* )( const void* )>( GothicMemoryLocations::zCObject::GetObjectName )( original ).ToChar();
        return c && ( _strnicmp( c, "SNEAK", 5 ) == 0 || _strnicmp( c, "TURN", 4 ) == 0 );
    }

    zCSoundFX* __cdecl StepSoundThunk( zCVob* actor, zCSoundFX* original, int matGroup ) {
        return SnowTracks::StepSound( actor, original, matGroup );
    }

    /** Replaces `mov esi,[edx+eax*4]; cmp esi,edi` at the ground-sound pick (ecx = homeVob, eax = matGroup, edi = 0). */
    __declspec( naked ) void StepSoundStub() {
        __asm {
            mov esi, dword ptr [edx + eax * 4]
            pushad
            push eax
            push esi
            push ecx
            call StepSoundThunk
            add esp, 12
            mov dword ptr [esp + 4], eax   // the pushad frame's ESI
            popad
            cmp esi, edi
            jmp dword ptr [g_StepResume]
        }
    }
}

// In snow (kStepSnowMin): SNOW_RUN_* above kStepRunSpeed, else SNOW_WALK_*, random without a repeat; engine pitch
// variance +-4 %, volume = the original step's x (0.75 + 0.25 snow) x +-12 % (sneak/turn x 0.6).
zCSoundFX* SnowTracks::StepSound( zCVob* actor, zCSoundFX* original, int matGroup ) {
    if ( !original || !actor || matGroup == kMatGroupWater || !Engine::GAPI ) return original;
    const GothicRendererSettings& rs = Engine::GAPI->GetRendererState().RendererSettings;
    if ( !rs.GroundSnow || !rs.SnowFootsteps ) return original;
    const auto it = std::find_if( g_StepGround.begin(), g_StepGround.end(), [actor]( const StepActor& s ) { return s.vob == actor; } );
    if ( it == g_StepGround.end() || it->ground.snow < kStepSnowMin ) return original;
    if ( !LoadStepSounds() ) return original;

    const bool run = it->ground.speed > kStepRunSpeed;
    const int count = run ? kRunCount : kWalkCount;
    int& last = run ? g_LastRun : g_LastWalk;
    int pick = static_cast<int>( StepRandom() % static_cast<uint32_t>( count ) );
    if ( pick == last ) pick = ( pick + 1 + static_cast<int>( StepRandom() % static_cast<uint32_t>( count - 1 ) ) ) % count;
    last = pick;
    zCSoundFX* fx = ( run ? g_Run : g_Walk )[pick];

    // Volume: the original's (the game's mix for this step), quieter when sneaking, softer in thin snow, jittered
    const uint8_t* from = FirstFrame( original );
    const int baseVolume = from ? *reinterpret_cast<const int*>( from + Mem::Frame_Offset_DefVolume ) : 100;
    float gain = ( 0.75f + 0.25f * it->ground.snow ) * ( 1.0f - kStepGainJitter + 2.0f * kStepGainJitter * StepRandom01() );
    if ( IsSoftStep( original ) ) gain *= kSoftGain;
    if ( uint8_t* frame = FirstFrame( fx ) )
        *reinterpret_cast<int*>( frame + Mem::Frame_Offset_DefVolume ) = std::clamp( static_cast<int>( baseVolume * gain + 0.5f ), 0, 127 );

    ++g_StepCount;
    if ( actor == Engine::GAPI->GetPlayerVob() ) ++g_StepHero;
    if ( run ) ++g_StepRun;
    if ( g_StepCount <= 3 || g_StepCount % 100 == 0 )
        Logging::Inf( "Snow footsteps: {} crunches ({} hero, {} run), last {} {}, snow {:.2f}, speed {:.0f}, volume {}", g_StepCount, g_StepHero, g_StepRun,
            run ? "run" : "walk", pick + 1, it->ground.snow, it->ground.speed, baseVolume );
    return fx;
}

void SnowTracks::HookStepSounds() {
    using Site = GothicMemoryLocations::zCModelGroundSound;
    static const unsigned char expected[] = { 0x8B, 0x34, 0x82, 0x3B, 0xF7 };   // mov esi,[edx+eax*4]; cmp esi,edi
    if ( memcmp( reinterpret_cast<const void*>( Site::PickSite ), expected, sizeof( expected ) ) != 0 ) {
        Logging::Wrn( "Snow footsteps: ground-sound pick not found at {:x}, left alone", Site::PickSite );
        return;
    }
    g_StepResume = Site::Resume;
    PatchJMP( Site::PickSite, reinterpret_cast<DWORD>( &StepSoundStub ) );
}
#else
zCSoundFX* SnowTracks::StepSound( zCVob*, zCSoundFX* original, int ) { return original; }
void SnowTracks::HookStepSounds() {}
#endif
