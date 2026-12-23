#include "AutomationInput.h"

#define DIRECTINPUT_VERSION 0x0700
#include <dinput.h>
#include <thread>
#include <algorithm>
#include <format>
#include <vector>
#include <sstream>
#include "GothicMemoryLocations.h"
#include "Engine.h"
#include "BspPortalCuller.h"
#include "GothicAPI.h"
#include "BaseGraphicsEngine.h"
#include "RHI/GpuDebug.h"
#include "D3D12Engine/UploadPeaks.h"
#include "D3D12Engine/GpuMemoryReport.h"
#include "RHI/GpuDebug.h"
#include "vendor/renderdoc_app.h"
#include "ImGuiSettingsWindow.h"
#include "ImGuiShim.h"
#include "oCGame.h"
#include "oCNPC.h"
#include "zCCamera.h"
#include "zCWorld.h"
#include "zCSkyController_Outdoor.h"
#include "zSTRING.h"
#include "zCParser.h"
#include "zCMaterial.h"
#include "MaterialLayers.h"
#include "LoadProfiler.h"

namespace AutomationInput {
    namespace {
        using GetDeviceStateFn = HRESULT( WINAPI* )(IDirectInputDevice7A*, DWORD, LPVOID);
        using GetDeviceDataFn = HRESULT( WINAPI* )(IDirectInputDevice7A*, DWORD, LPDIDEVICEOBJECTDATA, LPDWORD, DWORD);

        using AcquireFn = HRESULT( WINAPI* )(IDirectInputDevice7A*);
        constexpr int VtAcquire = 7;
        constexpr int VtUnacquire = 8;
        constexpr int VtGetDeviceState = 9;
        constexpr int VtGetDeviceData = 10;

        volatile BYTE* g_Keys = nullptr;      // shared with the driver
        int g_WorldRenderDepth = 0;           // > 0 while zCWorld::Render is on the stack (WorldRenderScope)
        int g_PendingSaveLoad = -1;           // "loadsave N": slot to load at the next safe point, -1 = none
        int g_PendingQuickSave = -1;          // "quicksave N ...": slot to write with thumbnail, -1 = none
        int g_QuickSaveRequests = 0;          // backbuffer captures requested before that save, as mods do
        bool g_QuickSaveBetweenFrames = false;
        WORD g_MenuKey = 0;                   // "menukey DIK": the next key Gothic's menu reads
        int g_MenuKeyReads = 0;
        bool g_PendingMenu = false;           // "openmenu": Gothic's in-game main menu, opened by BetweenFrames
        bool g_QuickSaveAfterMenu = false;    // between frames, after a frame without a world
        int g_PendingSaveWrite = -1;          // "savegame N": slot to write at the next safe point, -1 = none
        bool g_InSaveLoad = false;
        // Wall time between per-frame Ticks, for 'frametimes' (perf runs on any backend, GPU timers or not).
        std::vector<float> g_FrameMs;
        LARGE_INTEGER g_LastFrameQpc = {};

        std::string FrameTimes() {
            // Since the previous call: frame count, mean, percentiles and worst frame in ms; then starts over.
            std::vector<float> v;
            v.swap( g_FrameMs );
            if ( v.empty() ) return "ERR no frames";
            double sum = 0.0;
            for ( float f : v ) sum += f;
            std::sort( v.begin(), v.end() );
            auto pct = [&]( double p ) { return v[std::min( v.size() - 1, static_cast<size_t>( p * v.size() ) )]; };
            return std::format( "OK n={} avg={:.3f} p50={:.3f} p95={:.3f} p99={:.3f} max={:.3f}", v.size(), sum / v.size(),
                pct( 0.50 ), pct( 0.95 ), pct( 0.99 ), v.back() );
        }
        BYTE g_LastSent[256] = {};            // what GetDeviceData has already reported as events
        AcquireFn g_OrigAcquire = nullptr;
        AcquireFn g_OrigUnacquire = nullptr;
        GetDeviceStateFn g_OrigState = nullptr;
        GetDeviceDataFn g_OrigData = nullptr;

        // Gothic's keyboard and mouse share one vtable (dinput's device class) with every other DirectInput
        // device, so the hooks look at which device they were called on. Gothic's keyboard and mouse never touch
        // the real hardware during automation: Acquire is a no-op (no exclusive mouse, nothing grabbed, works
        // without focus), the keyboard reads auto_keys.bin and the mouse stands still. Other devices pass through.
        enum class Dev { Keyboard, Mouse, Other };
        Dev Which( IDirectInputDevice7A* self ) {
            if ( self == *reinterpret_cast<IDirectInputDevice7A**>(GothicMemoryLocations::GlobalObjects::DInput7DeviceKeyboard) ) return Dev::Keyboard;
            if ( self == *reinterpret_cast<IDirectInputDevice7A**>(GothicMemoryLocations::GlobalObjects::DInput7DeviceMouse) ) return Dev::Mouse;
            return Dev::Other;
        }

        HRESULT WINAPI HookedAcquire( IDirectInputDevice7A* self ) {
            return Which( self ) == Dev::Other ? g_OrigAcquire( self ) : DI_OK;
        }

        HRESULT WINAPI HookedUnacquire( IDirectInputDevice7A* self ) {
            return Which( self ) == Dev::Other ? g_OrigUnacquire( self ) : DI_OK;
        }

        HRESULT WINAPI HookedGetDeviceState( IDirectInputDevice7A* self, DWORD cb, LPVOID data ) {
            const Dev dev = Which( self );
            if ( dev == Dev::Other ) return g_OrigState( self, cb, data );
            if ( !data ) return DIERR_INVALIDPARAM;
            memset( data, 0, cb );
            if ( dev == Dev::Keyboard && cb == 256 ) {
                auto* state = static_cast<BYTE*>(data);
                for ( int i = 0; i < 256; i++ ) state[i] = g_Keys[i];
                state[0] = 0;  // DIK 0 carries the handshake, not a key
            }
            return DI_OK;
        }

        HRESULT WINAPI HookedGetDeviceData( IDirectInputDevice7A* self, DWORD cb, LPDIDEVICEOBJECTDATA rgdod, LPDWORD inOut, DWORD flags ) {
            const Dev dev = Which( self );
            if ( dev == Dev::Other ) return g_OrigData( self, cb, rgdod, inOut, flags );
            if ( !inOut ) return DIERR_INVALIDPARAM;
            const DWORD capacity = *inOut;
            *inOut = 0;
            if ( dev == Dev::Mouse ) return DI_OK;
            if ( !rgdod ) {
                // A flush (or count query): everything pending is consumed unless it is a peek.
                if ( !(flags & DIGDD_PEEK) ) for ( int i = 1; i < 256; i++ ) g_LastSent[i] = g_Keys[i] & 0x80;
                return DI_OK;
            }
            if ( cb != sizeof( DIDEVICEOBJECTDATA ) ) return DIERR_INVALIDPARAM;
            // Synthetic key transitions as buffered events (a peek must not consume them).
            for ( int i = 1; i < 256 && *inOut < capacity; i++ ) {
                const BYTE now = g_Keys[i] & 0x80;
                if ( now == (g_LastSent[i] & 0x80) ) continue;
                DIDEVICEOBJECTDATA& e = rgdod[(*inOut)++];
                e = {};
                e.dwOfs = i;
                e.dwData = now;
                e.dwTimeStamp = GetTickCount();
                if ( !(flags & DIGDD_PEEK) ) g_LastSent[i] = now;
            }
            return DI_OK;
        }

        template <typename Fn>
        void PatchVtable( void** vtable, int index, Fn hook, Fn& orig ) {
            DWORD old;
            if ( !VirtualProtect( &vtable[index], sizeof( void* ), PAGE_READWRITE, &old ) ) return;
            orig = reinterpret_cast<Fn>(vtable[index]);
            vtable[index] = reinterpret_cast<void*>(hook);
            VirtualProtect( &vtable[index], sizeof( void* ), old, &old );
        }

        // ---- Command channel (main thread: WM_AUTOMATION from the driver, or the per-frame tick) ---------------
        // <exe dir>\auto_cmd.txt holds "<id> <command> [args]"; the answer lands in auto_result.txt as "<id> OK|ERR ...".
        // Runtime settings come from a separate ini (never UserSettings.ini) and are never saved.
        constexpr const char* kRuntimeSettingsIni = "system\\GD3D11\\auto_settings.ini";  // relative to the game's cwd

#if !defined( BUILD_SPACER ) && !defined( BUILD_SPACER_NET )
#define AUTOMATION_HAS_GAME_CALLS 1
#if defined( BUILD_GOTHIC_2_6_fix ) || ( defined( BUILD_GOTHIC_1_08k ) && !defined( BUILD_1_12F ) )
#define AUTOMATION_HAS_BEAM 1
#endif
#endif
        std::string g_Dir;

        void WriteResult( const std::string& id, const std::string& text ) {
            const std::string tmp = g_Dir + "auto_result.tmp", dst = g_Dir + "auto_result.txt";
            if ( FILE* f = fopen( tmp.c_str(), "wb" ) ) {
                fprintf( f, "%s %s\n", id.c_str(), text.c_str() );
                fclose( f );
                MoveFileExA( tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING );
            }
        }

#ifdef AUTOMATION_HAS_BEAM
        /** Walks the loaded world's way-net list (zCListSort: {compare, data, next}); names at +0x5C, position at +0x44. */
        template <typename Fn>
        bool ForEachWaypoint( Fn&& fn ) {
            oCGame* game = oCGame::GetGame();
            if ( !game || !game->_zCSession_world ) return false;
            auto* world = reinterpret_cast<BYTE*>(game->_zCSession_world);
            auto* wayNet = *reinterpret_cast<BYTE**>(world + GothicMemoryLocations::zCWorld::Offset_WayNet);
            if ( !wayNet ) return false;
            struct Node { void* compare; BYTE* data; Node* next; };
            for ( Node* n = reinterpret_cast<Node*>(wayNet + 0x28); n; n = n->next ) {
                if ( !n->data ) continue;
                const float* pos = reinterpret_cast<const float*>(n->data + 0x44);
                const zSTRING* name = reinterpret_cast<const zSTRING*>(n->data + 0x5C);
                fn( name->ToChar(), XMFLOAT3( pos[0], pos[1], pos[2] ) );
            }
            return true;
        }

        std::string DumpWaypoints() {
            std::string out;
            ForEachWaypoint( [&]( const char* name, const XMFLOAT3& p ) {
                out += std::format( "{} {:.1f} {:.1f} {:.1f}\n", name, p.x, p.y, p.z );
            } );
            return out;
        }

