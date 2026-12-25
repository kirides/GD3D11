#include "AutomationInput.h"

#include <shlwapi.h>
#include <algorithm>
#include <format>
#include <sstream>
#include "GothicMemoryLocations.h"
#include "Engine.h"
#include "BspPortalCuller.h"
#include "GothicAPI.h"
#include "BaseGraphicsEngine.h"
#include "RHI/GpuDebug.h"
#include "D3D12Engine/D3D12ShaderBackend.h"
#include "D3D12Engine/UploadPeaks.h"
#include "D3D12Engine/GpuMemoryReport.h"
#include "RenderHost/RenderHostClient.h"
#include "vendor/renderdoc_app.h"
#include "ImGuiSettingsWindow.h"
#include "ImGuiShim.h"
#include "oCGame.h"
#include "zCWorld.h"
#include "zCSkyController_Outdoor.h"
#include "zCMaterial.h"
#include "MaterialLayers.h"
#include "LoadProfiler.h"
#include "../GothicAutomation/GothicAutomation.h"

extern "C" IMAGE_DOS_HEADER __ImageBase;   // this DLL

namespace AutomationInput {
    namespace {
        // Runtime settings come from a separate ini (never UserSettings.ini) and are never saved.
        constexpr const char* kRuntimeSettingsIni = "system\\GD3D11\\auto_settings.ini";  // relative to the game's cwd

        PFN_GothicAutomation_Tick g_Tick = nullptr;   // null = no automation run
        std::string g_Dir;                            // the exe's folder: all auto_* files are there

        int g_PendingQuickSave = -1;          // "quicksave N ...": slot to write with thumbnail, -1 = none
        int g_QuickSaveRequests = 0;          // backbuffer captures requested before that save, as mods do
        bool g_QuickSaveBetweenFrames = false;
        bool g_QuickSaveAfterMenu = false;    // between frames, after a frame without a world

        bool HasArg( const char* name ) {
            std::string cmd = GetCommandLineA();
            for ( auto& c : cmd ) c = static_cast<char>(toupper( static_cast<unsigned char>(c) ));
            return cmd.find( name ) != std::string::npos;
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
#if defined( BUILD_GOTHIC_2_6_fix ) && !defined( BUILD_SPACER_NET ) || defined( BUILD_GOTHIC_1_08k ) && !defined( BUILD_1_12F )
            void* gameMan = *reinterpret_cast<void**>(GothicMemoryLocations::CGameManager::Global);
            if ( g_PendingQuickSave < 0 || !gameMan || !oCGame::GetGame() || Engine::GAPI->IsInSavingLoadingState() ) return;
            const int slot = std::exchange( g_PendingQuickSave, -1 );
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
            reinterpret_cast<void( __fastcall* )( void*, void*, int )>(GothicMemoryLocations::CGameManager::Write_Savegame)( gameMan, nullptr, slot );
            Logging::Inf( "Automation: savegame slot {} written (quicksave)", slot );
#endif
        }