        bool FindWaypoint( const std::string& name, XMFLOAT3& out ) {
            bool found = false;
            ForEachWaypoint( [&]( const char* n, const XMFLOAT3& p ) {
                if ( !found && _stricmp( n, name.c_str() ) == 0 ) { out = p; found = true; }
            } );
            return found;
        }
#endif

#ifdef AUTOMATION_HAS_BEAM
        // ---- The hero during automation: immortal, and parked (asleep: no AI or physics, hits don't move him) after a beam ----
        oCNPC* g_ParkedPlayer = nullptr;   // a new world brings a new, awake hero

        void MakeImmortal( oCNPC* player ) {
            *reinterpret_cast<int*>( reinterpret_cast<char*>( player ) + GothicMemoryLocations::oCNPC::Offset_variousFlags ) |= NPC_FLAG_IMMORTAL;
        }

        void SetParked( oCNPC* player, bool parked ) {
            if ( parked == ( g_ParkedPlayer == player ) ) return;
            player->SetSleeping( parked ? 1 : 0 );   // oCNpc::Disable does not stop the hero
            g_ParkedPlayer = parked ? player : nullptr;
        }
#endif

#ifdef AUTOMATION_HAS_GAME_CALLS
        // ---- Free camera: Gothic's own free-look (F6, as the editor does) with the hero put to sleep ---------------
        bool g_FreeCam = false;
        float g_Yaw = 0, g_Pitch = 0;  // radians; forward = (cos p sin y, -sin p, cos p cos y), as in the editor camera

        zCVob* CamVob() {
            oCGame* game = oCGame::GetGame();
            return game ? game->_zCSession_camVob : nullptr;
        }

        void ReadCameraAngles() {
            const XMMATRIX w = XMMatrixTranspose( XMLoadFloat4x4( CamVob()->GetWorldMatrixPtr() ) );
            XMFLOAT4X4 m;
            XMStoreFloat4x4( &m, w );
            g_Yaw = atan2f( m._31, m._33 );
            g_Pitch = atan2f( -m._32, sqrtf( m._31 * m._31 + m._33 * m._33 ) );
        }

        void ApplyPose( const XMFLOAT3& pos, float yaw, float pitch ) {
            const float maxPitch = XM_PIDIV2 - 0.01f;
            g_Yaw = yaw;
            g_Pitch = std::clamp( pitch, -maxPitch, maxPitch );
            const XMMATRIX world = XMMatrixRotationRollPitchYaw( g_Pitch, g_Yaw, 0.0f ) * XMMatrixTranslation( pos.x, pos.y, pos.z );
            XMStoreFloat4x4( CamVob()->GetWorldMatrixPtr(), XMMatrixTranspose( world ) );
            zCCamera::GetCamera()->Activate();
            Engine::GAPI->SetViewTransformXM( Engine::GAPI->GetViewMatrixXM() );
        }

        std::string SetFreeCam( bool on ) {
            if ( !CamVob() || !zCCamera::GetCamera() ) return "ERR no world loaded";   // no active camera before the first world frame
            if ( Engine::ImGuiHandle && Engine::ImGuiHandle->GetIsEditorVisible() ) return "ERR close the editor panel first";
            if ( on == g_FreeCam ) return "OK";
            if ( on ) {
                oCGame::GetGame()->TestKey( GOTHIC_KEY::F6 );   // free-look on
                Engine::GAPI->SetEnableGothicInput( false );    // hero + camera AI sleep, game input off
                ReadCameraAngles();
            } else {
                oCGame::GetGame()->TestKey( GOTHIC_KEY::F4 );   // free-look off
                Engine::GAPI->SetEnableGothicInput( true );
            }
            g_FreeCam = on;
            return "OK";
        }

        std::string PoseText() {
            const XMFLOAT3 p = Engine::GAPI->GetCameraPosition();
            return std::format( "OK {:.1f} {:.1f} {:.1f} {:.2f} {:.2f}", p.x, p.y, p.z, XMConvertToDegrees( g_Yaw ), XMConvertToDegrees( g_Pitch ) );
        }

        std::vector<std::string> Split( const std::string& s ) {
            std::vector<std::string> out;
            size_t i = 0;
            while ( i < s.size() ) {
                while ( i < s.size() && s[i] == ' ' ) i++;
                const size_t j = s.find( ' ', i );
                if ( i < s.size() ) out.push_back( s.substr( i, j == std::string::npos ? std::string::npos : j - i ) );
                if ( j == std::string::npos ) break;
                i = j;
            }
            return out;
        }

        bool ToFloat( const std::string& s, float& out ) {
            char* end = nullptr;
            out = strtof( s.c_str(), &end );
            return end && *end == 0 && !s.empty();
        }

        /** campos x y z [yawDeg pitchDeg]  |  lookat x y z|@name [dist]  |  camget  |  freecam on|off */
        std::string ExecuteCamera( const std::string& cmd, const std::string& arg ) {
            if ( cmd == "freecam" ) return SetFreeCam( arg == "on" || arg == "1" );
            if ( !CamVob() || !zCCamera::GetCamera() ) return "ERR no world loaded";
            if ( cmd == "camget" ) {
                if ( !g_FreeCam ) ReadCameraAngles();
                return PoseText();
            }
            const auto t = Split( arg );
            if ( cmd == "campos" ) {
                float v[5] = {};
                if ( t.size() < 3 || t.size() == 4 || t.size() > 5 ) return "ERR usage: campos x y z [yaw pitch]";
                for ( size_t i = 0; i < t.size(); i++ ) if ( !ToFloat( t[i], v[i] ) ) return "ERR bad number " + t[i];
                if ( auto r = SetFreeCam( true ); r != "OK" ) return r;
                ApplyPose( XMFLOAT3( v[0], v[1], v[2] ), t.size() == 5 ? XMConvertToRadians( v[3] ) : g_Yaw, t.size() == 5 ? XMConvertToRadians( v[4] ) : g_Pitch );
                return PoseText();
            }
            if ( cmd == "lookat" ) {
                if ( t.empty() ) return "ERR usage: lookat x y z|@name [dist]";
                XMFLOAT3 target;
                size_t next = 1;
                if ( t[0][0] == '@' ) {
                    const std::string name = t[0].substr( 1 );
                    if ( _stricmp( name.c_str(), "hero" ) == 0 || _stricmp( name.c_str(), "player" ) == 0 ) {
                        oCNPC* player = oCGame::GetPlayer();
                        if ( !player ) return "ERR no player";
                        target = player->GetPositionWorld();
                    }
#ifdef AUTOMATION_HAS_BEAM
                    else if ( !FindWaypoint( name, target ) ) return "ERR unknown waypoint " + name;
#else
                    else return "ERR named targets are not supported on this Gothic build";
#endif
                } else {
                    float v[3];
                    if ( t.size() < 3 ) return "ERR usage: lookat x y z|@name [dist]";
                    for ( int i = 0; i < 3; i++ ) if ( !ToFloat( t[i], v[i] ) ) return "ERR bad number " + t[i];
                    target = XMFLOAT3( v[0], v[1], v[2] );
                    next = 3;
                }
                float dist = 0;
                if ( t.size() > next && !ToFloat( t[next], dist ) ) return "ERR bad distance " + t[next];
                if ( auto r = SetFreeCam( true ); r != "OK" ) return r;

                const XMFLOAT3 cam = Engine::GAPI->GetCameraPosition();
                XMVECTOR dir = XMVectorSet( target.x - cam.x, target.y - cam.y, target.z - cam.z, 0 );
                if ( XMVectorGetX( XMVector3Length( dir ) ) < 1e-3f ) return "ERR camera is at the target";
                dir = XMVector3Normalize( dir );
                XMFLOAT3 d;
                XMStoreFloat3( &d, dir );
                XMFLOAT3 pos = cam;
                if ( dist > 0 ) {  // fly toward the target along the current line of sight and stop dist away
                    pos = XMFLOAT3( target.x - d.x * dist, target.y - d.y * dist, target.z - d.z * dist );
                }
                ApplyPose( pos, atan2f( d.x, d.z ), atan2f( -d.y, sqrtf( d.x * d.x + d.z * d.z ) ) );
                return PoseText();
            }
            return {};
        }

        std::string DescribeVob( const zCVob* vob ) {
            if ( !vob ) return "?";
            const std::string name = vob->GetName();
            return std::format( "{:08X}:{}", reinterpret_cast<uintptr_t>( vob ), name.empty() ? "-" : name );
        }

        /** "pick X Y" (backbuffer pixels): asks the visibility buffer for the object there and answers with the
            newest result it has (which lags a few frames, so poll until its pixel matches), next to what the old
            CPU ray casts find through the same pixel. */
        std::string ExecutePick( const std::string& arg ) {
            int x = -1, y = -1;
            if ( sscanf_s( arg.c_str(), "%d %d", &x, &y ) != 2 ) return "ERR usage: pick X Y";
            if ( !Engine::GraphicsEngine ) return "ERR no graphics engine";
            VisPickHit hit;
            if ( !Engine::GraphicsEngine->PickVisibilityBuffer( x, y, hit ) ) return "ERR no visibility buffer";

            std::string vis = "none";
            switch ( hit.Kind ) {
            case VisPickHit::EKind::WorldMesh: vis = std::format( "world:{:08X}", reinterpret_cast<uintptr_t>( hit.Mesh ) ); break;
            case VisPickHit::EKind::Vob: vis = "vob:" + DescribeVob( hit.Vob ? hit.Vob->Vob : nullptr ); break;
            case VisPickHit::EKind::Skeletal: vis = "skel:" + DescribeVob( hit.SkeletalVob ? hit.SkeletalVob->Vob : nullptr ); break;
            case VisPickHit::EKind::Vegetation: vis = std::format( "grass:{:08X}", reinterpret_cast<uintptr_t>( hit.VegetationBox ) ); break;
            default: break;
            }

            XMVECTOR pos, dirV;
            Engine::GAPI->UnprojectXM( float2( static_cast<float>( x ), static_cast<float>( y ) ), pos, dirV );
            XMFLOAT3 dir; XMStoreFloat3( &dir, dirV );
            const XMFLOAT3 cam = Engine::GAPI->GetCameraPosition();
            XMFLOAT3 hw( FLT_MAX, FLT_MAX, FLT_MAX ), hv = hw, hs = hw;
            MeshInfo* mesh = nullptr;
            std::string worldTex;
            zCMaterial* worldMat = nullptr;
            const bool world = Engine::GAPI->TraceWorldMesh( cam, dir, hw, &worldTex, nullptr, &mesh, &worldMat );
            VobInfo* vob = Engine::GAPI->TraceStaticMeshVobsBB( cam, dir, hv );
            SkeletalVobInfo* skel = Engine::GAPI->TraceSkeletalMeshVobsBB( cam, dir, hs );
            auto dist = [&]( const XMFLOAT3& p ) { return XMVectorGetX( XMVector3Length( XMLoadFloat3( &p ) - XMLoadFloat3( &cam ) ) ); };
            const float dw = world ? dist( hw ) : FLT_MAX, dv = vob ? dist( hv ) : FLT_MAX, ds = skel ? dist( hs ) : FLT_MAX;
            std::string ray = "none";
            // tex/mat = the ray hit's material texture(s) and name(s) (layered materials are keyed by the name, see
            // MaterialLayers.h): the world triangle's, or every material of the VOB's visual; '-' = none, '?' = unnamed
            std::string tex = "-", mats = "-";
            auto matName = []( zCMaterial* m ) { const std::string n = MaterialLayers::FileStem( m->GetNameView() ); return n.empty() ? std::string( "?" ) : n; };
            if ( world && dw <= dv && dw <= ds ) {
                ray = std::format( "world:{:08X}", reinterpret_cast<uintptr_t>( mesh ) );
                if ( !worldTex.empty() ) tex = worldTex;
                if ( worldMat ) mats = matName( worldMat );
            } else if ( skel && ds <= dv ) ray = "skel:" + DescribeVob( skel->Vob );
            else if ( vob ) {
                ray = "vob:" + DescribeVob( vob->Vob );
                if ( vob->VisualInfo ) {
                    tex.clear(); mats.clear();
                    for ( const auto& m : vob->VisualInfo->Meshes ) {
                        if ( !m.first ) continue;
                        if ( !mats.empty() ) mats += ',';
                        mats += matName( m.first );
                        zCTexture* t = m.first->GetTextureSingle();
                        if ( !t ) continue;
                        if ( !tex.empty() ) tex += ',';
                        tex += t->GetNameWithoutExt();
                    }
                    if ( tex.empty() ) tex = "-";
                    if ( mats.empty() ) mats = "-";
                }
            }

            return std::format( "OK at {} {} valid {} vis={} ray={} tex={} mat={} pos {:.0f} {:.0f} {:.0f}", hit.X, hit.Y, hit.Valid ? 1 : 0,
                vis, ray, tex, mats, hit.Position.x, hit.Position.y, hit.Position.z );
        }