        /** The steps only this renderer has; an empty answer = not ours, GothicAutomation.dll handles it. */
        std::string Execute( const std::string& cmd, const std::string& arg ) {
            if ( cmd == "gpumem" ) {
                const std::string path = g_Dir + "auto_gpumem.txt";
                return RenderHostClient::Requested() ? RenderHostClient::MemoryReport( path.c_str() ) : GpuMemoryReport::Write( path.c_str() );
            }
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
            if ( cmd == "gbvplant" ) {   // -GBVSELFTEST's error once more
                if ( !GpuDebug::GbvSelfTest() ) return "ERR needs -GBVSELFTEST";
                GpuDebug::GbvPlantError().store( true );
                return "OK";
            }
            if ( cmd == "gbvskip" ) {   // a new -GBVSKIP list; the run must have started with one
                if ( arg.empty() || GpuDebug::D3D12GbvSkips().empty() ) return "ERR gbvskip a,b (needs -GBVSKIP)";
                GpuDebug::PendingGbvSkips() = arg;
                return "OK";
            }
            if ( cmd == "nowater" ) {   // -GPUNOWATER at runtime
                if ( arg != "on" && arg != "off" ) return "ERR nowater on|off";
                GpuDebug::NoWater().store( arg == "on" );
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
            if ( cmd == "applyini" ) return ApplyRuntimeSettings( arg == "reload" );
            if ( cmd == "reload" ) {
                if ( !Engine::GraphicsEngine ) return "ERR no graphics engine";
                Engine::GraphicsEngine->ReloadShaders();
                return "OK";
            }
            if ( cmd == "resize" ) {   // resize W H: a new output resolution, as the settings window applies it
                INT2 size = {};
                if ( !Engine::GraphicsEngine || sscanf_s( arg.c_str(), "%d %d", &size.x, &size.y ) != 2 ) return "ERR resize W H";
                Engine::GraphicsEngine->TriggerResize( size );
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
            if ( cmd == "pick" ) return ExecutePick( arg );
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
            if ( cmd == "matlayers" ) {
                // "matlayers reload": re-reads system\\GD3D11\\Materials\\*.json (layered materials) without a restart
                if ( arg != "reload" ) return "ERR usage: matlayers reload";
                return std::format( "OK {} files", MaterialLayers::Reload() );
            }
            if ( cmd == "weather" ) {
                zCWorld* world = oCGame::GetGame() ? oCGame::GetGame()->_zCSession_world : nullptr;
                zCSkyController_Outdoor* sky = world ? world->GetSkyControllerOutdoor() : nullptr;
                if ( !sky ) return "ERR no outdoor sky controller";
                return std::format( "OK type={} fx={:.3f} master={:.4f} cover={:.3f} snowfall={:.3f} rainfall={:.3f}",
                    static_cast<int>( sky->GetWeatherType() ), sky->GetRainFXWeight(), sky->GetMasterTime(), Engine::GAPI->GetSnowCover(),
                    Engine::GAPI->GetSnowFall(), Engine::GAPI->GetRainFall() );
            }
            if ( ( cmd == "freecam" || cmd == "campos" || cmd == "lookat" ) && Engine::ImGuiHandle && Engine::ImGuiHandle->GetIsEditorVisible() )
                return "ERR close the editor panel first";
            return {};
        }

        int __cdecl OnStep( void*, const char* command, const char* args, char* answer, unsigned answerSize ) {
            const std::string result = Execute( command, args );
            if ( result.empty() ) return 0;
            strncpy_s( answer, answerSize, result.c_str(), _TRUNCATE );
            return 1;
        }

        /** indoors: camera and player are in a room; compiling: shaders or pipelines are built in the background, effects
            that wait for them are missing; worlds: world draws so far. */
        void __cdecl OnState( void*, int changeLog, char* fields, unsigned fieldsSize ) {
            const int indoors = Engine::GAPI->GetPortalCuller().IsViewerIndoors() ? 1 : 0;
            const int compiling = D3D12ShaderBackend::GetPrecompileStatus().Active || D3D12ShaderBackend::GetPipelineBuildStatus().Active
                || Engine::GraphicsEngine->IsBuildingPipelines() ? 1 : 0;
            if ( changeLog ) sprintf_s( fields, fieldsSize, "indoors=%d compiling=%d", indoors, compiling );
            else sprintf_s( fields, fieldsSize, "indoors=%d compiling=%d worlds=%u", indoors, compiling, Engine::GraphicsEngine->GetWorldDraws() );
        }

        int __cdecl OnEvent( void*, int event, int value ) {
            switch ( event ) {
            case GOTHIC_AUTOMATION_EVENT_INPUT: Engine::GAPI->SetEnableGothicInput( value != 0 ); return 1;
            case GOTHIC_AUTOMATION_EVENT_CAMERA: Engine::GAPI->SetViewTransformXM( Engine::GAPI->GetViewMatrixXM() ); return 1;
            case GOTHIC_AUTOMATION_EVENT_SAVING: LoadProfiler::BeginLoad( value ); return 1;
            case GOTHIC_AUTOMATION_EVENT_SAVED: LoadProfiler::EndLoad(); return 1;
            default: return 0;
            }
        }

        void __cdecl OnLog( void*, int level, const char* message ) {
            if ( level >= 2 ) Logging::Err( "Automation: {}", message );
            else if ( level == 1 ) Logging::Wrn( "Automation: {}", message );
            else Logging::Inf( "Automation: {}", message );
        }

        /** The copy that is already loaded (Union's), else from our own folder, else beside the exe. */
        HMODULE LoadPlugin() {
            if ( HMODULE loaded = GetModuleHandleW( L"GothicAutomation.dll" ) ) return loaded;
            for ( HMODULE base : { reinterpret_cast<HMODULE>( &__ImageBase ), static_cast<HMODULE>( nullptr ) } ) {
                wchar_t path[MAX_PATH] = {};
                const DWORD n = GetModuleFileNameW( base, path, MAX_PATH );
                if ( !n || n >= MAX_PATH ) continue;
                PathRemoveFileSpecW( path );
                if ( !PathAppendW( path, L"GothicAutomation.dll" ) ) continue;
                if ( HMODULE loaded = LoadLibraryW( path ) ) return loaded;
            }
            return nullptr;
        }
    }

    void InstallEarly() {
        if ( !IsActive() ) return;
        const GothicAutomationClient client = { sizeof( client ), GOTHIC_AUTOMATION_RENDERER, "GD3D11", nullptr, OnStep, OnState, OnEvent, OnLog };
        const HMODULE plugin = LoadPlugin();
        const auto registerClient = plugin ? reinterpret_cast<PFN_GothicAutomation_Register>( GetProcAddress( plugin, "GothicAutomation_Register" ) ) : nullptr;
        if ( registerClient && registerClient( &client ) ) {
            g_Tick = reinterpret_cast<PFN_GothicAutomation_Tick>( GetProcAddress( plugin, "GothicAutomation_Tick" ) );
            return;
        }
        // Without it the game would take the foreground and the keyboard, which a background run must never do.
        Logging::Err( "Automation: GothicAutomation.dll is {}, stopping this -GAUTOMATION run", plugin ? "not usable (other version or unknown game exe)" : "missing" );
        Logging::Shutdown();   // writes the queued lines
        TerminateProcess( GetCurrentProcess(), 3 );
    }

    void Init() {
        if ( !g_Tick ) return;
        char path[MAX_PATH] = {};
        GetModuleFileNameA( nullptr, path, MAX_PATH );
        g_Dir.assign( path, strrchr( path, '\\' ) + 1 );
        LoadRenderDoc();   // before CreateGraphicsEngine makes the device
    }

    void Tick( bool force ) {
        if ( g_Tick ) g_Tick( force ? GOTHIC_AUTOMATION_TICK_MESSAGE : GOTHIC_AUTOMATION_TICK_FRAME );
    }

    void BetweenFrames() {
        if ( !g_Tick ) return;
        if ( g_QuickSaveBetweenFrames ) RunQuickSave();
        g_Tick( GOTHIC_AUTOMATION_TICK_BETWEEN_FRAMES );
    }

    void BeforeEndFrame() {
        if ( g_PendingQuickSave >= 0 && !g_QuickSaveBetweenFrames ) RunQuickSave();
    }

    bool IsActive() {
#if defined( BUILD_SPACER ) || defined( BUILD_SPACER_NET )
        return false;
#else
        static const bool active = HasArg( "-GAUTOMATION" );
        return active;
#endif
    }

    bool SkipVideos() {
        static const bool skip = IsActive() && !HasArg( "-GAUTOMATIONVIDEOS" );
        return skip;
    }

    bool FilterWindowMessage( unsigned msg, long& result ) {
        // The real cursor is elsewhere, so each posted mouse move is followed by a "left the window", which would undo it
        if ( msg == WM_MOUSELEAVE ) { result = 0; return true; }
        if ( msg != WM_MOUSEACTIVATE ) return false;
        result = MA_NOACTIVATE;  // a click on the window doesn't bring it forward or take focus
        return true;
    }
}