        /** Replaces the spaces inside values ("k=a b c" -> "k=a_b_c") of a " k=v" line. */
        std::string NoSpacesInValues( std::string line ) {
            for ( size_t i = 0; i < line.size(); i++ ) {
                if ( line[i] != ' ' ) continue;
                const size_t next = line.find_first_of( " =", i + 1 );
                if ( next == std::string::npos || line[next] == ' ' ) line[i] = '_';  // no key follows: part of a value
            }
            return line;
        }

        /** "state": one line of key=value pairs the driver waits on (tools/gothic_auto.py waitfor:):
            frame, game (session), world (zen name or -), player, loading (load/save screen), paused (in-game menu),
            indoors (camera and player in a room), and the information manager (dialogs): dialog (open), mode (0 important, 1 info, 2 choice, 3 trade),
            select (waiting for the player to pick), choices, sel (highlighted one), npc,
            list (signature of the choice lines: changes when the options change, even at the same count).
            StateFields() is everything but the frame; every change of it is also logged to auto_events.txt. */
        std::string StateFields() {
            oCGame* game = oCGame::GetGame();
            const WorldInfo* world = Engine::GAPI->GetLoadedWorldInfo();
            std::string out = std::format( "game={} world={} player={} loading={} paused={} indoors={}",
                game ? 1 : 0, world && !world->WorldName.empty() ? world->WorldName : "-", oCGame::GetPlayer() ? 1 : 0,
                Engine::GAPI->IsInSavingLoadingState() ? 1 : 0, Engine::GAPI->IsIngameMenuPaused() ? 1 : 0,
                Engine::GAPI->GetPortalCuller().IsViewerIndoors() ? 1 : 0 );
#ifdef AUTOMATION_HAS_BEAM
            // oCInformationManager (ZenGin API layout, same in G1 and G2): DlgChoice +0x1C, Npc +0x20,
            // IsDone +0x2C, IsWaitingForSelection +0x40, Mode +0x54; zCViewDialogChoice: ListTextLines (zCArray of
            // zCViewText2*: array, numAlloc, numInArray) +0xAC, ChoiceSelected +0x100, Choices +0x104.
            auto* im = reinterpret_cast<const BYTE*>(reinterpret_cast<void* ( __cdecl* )()>(
                GothicMemoryLocations::oCInformationManager::GetInformationManager)());
            auto field = [&]( unsigned offset ) { return *reinterpret_cast<const int*>(im + offset); };
            const bool open = game && field( 0x2C ) == 0;
            const BYTE* choice = open ? *reinterpret_cast<BYTE* const*>(im + 0x1C) : nullptr;
            // The manager keeps its last Npc after the dialog ends, and a savegame load frees that NPC without
            // clearing it ("loadsave" made this a crash). Only name it while it is one of the live world's NPCs.
            const zCVob* npc = *reinterpret_cast<zCVob* const*>(im + 0x20);
            if ( npc ) {
                const auto& live = Engine::GAPI->GetNpcSkeletalVobs();
                if ( std::none_of( live.begin(), live.end(), [npc]( const SkeletalVobInfo* s ) { return s && s->Vob == npc; } ) )
                    npc = nullptr;
            }
            uint32_t list = 0;  // 0: no option lines
            if ( choice ) {
                // The text lines are created anew for every set of options: hash their addresses.
                void* const* lines = *reinterpret_cast<void* const* const*>(choice + 0xAC);
                const int count = std::clamp( *reinterpret_cast<const int*>(choice + 0xAC + 8), 0, 256 );
                for ( int i = 0; lines && i < count; i++ )
                    list = ((list ? list : 2166136261u) ^ static_cast<uint32_t>(reinterpret_cast<uintptr_t>(lines[i]))) * 16777619u;
            }
            out += std::format( " dialog={} mode={} select={} choices={} sel={} npc={} list={:08X}", open ? 1 : 0,
                open ? field( 0x54 ) : -1, open ? field( 0x40 ) : 0,
                choice ? *reinterpret_cast<const int*>(choice + 0x104) : 0,
                choice ? *reinterpret_cast<const int*>(choice + 0x100) : -1,
                open && npc ? npc->GetName() : std::string( "-" ), list );
#endif
            return NoSpacesInValues( " " + out ).substr( 1 );  // one token per value for the driver's key=value parsing
        }

#ifdef AUTOMATION_HAS_BEAM
        /** "dlgkey DIK [DIK...]" / "dlgpick N": keys straight into the dialog's option list (zCViewDialogChoice::
            HandleEvent, what Gothic's input callback calls), since the list doesn't take the synthetic keyboard.
            dlgpick N (1-based) moves the highlight to option N and confirms it. */
        std::string ExecuteDialogKeys( const std::string& cmd, const std::string& arg ) {
            auto* im = reinterpret_cast<BYTE*>(reinterpret_cast<void* ( __cdecl* )()>(
                GothicMemoryLocations::oCInformationManager::GetInformationManager)());
            BYTE* choice = *reinterpret_cast<BYTE**>(im + 0x1C);
            if ( !oCGame::GetGame() || *reinterpret_cast<int*>(im + 0x2C) != 0 || !choice ) return "ERR no dialog open";
            if ( *reinterpret_cast<int*>(im + 0x40) == 0 ) return "ERR the dialog isn't waiting for a choice";
            // zCViewDialogChoice : zCViewPrint (0xEC bytes), zCInputCallback: HandleEvent is that base's first virtual.
            BYTE* callback = choice + 0xEC;
            auto send = [&]( int key ) {
                using HandleEventFn = int( __fastcall* )( void*, void*, int );
                reinterpret_cast<HandleEventFn>( ( *reinterpret_cast<void***>( callback ) )[0] )( callback, nullptr, key );
            };
            constexpr int kDown = 0xD0, kUp = 0xC8, kReturn = 0x1C;
            if ( cmd == "dlgpick" ) {
                const int n = atoi( arg.c_str() );
                const int count = *reinterpret_cast<int*>(choice + 0x104);
                if ( n < 1 || n > count ) return std::format( "ERR pick 1..{}", count );
                const int sel = *reinterpret_cast<int*>(choice + 0x100);
                for ( int i = sel; i < n - 1; i++ ) send( kDown );
                for ( int i = sel; i > n - 1; i-- ) send( kUp );
                send( kReturn );
                return "OK";
            }
            for ( const auto& t : Split( arg ) ) send( static_cast<int>( strtol( t.c_str(), nullptr, 0 ) ) );
            return "OK";
        }
#endif

        std::string StateText() {
            return std::format( "OK frame={} worlds={} ", Engine::GAPI->GetFrameNumber(), Engine::GraphicsEngine->GetWorldDraws() ) + StateFields();
        }

        /** Every frame: appends "frame=N <fields>" to auto_events.txt whenever the state fields change, so the driver
            sees every transition (a dialog line that lasts one frame, a new set of options) without polling the game. */
        std::string g_LastFields;
        void LogStateEvents() {
            std::string fields = StateFields();
            if ( fields == g_LastFields ) return;
            g_LastFields = std::move( fields );
            if ( FILE* f = fopen( (g_Dir + "auto_events.txt").c_str(), "ab" ) ) {
                fprintf( f, "frame=%u %s\n", static_cast<unsigned>( Engine::GAPI->GetFrameNumber() ), g_LastFields.c_str() );
                fclose( f );
            }
        }

        /** Loads the runtime ini over the live settings (the driver writes launch ini + overrides there). Never saves. */
        std::string ApplyRuntimeSettings( bool reloadShaders ) {
            if ( !Toolbox::FileExists( kRuntimeSettingsIni ) ) return std::string( "ERR " ) + kRuntimeSettingsIni + " missing";
            auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
            const auto textureKeys = [&settings] { return std::pair( settings.textureMaxSize, settings.AllowNormalmaps ); };
            const auto texturesBefore = textureKeys();
            Engine::GAPI->LoadMenuSettings( kRuntimeSettingsIni );
            Engine::GAPI->LoadRendererWorldSettings( settings, kRuntimeSettingsIni );
            ImGuiSettings::FixupSettings( settings );
            if ( Engine::GraphicsEngine ) {
                settings.ApplyDeviceCapabilities( Engine::GraphicsEngine->GetDeviceCapabilities() );
                if ( reloadShaders ) Engine::GraphicsEngine->ReloadShaders();
            }
            // Reloads every texture, so only for the settings that need it, as in the menus.
            if ( textureKeys() != texturesBefore ) Engine::GAPI->UpdateTextureMaxSize();
            return "OK";
        }

        /** In-launch A/B of an integrated-GPU feature override ([Debug] *Override): on = Force On, off = Force Off,
            default = Auto. Not saved; re-resolved against the device like the advanced settings combo does. */
        std::string SetFeatureOverride( GothicRendererSettings::E_FeatureOverride& value, const std::string& cmd, const std::string& arg ) {
            if ( arg == "on" ) value = GothicRendererSettings::FEATURE_FORCE_ON;
            else if ( arg == "off" ) value = GothicRendererSettings::FEATURE_FORCE_OFF;
            else if ( arg == "default" ) value = GothicRendererSettings::FEATURE_AUTO;
            else return "ERR " + cmd + " on|off|default";
            if ( Engine::GraphicsEngine )
                Engine::GAPI->GetRendererState().RendererSettings.ApplyDeviceCapabilities( Engine::GraphicsEngine->GetDeviceCapabilities() );
            return "OK";
        }
#endif

#ifdef AUTOMATION_HAS_BEAM
        // ---- Marvin mode: the F2 console and the O key's takeover, called directly (no keys, no testmode) -----------
        struct ConsoleEntry { zSTRING hint, name; int type; void* adr; int ele; int var; ConsoleEntry* next; };   // zCConDat
        static_assert( sizeof( ConsoleEntry ) == 0x3C );

        std::string OneLine( std::string s ) {
            for ( char& c : s ) if ( c == '\n' || c == '\r' ) c = ' ';
            while ( !s.empty() && s.back() == ' ' ) s.pop_back();
            return s;
        }

        std::string ConsoleValue( const ConsoleEntry& e ) {
            if ( !e.adr ) return {};
            if ( e.ele > 1 ) return std::format( "({} values)", e.ele );
            switch ( e.type ) {   // zCON_TYPE_*
            case 0: return std::to_string( *static_cast<int*>(e.adr) );
            case 1: return std::format( "{}", *static_cast<float*>(e.adr) );
            case 2: return static_cast<zSTRING*>(e.adr)->ToChar();
            case 3: return *static_cast<zSTRING**>(e.adr) ? (*static_cast<zSTRING**>(e.adr))->ToChar() : "";
            default: return {};
            }
        }

        /** "console TEXT": what typing TEXT + Enter does. Like the keys, it goes to an open edit console first
            ("edit focus" opens one, "VAR = VALUE" sets, "console close" closes it), else to the F2 console.
            Without TEXT: lists that console's commands or variables to auto_console.txt. */
        std::string ExecuteConsole( const std::string& arg ) {
            using Loc = GothicMemoryLocations::zCConsole;
            if ( !*reinterpret_cast<int*>(Loc::GameInitDone) ) reinterpret_cast<void( __cdecl* )()>(Loc::GameInit)();
            BYTE* current = *reinterpret_cast<BYTE**>(Loc::Current);
            BYTE* con = current ? current : reinterpret_cast<BYTE*>(Loc::Global);
            auto call = [&]( unsigned int fn ) { return reinterpret_cast<int( __fastcall* )( void*, void* )>(fn)( con, nullptr ); };
            const std::string id = OneLine( reinterpret_cast<zSTRING*>(con + Loc::Offset_Id)->ToChar() );
            const std::string where = current && !id.empty() ? "[" + id + "] " : "";

            if ( arg.empty() ) {
                std::string list;
                int count = 0;
                for ( auto* e = *reinterpret_cast<ConsoleEntry**>(con + Loc::Offset_FirstEntry); e; e = e->next, ++count ) {
                    list += std::format( "{} : {}", e->name.ToChar(), e->hint.ToChar() );
                    if ( e->adr ) list += " = " + ConsoleValue( *e );
                    list += '\n';
                }
                FILE* f = fopen( (g_Dir + "auto_console.txt").c_str(), "wb" );
                if ( !f ) return "ERR cannot write auto_console.txt";
                fwrite( list.data(), 1, list.size(), f );
                fclose( f );
                return std::format( "OK {}{} entries", where, count );
            }
            if ( _stricmp( arg.c_str(), "close" ) == 0 ) {
                if ( !current ) return "ERR no console open";
                call( Loc::Hide );
                return "OK " + where + "closed";
            }

            std::string line = arg;
            for ( char& c : line ) if ( c >= 'a' && c <= 'z' ) c -= 'a' - 'A';   // Enter upper-cases the line too
            reinterpret_cast<int( __fastcall* )( void*, void*, const zSTRING& )>(Loc::Evaluate)( con, nullptr, zSTRING( line.c_str() ) );
            const std::string msg = OneLine( reinterpret_cast<zSTRING*>(con + Loc::Offset_LastResult)->ToChar() );
            if ( *reinterpret_cast<int*>(con + Loc::Offset_HasVars) && call( Loc::IsVisible ) ) call( Loc::Update );
            if ( _strnicmp( msg.c_str(), "unknown command", 15 ) == 0 ) {
                // Gothic runs these three and still reports them as unknown.
                const bool ran = line.starts_with( "TOGGLE MUSICCONTROL" ) || line.starts_with( "EDIT ABILITIES" ) || line.starts_with( "TORCH" );
                return ran ? "OK " + where : "ERR " + where + msg;
            }
            return "OK " + where + msg;
        }

        /** Nearest NPC in the world with that instance name (PC_ITEMFELLER) or display name, never the current hero. */
        oCNPC* FindNpc( const std::string& name, oCNPC* player ) {
            oCNPC* best = nullptr;
            float bestDist = FLT_MAX;
            const XMFLOAT3 from = player->GetPositionWorld();
            for ( const SkeletalVobInfo* s : Engine::GAPI->GetNpcSkeletalVobs() ) {
                if ( !s || !s->Vob || s->Vob == player ) continue;
                auto* npc = static_cast<oCNPC*>(s->Vob);
                if ( _stricmp( npc->GetName().ToChar(), name.c_str() ) != 0 && _stricmp( npc->zCVob::GetName().c_str(), name.c_str() ) != 0 ) continue;
                const XMFLOAT3 p = npc->GetPositionWorld();
                const float dist = XMVectorGetX( XMVector3LengthSq( XMLoadFloat3( &p ) - XMLoadFloat3( &from ) ) );
                if ( dist < bestDist ) { best = npc; bestDist = dist; }
            }
            return best;
        }

        std::string DescribeNpc( oCNPC* npc ) {
            const XMFLOAT3 p = npc->GetPositionWorld();
            return std::format( "{} \"{}\" at {:.0f} {:.0f} {:.0f}", npc->zCVob::GetName(), npc->GetName().ToChar(), p.x, p.y, p.z );
        }

        /** "npcfocus [NAME]": reports the focused NPC, or focuses NAME first (an awake hero picks his own focus again).
            "takeover [NAME]": marvin mode's O key, the focused NPC (or NAME) becomes the hero. */
        std::string ExecuteNpc( const std::string& cmd, const std::string& arg ) {
            oCNPC* player = oCGame::GetPlayer();
            oCNPC* npc = nullptr;
            if ( !arg.empty() ) {
                npc = FindNpc( arg, player );
                if ( !npc ) return "ERR no such NPC in the world: " + arg;
            } else {
                zCVob* focus = player->GetFocusVob();
                if ( !focus || focus->GetVobType() != zVOB_TYPE_NSC ) return "ERR no NPC in focus";
                npc = static_cast<oCNPC*>(focus);
            }
            if ( cmd == "npcfocus" ) {
                if ( !arg.empty() ) reinterpret_cast<void( __fastcall* )( oCNPC*, void*, zCVob* )>(GothicMemoryLocations::oCNPC::SetFocusVob)( player, nullptr, npc );
                return "OK " + DescribeNpc( npc );
            }
            if ( g_FreeCam ) if ( auto r = SetFreeCam( false ); r != "OK" ) return r;
            SetParked( player, false );   // or the old hero would stay asleep
            reinterpret_cast<void( __fastcall* )( oCNPC*, void* )>(GothicMemoryLocations::oCNPC::SetAsPlayer)( npc, nullptr );
            if ( oCGame::GetPlayer() != npc ) return "ERR Gothic refused the takeover";
            return "OK " + DescribeNpc( npc );
        }

        /** "inventory open|close|state|select N [CATEGORY]": the hero's inventory, without the key Gothic only reads in an
            active window. select marks item N (from 0) and scrolls its row to the top; CATEGORY is Gothic 1 only. */
        std::string ExecuteInventory( const std::string& arg ) {
            using Loc = GothicMemoryLocations::oCNPC;
            oCNPC* player = oCGame::GetPlayer();
            auto isOpen = [&] {
                return reinterpret_cast<int( __fastcall* )( void*, void* )>(Loc::InventoryIsOpen)( reinterpret_cast<BYTE*>(player) + Loc::Offset_inventory, nullptr ) != 0;
            };
            BYTE* inv = reinterpret_cast<BYTE*>(player) + Loc::Offset_inventory;
            auto field = [inv]( unsigned int offset ) -> int& { return *reinterpret_cast<int*>(inv + offset); };
            auto count = [inv] {
                struct Node { void* compare; void* item; Node* next; };
                int n = 0;
                const Node* head = *reinterpret_cast<Node**>(inv + Loc::Offset_InvContents);
                for ( const Node* i = head ? head->next : nullptr; i; i = i->next ) n++;
                return n;
            };
            auto describe = [&] {
                std::string s = std::format( "OK open item={} count={} top={} page={}", field( Loc::Offset_InvSelected ), count(),
                    field( Loc::Offset_InvTop ), field( Loc::Offset_InvPageSize ) );
#ifndef BUILD_GOTHIC_2_6_fix
                s += std::format( " category={}", field( Loc::Offset_InvCategory ) );
#endif
                return s;
            };
            if ( arg == "open" ) {
                if ( g_FreeCam ) return "ERR the free camera is on (freecam off)";
                SetParked( player, false );
#ifdef BUILD_GOTHIC_2_6_fix
                reinterpret_cast<void( __fastcall* )( oCNPC*, void*, int )>(Loc::OpenInventory)( player, nullptr, 0 );
#else
                reinterpret_cast<void( __fastcall* )( oCNPC*, void* )>(Loc::OpenInventory)( player, nullptr );
#endif
                return isOpen() ? describe() : "ERR Gothic didn't open it (paused, busy animation, or the hero is a monster)";
            }
            if ( arg == "close" ) {
                if ( isOpen() ) reinterpret_cast<void( __fastcall* )( oCNPC*, void* )>(Loc::CloseInventory)( player, nullptr );
                return isOpen() ? "ERR still open" : "OK";
            }
            if ( arg == "state" ) return isOpen() ? describe() : "OK closed";
            int item = -1, category = -1;
            if ( sscanf_s( arg.c_str(), "select %d %d", &item, &category ) >= 1 ) {
                if ( !isOpen() ) return "ERR the inventory is closed";
#ifdef BUILD_GOTHIC_2_6_fix
                const int columns = std::max( 1, field( Loc::Offset_InvColumns ) );
#else
                const int columns = 1;
                if ( category > 8 ) return "ERR categories are 0..8";
                if ( category >= 0 ) reinterpret_cast<int( __fastcall* )( void*, void*, int )>(Loc::InventorySwitchToCategory)( inv, nullptr, category );
#endif
                if ( item < 0 || item >= count() ) return std::format( "ERR the list has {} items (0 = first)", count() );
                field( Loc::Offset_InvSelected ) = item;
                field( Loc::Offset_InvTop ) = item / columns * columns;
                return describe();
            }
            return "ERR usage: inventory open|close|state|select N [CATEGORY]";
        }

        // These change the world or load games, so they wait for BetweenFrames, which also writes their answer.
        bool IsBetweenFramesCommand( const std::string& cmd ) { return cmd == "console" || cmd == "npcfocus" || cmd == "takeover" || cmd == "inventory"; }
        struct { std::string id, line, cmd, arg; } g_PendingGameCommand;   // no id = none

        int g_InventoryLayoutFrames = 0;   // > 0: "inventory open" answers once Gothic has drawn (and laid out) the slots

        void RunPendingGameCommand() {
            if ( g_InventoryLayoutFrames > 0 && --g_InventoryLayoutFrames > 0 ) return;
            if ( g_PendingGameCommand.id.empty() || g_InSaveLoad || Engine::GAPI->IsInSavingLoadingState() ) return;
            auto pending = std::exchange( g_PendingGameCommand, {} );
            std::string result = "ERR no player (world not loaded)";
            if ( oCGame::GetGame() && oCGame::GetPlayer() ) {
                g_InSaveLoad = true;   // "load game" and "save game" pump messages
                result = pending.cmd == "console" ? ExecuteConsole( pending.arg ) : pending.cmd == "inventory" ? ExecuteInventory( pending.arg ) : ExecuteNpc( pending.cmd, pending.arg );
                g_InSaveLoad = false;
                if ( pending.cmd == "inventory" && pending.arg == "open" && result.starts_with( "OK" ) ) {
                    g_InventoryLayoutFrames = 3;
                    pending.arg = "state";
                    g_PendingGameCommand = std::move( pending );
                    return;
                }
            }
            Logging::Inf( "Automation: '{}' -> {}", pending.line, result );
            WriteResult( pending.id, result );
        }
#endif

        /** -RENDERDOCLOAD: RenderDoc's 32-bit capture DLL loaded before the graphics device exists, so captures
            can be taken without a launcher ('rdoccapture', 'rdocstatus'). Test tooling only. */
        RENDERDOC_API_1_6_0* g_RenderDoc = nullptr;

        void LoadRenderDoc() {
            if ( !GpuDebug::CommandLineHas( "-RENDERDOCLOAD" ) ) return;
            HMODULE mod = GetModuleHandleA( "renderdoc.dll" );
            if ( !mod ) {
                char pf[MAX_PATH] = {};   // ProgramW6432: the 64-bit Program Files, also from a 32-bit process
                if ( !GetEnvironmentVariableA( "ProgramW6432", pf, MAX_PATH ) ) strcpy_s( pf, "C:/Program Files" );
                mod = LoadLibraryA( ( std::string( pf ) + "/RenderDoc/x86/renderdoc.dll" ).c_str() );
            }
            auto getApi = mod ? reinterpret_cast<pRENDERDOC_GetAPI>( GetProcAddress( mod, "RENDERDOC_GetAPI" ) ) : nullptr;
            if ( !getApi || !getApi( eRENDERDOC_API_Version_1_6_0, reinterpret_cast<void**>( &g_RenderDoc ) ) ) {
                g_RenderDoc = nullptr;
                Logging::Err( "Automation: -RENDERDOCLOAD could not load RenderDoc" );
                return;
            }
            g_RenderDoc->SetCaptureFilePathTemplate( ( g_Dir + "rdoc/capture" ).c_str() );
            g_RenderDoc->MaskOverlayBits( 0, 0 );   // keep the overlay out of screenshots
            Logging::Inf( "Automation: RenderDoc loaded, captures go to {}rdoc", g_Dir );
        }

        std::string RenderDocStatus() {
            if ( !g_RenderDoc ) return "ERR RenderDoc not loaded (-RENDERDOCLOAD)";
            const uint32_t n = g_RenderDoc->GetNumCaptures();
            std::string text = std::format( "OK captures={} capturing={}", n, g_RenderDoc->IsFrameCapturing() );
            if ( n ) {
                char path[1024] = {};
                uint32_t len = sizeof( path );
                if ( g_RenderDoc->GetCapture( n - 1, path, &len, nullptr ) ) {
                    WIN32_FILE_ATTRIBUTE_DATA fa = {};
                    const uint64_t size = GetFileAttributesExA( path, GetFileExInfoStandard, &fa )
                        ? ( uint64_t( fa.nFileSizeHigh ) << 32 ) | fa.nFileSizeLow : 0;
                    text += std::format( " last={} bytes={}", path, size );
                }
            }
            return text;
        }

        std::string Execute( const std::string& cmd, const std::string& arg ) {
            if ( cmd == "frametimes" ) return FrameTimes();
            if ( cmd == "gpumem" ) return GpuMemoryReport::Write( ( g_Dir + "auto_gpumem.txt" ).c_str() );
            if ( cmd == "uploadpeaks" ) return "OK " + UploadPeaks::TakeReport();
            if ( cmd == "rdoccapture" ) {
                if ( !g_RenderDoc ) return "ERR RenderDoc not loaded (-RENDERDOCLOAD)";
                g_RenderDoc->TriggerCapture();
                return "OK";
            }
            if ( cmd == "rdocstatus" ) return RenderDocStatus();
            if ( cmd == "advanced" ) {   // toggles the advanced settings windows (CTRL+F11) without keyboard input
                Engine::GraphicsEngine->OnUIEvent( BaseGraphicsEngine::EUIEvent::UI_ToggleAdvancedSettings );
                return "OK";
            }
            if ( cmd == "skelinst" ) {   // in-launch A/B of the D3D12/Vulkan skinned instancing (-GPUNOSKELINST)
                const int v = arg == "on" ? 1 : arg == "off" ? 0 : arg == "default" ? -1 : -2;
                if ( v == -2 ) return "ERR skelinst on|off|default";
                GpuDebug::SkelInstancingOverride().store( v );
                return "OK";
            }
            if ( cmd == "ssrcopyrows" ) {   // in-launch A/B of the water-only snapshot row limit (-GPUNOSSRCOPYROWS)
                const int v = arg == "on" ? 1 : arg == "off" ? 0 : arg == "default" ? -1 : -2;
                if ( v == -2 ) return "ERR ssrcopyrows on|off|default";
                GpuDebug::SsrCopyRowsOverride().store( v );
                return "OK";
            }
            if ( cmd == "vismatloop" ) {   // in-launch A/B of the resolves' material loop (-GPUNOVISMATLOOP)
                const int v = arg == "on" ? 1 : arg == "off" ? 0 : arg == "default" ? -1 : -2;
                if ( v == -2 ) return "ERR vismatloop on|off|default";
                GpuDebug::VisMatLoopOverride().store( v );
                return "OK";
            }
#ifdef AUTOMATION_HAS_GAME_CALLS
            if ( cmd == "applyini" ) return ApplyRuntimeSettings( arg == "reload" );
            if ( cmd == "reload" ) {
                if ( !Engine::GraphicsEngine ) return "ERR no graphics engine";
                Engine::GraphicsEngine->ReloadShaders();
                return "OK";
            }
            if ( cmd == "halffog" )   // half-resolution height fog ([Debug] HalfResFogOverride)
                return SetFeatureOverride( Engine::GAPI->GetRendererState().RendererSettings.DebugSettings.FeatureSet.HalfResFogOverride, cmd, arg );
            if ( cmd == "reducedsmaa" )   // SMAA capped at the MEDIUM preset ([Debug] ReducedSmaaOverride)
                return SetFeatureOverride( Engine::GAPI->GetRendererState().RendererSettings.DebugSettings.FeatureSet.ReducedSmaaOverride, cmd, arg );
            if ( cmd == "quarterbloom" )   // bloom pyramid from quarter resolution ([Debug] QuarterResBloomOverride)
                return SetFeatureOverride( Engine::GAPI->GetRendererState().RendererSettings.DebugSettings.FeatureSet.QuarterResBloomOverride, cmd, arg );
            if ( cmd == "igpufixes" ) {
                // One step that sets every integrated-GPU switch, so an A/B toggle list never inherits the previous
                // step's state: "igpufixes fog=on smaa=off rows=default" (each on|off|default; missing ones unchanged).
                auto& fs = Engine::GAPI->GetRendererState().RendererSettings.DebugSettings.FeatureSet;
                std::istringstream in( arg );
                std::string tok;
                while ( in >> tok ) {
                    const size_t eq = tok.find( '=' );
                    const std::string key = tok.substr( 0, eq ), val = eq == std::string::npos ? "" : tok.substr( eq + 1 );
                    std::string r;
                    if ( key == "fog" ) r = SetFeatureOverride( fs.HalfResFogOverride, key, val );
                    else if ( key == "smaa" ) r = SetFeatureOverride( fs.ReducedSmaaOverride, key, val );
                    else if ( key == "bloom" ) r = SetFeatureOverride( fs.QuarterResBloomOverride, key, val );
                    else if ( key == "rows" ) {
                        const int v = val == "on" ? 1 : val == "off" ? 0 : val == "default" ? -1 : -2;
                        r = v == -2 ? "ERR rows on|off|default" : "OK";
                        if ( v != -2 ) GpuDebug::SsrCopyRowsOverride().store( v );
                    } else if ( key == "fogedge" ) {   // half-res fog edges: on = nearest neighbour, off = full fog (old)
                        const int v = val == "on" ? 0 : val == "off" ? 1 : val == "default" ? -1 : -2;
                        r = v == -2 ? "ERR fogedge on|off|default" : "OK";
                        if ( v != -2 ) GpuDebug::FogEdgeFullOverride().store( v );
                    } else if ( key == "skyvis" ) {   // fog viewer sky visibility once per frame (on) or per pixel (off)
                        const int v = val == "on" ? 1 : val == "off" ? 0 : val == "default" ? -1 : -2;
                        r = v == -2 ? "ERR skyvis on|off|default" : "OK";
                        if ( v != -2 ) GpuDebug::FogSkyVisOnceOverride().store( v );
                    } else if ( key == "lum" ) {   // auto-exposure reduce from 4x4 blocks (on) or per pixel (off)
                        const int v = val == "on" ? 1 : val == "off" ? 0 : val == "default" ? -1 : -2;
                        r = v == -2 ? "ERR lum on|off|default" : "OK";
                        if ( v != -2 ) GpuDebug::LumReduceBlock4Override().store( v );
                    } else if ( key == "bloomfold" ) {   // bloom added in the tonemap (on) or onto the scene colour (off)
                        const int v = val == "on" ? 1 : val == "off" ? 0 : val == "default" ? -1 : -2;
                        r = v == -2 ? "ERR bloomfold on|off|default" : "OK";
                        if ( v != -2 ) GpuDebug::BloomInTonemapOverride().store( v );
                    } else if ( key == "backdrop" ) {   // skip the transparency backdrop copy without additive draws
                        const int v = val == "on" ? 1 : val == "off" ? 0 : val == "default" ? -1 : -2;
                        r = v == -2 ? "ERR backdrop on|off|default" : "OK";
                        if ( v != -2 ) GpuDebug::TransparencyBackdropSkipOverride().store( v );
                    } else if ( key == "smaaclear" ) {   // clear SMAA's edge/blend targets first (on, old) or not (off)
                        const int v = val == "on" ? 1 : val == "off" ? 0 : val == "default" ? -1 : -2;
                        r = v == -2 ? "ERR smaaclear on|off|default" : "OK";
                        if ( v != -2 ) GpuDebug::SmaaClearOverride().store( v );
                    } else r = "ERR unknown " + key + " (fog, smaa, rows, fogedge, skyvis, lum, bloom, bloomfold, backdrop, smaaclear)";
                    if ( r != "OK" ) return r;
                }
                return "OK";
            }
            if ( cmd == "freecam" || cmd == "campos" || cmd == "lookat" || cmd == "camget" ) return ExecuteCamera( cmd, arg );
            if ( cmd == "pick" ) return ExecutePick( arg );
            if ( cmd == "state" ) return StateText();
#ifdef AUTOMATION_HAS_BEAM
            if ( cmd == "dlgkey" || cmd == "dlgpick" ) return ExecuteDialogKeys( cmd, arg );
            if ( cmd == "loadsave" ) {
                // Lifetime testing: a savegame load while the current world is live (ResetVobs with background
                // extraction still in flight, see -GSTRESSSLOWEXTRACT). Never run from here - this may be the
                // per-frame poll inside zCWorld::Render - but queued for the next WM_AUTOMATION tick, which the
                // message pump serves between frames.
                const int slot = arg.empty() ? -1 : atoi( arg.c_str() );
                if ( slot < 0 ) return "ERR usage: loadsave SLOT";
                if ( !oCGame::GetGame() ) return "ERR no game";
                g_PendingSaveLoad = slot;
                return std::format( "OK queued slot {}", slot );
            }
            if ( cmd == "quicksave" ) {
                // A save the way a quicksave mod does it: REQUESTS backbuffer captures of its own (written to
                // auto_capture_<i>.bmp), then the menu's save, which takes one more for the thumbnail. "frame" (default)
                // runs inside the open frame after the UI, "between" between two frames, "menu" the same after a frame
                // that drew no world, like the save menu.
                // Overwrites the slot: only for test copies of a game folder.
                int slot = -1, requests = 1;
                char when[16] = "frame";
                if ( sscanf_s( arg.c_str(), "%d %d %15s", &slot, &requests, when, static_cast<unsigned>( sizeof( when ) ) ) < 1 || slot < 0 )
                    return "ERR usage: quicksave SLOT [REQUESTS] [frame|between|menu]";
                if ( !oCGame::GetGame() ) return "ERR no game";
                g_QuickSaveRequests = std::clamp( requests, 0, 16 );
                g_QuickSaveAfterMenu = std::string_view( when ) == "menu";
                g_QuickSaveBetweenFrames = g_QuickSaveAfterMenu || std::string_view( when ) == "between";
                g_PendingQuickSave = slot;
                return std::format( "OK queued slot {}", slot );
            }
            if ( cmd == "openmenu" ) {
                // The menu Esc opens (it can't under -GAUTOMATION); "menukey" drives it. With -nomenu it would quit the game,
                // so the parameter name it looks up (nothing else uses that string) is changed first.
                if ( !oCGame::GetGame() ) return "ERR no game";
                PatchAddr( GothicMemoryLocations::CGameManager::MenuNoMenuParm, "-" );
                g_PendingMenu = true;
                return "OK queued";
            }
            if ( cmd == "menukey" ) {
                // A key (DIK code) for the open menu, which doesn't take the synthetic keyboard: the next READS calls of
                // zCInput::GetKey return it. 1 (default) for the menu, 2 for its text field, which reads second.
                int key = 0, reads = 1;
                if ( sscanf_s( arg.c_str(), "%i %d", &key, &reads ) < 1 || key <= 0 || key > 255 || reads < 1 )
                    return "ERR usage: menukey DIK [READS]";
                using GetKeyFn = WORD( __fastcall* )( void*, void*, int, int );
                static GetKeyFn orig = nullptr;
                if ( !orig ) PatchVtable( **reinterpret_cast<void****>(GothicMemoryLocations::GlobalObjects::zCInput),
                    GothicMemoryLocations::zCInput::GetKey_Offset / sizeof( void* ),
                    static_cast<GetKeyFn>([]( void* input, void* edx, int repeat, int delayed ) -> WORD {
                        return g_MenuKeyReads > 0 ? ( --g_MenuKeyReads, g_MenuKey ) : orig( input, edx, repeat, delayed );
                    }), orig );
                g_MenuKey = static_cast<WORD>(key);
                g_MenuKeyReads = reads;
                return "OK";
            }
            if ( cmd == "savegame" ) {
                // Save timing: writes the running game into that slot at the next safe point (as "loadsave").
                // Overwrites the slot: only for test copies of a game folder.
                const int slot = arg.empty() ? -1 : atoi( arg.c_str() );
                if ( slot < 0 ) return "ERR usage: savegame SLOT";
                if ( !oCGame::GetGame() ) return "ERR no game";
                g_PendingSaveWrite = slot;
                return std::format( "OK queued slot {}", slot );
            }
#endif
            if ( cmd == "matlayers" ) {
                // "matlayers reload": re-reads system\GD3D11\Materials\*.json (layered materials) without a restart
                if ( arg != "reload" ) return "ERR usage: matlayers reload";
                return std::format( "OK {} files", MaterialLayers::Reload() );
            }
#ifdef AUTOMATION_HAS_BEAM
            oCNPC* player = oCGame::GetPlayer();
            if ( !player ) return "ERR no player (world not loaded)";
            if ( cmd == "beam" ) {
                zSTRING name( arg.c_str() );
                SetParked( player, false );   // BeamTo moves an awake NPC
                const int ok = reinterpret_cast<int( __fastcall* )(oCNPC*, int, const zSTRING&)>(GothicMemoryLocations::oCNPC::BeamTo)(player, 0, name);
                SetParked( player, true );
                return ok ? "OK" : "ERR waypoint/freepoint/vob not found: " + arg;
            }
            if ( cmd == "park" ) {
                SetParked( player, arg != "off" && arg != "0" );
                return "OK";
            }
            if ( cmd == "script" ) {
#ifdef zCParserSupported
                // Runs a parameterless Daedalus function with SELF, OTHER and HERO set to the player, e.g. to
                // trigger a spell effect a test wants on screen. zCParser::symtab.table at +0x18, and an
                // instance symbol keeps its object in zCPar_Symbol::offset at +0x1C (as Ikarus' MEM_AssignInst).
                zCParser* parser = zCParser::GetParser();
                const int fn = parser ? parser->GetIndex( zSTRING( arg.c_str() ) ) : -1;
                if ( fn < 0 ) return "ERR no such script function: " + arg;
                char** symbols = *reinterpret_cast<char***>( reinterpret_cast<char*>( parser ) + 0x18 );
                for ( const char* inst : { "SELF", "OTHER", "HERO" } ) {
                    const int id = parser->GetIndex( zSTRING( inst ) );
                    if ( id >= 0 && symbols[id] ) *reinterpret_cast<void**>( symbols[id] + 0x1C ) = player;
                }
                parser->CallFunc( fn );
                return "OK";
#else
                return "ERR no script calls on this build";
#endif
            }
#if defined( BUILD_GOTHIC_2_6_fix )
            if ( cmd == "zstartsnow" ) {
                // What the marvin console command "zStartSnow [STRENGTH]" does (Gothic2.exe 0x00636B7F): snow
                // weather on the outdoor sky controller (vtable +0x88 = SetWeatherType), then 0x005EB230 (s, 0.1)
                // sets the rain/snow window to [now - s * 0.1, now + (1 - s) * 0.1] days. ProcessRainFX ramps the
                // effect weight up over the first 20 % of that window and down over the last 20 %, so STRENGTH is
                // really the start position: 0 (the console default) fades in, 0.2..0.8 starts at full strength,
                // 1 means the window has already ended (no snow).
                zCWorld* world = oCGame::GetGame() ? oCGame::GetGame()->_zCSession_world : nullptr;
                zCSkyController_Outdoor* sky = world ? world->GetSkyControllerOutdoor() : nullptr;
                if ( !sky ) return "ERR no outdoor sky controller";
                const float strength = arg.empty() ? 0.0f : static_cast<float>( atof( arg.c_str() ) );
                void** vtbl = *reinterpret_cast<void***>( sky );
                reinterpret_cast<void( __thiscall* )( zCSkyController_Outdoor*, int )>( vtbl[0x88 / 4] )( sky, zTWEATHER_SNOW );
                reinterpret_cast<void( __thiscall* )( zCSkyController_Outdoor*, float, float )>( 0x005EB230 )( sky, strength, 0.1f );
                return std::format( "OK snow {:.2f}", strength );
            }
            if ( cmd == "startrain" ) {
                // Same as zstartsnow with rain weather: with RainAsSnow on, the renderer draws it as snow
                zCWorld* world = oCGame::GetGame() ? oCGame::GetGame()->_zCSession_world : nullptr;
                zCSkyController_Outdoor* sky = world ? world->GetSkyControllerOutdoor() : nullptr;
                if ( !sky ) return "ERR no outdoor sky controller";
                const float strength = arg.empty() ? 0.0f : static_cast<float>( atof( arg.c_str() ) );
                void** vtbl = *reinterpret_cast<void***>( sky );
                reinterpret_cast<void( __thiscall* )( zCSkyController_Outdoor*, int )>( vtbl[0x88 / 4] )( sky, zTWEATHER_RAIN );
                reinterpret_cast<void( __thiscall* )( zCSkyController_Outdoor*, float, float )>( 0x005EB230 )( sky, strength, 0.1f );
                return std::format( "OK rain {:.2f}", strength );
            }
            if ( cmd == "weather" ) {
                zCWorld* world = oCGame::GetGame() ? oCGame::GetGame()->_zCSession_world : nullptr;
                zCSkyController_Outdoor* sky = world ? world->GetSkyControllerOutdoor() : nullptr;
                if ( !sky ) return "ERR no outdoor sky controller";
                const float cover = Engine::GAPI->GetSnowCover();
                return std::format( "OK type={} fx={:.3f} master={:.4f} cover={:.3f} snowfall={:.3f} rainfall={:.3f}",
                    static_cast<int>( sky->GetWeatherType() ), sky->GetRainFXWeight(), sky->GetMasterTime(), cover,
                    Engine::GAPI->GetSnowFall(), Engine::GAPI->GetRainFall() );
            }
#endif
#if defined( BUILD_GOTHIC_1_08k )
            if ( cmd == "startrain" ) {
                // Gothic 1 (1.08k) has no snow weather and no zStartSnow: start the rain window like the G2 snow command
                // does, zCSkyControler_Outdoor::SetRainFXWeight (0x005C1090) with the strength as the window position.
                // With RainAsSnow on, the renderer draws that rain as snow.
                zCWorld* world = oCGame::GetGame() ? oCGame::GetGame()->_zCSession_world : nullptr;
                zCSkyController_Outdoor* sky = world ? world->GetSkyControllerOutdoor() : nullptr;
                if ( !sky ) return "ERR no outdoor sky controller";
                const float strength = arg.empty() ? 0.0f : static_cast<float>( atof( arg.c_str() ) );
                reinterpret_cast<void( __thiscall* )( zCSkyController_Outdoor*, float, float )>( 0x005C1090 )( sky, strength, 0.1f );
                return std::format( "OK rain {:.2f}", strength );
            }
            if ( cmd == "weather" ) {
                zCWorld* world = oCGame::GetGame() ? oCGame::GetGame()->_zCSession_world : nullptr;
                zCSkyController_Outdoor* sky = world ? world->GetSkyControllerOutdoor() : nullptr;
                if ( !sky ) return "ERR no outdoor sky controller";
                return std::format( "OK type={} fx={:.3f} cover={:.3f} snowfall={:.3f} rainfall={:.3f}",
                    static_cast<int>( sky->GetWeatherType() ), sky->GetRainFXWeight(), Engine::GAPI->GetSnowCover(),
                    Engine::GAPI->GetSnowFall(), Engine::GAPI->GetRainFall() );
            }
#endif
            if ( cmd == "pos" ) {
                const XMFLOAT3 p = player->GetPositionWorld();
                return std::format( "OK {:.1f} {:.1f} {:.1f}", p.x, p.y, p.z );
            }
            if ( cmd == "waypoints" ) {
                const std::string list = DumpWaypoints();
                if ( list.empty() ) return "ERR no way-net";
                if ( FILE* f = fopen( (g_Dir + "auto_waypoints.txt").c_str(), "wb" ) ) { fwrite( list.data(), 1, list.size(), f ); fclose( f ); }
                return "OK " + std::to_string( std::count( list.begin(), list.end(), '\n' ) );
            }
#endif
            return "ERR unknown command " + cmd;
#else
            return "ERR automation commands are not supported on this build";
#endif
        }
    }

    namespace {
        HHOOK g_ActivationBlock = nullptr;

        LRESULT CALLBACK ActivationBlockProc( int code, WPARAM wParam, LPARAM lParam ) {
            if ( code == HCBT_ACTIVATE ) return 1;  // nonzero = refuse
            return CallNextHookEx( g_ActivationBlock, code, wParam, lParam );
        }

#ifdef AUTOMATION_HAS_BEAM
        using LoadGameFn = void( __fastcall* )( void* game, void* edx, int slot, const zSTRING& world );
        using ReadSavegameFn = void( __fastcall* )( void* gameMan, void* edx, int slot );
        LoadGameFn g_OrigLoadGame = nullptr;
        int g_LoadSaveSlot = -1;

        // Loads like the menu does: Union patches the call sites inside it, so its load events (and plugin cache resets) fire.
        void ReadSavegame( int slot ) {
            void* gameMan = *reinterpret_cast<void**>(GothicMemoryLocations::CGameManager::Global);
            if ( !gameMan ) { Logging::Err( "Automation: no CGameManager, savegame slot {} not loaded", slot ); return; }
            reinterpret_cast<ReadSavegameFn>(GothicMemoryLocations::CGameManager::Read_Savegame)( gameMan, nullptr, slot );
        }

        /** 32-bit top-down BMP beside auto_cmd.txt */
        void WriteCapture( int index, const byte* pixels, INT2 size ) {
            BITMAPFILEHEADER file = {};
            BITMAPINFOHEADER info = {};
            const DWORD bytes = static_cast<DWORD>( size.x ) * size.y * 4;
            file.bfType = 0x4D42;
            file.bfOffBits = sizeof( file ) + sizeof( info );
            file.bfSize = file.bfOffBits + bytes;
            info.biSize = sizeof( info );
            info.biWidth = size.x;
            info.biHeight = -size.y;
            info.biPlanes = 1;
            info.biBitCount = 32;
            FILE* f = fopen( std::format( "{}auto_capture_{}.bmp", g_Dir, index ).c_str(), "wb" );
            if ( !f ) return;
            fwrite( &file, sizeof( file ), 1, f );
            fwrite( &info, sizeof( info ), 1, f );
            fwrite( pixels, 1, bytes, f );
            fclose( f );
        }

        /** Serves the queued "quicksave"; the caller picked the point in the frame. */
        void RunQuickSave() {
            void* gameMan = *reinterpret_cast<void**>(GothicMemoryLocations::CGameManager::Global);
            if ( g_PendingQuickSave < 0 || g_InSaveLoad || !gameMan || !oCGame::GetGame() || Engine::GAPI->IsInSavingLoadingState() ) return;
            const int slot = g_PendingQuickSave;
            g_PendingQuickSave = -1;
            g_InSaveLoad = true;
            if ( g_QuickSaveAfterMenu ) {
                Engine::GraphicsEngine->OnBeginFrame();
                Engine::GraphicsEngine->OnEndFrame();
            }
            for ( int i = 0; i < g_QuickSaveRequests; ++i ) {
                byte* pixels = nullptr;
                INT2 size( 0, 0 );
                int pixelSize = 4;
                Engine::GraphicsEngine->CaptureWorldImage( false, &pixels, size, pixelSize );
                if ( pixels ) WriteCapture( i, pixels, size );
                else Logging::Wrn( "Automation: quicksave capture {} failed", i );
                delete[] pixels;
            }
            reinterpret_cast<ReadSavegameFn>(GothicMemoryLocations::CGameManager::Write_Savegame)( gameMan, nullptr, slot );
            g_InSaveLoad = false;
            Logging::Inf( "Automation: savegame slot {} written (quicksave)", slot );
        }

        void __fastcall HookedLoadGame( void* game, void* edx, int slot, const zSTRING& world ) {
            const int load = g_LoadSaveSlot;
            g_LoadSaveSlot = -1;  // once: later loads (a level change, a load from the menu) are the game's own
            if ( load < 0 ) return g_OrigLoadGame( game, edx, slot, world );
            Logging::Inf( "Automation: loading savegame slot {} instead of the new game (slot {}, world '{}')", load, slot, world.ToChar() );
            ReadSavegame( load );
        }
#endif
    }

    /** Prefixes the game window title with "[<GD3D11_AUTOMATION_TITLE>]" so a glance shows which job runs it.
        Re-checked about once a second: the driver may extend the label (current step), as long as it keeps the prefix. */
    static void UpdateWindowTitle() {
        static const std::wstring label = [] {
            wchar_t buf[256] = {};
            const DWORD n = GetEnvironmentVariableW( L"GD3D11_AUTOMATION_TITLE", buf, _countof( buf ) );
            return n && n < _countof( buf ) ? L"[" + std::wstring( buf, n ) : std::wstring();
        }();
        const HWND hwnd = Engine::GAPI ? Engine::GAPI->GetOutputWindow() : nullptr;
        if ( label.empty() || !hwnd ) return;
        wchar_t title[512] = {};
        const int len = GetWindowTextW( hwnd, title, _countof( title ) );
        if ( std::wstring_view( title, len ).starts_with( label ) ) return;
        SetWindowTextW( hwnd, (label + L"] " + std::wstring( title, len )).c_str() );
    }

    void Tick( bool force ) {
        if ( !g_Keys ) return;
        if ( !force ) {
            static LARGE_INTEGER s_freq = {};
            if ( !s_freq.QuadPart ) QueryPerformanceFrequency( &s_freq );
            LARGE_INTEGER now;
            QueryPerformanceCounter( &now );
            if ( g_LastFrameQpc.QuadPart && g_FrameMs.size() < 1000000 )
                g_FrameMs.push_back( static_cast<float>( 1000.0 * ( now.QuadPart - g_LastFrameQpc.QuadPart ) / s_freq.QuadPart ) );
            g_LastFrameQpc = now;
        }
#ifdef AUTOMATION_HAS_BEAM
        if ( oCNPC* player = oCGame::GetPlayer() ) MakeImmortal( player );   // a dead hero leaves the camera on the ground
#endif
#ifdef AUTOMATION_HAS_GAME_CALLS
        if ( !force ) LogStateEvents();
#endif
#ifdef AUTOMATION_HAS_BEAM
        // A queued "loadsave": only from the message pump (force), outside any world render, not while Gothic is
        // already loading or saving, and never nested (the load pumps messages itself).
        if ( force && g_PendingSaveLoad >= 0 && !g_InSaveLoad && g_WorldRenderDepth == 0
            && oCGame::GetGame() && !Engine::GAPI->IsInSavingLoadingState() ) {
            const int slot = g_PendingSaveLoad;
            g_PendingSaveLoad = -1;
            g_InSaveLoad = true;
            Logging::Inf( "Automation: loading savegame slot {} (loadsave)", slot );
            ReadSavegame( slot );
            g_InSaveLoad = false;
            Logging::Inf( "Automation: savegame slot {} loaded (loadsave)", slot );
        }
        if ( force && g_QuickSaveBetweenFrames && g_WorldRenderDepth == 0 ) RunQuickSave();
        // A queued "savegame": same safe point. Times the write (with -GLOADPROFILE also its call stacks).
        if ( force && g_PendingSaveWrite >= 0 && !g_InSaveLoad && g_WorldRenderDepth == 0
            && oCGame::GetGame() && !Engine::GAPI->IsInSavingLoadingState() ) {
            const int slot = g_PendingSaveWrite;
            g_PendingSaveWrite = -1;
            g_InSaveLoad = true;
            LoadProfiler::BeginLoad( slot );
            LARGE_INTEGER freq, t0, t1;
            QueryPerformanceFrequency( &freq );
            QueryPerformanceCounter( &t0 );
            reinterpret_cast<void( __fastcall* )( void*, void*, int, int )>( GothicMemoryLocations::oCGame::WriteSavegame )(
                oCGame::GetGame(), nullptr, slot, 1 );
            QueryPerformanceCounter( &t1 );
            LoadProfiler::EndLoad();
            g_InSaveLoad = false;
            Logging::Inf( "Automation: savegame slot {} written in {:.1f} ms", slot,
                1000.0 * ( t1.QuadPart - t0.QuadPart ) / freq.QuadPart );
        }
#endif
        static unsigned frame = 0;
        if ( !force && (++frame & 63) == 0 ) UpdateWindowTitle();
        if ( !force && (frame & 7) != 0 ) return;  // poll about every 8th frame
        const std::string path = g_Dir + "auto_cmd.txt";
        FILE* f = fopen( path.c_str(), "rb" );
        if ( !f ) return;
        char buf[512] = {};
        const size_t n = fread( buf, 1, sizeof( buf ) - 1, f );
        fclose( f );
        DeleteFileA( path.c_str() );
        std::string line( buf, n );
        while ( !line.empty() && (line.back() == '\n' || line.back() == '\r') ) line.pop_back();
        const size_t a = line.find( ' ' );
        if ( a == std::string::npos ) return;
        const size_t b = line.find( ' ', a + 1 );
        const std::string id = line.substr( 0, a );
        const std::string cmd = line.substr( a + 1, b == std::string::npos ? std::string::npos : b - a - 1 );
        const std::string arg = b == std::string::npos ? std::string() : line.substr( b + 1 );
#ifdef AUTOMATION_HAS_BEAM
        if ( IsBetweenFramesCommand( cmd ) ) {
            g_PendingGameCommand = { id, line, cmd, arg };
            return;
        }
#endif
        const std::string result = Execute( cmd, arg );
        Logging::Inf( "Automation: '{}' -> {}", line, result );
        WriteResult( id, result );
    }

    void Init() {
#ifndef BUILD_SPACER
        if ( !IsActive() ) return;
        Logging::Inf( "Automation: Init, cmdline '{}'", GetCommandLineA() );

        // File-backed so the driver needs no shared object namespace: <exe dir>/auto_keys.bin, 256 bytes.
        char path[MAX_PATH];
        GetModuleFileNameA( nullptr, path, MAX_PATH );
        *strrchr( path, '\\' ) = 0;
        g_Dir = std::string( path ) + "\\";
        DeleteFileA( (g_Dir + "auto_events.txt").c_str() );  // events of this run only
        strcat_s( path, "\\auto_keys.bin" );
        HANDLE file = CreateFileA( path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr );
        if ( file == INVALID_HANDLE_VALUE ) { Logging::Err( "Automation: cannot open {} ({})", path, GetLastError() ); return; }
        HANDLE map = CreateFileMappingA( file, nullptr, PAGE_READWRITE, 0, 256, nullptr );
        if ( !map ) { Logging::Err( "Automation: CreateFileMapping failed ({})", GetLastError() ); return; }
        g_Keys = static_cast<volatile BYTE*>(MapViewOfFile( map, FILE_MAP_ALL_ACCESS, 0, 0, 256 ));
        if ( !g_Keys ) { Logging::Err( "Automation: MapViewOfFile failed ({})", GetLastError() ); return; }
        memset( const_cast<BYTE*>(g_Keys), 0, 256 );
        const_cast<BYTE*>(g_Keys)[0] = 0xA5;  // handshake for the driver; DIK 0 is unused
        Logging::Inf( "Automation: key block ready" );
        LoadRenderDoc();   // before CreateGraphicsEngine makes the device

        // The keyboard device is created by the game after our DLL loads; wait for it, then patch its (class-shared) vtable.
        std::thread( [] {
            auto device = []( unsigned int global ) { return *reinterpret_cast<IDirectInputDevice7A**>(global); };
            for ( int tries = 0; tries < 600; tries++ ) {
                Sleep( 100 );
                IDirectInputDevice7A* keyboard = device( GothicMemoryLocations::GlobalObjects::DInput7DeviceKeyboard );
                if ( !keyboard ) continue;
                void** vtable = *reinterpret_cast<void***>(keyboard);
                PatchVtable( vtable, VtAcquire, &HookedAcquire, g_OrigAcquire );
                PatchVtable( vtable, VtUnacquire, &HookedUnacquire, g_OrigUnacquire );
                PatchVtable( vtable, VtGetDeviceState, &HookedGetDeviceState, g_OrigState );
                PatchVtable( vtable, VtGetDeviceData, &HookedGetDeviceData, g_OrigData );
                // Let go of the real devices in case Gothic acquired them before the hooks (an exclusive mouse).
                g_OrigUnacquire( keyboard );
                if ( IDirectInputDevice7A* mouse = device( GothicMemoryLocations::GlobalObjects::DInput7DeviceMouse ) ) g_OrigUnacquire( mouse );
                Logging::Inf( "Automation: DirectInput keyboard and mouse replaced (no real input)" );
                return;
            }
            Logging::Err( "Automation: keyboard device never appeared" );
        } ).detach();
#endif
    }

    bool IsActive() {
#if defined( BUILD_SPACER ) || defined( BUILD_SPACER_NET )
        return false;
#else
        static const bool active = [] {
            std::string cmd = GetCommandLineA();
            for ( auto& c : cmd ) c = static_cast<char>(toupper( static_cast<unsigned char>(c) ));
            return cmd.find( "-GAUTOMATION" ) != std::string::npos;
        }();
        return active;
#endif
    }

    bool SkipVideos() {
        if ( !IsActive() ) return false;
        static const bool skip = [] {
            std::string cmd = GetCommandLineA();
            for ( auto& c : cmd ) c = static_cast<char>(toupper( static_cast<unsigned char>(c) ));
            return cmd.find( "-GAUTOMATIONVIDEOS" ) == std::string::npos;
        }();
        return skip;
    }

    static decltype(&CreateFileMappingA) g_OrigCreateFileMappingA = CreateFileMappingA;

    /** Gothic's WinMain exits with code 1 when its "Lock_<game>" mapping already exists (another Gothic runs, any folder).
        Automation runs get a per-process name so several test instances can run at once. */
    static HANDLE WINAPI HookedCreateFileMappingA( HANDLE file, LPSECURITY_ATTRIBUTES sa, DWORD protect, DWORD sizeHigh,
                                                   DWORD sizeLow, LPCSTR name ) {
        if ( name && strncmp( name, "Lock_", 5 ) == 0 ) {
            const std::string unique = std::format( "{}_{}", name, GetCurrentProcessId() );
            Logging::Inf( "Automation: single-instance lock '{}' renamed to '{}'", name, unique );
            return g_OrigCreateFileMappingA( file, sa, protect, sizeHigh, sizeLow, unique.c_str() );
        }
        return g_OrigCreateFileMappingA( file, sa, protect, sizeHigh, sizeLow, name );
    }

    void InstallEarly() {
        if ( !IsActive() ) return;
        DetourAttachTyped( &g_OrigCreateFileMappingA, HookedCreateFileMappingA );
        // Every window of this (Gothic's main) thread is refused activation, from its splash on: the game never
        // takes the foreground or keyboard focus, whatever Gothic, the engine or a click on it asks for.
        // -GAUTOMATIONFG (attended runs only: the game takes the foreground) leaves activation alone: Gothic opens
        // its inventory, status, log and game menu only while it is the active app, keys still come from the block.
        std::string upper = GetCommandLineA();
        for ( auto& c : upper ) c = static_cast<char>(toupper( static_cast<unsigned char>(c) ));
        if ( upper.find( "-GAUTOMATIONFG" ) == std::string::npos ) {
            g_ActivationBlock = SetWindowsHookExA( WH_CBT, ActivationBlockProc, nullptr, GetCurrentThreadId() );
            if ( !g_ActivationBlock ) Logging::Err( "Automation: activation block failed ({})", GetLastError() );
        } else {
            Logging::Wrn( "Automation: -GAUTOMATIONFG, the game window may take the foreground" );
        }
#ifdef AUTOMATION_HAS_BEAM
        // -GLOADSAVE:<slot>: the start of the new game that -nomenu begins loads that savegame instead.
        std::string cmd = GetCommandLineA();
        for ( auto& c : cmd ) c = static_cast<char>(toupper( static_cast<unsigned char>(c) ));
        const size_t at = cmd.find( "-GLOADSAVE:" );
        if ( at != std::string::npos ) {
            g_LoadSaveSlot = atoi( cmd.c_str() + at + strlen( "-GLOADSAVE:" ) );
            g_OrigLoadGame = reinterpret_cast<LoadGameFn>(GothicMemoryLocations::oCGame::LoadGame);
            DetourAttachTyped( &g_OrigLoadGame, HookedLoadGame );
        }
#endif
    }

    void BetweenFrames() {
#ifdef AUTOMATION_HAS_BEAM
        RunPendingGameCommand();
        if ( !g_PendingMenu || g_InSaveLoad || !oCGame::GetPlayer() || Engine::GAPI->IsInSavingLoadingState() ) return;
        g_PendingMenu = false;
        void* gameMan = *reinterpret_cast<void**>(GothicMemoryLocations::CGameManager::Global);
        Logging::Inf( "Automation: opening the in-game menu, {} world draws so far", Engine::GraphicsEngine->GetWorldDraws() );
        reinterpret_cast<void( __fastcall* )( void*, void*, int )>(GothicMemoryLocations::CGameManager::Menu)( gameMan, nullptr, 1 );
        Logging::Inf( "Automation: the in-game menu closed, {} world draws so far", Engine::GraphicsEngine->GetWorldDraws() );
#endif
    }

    void BeforeEndFrame() {
#ifdef AUTOMATION_HAS_BEAM
        if ( g_PendingQuickSave >= 0 && !g_QuickSaveBetweenFrames ) RunQuickSave();
#endif
    }

    WorldRenderScope::WorldRenderScope() { ++g_WorldRenderDepth; }
    WorldRenderScope::~WorldRenderScope() { --g_WorldRenderDepth; }

    bool FilterWindowMessage( unsigned msg, long& result ) {
        switch ( msg ) {
        case WM_MOUSEACTIVATE:
            result = MA_NOACTIVATE;  // a click on the window doesn't bring it forward or take focus
            return true;
        default:
            return false;
        }
    }
}
