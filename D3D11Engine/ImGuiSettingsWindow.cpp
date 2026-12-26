#include "ImGuiSettingsWindow.h"
#include "ImGuiShim.h"
#include "ImGuiWidgets.h"

#include "Engine.h"
#include "GothicAPI.h"
#include "BaseGraphicsEngine.h"
#include "ConstantBufferStructs.h"
#include "InventoryRenderer.h"
#include "Toolbox.h"
#include "AddressSpace.h"
#include "DriverCache.h"
#include "RHI/Rhi.h"

#include <shellapi.h>
#include <bit>
#include <sstream>

#if defined(BUILD_GOTHIC_1_CLASSIC)
extern bool haveWindAnimations;
#endif

namespace {
    /** Width of the label column every row starts with. */
    constexpr float LabelWidth = 250.0f;

    /** Draws a row's label and leaves the next item stretched across the rest of the width. */
    void Label( const char* label, const char* tooltip ) {
        ImText( label, ImVec2( LabelWidth, 0 ) );
        if ( tooltip ) {
            ImGui::SetItemTooltip( "%s", tooltip );
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth( -FLT_MIN );
    }

    /** True while the mouse is over the group that just ended - i.e. over the whole row, label
        included. NoPopupHierarchy is what keeps a row *behind* an open combo popup from claiming the
        hover (and overriding the entry the popup hinted) - without it ImGui counts the popup as a
        child of this window, and IsMouseHoveringRect knows nothing about what is drawn on top. */
    bool RowHovered() {
        return ImGui::IsWindowHovered( ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_NoPopupHierarchy )
            && ImGui::IsMouseHoveringRect( ImGui::GetItemRectMin(), ImGui::GetItemRectMax() );
    }

    /** Label + combo. Pointing at the row pins the selected entry's preview; pointing at an entry of
        the open list pins that one (see Internal::ImComboBox). */
    template <typename T, size_t N>
    void ComboRow( const char* label, const char* id, const ListItem<T>( &items )[N],
        T* storage, const char* tooltip = nullptr, const std::move_only_function<void() const>& changed = {} ) {
        ImGui::BeginGroup();
        Label( label, tooltip );
        if ( ImComboBox( id, items, storage, changed ) ) {
            ImGui::EndCombo();
        }
        ImGui::EndGroup();

        if ( RowHovered() ) {
            if ( const ListItem<T>* selected = FindListItem( items, N, *storage ) ) {
                ImPreview::Hint( PreviewNameOf( *selected ), std::string( label ) + ": " + selected->label );
            }
        }
    }

    /** Label + checkbox. `preview` names a "<preview>_On" / "<preview>_Off" image pair. */
    bool CheckRow( const char* label, bool* value, const char* tooltip = nullptr, const char* preview = nullptr ) {
        ImGui::BeginGroup();
        ImText( label, ImVec2( LabelWidth, 0 ) );
        if ( tooltip ) {
            ImGui::SetItemTooltip( "%s", tooltip );
        }
        ImGui::SameLine();
        ImGui::PushID( label );
        const bool changed = ImGui::Checkbox( "##Value", value );
        ImGui::PopID();
        ImGui::EndGroup();

        if ( preview && RowHovered() ) {
            ImPreview::Hint( ImPreview::NameOfToggle( preview, *value ),
                std::string( label ) + ( *value ? ": on" : ": off" ) );
        }
        return changed;
    }

    bool SliderIntRow( const char* label, const char* id, int* value, int min, int max,
        const char* format = "%d", const char* tooltip = nullptr ) {
        Label( label, tooltip );
        return ImGui::SliderInt( id, value, min, max, format, ImGuiSliderFlags_::ImGuiSliderFlags_AlwaysClamp );
    }

    bool SliderFloatRow( const char* label, const char* id, float* value, float min, float max,
        const char* format = "%.2f", const char* tooltip = nullptr ) {
        Label( label, tooltip );
        return ImGui::SliderFloat( id, value, min, max, format, ImGuiSliderFlags_::ImGuiSliderFlags_AlwaysClamp );
    }

    /** A draw distance, edited in meters but stored in Gothic units (100 = 1m). */
    void DistanceRow( const char* label, const char* id, float* value, float min, float max,
        const char* tooltip = nullptr ) {
        float meters = *value / 100.0f;
        if ( SliderFloatRow( label, id, &meters, min, max, "%.0f m", tooltip ) ) {
            *value = meters * 100.0f;
        }
    }

    bool IsD3D12() {
        // The modern renderer (D3D12 or Vulkan). Ask the ENGINE, not settings.GraphicsAPI - that one is the
        // REQUESTED api, which a failed init falls back from without a restart.
        return Engine::IsModernBackend();
    }

    /** Spells out what the device reported, so an "Auto" row isn't a mystery. */
    std::string DeviceTooltip( const char* text, bool supported ) {
        return std::string( text ) + "\n\nAuto follows the device, which reports this as "
            + ( supported ? "supported." : "unsupported." );
    }

    void ReloadD3D11Shaders( ShaderCategory category ) {
        if ( Engine::GraphicsEngine->GetBackendAPI() == EGraphicsEngineBackend::D3D11 ) {
            Engine::GraphicsEngine->ReloadShaders( category );
        }
    }
}

void ImGuiSettings::FixupSettings( GothicRendererSettings& s ) {
    // AA_FSR and a temporal upscaler (FSR 2/3, DLSS) only come as a pair; the AA mode wins a conflict.
    const bool temporalUpscaler = GothicRendererSettings::IsTemporalUpscaler( s.Upscaler );
    if ( s.AntiAliasingMode == GothicRendererSettings::E_AntiAliasingMode::AA_FSR && !temporalUpscaler ) {
        s.Upscaler = GothicRendererSettings::E_Upscaler::UPSCALER_FSR_3;
    }
    if ( s.AntiAliasingMode != GothicRendererSettings::E_AntiAliasingMode::AA_FSR && temporalUpscaler ) {
        s.Upscaler = GothicRendererSettings::E_Upscaler::UPSCALER_FSR_1;
    }
    if ( s.ResolutionScalePercent > 100 && s.AntiAliasingMode == GothicRendererSettings::E_AntiAliasingMode::AA_FSR ) {
        // switch to regular TAA if upsampled
        s.AntiAliasingMode = GothicRendererSettings::AA_TAA;
    }

    // MSAA (Forward+, which D3D12/Vulkan always are) and TAA/FSR are mutually exclusive: both do their own edge/temporal
    // resolve and combining them adds no value while doubling the resolve complexity.
    if ( s.MSAASamples > 1 && ( s.AntiAliasingMode == GothicRendererSettings::E_AntiAliasingMode::AA_TAA
        || s.AntiAliasingMode == GothicRendererSettings::E_AntiAliasingMode::AA_FSR ) ) {
        s.AntiAliasingMode = GothicRendererSettings::E_AntiAliasingMode::AA_NONE;
    }
    if ( s.RendererMode != GothicRendererSettings::E_RendererMode::RM_ForwardPlus && !IsD3D12() ) {
        s.MSAASamples = 1;
    }
}

namespace {

constexpr const char* kNvidiaFiles =
    "Download the latest streamline-sdk zip (not aarch64 or arm64ec) from\n"
    "github.com/NVIDIA-RTX/Streamline/releases and copy these files from its bin\\x64 folder\n"
    "(not from bin\\x64\\development) to System\\GD3D11\\RenderHost\\DLSS, then restart the game:\n"
    "DLSS: sl.interposer.dll, sl.common.dll, sl.dlss.dll, nvngx_dlss.dll\n"
    "NVIDIA Reflex: also sl.reflex.dll, sl.pcl.dll\n"
    "DLSS frame generation: also sl.dlss_g.dll, nvngx_dlssg.dll";

/** One line on why DLSS is not there; null when it is, or without the 64-bit renderer. */
const char* DlssHint( Rhi::DlssState state ) {
    switch ( state ) {
    case Rhi::DlssState::NoRtxCard:    return "DLSS: needs an NVIDIA RTX graphics card.";
    case Rhi::DlssState::FilesMissing: return "DLSS: NVIDIA's files are missing (point here for how to add them).";
    case Rhi::DlssState::NotSigned:    return "DLSS: a file has no valid NVIDIA signature and was not loaded (point here).";
    case Rhi::DlssState::DriverTooOld: return "DLSS: needs a newer NVIDIA driver.";
    case Rhi::DlssState::Failed:       return "DLSS: did not start, see GD3D11\\RenderHost\\RenderHost.log.";
    default:                           return nullptr;
    }
}

/** The same for DLSS frame generation; only where DLSS itself works. */
const char* DlssFgHint( Rhi::DlssFgState state ) {
    using S = Rhi::DlssFgState;
    switch ( state ) {
    case S::FilesMissing:  return "DLSS frame generation: more of NVIDIA's files are needed (point here).";
    case S::NoReflex:      return "DLSS frame generation: needs NVIDIA Reflex, which did not start.";
    case S::CardTooOld:    return "DLSS frame generation: needs an RTX 40 series card or newer.";
    case S::SchedulingOff: return "DLSS frame generation: turn on Hardware-accelerated GPU scheduling in Windows.";
    case S::WindowsTooOld: return "DLSS frame generation: needs a newer Windows.";
    case S::DriverTooOld:  return "DLSS frame generation: needs a newer NVIDIA driver.";
    case S::Failed:        return "DLSS frame generation: did not start, see GD3D11\\RenderHost\\RenderHost.log.";
    default:               return nullptr;
    }
}

void RenderFrameGeneration( GothicRendererSettings& settings, bool dlssReady ) {
    using FG = GothicRendererSettings::E_FrameGeneration;
    if ( !Engine::GraphicsEngine ) return;
    const Rhi::DlssFgState state = Engine::GraphicsEngine->GetDlssFrameGenerationState();
    const bool fsr = Engine::GraphicsEngine->SupportsFrameGeneration(), dlss = state == Rhi::DlssFgState::Ready;
    static constexpr const char* tooltip =
        "Shows computed pictures between the rendered ones. Looks smoother, but adds some input delay. Best from about\n"
        "60 rendered frames per second and with a monitor of 120 Hz or more. Pauses in menus. The FPS Display counts\n"
        "rendered and shown pictures separately.";
    static constexpr ListItem<FG> all[] = {
        { "Off", FG::FRAME_GENERATION_OFF },
        { "FSR", FG::FRAME_GENERATION_FSR, "AMD FidelityFX Super Resolution 3: one computed picture between every two rendered ones, on any card." },
        { "DLSS", FG::FRAME_GENERATION_DLSS, "NVIDIA DLSS: one or more computed pictures, for RTX 40 series cards and newer. Turns NVIDIA Reflex on." },
    };
    static constexpr ListItem<FG> onlyFsr[] = { all[0], all[1] };
    static constexpr ListItem<FG> onlyDlss[] = { all[0], all[2] };
    if ( fsr && dlss ) ComboRow( "Frame Generation", "##FrameGeneration", all, &settings.FrameGeneration, tooltip );
    else if ( fsr ) ComboRow( "Frame Generation", "##FrameGeneration", onlyFsr, &settings.FrameGeneration, tooltip );
    else if ( dlss ) ComboRow( "Frame Generation", "##FrameGeneration", onlyDlss, &settings.FrameGeneration, tooltip );
    if ( const char* hint = dlssReady ? DlssFgHint( state ) : nullptr ) {
        ImGui::TextDisabled( "%s", hint );
        if ( state == Rhi::DlssFgState::FilesMissing ) ImGui::SetItemTooltip( "%s", kNvidiaFiles );
    }
    if ( !dlss || settings.FrameGeneration != FG::FRAME_GENERATION_DLSS ) return;

    uint32_t most = 1;
    bool dynamic = false;
    Engine::GraphicsEngine->GetDlssFrameGenerationLimits( most, dynamic );
    bool chooses = dynamic && settings.DlssFrameMultiplier == 0;
    if ( dynamic && CheckRow( "DLSS Chooses The Number", &chooses, "Generates as many pictures as the monitor can show." ) )
        settings.DlssFrameMultiplier = chooses ? 0 : 2;
    if ( !chooses && most > 1 ) {
        int times = std::clamp( settings.DlssFrameMultiplier, 2, static_cast<int>( most ) + 1 );
        if ( SliderIntRow( "DLSS Multi Frame", "##DlssFrameMultiplier", &times, 2, static_cast<int>( most ) + 1, "%dx",
            "How many pictures are shown for every rendered one." ) ) settings.DlssFrameMultiplier = times;
    }
}

void RenderDisplayTab( ImGuiShim& shim, GothicRendererSettings& settings ) {
    if ( !ImGui::BeginTabItem( "Display" ) ) {
        return;
    }

    for ( size_t i = 0; i < shim.Resolutions.size(); ++i ) {
        if ( shim.Resolutions[i].first == shim.CurrentResolution ) {
            shim.ResolutionState = i;
            break;
        }
    }

    static std::string resolutionLabel = "Resolution";
    if ( settings.ResolutionScalePercent != 100 ) {
        std::stringstream ss;
        ss << "Resolution (scaled: " << ( shim.CurrentResolution.x * settings.ResolutionScalePercent / 100 )
            << " x " << ( shim.CurrentResolution.y * settings.ResolutionScalePercent / 100 ) << ")";
        resolutionLabel = ss.str();
    }

    Label( settings.ResolutionScalePercent != 100 ? resolutionLabel.c_str() : "Resolution", nullptr );
    if ( !shim.Resolutions.empty() && ImGui::BeginCombo( "##Resolution", shim.Resolutions[shim.ResolutionState].second.c_str() ) ) {
        for ( size_t i = 0; i < shim.Resolutions.size(); i++ ) {
            const bool isSelected = ( shim.ResolutionState == i );
            if ( ImGui::Selectable( shim.Resolutions[i].second.c_str(), isSelected ) ) {
                Engine::GraphicsEngine->TriggerResize( shim.Resolutions[i].first );
            }
            if ( isSelected ) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }

    constexpr ListItem<WindowModes> displayModes[] = {
        { "Fullscreen Borderless", WindowModes::WINDOW_MODE_FULLSCREEN_BORDERLESS },
        { "Fullscreen Lowlatency", WindowModes::WINDOW_MODE_FULLSCREEN_LOWLATENCY, "Switching requires restarting the game." },
        { "Fullscreen Exclusive", WindowModes::WINDOW_MODE_FULLSCREEN_EXCLUSIVE, "Switching requires restarting the game." },
        { "Windowed", WindowModes::WINDOW_MODE_WINDOWED },
    };
    // ChangeWindowPreset is a request that GothicAPI clears once applied, so the combo keeps its own
    // copy of what the player picked.
    static WindowModes displayMode = ImGuiShim::InterpretWindowMode( settings );
    ComboRow( "Display Mode [*]", "##DisplayMode", displayModes, &displayMode,
        "Some changes require a restart.", [&settings] { settings.ChangeWindowPreset = displayMode; } );

#ifndef PUBLIC_RELEASE
    constexpr ListItem<GothicRendererSettings::E_GraphicsAPI> graphicsApis[] = {
        { "Direct3D 11", GothicRendererSettings::GRAPHICS_API_D3D11 },
        { "Direct3D 12", GothicRendererSettings::GRAPHICS_API_D3D12, "Falls back to Direct3D 11 if the device can't be created." },
        { "Vulkan (experimental)", GothicRendererSettings::GRAPHICS_API_VULKAN, "Work in progress: renders the game without FSR 3; expect missing effects. Falls back to Direct3D 11 without Vulkan 1.3." },
    };
    ComboRow( "Graphics API [*]", "##GraphicsAPI", graphicsApis, &settings.GraphicsAPI,
        "Takes effect after restarting the game." );
#endif

    CheckRow( "V-Sync", &settings.EnableVSync );

    ImText( "FPS Limit", ImVec2( LabelWidth, 0 ) );
    ImGui::SameLine();
    bool fpsLimitEnabled = settings.FpsLimit > 0;
    if ( ImGui::Checkbox( "##EnableFpsLimit", &fpsLimitEnabled ) ) {
        settings.FpsLimit = fpsLimitEnabled ? 60 : 0;
    }
    ImGui::SameLine();
    ImGui::BeginDisabled( !fpsLimitEnabled );
    ImGui::SetNextItemWidth( -FLT_MIN );
    ImGui::SliderInt( "##FpsLimit", &settings.FpsLimit, 10, 300 );
    ImGui::EndDisabled();

    // Always on by design - Gothic renders paused frames from its own unthrottled loop, and letting
    // that run free crashes some drivers. Only the value is up to the player.
    SliderIntRow( "Paused FPS Limit", "##PausedFpsLimit", &settings.PausedFpsLimit,
        GothicRendererSettings::PausedFpsLimitMin, GothicRendererSettings::PausedFpsLimitMax, "%d",
        "Framerate while an in-game menu has the game paused.\n"
        "Gothic renders those frames from its own loop without any limit, which can\n"
        "reach thousands of FPS and crash some drivers, so this cap can't be turned off." );

    static constexpr ListItem<GothicRendererSettings::E_FpsDisplay> fpsDisplays[] = {
        { "Off", GothicRendererSettings::FPS_DISPLAY_OFF },
        { "FPS", GothicRendererSettings::FPS_DISPLAY_NUMBERS },
        { "FPS And Frame Time Graph", GothicRendererSettings::FPS_DISPLAY_GRAPH },
    };
    ComboRow( "FPS Display", "##FpsDisplay", fpsDisplays, &settings.FpsDisplay,
        "Shows the frames per second and the time per frame, averaged over half a second.\nThe graph shows every single frame; its lines are at 120, 60, 30 and 10 fps.\n"
        "With frame generation it counts rendered frames; \"shown\" are all pictures that reach the screen." );
    if ( settings.FpsDisplay != GothicRendererSettings::FPS_DISPLAY_OFF ) {
        static constexpr const char* position = "Position on a grid of 4096 x 4096 over the screen, whatever the resolution.\n0 is left or top, 4096 is right or bottom.";
        SliderIntRow( "FPS Display X", "##FpsDisplayX", &settings.FpsDisplayX, 0, GothicRendererSettings::FpsDisplayPosMax, "%d", position );
        SliderIntRow( "FPS Display Y", "##FpsDisplayY", &settings.FpsDisplayY, 0, GothicRendererSettings::FpsDisplayPosMax, "%d", position );
        CheckRow( "Lock FPS Display", &settings.FpsDisplayLocked, "Unlock it to drag the display with the mouse while this window is open." );
    }

    ImGui::SeparatorText( "Render Resolution" );

    Label( "Resolution Scale", nullptr );
    if ( GothicRendererSettings::IsTemporalUpscaler( settings.Upscaler ) ) {
        settings.ResolutionScalePercent = std::clamp( settings.ResolutionScalePercent, 33, 100 );
        // Display "levels" as typical for FSR
        static constexpr ListItem<int> fsrLevels[] = {
            { "Native AA", 100 },
            { "High Quality", 83 },
            { "Quality", 75 },
            { "Balanced", 66 },
            { "Performance", 50 },
            { "Ultra Performance", 33 },
        };
        static constexpr ListItem<int> dlssLevels[] = {
            { "DLAA (native)", 100 },
            { "Quality", 67 },
            { "Balanced", 58 },
            { "Performance", 50 },
            { "Ultra Performance", 33 },
        };
        const bool dlss = settings.Upscaler == GothicRendererSettings::E_Upscaler::UPSCALER_DLSS;
        if ( dlss ) {
            settings.ResolutionScalePercent = std::ranges::min_element( dlssLevels, {}, [&settings]( const ListItem<int>& l ) {
                return std::abs( l.value - settings.ResolutionScalePercent ); } )->value;
        }
        if ( dlss ? ImComboBox( "##ResolutionScalePercent", dlssLevels, &settings.ResolutionScalePercent )
            : ImComboBox( "##ResolutionScalePercent", fsrLevels, &settings.ResolutionScalePercent ) ) {
            ImGui::EndCombo();
        }
    } else {
        ImGui::SliderInt( "##ResolutionScalePercent", &settings.ResolutionScalePercent, 25, 200, "%d %%",
            ImGuiSliderFlags_::ImGuiSliderFlags_AlwaysClamp );
    }
    ImGui::SetItemTooltip( "Effective resolution: %d x %d",
        shim.CurrentResolution.x * settings.ResolutionScalePercent / 100,
        shim.CurrentResolution.y * settings.ResolutionScalePercent / 100 );

    static constexpr ListItem<GothicRendererSettings::E_Upscaler> upscalers[] = {
        { "Simple", GothicRendererSettings::E_Upscaler::UPSCALER_DEFAULT, "Bilinear scaling." },
        { "FSR 1", GothicRendererSettings::E_Upscaler::UPSCALER_FSR_1,
            "FidelityFX Super Resolution 1: spatial upscaling, very cheap. Works with any anti-aliasing." },
        { "FSR 2", GothicRendererSettings::E_Upscaler::UPSCALER_FSR_2,
            "FidelityFX Super Resolution 2: temporal upscaling and anti-aliasing. Cheaper than FSR 3." },
        { "FSR 3", GothicRendererSettings::E_Upscaler::UPSCALER_FSR_3,
            "FidelityFX Super Resolution 3: temporal upscaling and anti-aliasing, best quality." },
        { "DLSS", GothicRendererSettings::E_Upscaler::UPSCALER_DLSS,   // last: left out where it can't be used
            "NVIDIA DLSS: temporal upscaling and anti-aliasing for RTX cards. FSR 3 runs instead when DLSS is not available." },
    };
    static constexpr ListItem<GothicRendererSettings::E_Upscaler> withoutDlss[] = { upscalers[0], upscalers[1], upscalers[2], upscalers[3] };
    const auto upscalerRow = [&settings]( const auto& items ) {
        ComboRow( "Upscaler", "##Upscaler", items, &settings.Upscaler, nullptr,
            [&settings] {
                if ( GothicRendererSettings::IsTemporalUpscaler( settings.Upscaler ) ) {
                    settings.AntiAliasingMode = GothicRendererSettings::E_AntiAliasingMode::AA_FSR;
                }
            } );
    };
    const Rhi::DlssState dlssState = Engine::GraphicsEngine ? Engine::GraphicsEngine->GetDlssState() : Rhi::DlssState::NoRenderHost;
    if ( dlssState == Rhi::DlssState::Ready || settings.Upscaler == GothicRendererSettings::E_Upscaler::UPSCALER_DLSS ) upscalerRow( upscalers );
    else upscalerRow( withoutDlss );
    if ( const char* hint = DlssHint( dlssState ) ) {
        ImGui::TextDisabled( "%s", hint );
        if ( dlssState == Rhi::DlssState::FilesMissing || dlssState == Rhi::DlssState::NotSigned ) ImGui::SetItemTooltip( "%s", kNvidiaFiles );
    }

    RenderFrameGeneration( settings, dlssState == Rhi::DlssState::Ready );

    if ( Engine::GraphicsEngine && Engine::GraphicsEngine->SupportsAntiLag2() ) {
        CheckRow( "Anti-Lag 2", &settings.AntiLag2,
            "AMD Radeon Anti-Lag 2: waits before reading mouse and keyboard instead of queueing frames, so the game\n"
            "reacts sooner when the graphics card is the limit. Useful together with Frame Generation." );
    }
    if ( Engine::GraphicsEngine && Engine::GraphicsEngine->SupportsReflex() ) {
        static constexpr ListItem<GothicRendererSettings::E_Reflex> modes[] = {
            { "Off", GothicRendererSettings::REFLEX_OFF },
            { "On", GothicRendererSettings::REFLEX_ON },
            { "On + Boost", GothicRendererSettings::REFLEX_BOOST, "Also keeps the graphics card's clock up: a little faster still, for more power." },
        };
        ComboRow( "NVIDIA Reflex", "##Reflex", modes, &settings.Reflex,
            "Waits before reading mouse and keyboard instead of queueing frames, so the game reacts sooner when the\n"
            "graphics card is the limit. Always on during DLSS frame generation." );
    } else if ( dlssState == Rhi::DlssState::Ready ) {
        ImGui::TextDisabled( "NVIDIA Reflex: two more of NVIDIA's files are needed (point here)." );
        ImGui::SetItemTooltip( "%s", kNvidiaFiles );
    }

    static constexpr ListItem<GothicRendererSettings::E_SharpeningMode> sharpeners[] = {
        { "Disabled", GothicRendererSettings::E_SharpeningMode::SHARPEN_NONE },
        { "Simple", GothicRendererSettings::E_SharpeningMode::SHARPEN_SIMPLE },
        { "CAS", GothicRendererSettings::E_SharpeningMode::SHARPEN_CAS },
    };
    const bool upscalerSharpens = settings.Upscaler && settings.Upscaler != GothicRendererSettings::E_Upscaler::UPSCALER_DLSS;
    if ( !upscalerSharpens )
    {
        ComboRow( "Sharpener", "##Sharpener", sharpeners, &settings.SharpeningMode, nullptr,
            [] {} );
    }
    
    if ( settings.SharpeningMode || upscalerSharpens ) {
        SliderFloatRow( "Sharpening factor", "##SharpenFactor", &settings.SharpenFactor, 0.0f, 1.0f, "%.2f" );
    }

    ImGui::SeparatorText( "Image" );

    constexpr ListItem<GothicRendererSettings::E_AntiAliasingMode> antiAliasing[] = {
        { "Disabled", GothicRendererSettings::E_AntiAliasingMode::AA_NONE },
        { "SMAA", GothicRendererSettings::E_AntiAliasingMode::AA_SMAA },
        { "TAA", GothicRendererSettings::E_AntiAliasingMode::AA_TAA, "Temporal Anti-Aliasing" },
        { "FSR / DLSS", GothicRendererSettings::E_AntiAliasingMode::AA_FSR,
            "The temporal upscaler chosen under Upscaler does the anti-aliasing" },
    };
    ComboRow( "Anti-Aliasing", "##AntiAliasing", antiAliasing, &settings.AntiAliasingMode, nullptr,
        [&settings] {
            if ( settings.AntiAliasingMode == GothicRendererSettings::E_AntiAliasingMode::AA_FSR
                && !GothicRendererSettings::IsTemporalUpscaler( settings.Upscaler ) ) {
                settings.Upscaler = GothicRendererSettings::E_Upscaler::UPSCALER_FSR_3;
            }
            // Picking a temporal mode replaces MSAA; FixupSettings would undo the pick otherwise
            if ( settings.AntiAliasingMode == GothicRendererSettings::E_AntiAliasingMode::AA_TAA
                || settings.AntiAliasingMode == GothicRendererSettings::E_AntiAliasingMode::AA_FSR ) {
                settings.MSAASamples = 1;
            }
        } );

    if ( settings.RendererMode == GothicRendererSettings::RM_ForwardPlus || IsD3D12() ) {
        constexpr ListItem<int> msaaSamples[] = {
            { "Off", 1, nullptr, "MSAA_Off" },
            { "2x",  2, nullptr, "MSAA_2x" },
            { "4x",  4, nullptr, "MSAA_4x" },
            { "8x",  8, nullptr, "MSAA_8x" },
        };
        ComboRow( "MSAA", "##MSAA", msaaSamples, &settings.MSAASamples,
            "Hardware multisample anti-aliasing for solid geometry, foliage and grass.\n"
            "Sharp and free of ghosting, but costs video memory and GPU time.\n"
            "Needs the Forward+ renderer. Replaces TAA/FSR, and can be combined with SMAA." );
    }

    SliderFloatRow( "Brightness", "##Brightness", &settings.BrightnessValue, 0.10f, 3.0f );
    SliderFloatRow( "Contrast", "##Contrast", &settings.GammaValue, 0.20f, 2.0f );

    ImGui::SeparatorText( "HDR Display Output" );

    CheckRow( "HDR Monitor Output [*]", &settings.HDR_Monitor,
        "Real HDR scanout. Needs the Direct3D 12 backend and an HDR-enabled display.\n"
        "The swapchain colour space is decided at startup, so this takes effect after a restart." );

    float detectedMax = 0.0f, detectedMin = 0.0f, detectedMaxFullFrame = 0.0f;
    const bool hdrActive = Engine::GraphicsEngine
        && Engine::GraphicsEngine->GetHdrOutputInfo( detectedMax, detectedMin, detectedMaxFullFrame );

    if ( hdrActive ) {
        ImGui::Text( "Active. Monitor reports %.0f nits peak (%.0f full-frame, %.4f black).",
            detectedMax, detectedMaxFullFrame, detectedMin );
    } else if ( settings.HDR_Monitor ) {
        ImGui::TextDisabled( "Not active (needs the Direct3D 12 backend and an HDR-enabled display in Windows)." );
    } else {
        ImGui::TextDisabled( "Disabled - the SDR tonemapper is in use." );
    }

    ImGui::BeginDisabled( !settings.HDR_Monitor );
    CheckRow( "Use Monitor Metadata", &settings.HDR_AutoMaxBrightness,
        "Take the peak brightness from what the display reports instead of the slider below." );
    ImGui::BeginDisabled( settings.HDR_AutoMaxBrightness );
    SliderFloatRow( "HDR Max Brightness", "##HdrMaxBrightness", &settings.HDR_MaxBrightness,
        400.0f, 2000.0f, "%.0f nits",
        "Peak luminance the highlight roll-off targets. Monitor-reported metadata is\n"
        "frequently wrong - lower this until the brightest highlights stop clipping." );
    ImGui::EndDisabled();
    SliderFloatRow( "Paper White / UI Brightness", "##HdrPaperWhite", &settings.HDR_PaperWhite,
        80.0f, 500.0f, "%.0f nits",
        "Nit level that SDR white maps to. Sets the brightness of the HUD/menus and of\n"
        "diffuse-white surfaces; the headroom above it is what highlights get to use." );
    ImGui::EndDisabled();

    ImGui::EndTabItem();
}

void RenderGraphicsTab( GothicRendererSettings& settings, ShaderCategory& shadersToReload ) {
    if ( !ImGui::BeginTabItem( "Graphics" ) ) {
        return;
    }

    constexpr ListItem<int> textureQuality[] = {
        { "Very Low", static_cast<int>( GothicRendererSettings::TX_QUALITY::VeryLow ), nullptr, "TextureQuality_VeryLow" },
        { "Low", static_cast<int>( GothicRendererSettings::TX_QUALITY::Low ), nullptr, "TextureQuality_Low" },
        { "Medium", static_cast<int>( GothicRendererSettings::TX_QUALITY::Medium ), nullptr, "TextureQuality_Medium" },
        { "High", static_cast<int>( GothicRendererSettings::TX_QUALITY::High ), nullptr, "TextureQuality_High" },
        { "Very High", static_cast<int>( GothicRendererSettings::TX_QUALITY::VeryHigh ), nullptr, "TextureQuality_High" },
        { "Maximum", static_cast<int>( GothicRendererSettings::TX_QUALITY::MAX ), nullptr, "TextureQuality_High" },
    };
    settings.textureMaxSize = std::clamp( settings.textureMaxSize,
        textureQuality[0].value, textureQuality[std::size( textureQuality ) - 1].value );
    ComboRow( "Texture Quality", "##TextureQuality", textureQuality, &settings.textureMaxSize, nullptr,
        [] { Engine::GAPI->UpdateTextureMaxSize(); } );

    // Slider over the power-of-two steps; stored as the max anisotropy itself (1 = off).
    static constexpr const char* anisoLabels[] = { "Off (trilinear)", "2x", "4x", "8x", "16x" };
    int anisoStep = std::clamp( std::bit_width( static_cast<unsigned>( std::max( 1, settings.AnisotropicFiltering ) ) ) - 1, 0, 4 );
    ImGui::BeginGroup();
    if ( SliderIntRow( "Anisotropic Filtering", "##AnisotropicFiltering", &anisoStep, 0, 4, anisoLabels[anisoStep],
        "Sharpens textures seen at grazing angles (ground, walls). Lower values save texture\n"
        "bandwidth, which helps integrated GPUs most." ) ) {
        settings.AnisotropicFiltering = 1 << std::clamp( anisoStep, 0, 4 );
    }
    ImGui::EndGroup();
    if ( RowHovered() ) {
        const int step = std::clamp( anisoStep, 0, 4 );
        ImPreview::Hint( "AnisotropicFiltering_" + std::to_string( 1 << step ),
            std::string( "Anisotropic Filtering: " ) + anisoLabels[step] );
    }

    constexpr ListItem<int> normalMapModes[] = {
        { "Disabled", 0, nullptr, "NormalMapping_Disabled" },
        { "OpenGL (Y+)", 1, nullptr, "NormalMapping_OpenGL" },
        { "DirectX (Y-)", 2, nullptr, "NormalMapping_DirectX" },
    };
    ComboRow( "Normal Mapping", "##NormalMapping", normalMapModes, &settings.AllowNormalmaps,
        "Needs a texture pack that ships normal maps. If in doubt, ask its author which\n"
        "channel layout it uses. Changing this reloads shaders.",
        [] {
            ReloadD3D11Shaders( ShaderCategory::All );
            Engine::GAPI->UpdateTextureMaxSize();
        } );

    CheckRow( "Environment Mapping", &settings.EnvMapping,
        "The reflective overlay Gothic draws on metal, ice and other materials flagged\n"
        "environmentalMapping, and on metal and glass items lying in the world.\n"
        "Metal Reflections picks what it shows.", "EnvMapping" );
    ImGui::BeginDisabled( !settings.EnvMapping );
    SliderFloatRow( "Environment Map Strength", "##EnvMappingStrength", &settings.EnvMappingStrength, 0.0f, 2.0f );
    {
        using RS = GothicRendererSettings;
        constexpr ListItem<RS::E_MetalReflections> looks[] = {
            { "Original", RS::METAL_REFLECTIONS_ORIGINAL,
                "As the original engine: the textures named by zEnvMapTextureName and\nzWaterEnvMapTextureName in Gothic.ini, sliding with the view." },
            { "Sky Picture", RS::METAL_REFLECTIONS_SKY_PICTURE, "A fixed picture of a daytime sky that stays put as you turn." },
            { "Sky + Screen Space", RS::METAL_REFLECTIONS_SCREEN_SPACE,
                "Objects mirror the current sky, and what is on screen while Wet Surface Reflections is on." },
            { "Ray-Traced", RS::METAL_REFLECTIONS_RAY_TRACED,
                "Objects mirror the world, objects and characters, also behind the camera.\nChanging this reloads shaders." },
        };
        constexpr ListItem<RS::E_MetalReflections> looksNoRt[] = { looks[0], looks[1], looks[2] };
        constexpr ListItem<RS::E_MetalReflections> looksD3D11[] = { looks[0], looks[1] };
        const char* tooltip = "What metal armor and other environment-mapped surfaces reflect.\nScreen-space and ray-traced reflections need D3D12 or Vulkan.";
        if ( !IsD3D12() )
            ComboRow( "Metal Reflections", "##MetalReflections", looksD3D11, &settings.MetalReflections, tooltip );
        else if ( !Engine::GraphicsEngine->GetDeviceCapabilities().RayQuery )
            ComboRow( "Metal Reflections", "##MetalReflections", looksNoRt, &settings.MetalReflections, tooltip );
        else
            ComboRow( "Metal Reflections", "##MetalReflections", looks, &settings.MetalReflections, tooltip );
    }
    ImGui::EndDisabled();
    CheckRow( "Detail Textures", &settings.DetailTextures,
        "Gothic's close-up detail layer on materials that name a detail texture\n"
        "(the material's detailObject or Presets\\detailTexturePresets.txt)." );
    CheckRow( "Layered Materials", &settings.MaterialLayers,
        "Materials with a file system\\GD3D11\\Materials\\<material name>.json blend\n"
        "its layer texture in where the layer mask is white." );

    ImGui::SeparatorText( "Shadows" );

    if ( CheckRow( "Shadows", &settings.EnableShadows, nullptr, "Shadows" ) ) {
        shadersToReload |= ShaderCategory::LightsAndShadows;
    }

    ImGui::BeginDisabled( !settings.EnableShadows );
    {
        // One knob for resolution, cascade count and filtering together - the individual values are
        // still tweakable in the classic settings window.
        constexpr ListItem<GothicRendererSettings::E_GraphicsPreset> shadowQualities[] = {
            { "Custom", GothicRendererSettings::E_GraphicsPreset::GRAPHICS_CUSTOM },
            { "Very Low", GothicRendererSettings::E_GraphicsPreset::GRAPHICS_VERY_LOW, nullptr, "ShadowQuality_VeryLow" },
            { "Low", GothicRendererSettings::E_GraphicsPreset::GRAPHICS_LOW, nullptr, "ShadowQuality_Low" },
            { "Medium", GothicRendererSettings::E_GraphicsPreset::GRAPHICS_MEDIUM, nullptr, "ShadowQuality_Medium" },
            { "High", GothicRendererSettings::E_GraphicsPreset::GRAPHICS_HIGH, nullptr, "ShadowQuality_High" },
            { "Very High", GothicRendererSettings::E_GraphicsPreset::GRAPHICS_VERY_HIGH, nullptr, "ShadowQuality_VeryHigh" },
        };
        ComboRow( "Shadow Quality", "##ShadowQuality", shadowQualities, &settings.ShadowQuality,
            "Shadow map resolution, cascade count and filtering, taken from the graphics preset\n"
            "of the same name. Changing this reloads shaders.",
            [&settings, &shadersToReload] {
                settings.ApplyShadowPreset();
                shadersToReload |= ShaderCategory::LightsAndShadows;
            } );

        SliderFloatRow( "Shadow Distance", "##ShadowDistance", &settings.WorldShadowRangeScale, 0.25f, 4.0f, "%.2f",
            "Scales how far the sun shadows reach. Larger covers more of the world with\n"
            "the same shadow map, so everything gets less detailed." );

        SliderFloatRow( "Shadow Strength", "##ShadowStrength", &settings.ShadowStrength, 0.0f, 1.0f, "%.2f",
            "How dark a shadowed surface gets." );

        if ( Engine::GraphicsEngine->GetDeviceCapabilities().RayQuery ) {
            constexpr ListItem<GothicRendererSettings::E_RayTracedShadows> rtSun[] = {
                { "Off", GothicRendererSettings::RT_SHADOWS_OFF, "Shadow maps only.", "RayTracedSunShadows_Off" },
                { "Hard", GothicRendererSettings::RT_SHADOWS_HARD, "One ray per pixel. Sharp shadow edges.", "RayTracedSunShadows_Hard" },
                { "Smooth", GothicRendererSettings::RT_SHADOWS_SMOOTH, "One ray per pixel, edges blurred by the distance to the caster: sharp where it touches, softer further out. No grain.", "RayTracedSunShadows_Smooth" },
                { "Soft", GothicRendererSettings::RT_SHADOWS_SOFT, "Two rays per pixel with soft edges. Grainy without TAA or FSR.", "RayTracedSunShadows_Soft" },
                { "Ultra", GothicRendererSettings::RT_SHADOWS_ULTRA, "Four rays per pixel with soft edges. Expensive.", "RayTracedSunShadows_Ultra" },
            };
            ComboRow( "Ray-Traced Sun Shadows", "##RayTracedSunShadows", rtSun, &settings.RayTracedSunShadows,
                "Traces the sun and moon shadows of nearby surfaces against the world, objects and characters,\n"
                "pixel-exact and without shadow-map flicker. Shadow maps still cover the distance. D3D12 only." );
            ImGui::BeginDisabled( settings.RayTracedSunShadows == GothicRendererSettings::RT_SHADOWS_OFF );
            DistanceRow( "Ray-Traced Shadow Distance", "##RayTracedSunShadowDistance", &settings.RayTracedSunShadowDistance, 10.0f, 400.0f,
                "How far from the camera sun shadows are ray traced before they fade into the shadow maps." );
            CheckRow( "Ray-Traced Moon Shadows", &settings.RayTracedMoonShadows,
                "Also traces the moon's shadows at night. Off, the shadow maps cast them, which costs\n"
                "about a millisecond less at 1440p and is hard to tell apart in the dark." );
            ImGui::EndDisabled();
        }
    }
    ImGui::EndDisabled();

    ImGui::SeparatorText( "Lighting" );

    CheckRow( "Dynamic Lighting", &settings.EnableDynamicLighting, nullptr, "DynamicLighting" );

    ImGui::BeginDisabled( !settings.EnableDynamicLighting );
    {
        constexpr ListItem<GothicRendererSettings::EPointLightShadowMode> pointLightShadows[] = {
            { "Off", GothicRendererSettings::EPointLightShadowMode::PLS_DISABLED },
            { "Static", GothicRendererSettings::EPointLightShadowMode::PLS_STATIC_ONLY,
              "Only the world geometry casts shadows from torches and spells." },
            { "Dynamic Update", GothicRendererSettings::EPointLightShadowMode::PLS_UPDATE_DYNAMIC },
            { "Full", GothicRendererSettings::EPointLightShadowMode::PLS_FULL,
              "Very expensive. Don't use unless you encounter visual bugs.", "EPointLightShadowMode_PLS_UPDATE_DYNAMIC" },
        };
        ComboRow( "Point Light Shadows", "##PointLightShadows", pointLightShadows,
            &settings.EnablePointlightShadows );

        constexpr ListItem<GothicRendererSettings::E_PointlightShadowQuality> pointShadowQualities[] = {
            { "Low", GothicRendererSettings::PLSQ_LOW, "Fastest. Shadow edges are harder and can look stepped." },
            { "Medium", GothicRendererSettings::PLSQ_MEDIUM },
            { "High", GothicRendererSettings::PLSQ_HIGH, "Softest shadow edges." },
        };
        ImGui::BeginDisabled( settings.EnablePointlightShadows == GothicRendererSettings::PLS_DISABLED );
        ComboRow( "Point Light Shadow Quality", "##PointLightShadowQuality", pointShadowQualities, &settings.PointlightShadowQuality,
            "How finely the edges of torch and lamp shadows are filtered. Lower it if rooms with many\n"
            "lights are slow. On D3D12 and Vulkan, Medium and High are the same.\n"
            "Changing this reloads shaders.",
            [] { ReloadD3D11Shaders( ShaderCategory::LightsAndShadows ); } );
        ImGui::EndDisabled();

        if ( Engine::GraphicsEngine->GetDeviceCapabilities().RayQuery ) {
            constexpr ListItem<GothicRendererSettings::E_RayTracedShadows> rtPoint[] = {
                { "Off", GothicRendererSettings::RT_SHADOWS_OFF, "Shadow cubes.", "RayTracedPointShadows_Off" },
                { "Hard", GothicRendererSettings::RT_SHADOWS_HARD, "One ray per light and pixel. Sharp shadow edges.", "RayTracedPointShadows_Hard" },
                { "Smooth", GothicRendererSettings::RT_SHADOWS_SMOOTH, "One ray per light and pixel, edges blurred by the distance to the caster: sharp where it touches, softer further out. No grain.", "RayTracedPointShadows_Smooth" },
                { "Soft", GothicRendererSettings::RT_SHADOWS_SOFT, "Two rays per light and pixel with soft edges. Grainy without TAA or FSR.", "RayTracedPointShadows_Soft" },
                { "Ultra", GothicRendererSettings::RT_SHADOWS_ULTRA, "Four rays per light and pixel with soft edges. Expensive.", "RayTracedPointShadows_Ultra" },
            };
            ImGui::BeginDisabled( settings.EnablePointlightShadows == GothicRendererSettings::PLS_DISABLED );
            ComboRow( "Ray-Traced Point Light Shadows", "##RayTracedPointShadows", rtPoint, &settings.RayTracedPointShadows,
                "Every shadowed light traces its own shadows instead of rendering a shadow cube: no budget,\n"
                "no pop-in, characters shadow every light. A pixel keeps shadows for up to 15 nearby lights\n"
                "(lights stacked at one spot count once); further lights, and transparent surfaces, shade\n"
                "unshadowed with a shortened range. \"Static\" above leaves characters out. D3D12 only." );
            ImGui::EndDisabled();
            ImGui::BeginDisabled( settings.RayTracedSunShadows == GothicRendererSettings::RT_SHADOWS_OFF
                && settings.RayTracedPointShadows == GothicRendererSettings::RT_SHADOWS_OFF );
            CheckRow( "Ray-Traced Contact Shadows", &settings.RayTracedContactShadows,
                "Adds short shadows from what is on screen next to the ray-traced ones: grass, and anything\n"
                "swaying in the wind. Only covers the first metre or two from the caster.", "RayTracedContactShadows" );
            ImGui::EndDisabled();
        }

        CheckRow( "No Light Pop-In", &settings.UnshadowedPointlightsBleed,
            "Lights without a shadow yet shine at full range right away instead of starting\n"
            "dimmed. Avoids lights popping in late, but they may bleed through walls until\n"
            "their shadows arrive (or always, with point light shadows off)." );
        CheckRow( "Baked Distant Lights", &settings.StaticLightFarField,
            "Torches and fires further away than the radius below come from lighting baked at\n"
            "world load (shadowed by walls and objects) instead of real lights, so they never pop\n"
            "in or shine out of buildings. Cached per world; the first load of a world takes longer." );
        ImGui::BeginDisabled( !settings.StaticLightFarField );
        CheckRow( "Baked Lights Only", &settings.StaticLightBakedOnly,
            "Fast: torches and fires use the baked lighting at every distance and render no shadow\n"
            "maps. Characters still get their light, without shadows. Your own torch and spells stay real." );
        ImGui::BeginDisabled( settings.StaticLightBakedOnly );
        SliderFloatRow( "Baked Lights From", "##StaticLightNearRadius", &settings.StaticLightNearRadius, 1000.0f, 8000.0f, "%.0f",
            "Distance from the camera (Gothic units, 100 = 1 m) where real lights hand over to the baked ones." );
        ImGui::EndDisabled();
        ImGui::EndDisabled();
        CheckRow( "Limit Light Intensity", &settings.LimitLightIntesity, nullptr, "LimitLightIntensity" );
    }
    ImGui::EndDisabled();

    if ( IsD3D12() ) {
        SliderFloatRow( "Sky Light", "##SkyIblIntensity", &settings.SkyIblIntensity, 0.0f, 2.0f, "%.2f",
            "How strongly the sky's colour lights surfaces out of direct sunlight.\n"
            "0 = plain flat ambient light, as in D3D11." );
        SliderFloatRow( "Time of Day Color", "##TimeOfDayColor", &settings.TimeOfDayColor, 0.0f, 2.0f, "%.2f",
            "Colour temperature that follows the sun: red-orange light and haze at sunrise and sunset,\n"
            "neutral white at midday, a cool blue hour after dusk. Clouds and rain mute it; interiors\n"
            "never follow it. 0 = off." );
        ImGui::BeginDisabled( !settings.AtmosphericScattering );
        SliderFloatRow( "Sky-Driven Lighting", "##SkyCoupling", &settings.SkyCoupling, 0.0f, 1.0f, "%.2f",
            "Lets the atmospheric sky drive the rest of the scene: a low sun deepens with the air it\n"
            "crosses (with Time of Day Color), haze glows toward the sun and sinks away from it, and water\n"
            "reflects the live sky and the sun's real colour. Needs Atmospheric Scattering. 0 = off." );
        ImGui::EndDisabled();
    }

    ImText( "Specular Highlights", ImVec2( LabelWidth, 0 ) );
    ImGui::SetItemTooltip( "Some players find specular highlights (bright glints on lit surfaces) visually\n"
        "distracting. Untick a category to keep its diffuse lighting but drop its highlight." );
    ImGui::SameLine();
    ImGui::CheckboxFlags( "Sun##SpecSun", &settings.SpecularHighlightsFlags, GothicRendererSettings::SH_SUN );
    ImGui::SameLine();
    ImGui::CheckboxFlags( "Lights##SpecPointlights", &settings.SpecularHighlightsFlags, GothicRendererSettings::SH_POINTLIGHTS );
    ImGui::SameLine();
    ImGui::CheckboxFlags( "Ambient##SpecAtmospheric", &settings.SpecularHighlightsFlags, GothicRendererSettings::SH_ATMOSPHERIC );
    ImGui::SetItemTooltip( "The static, co-located fill lights Gothic pre-places to brighten rooms/caves." );

    ImGui::SeparatorText( "Ambient Occlusion" );

    constexpr ListItem<AOMode> aoModes[] = {
        { "Disabled", AOMode::AO_NONE },
        { "HBAO+", AOMode::AO_HBAO, "NVIDIA HBAO+ (Horizon-Based Ambient Occlusion Plus)" },
        { "SAO", AOMode::AO_SAO },
        { "ASSAO / XeGTAO", AOMode::AO_ASSAO,
          "D3D11: Intel ASSAO (Adaptive Screen Space Ambient Occlusion).\nD3D12: Intel XeGTAO (ground-truth ambient occlusion)." },
    };
    // HBAO+ has no D3D12 port (NVIDIA GFSDK is D3D11-only); a stored HBAO+ choice must survive a
    // switch back to D3D11, so it is NOT written back here - it silently behaves as SAO instead
    // (see D3D12GraphicsEngine::RenderSSAO), the combo just doesn't show it as selected.
    constexpr ListItem<AOMode> aoModesNoHbao[] = {
        { "Disabled", AOMode::AO_NONE },
        { "SAO", AOMode::AO_SAO },
        { "ASSAO / XeGTAO", AOMode::AO_ASSAO, "Intel XeGTAO (ground-truth ambient occlusion)." },
    };
    if ( IsD3D12() ) {
        ComboRow( "Ambient Occlusion", "##AoMode", aoModesNoHbao, &settings.AoMode,
            "Darkens creases and contact points. HBAO+ needs the Direct3D 11 backend. Changing this reloads shaders.",
            [] { ReloadD3D11Shaders( ShaderCategory::Other ); } );
    } else {
        ComboRow( "Ambient Occlusion", "##AoMode", aoModes, &settings.AoMode,
            "Darkens creases and contact points. Changing this reloads shaders.",
            [] { ReloadD3D11Shaders( ShaderCategory::Other ); } );
    }

    if ( IsD3D12() ) {
        ImGui::SeparatorText( "Global Illumination" );

        auto& ssgi = settings.SsgiSettings;
        CheckRow( "Screen-Space GI", &ssgi.Enabled,
            "Light bounces off lit surfaces onto their surroundings: sunlit ground brightens nearby walls,\n"
            "torches tint the cave around them. Only what is on screen can bounce light.", "SSGI" );
        ImGui::BeginDisabled( !ssgi.Enabled );
        constexpr ListItem<int> ssgiQuality[] = {
            { "Low", 0, "One ray per pixel. Noisier while moving." },
            { "Medium", 1, "Two rays per pixel." },
            { "High", 2, "Four rays per pixel with finer steps. Expensive." },
        };
        ComboRow( "GI Quality", "##SsgiQuality", ssgiQuality, &ssgi.Quality );
        ImGui::EndDisabled();

        if ( Engine::GraphicsEngine->GetDeviceCapabilities().RayQuery ) {
            auto& ddgi = settings.DdgiSettings;
            CheckRow( "Ray-Traced GI (DDGI)", &ddgi.Enabled,
                "A grid of light probes around the camera, ray traced every frame. Replaces the flat\n"
                "ambient light with bounced sun, sky and torch light, including what is off screen.", "DDGI" );
            ImGui::BeginDisabled( !ddgi.Enabled );
            constexpr ListItem<int> ddgiQuality[] = {
                { "Low", 0, "24x8x24 probes, 32 rays each." },
                { "Medium", 1, "32x10x32 probes, 64 rays each." },
                { "High", 2, "40x12x40 probes, 96 rays each. Expensive." },
            };
            ComboRow( "DDGI Quality", "##DdgiQuality", ddgiQuality, &ddgi.Quality );
            ImGui::EndDisabled();
        }
        CheckRow( "Spell Effect Lights", &settings.GiLook.EffectLights,
            "Glowing spell effects light and tint their surroundings in their own colour, also spells\n"
            "that carry no light of their own (Fear's red glow). With GI on, the light bounces too." );
    }

    ImGui::SeparatorText( "Reflections" );

    constexpr ListItem<GothicRendererSettings::E_WaterSSRQuality> waterSsr[] = {
        { "Disabled", GothicRendererSettings::WATER_SSR_DISABLED },
        { "Low", GothicRendererSettings::WATER_SSR_LOW },
        { "Medium", GothicRendererSettings::WATER_SSR_MEDIUM },
        { "High", GothicRendererSettings::WATER_SSR_HIGH },
        { "Ultra", GothicRendererSettings::WATER_SSR_ULTRA, "Thin foliage and other fine detail reflect cleanly. Expensive." },
    };
    // Ray tracing replaces the screen-space geometry march; the stored SSR choice survives untouched.
    const bool rayTracingAvailable = Engine::GraphicsEngine->GetDeviceCapabilities().RayQuery;
    const bool rayTracingActive = rayTracingAvailable && settings.WaterRayTracing != GothicRendererSettings::WATER_RT_OFF;
    if ( rayTracingAvailable ) {
        constexpr ListItem<GothicRendererSettings::E_WaterRayTracing> waterRt[] = {
            { "Off", GothicRendererSettings::WATER_RT_OFF, "Screen-space reflections only." },
            { "Low", GothicRendererSettings::WATER_RT_LOW, "Half resolution. Reflected objects are dark, untextured silhouettes." },
            { "Medium", GothicRendererSettings::WATER_RT_MEDIUM, "Half resolution, textured and lit; foliage is alpha-tested." },
            { "High", GothicRendererSettings::WATER_RT_HIGH, "Half resolution with one ray per screen pixel, so thin detail survives." },
            { "Ultra", GothicRendererSettings::WATER_RT_ULTRA, "Full resolution, four rays per pixel. Expensive." },
        };
        ComboRow( "Ray-Traced Water Reflections", "##WaterRayTracing", waterRt, &settings.WaterRayTracing,
            "Traces reflection rays against the world, objects and characters, so off-screen and occluded\n"
            "geometry reflects too. Replaces the screen-space Water Reflections. D3D12 only." );
        ImGui::BeginDisabled( settings.WaterRayTracing < GothicRendererSettings::WATER_RT_MEDIUM );
        CheckRow( "Combine With Screen Space", &settings.WaterRayTracingScreenSpace,
            "Reflected objects the camera also sees take their color from the finished image, torch light\n"
            "included. Off shades every hit by ray tracing alone: no seams where hits leave the screen,\n"
            "but point lights don't show in reflections. Has no effect on Low.", "WaterRayTracingScreenSpace" );
        ImGui::EndDisabled();
    }

    ImGui::BeginDisabled( rayTracingActive );
    ComboRow( "Water Reflections", "##WaterSSR", waterSsr, &settings.WaterSSRQuality,
        rayTracingActive ? "Replaced by Ray-Traced Water Reflections." : nullptr,
        [&shadersToReload] { shadersToReload |= ShaderCategory::Water; } );
    ImGui::EndDisabled();

    constexpr ListItem<GothicRendererSettings::E_WaterReflectionMode> waterReflectionModes[] = {
        { "Geometry", GothicRendererSettings::WATER_REFLECTION_GEOMETRY,
            "Terrain and objects in screen space; the sky comes from the static reflection cube." },
        { "Geometry + Sky", GothicRendererSettings::WATER_REFLECTION_GEOMETRY_SKY,
            "Also reflects the on-screen sky and clouds. Makes open water noticeably bluer by day." },
    };
    ImGui::BeginDisabled( settings.WaterSSRQuality == GothicRendererSettings::WATER_SSR_DISABLED && !rayTracingActive );
    ComboRow( "Water Reflection Sources", "##WaterReflectionMode", waterReflectionModes, &settings.WaterReflectionMode,
        "What the water mirrors in screen space. Needs Water Reflections." );
    ImGui::EndDisabled();

    // D3D12 treats the quality as a runtime loop bound, so there is no shader recompile here.
    if ( IsD3D12() ) {
        constexpr ListItem<GothicRendererSettings::E_WaterSSRQuality> opaqueSsr[] = {
            { "Disabled", GothicRendererSettings::WATER_SSR_DISABLED, nullptr, "OpaqueSSR_Disabled" },
            { "Low", GothicRendererSettings::WATER_SSR_LOW, nullptr, "OpaqueSSR_Low" },
            { "Medium", GothicRendererSettings::WATER_SSR_MEDIUM, nullptr, "OpaqueSSR_Medium" },
            { "High", GothicRendererSettings::WATER_SSR_HIGH, nullptr, "OpaqueSSR_High" },
            { "Ultra", GothicRendererSettings::WATER_SSR_ULTRA, "Longer reflection reach and finer hits. Expensive.", "OpaqueSSR_Ultra" },
        };
        ComboRow( "Wet Surface Reflections", "##OpaqueSSR", opaqueSsr, &settings.OpaqueSSRQuality,
            "Screen-space reflections on wet/glossy ground and metal. One frame of lag; D3D12 only." );
    }

    ImGui::EndTabItem();
}

void RenderEffectsTab( GothicRendererSettings& settings, ShaderCategory& shadersToReload ) {
    if ( !ImGui::BeginTabItem( "Effects" ) ) {
        return;
    }

    ImGui::SeparatorText( "Tone Mapping" );

    const bool hdrEnabled = IsD3D12() || settings.EnableHDR;
    if (!IsD3D12()) { // dx12 always renders hdr.
        CheckRow( "HDR Rendering", &settings.EnableHDR,
            "Render the scene in high dynamic range and tone-map it down. Not the same as HDR\n"
            "monitor output, which lives on the Display tab.", "HDR" );
    }

    ImGui::BeginDisabled( !hdrEnabled );
    {
        constexpr ListItem<GothicRendererSettings::E_HDRToneMap> toneMaps[] = {
            { "Simple", GothicRendererSettings::ToneMap_Simple },
            { "jafEq4", GothicRendererSettings::ToneMap_jafEq4 },
            { "Uncharted 2", GothicRendererSettings::Uncharted2Tonemap },
            { "ACES Film", GothicRendererSettings::ACESFilmTonemap },
            { "ACES Fitted", GothicRendererSettings::ACESFittedTonemap },
            { "AgX", GothicRendererSettings::AgXTonemap },
            { "Perceptual Quantizer", GothicRendererSettings::PerceptualQuantizerTonemap },
        };
        ComboRow( "Tone Mapping", "##ToneMap", toneMaps, &settings.HDRToneMap,
            "The curve that maps the HDR scene onto the display. Changing this reloads shaders.",
            [] { ReloadD3D11Shaders( ShaderCategory::Tonemapping ); } );

        SliderFloatRow( "Exposure", "##Exposure", &settings.Exposure, 0.0f, 4.0f );
    }
    ImGui::EndDisabled();

    ImGui::SeparatorText( "Post Processing" );

    CheckRow( "Bloom", &settings.EnableBloom, "Bright surfaces bleed a soft glow.", "Bloom" );
    ImGui::BeginDisabled( !settings.EnableBloom );
    SliderFloatRow( "Bloom Strength", "##BloomStrength", &settings.BloomStrength, 0.0f, 4.0f );
    ImGui::EndDisabled();

    if ( CheckRow( "God Rays", &settings.EnableGodRays,
        "Shafts of sunlight. Changing this reloads shaders.", "GodRays" ) ) {
        ReloadD3D11Shaders( ShaderCategory::Other );
    }

    CheckRow( "Depth of Field", &settings.EnableDoF, "Blurs whatever the camera isn't focused on.", "DepthOfField" );
    ImGui::BeginDisabled( !settings.EnableDoF );
    SliderFloatRow( "Focus Range", "##DoFFocusRange", &settings.DoFFocusRange, 500.0f, 50000.0f, "%.0f",
        "Range around the auto-focus point that remains sharp." );
    ImGui::EndDisabled();

    ImGui::SeparatorText( "Weather & Water" );

    CheckRow( "Low Clouds", &settings.EnableLowClouds,
        "Drifting cloud banks above the valleys and along the horizon. Costs a half-resolution ray march.", "LowClouds" );

    CheckRow( "Dynamic Weather", &settings.DynamicWeather,
        "Each day gets its own weather - clear, cloudy or overcast - derived from the game's sky. Needs Atmospheric Scattering." );
    ImGui::BeginDisabled( !settings.DynamicWeather );
    SliderFloatRow( "Weather Variety", "##WeatherVariety", &settings.WeatherVariety, 0.0f, 1.0f );
    ImGui::EndDisabled();

    CheckRow( "Rain", &settings.EnableRain, nullptr, "Rain" );
    ImGui::BeginDisabled( !settings.EnableRain );
    CheckRow( "Rain Effects", &settings.EnableRainEffects,
        "Wet surfaces, puddles and splashes while it rains.", "RainEffects" );
    ImGui::EndDisabled();

    CheckRow( "Rain Falls as Snow", &settings.RainAsSnow,
        "Gothic's rain is drawn as snow (falling flakes, no wet ground). The only way to get snow in Gothic 1.", "RainAsSnow" );
    CheckRow( "Ground Snow", &settings.GroundSnow,
        "While it snows, snow settles on open ground over a few minutes (not under roofs, in caves or under trees) and melts some minutes after it stops.", "GroundSnow" );
    ImGui::BeginDisabled( !settings.GroundSnow );
    CheckRow( "Footprints", &settings.SnowFootprints,
        "Characters within ~25 m leave footprints in the settled snow; they fill in while it snows and fade as it melts.", "SnowFootprints" );
    // D3D11: feature level 11 and the deferred renderer (D3D11SnowShell)
    if ( IsD3D12() || !FeatureLevel10Compatibility ) {
        const bool forwardPlus = !IsD3D12() && settings.RendererMode == GothicRendererSettings::RM_ForwardPlus;
        CheckRow( "Snow as Geometry", &settings.SnowGeometry, forwardPlus
            ? "Within ~40 m the settled snow is a real layer over the ground that characters wade through. Costs some GPU time.\n\n"
              "D3D11: only with the Deferred renderer."
            : "Within ~40 m the settled snow is a real layer over the ground that characters wade through. Costs some GPU time.",
            "SnowGeometry" );
        ImGui::BeginDisabled( !settings.SnowGeometry );
        SliderFloatRow( "Snow Layer Depth", "##SnowGeometryDepth", &settings.SnowGeometryDepth, 0.0f, 150.0f, "%.0f cm",
            "How thick full snow is as geometry." );
        ImGui::EndDisabled();
    }
#if defined( BUILD_GOTHIC_2_6_fix ) && !defined( BUILD_SPACER )
    CheckRow( "Footstep Crunch", &settings.SnowFootsteps,
        "Steps in settled snow crunch instead of the ground's usual sound. Needs Data\\GD3D11_Snow.vdf." );
#endif
    ImGui::EndDisabled();
    CheckRow( "Snow on Characters", &settings.ActorSnow,
        "Characters gather snow while outdoors in snowfall and get wet in the rain; it melts and dries slowly.", "ActorSnow" );

    constexpr ListItem<GothicRendererSettings::E_WaterWaves> waterWaves[] = {
        { "Off", GothicRendererSettings::WATER_WAVES_OFF, "Flat water surfaces, and no other material waves either." },
        { "Original", GothicRendererSettings::WATER_WAVES_ORIGINAL, "Gothic's own waves: each vertex bobs on the material's wave grid." },
        { "DX11", GothicRendererSettings::WATER_WAVES_D3D11, "A smooth rolling swell that also sways the surface sideways." },
    };
    // A runtime mode on D3D12, a shader permutation on D3D11
    ComboRow( "Water Waves", "##WaterWaves", waterWaves, &settings.WaterWaves,
        "Other materials with a wave mode always move with Gothic's own waves unless this is Off.", [&] {
        if ( !IsD3D12() ) shadersToReload |= ShaderCategory::Water;
    } );
    ImGui::BeginDisabled( settings.WaterWaves == GothicRendererSettings::WATER_WAVES_OFF );
    CheckRow( "Waving Objects", &settings.ObjectMaterialWaves,
        "Also moves objects (static VOBs) whose material has a wave mode. Gothic itself only waves the level mesh, so a flag texture on a table or chest moves as a whole.", "ObjectMaterialWaves" );
    ImGui::EndDisabled();

#if defined( BUILD_GOTHIC_2_6_fix ) && !defined( PUBLIC_RELEASE )
    if ( IsD3D12() && settings.WaterWaves == GothicRendererSettings::WATER_WAVES_D3D11 ) {
        CheckRow( "Water Tessellation", &settings.WaterTessellation,
            "Evaluates the DX11 waves on a finely tessellated water mesh that adapts to distance, instead of only at Gothic's coarse vertices. Big lakes only get their full detail after the next world load. The FFT sea (Water Simulation) is always tessellated." );
        ImGui::BeginDisabled( !settings.WaterTessellation );
        SliderIntRow( "Tessellation Detail", "##WaterTessellationMaxFactor", &settings.WaterTessellationMaxFactor, 4, 64, "%d",
            "Maximum subdivision per water edge. Lower is faster; near the camera the wave spacing is about 38 m divided by this." );
        ImGui::EndDisabled();
    }
#endif //BUILD_GOTHIC_2_6_fix && !PUBLIC_RELEASE

#ifndef PUBLIC_RELEASE
    if ( IsD3D12() ) {
        CheckRow( "World Tessellation", &settings.WorldTessellation,
            "Smooths the terrain and buildings by tessellating the world mesh near the camera; hard edges stay sharp. Needs Vertex Pulling (D3D12/Vulkan). Objects and decals resting on smoothed terrain can float or sink slightly." );
        ImGui::BeginDisabled( !settings.WorldTessellation );
        SliderIntRow( "World Tessellation Detail", "##WorldTessellationMaxFactor", &settings.WorldTessellationMaxFactor, 1, 16, "%d",
            "Maximum subdivision per world triangle edge. Lower is faster." );
        SliderFloatRow( "World Tessellation Range", "##WorldTessellationRange", &settings.WorldTessellationRange, 500.0f, 20000.0f, "%.0f",
            "Distance in world units up to which the world is smoothed; it fades out over the last quarter." );
        SliderFloatRow( "World Tessellation Strength", "##WorldTessellationStrength", &settings.WorldTessellationStrength, 0.0f, 1.0f, "%.2f",
            "How strongly surfaces are rounded. 0 keeps the original shape." );
        ImGui::EndDisabled();
    }

    if ( IsD3D12() ) {
        CheckRow( "Height Map Shading", &settings.HeightMapShading,
            "Micro shadows from the sun, cavity occlusion, and normals for materials without a normal map, from <texture>_HEIGHT.DDS height maps (R channel, 0.5 = rest surface). Materials without a height map are unaffected." );
        ImGui::BeginDisabled( !settings.HeightMapShading );
        SliderFloatRow( "Height Map Depth (cm)", "##HeightMapDepth", &settings.HeightMapDepth, 0.0f, 50.0f, "%.1f",
            "Peak-to-peak height of the height maps in cm. Also drives the displacement when World Tessellation is on. 0 disables height effects." );
        SliderIntRow( "Height Map Shadow Quality", "##HeightMapShadowSteps", &settings.HeightMapShadowSteps, 0, 32, "%d",
            "Ray steps for the sun's micro shadows. 0 turns them off; higher is smoother and slower." );
        SliderFloatRow( "Height Map Range", "##HeightMapRange", &settings.HeightMapRange, 2000.0f, 20000.0f, "%.0f",
            "How far height shading and parallax reach, in world units; they fade out over the last quarter." );
        CheckRow( "Parallax", &settings.HeightMapPom,
            "Parallax occlusion mapping: gives height maps apparent depth beyond the tessellation range (everywhere when World Tessellation is off)." );
        ImGui::BeginDisabled( !settings.HeightMapPom );
        SliderIntRow( "Parallax Steps", "##HeightMapPomSteps", &settings.HeightMapPomSteps, 8, 64, "%d",
            "Ray steps of the parallax search. Higher is better quality and slower." );
        CheckRow( "Parallax Silhouettes", &settings.HeightMapSilhouettes,
            "Curved edges are cut out by the parallax ray. Needs Parallax." );
        ImGui::EndDisabled();
        ImGui::EndDisabled();
    }
#endif // !PUBLIC_RELEASE

    constexpr ListItem<GothicRendererSettings::E_WaterSimulation> waterSims[] = {
        { "Off", GothicRendererSettings::WATER_SIM_OFF, "The sea uses the Water Waves mode above." },
        { "Low", GothicRendererSettings::WATER_SIM_LOW, "Simulated ocean waves, 3 cascades of 128x128." },
        { "Medium", GothicRendererSettings::WATER_SIM_MEDIUM, "Simulated ocean waves, 4 cascades of 256x256." },
        { "High", GothicRendererSettings::WATER_SIM_HIGH, "Simulated ocean waves, 4 cascades of 512x512. Medium on D3D11." },
    };
    ComboRow( "Ocean Simulation", "##WaterSimulation", waterSims, &settings.WaterSimulation,
        "Physically based sea waves with choppy crests and whitecaps, on the sea only. Needs hardware tessellation and compute shaders; uses video memory. Switching it on from Off takes effect on the next world load." );
    ImGui::BeginDisabled( settings.WaterSimulation == GothicRendererSettings::WATER_SIM_OFF );
    SliderFloatRow( "Sea State", "##WaterSeaState", &settings.WaterSeaState, 0.0f, 3.0f, "%.1f",
        "0 = calm, 1 = moderate, 2 = rough, 3 = storm. Rain roughens the sea towards 2, thunderstorms towards 3." );
    SliderFloatRow( "Wave Height", "##WaterWaveScale", &settings.WaterWaveScale, 0.0f, 3.0f );
    SliderFloatRow( "Wave Choppiness", "##WaterChoppiness", &settings.WaterChoppiness, 0.0f, 2.0f );
    SliderFloatRow( "Wind Direction", "##WaterWindAngle", &settings.WaterWindAngle, -180.0f, 180.0f, "%.0f" );
    CheckRow( "Changing Wind", &settings.WaterWindDrift, "The wind direction wanders over the course of each day, around the direction above." );
    ImGui::EndDisabled();

    constexpr ListItem<GothicRendererSettings::E_OceanColor> oceanColors[] = {
        { "Natural", GothicRendererSettings::OCEAN_COLOR_NATURAL, "Coastal sea water with the classic water texture, in every world." },
        { "Per World", GothicRendererSettings::OCEAN_COLOR_PER_WORLD, "Clear turquoise sea in Jharkendar, natural elsewhere." },
        { "Tropical", GothicRendererSettings::OCEAN_COLOR_TROPICAL, "Clear turquoise sea without the water texture, in every world." },
        { "Custom", GothicRendererSettings::OCEAN_COLOR_CUSTOM, "Pick the tint and clarity yourself." },
    };
    ComboRow( "Ocean Color", "##OceanColor", oceanColors, &settings.OceanColor,
        "Look of the open sea. Lakes and rivers keep their texture color." );
    if ( settings.OceanColor == GothicRendererSettings::OCEAN_COLOR_CUSTOM ) {
        Label( "Ocean Tint", "Hue only; the water keeps its brightness." );
        ImGui::ColorEdit3( "##OceanCustomColor", &settings.OceanCustomColor.x );
        SliderFloatRow( "Ocean Tint Strength", "##OceanCustomColorStrength", &settings.OceanCustomColorStrength, 0.0f, 1.0f );
        SliderFloatRow( "Ocean Clarity", "##OceanCustomClarity", &settings.OceanCustomClarity, 0.0f, 1.0f, "%.2f",
            "0 = dense coastal water, 1 = clear tropical water you can see the floor through." );
        SliderFloatRow( "Ocean Texture", "##OceanCustomTexture", &settings.OceanCustomTexture, 0.0f, 1.0f, "%.2f",
            "How much of the water texture shows on the sea. 1 = classic GD3D11 water." );
    }

    constexpr ListItem<GothicRendererSettings::E_WaterShoreFoam> shoreFoams[] = {
        { "Off", GothicRendererSettings::WATER_FOAM_OFF },
        { "Ocean", GothicRendererSettings::WATER_FOAM_OCEAN, "Surf along the shores of the sea ([Display] OceanIdentifiers)." },
        { "All Water", GothicRendererSettings::WATER_FOAM_ALL, "The sea, plus gentler foam along lakes and rivers." },
    };
    ComboRow( "Shore Foam", "##WaterShoreFoam", shoreFoams, &settings.WaterShoreFoam,
        "Foam where the water gets shallow, with swash lines running up the shore." );
    constexpr ListItem<GothicRendererSettings::E_WaterShoreFoamStyle> shoreFoamStyles[] = {
        { "Simple", GothicRendererSettings::WATER_FOAM_STYLE_SIMPLE, "Foam bands from the water depth under each pixel. No waves." },
        { "Coast Simulation", GothicRendererSettings::WATER_FOAM_STYLE_COAST,
            "Waves roll in along the coast, break in the shallows and carry the foam up the beach and back.\n"
            "With Ocean Simulation on, the simulated sea runs up to the surf zone and the swell rolls the surface in.\n"
            "Bakes a map of the coastline when the world loads (or when you switch to it)." },
    };
    ImGui::BeginDisabled( settings.WaterShoreFoam == GothicRendererSettings::WATER_FOAM_OFF );
    ComboRow( "Shore Foam Style", "##WaterShoreFoamStyle", shoreFoamStyles, &settings.WaterShoreFoamStyle );
    ImGui::EndDisabled();

#if defined(BUILD_GOTHIC_2_6_fix) || defined(BUILD_GOTHIC_1_CLASSIC)
#if defined(BUILD_GOTHIC_1_CLASSIC)
    if ( haveWindAnimations )
#endif
    {
        ImGui::SeparatorText( "Vegetation" );

        bool windEffect = settings.WindQuality != GothicRendererSettings::EWindQuality::WIND_QUALITY_NONE;
        if ( CheckRow( "Wind", &windEffect, "Trees, grass and wheat wave in the wind.", "Wind" ) ) {
            settings.WindQuality = windEffect
                ? GothicRendererSettings::EWindQuality::WIND_QUALITY_ADVANCED
                : GothicRendererSettings::EWindQuality::WIND_QUALITY_NONE;
            shadersToReload |= ShaderCategory::Other;
        }

        ImGui::BeginDisabled( !windEffect );
        SliderFloatRow( "Wind Strength", "##WindStrength", &settings.GlobalWindStrength, 0.1f, 5.0f );
        ImGui::EndDisabled();
    }

    if ( CheckRow( "Hero Affects Objects", &settings.HeroAffectsObjects,
        "Grass and wheat move when the player runs through it.", "HeroAffectsObjects" ) ) {
        shadersToReload |= ShaderCategory::Other;
    }
#endif //BUILD_GOTHIC_2_6_fix

    CheckRow( "Soft Foliage Edges", &settings.SoftAlphaEdges,
        "Leaves, twigs and other cut-out textures fade out at their edges instead of ending in hard pixels.", "SoftAlphaEdges" );

    if ( IsD3D12() ) {
        CheckRow( "Backlit Vegetation", &settings.BacklitVegetation,
            "Sun and moonlight shine through leaves and thin plants when they are between you and the light.",
            "BacklitVegetation" );
    }

    ImGui::EndTabItem();
}

void RenderWorldTab( GothicRendererSettings& settings ) {
    if ( !ImGui::BeginTabItem( "World" ) ) {
        return;
    }

    ImGui::SeparatorText( "Draw Distance" );

    SliderIntRow( "World", "##SectionDrawRadius", &settings.SectionDrawRadius, 1, 20, "%d",
        "How many world chunks around the camera are drawn." );
    DistanceRow( "Objects", "##OutdoorVobDrawRadius", &settings.OutdoorVobDrawRadius, 10.0f, 1000.0f );
    DistanceRow( "Small Objects", "##OutdoorSmallVobDrawRadius", &settings.OutdoorSmallVobDrawRadius, 10.0f, 1000.0f );
    DistanceRow( "Indoor Objects", "##IndoorVobDrawRadius", &settings.IndoorVobDrawRadius, 10.0f, 1000.0f );
    DistanceRow( "NPCs", "##SkeletalMeshDrawRadius", &settings.SkeletalMeshDrawRadius, 10.0f, 500.0f );
    DistanceRow( "Effects", "##VisualFXDrawRadius", &settings.VisualFXDrawRadius, 1.0f, 500.0f,
        "Draw distance for torches, spells, campfires and other special effects." );

    ImGui::SeparatorText( "Culling" );

    CheckRow( "Portal Culling", &settings.EnablePortalCulling,
        "Skip rooms the camera cannot see into through any doorway. Portal-compiled worlds only." );
    CheckRow( "Occlusion Culling", &settings.EnableOcclusionCulling,
        "Hides objects that are not visible by camera. Doesn't work properly, turn off if you don't play on potato." );

    ImGui::SeparatorText( "Objects" );

    CheckRow( "Animate Static Objects", &settings.AnimateStaticVobs );
    CheckRow( "Draw World Section Intersections", &settings.DrawSectionIntersections,
        "Draws every world chunk that intersects with the GD3D11 world draw distance." );

#ifdef BUILD_GOTHIC_1_08k
    CheckRow( "Forest Portals", &settings.DrawG1ForestPortals,
        "The darkening textures Gothic 1 places around forests and some doors." );
    CheckRow( "Highlight Interactive Focus", &settings.G1HighlightInteractiveFocus,
        "Brightens whatever the player currently has in focus." );
#endif

    ImGui::EndTabItem();
}

void RenderSystemTab( ImGuiShim& shim, GothicRendererSettings& settings ) {
    if ( !ImGui::BeginTabItem( "System" ) ) {
        return;
    }

    ImGui::SeparatorText( "Interface" );

    constexpr ListItem<GothicRendererSettings::E_InventoryRenderMode> inventoryModes[] = {
        { "Original", GothicRendererSettings::INVENTORY_RENDER_ORIGINAL, "ZenGin renders every slot's item on its own." },
        { "RenderItem", GothicRendererSettings::INVENTORY_RENDER_RENDERITEM,
            "Batched item previews, tiles and labels.\nBypasses plugins that hook oCItem::RenderItem." },
    };
    ImGui::BeginDisabled( !InventoryRenderer::IsSupported() );
    ComboRow( "Inventory Rendering", "##InventoryRenderMode", inventoryModes, &settings.InventoryRenderMode,
        "How item previews in inventories, chests and trade screens are drawn.\nA fully reimplemented container layout (Full) is planned." );
    ImGui::EndDisabled();

    ImGui::BeginDisabled( settings.InventoryRenderMode != GothicRendererSettings::INVENTORY_RENDER_ORIGINAL );
    CheckRow( "Fast Inventory Rendering", &settings.FastInventoryRendering,
        "Skips ZenGin's per-slot pseudo-world render for inventory items. Original mode only." );
    ImGui::EndDisabled();
    CheckRow( "Native UI renderer", &settings.NativeUIRenderer,
        "Draws Gothic's 2D UI through the batched native renderer.\nOff = the old fixed-function emulation, for comparison.");
    CheckRow( "Allow Numpad Keys", &settings.AllowNumpadKeys,
        "Lets the mod's debug hotkeys on the numpad through to the engine." );

    ImGui::SeparatorText( "Performance" );

    CheckRow( "Threaded Shadow Culling", &settings.ThreadedShadowCulling,
        "Culls the shadow cascades on worker threads instead of the render thread.\n"
        "Off by default on NVIDIA with D3D12/Vulkan, where it has caused crashes." );
    if ( IsD3D12() ) {
        CheckRow( "Accurate Normals [*]", &settings.AccurateNormals,
            "Precision of the surface normals ambient occlusion and global illumination read. Off halves\n"
            "their bandwidth for about a degree of error, which helps integrated GPUs.\n"
            "[*] Applies after a restart." );
    }

    ImGui::SeparatorText( "Memory" );

    {
        // D3D12 bakes the scene-colour format into every PSO, so it only reads this at startup.
        const bool d3d12 = IsD3D12();
        const bool uavOk = Engine::GraphicsEngine->GetDeviceCapabilities().TypedUAVLoadAdditionalFormats;
        std::string tip =
            "Halves the backbuffer's memory and bandwidth cost at a small quality loss.\n"
            "Recommended for APUs and low end GPUs";
        if ( d3d12 ) {
            tip += uavOk ? "\n\nTakes effect after a restart."
                         : "\n\nUnavailable: this device can't use R11G11B10 as a typed UAV.";
        }
        const bool taa = settings.AntiAliasingMode == GothicRendererSettings::AA_TAA;
        if ( taa ) {
            tip += "\n\nIgnored while TAA is enabled: TAA needs the full-precision backbuffer.";
        }
        ImGui::BeginDisabled( ( d3d12 && !uavOk ) || taa );
        if ( CheckRow( "Compress Backbuffer", &settings.CompressBackBuffer, tip.c_str() ) ) {
            Engine::GAPI->UpdateCompressBackBuffer();
        }
        ImGui::EndDisabled();
    }

    CheckRow( "Optimize Meshes On Load", &settings.EnableMeshOptimization,
        "Reorders geometry for GPU cache locality when a world is first converted. This is\n"
        "most of what makes a big world slow to load; each world only pays for it once.\n"
        "Takes effect on the next world load." );

    ImGui::SeparatorText( "Troubleshooting" );

    CheckRow( "Classic Settings Window", &shim.UseClassicSettingsWindow,
        "Switches back to the pre-tab settings window. Everything not listed here lives in\n"
        "the advanced windows (CTRL+F11) either way." );

    // D3D11 only: D3D12 clusters its lights, renders the cascades layered and issues indirect draws
    // unconditionally, so there is nothing to switch off over there.
    if ( !IsD3D12() ) {
        const auto& caps = Engine::GraphicsEngine->GetDeviceCapabilities();

        CheckRow( "Clustered Lighting", &settings.EnableTiledLighting,
            "Culls point lights in a compute shader instead of drawing each one on its own. Fewer\n"
            "draw calls and less overdraw - turn it off if lit scenes come out wrong." );

        if ( !caps.FeatureLevel10Only ) {
            constexpr ListItem<GothicRendererSettings::E_FeatureOverride> featureOverrides[] = {
                { "Auto", GothicRendererSettings::FEATURE_AUTO },
                { "Off", GothicRendererSettings::FEATURE_FORCE_OFF },
                { "On", GothicRendererSettings::FEATURE_FORCE_ON },
            };
            auto applyCaps = [&settings, &caps] { settings.ApplyDeviceCapabilities( caps ); };

            ComboRow( "Layered Shadow Rendering", "##LayeredRendering", featureOverrides,
                &settings.DebugSettings.FeatureSet.UseLayeredRenderingOverride,
                DeviceTooltip( "Renders every shadow cascade in one layered pass instead of one draw per\n"
                    "cascade. Force it off if shadows are missing or land in the wrong cascade.",
                    caps.LayeredRendering ).c_str(), applyCaps );

            ComboRow( "Use MultiDrawIndirect", "##UseMDI", featureOverrides,
                &settings.DebugSettings.FeatureSet.UseMDIOverride,
                DeviceTooltip( "Merges instanced draws through a GPU driver extension (AMD, Nvidia, Intel).\n"
                    "Takes effect on the next restart.", caps.MultiDrawIndirect ).c_str(), applyCaps );
        }
    }

    ImGui::TextDisabled( "Advanced settings: CTRL+F11" );

    if ( ImGui::Button( "Reset All Settings", ImVec2( LabelWidth, 0 ) ) ) {
        settings.ResetToDeviceDefaults();
        Engine::GraphicsEngine->ReloadShaders( ShaderCategory::All );
    }
    ImGui::SetItemTooltip( "Reset all settings to their default values." );
    ImGui::SameLine();
    if ( ImGui::Button( "Reload Shaders" ) ) {
        Engine::GraphicsEngine->ReloadShaders( ShaderCategory::All );
    }

    ImGui::EndTabItem();
}

/** A bright box above the tabs while the graphics driver's shader cache takes a large part of the game's 4 GB. */
void RenderDriverCacheWarning() {
    static DriverCache::Usage usage;
    if ( ImGui::IsWindowAppearing() ) usage = DriverCache::Query();
    if ( usage.MappedBytes < DriverCache::kLargeBytes ) return;

    ImGui::PushStyleColor( ImGuiCol_ChildBg, IM_COL32( 120, 45, 0, 255 ) );
    ImGui::PushStyleColor( ImGuiCol_Border, IM_COL32( 255, 170, 0, 255 ) );
    ImGui::PushStyleVar( ImGuiStyleVar_ChildBorderSize, 2.0f );
    if ( ImGui::BeginChild( "##DriverCacheWarning", ImVec2( 0, 0 ), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY ) ) {
        ImGui::PushStyleColor( ImGuiCol_Text, IM_COL32( 255, 215, 90, 255 ) );
        ImGui::TextWrapped( "The %s driver's shader cache takes %u MB of the game's memory", usage.Vendor, AddressSpace::Mib( usage.MappedBytes ) );
        ImGui::PopStyleColor();
        const std::string files = usage.FilePrefix.empty() ? "the files in its folder" : "the files starting with \"" + usage.FilePrefix + "\"";
        ImGui::TextWrapped( "Gothic can only use 4 GB in total, so this can lead to crashes. To free it, quit the game and delete %s. "
            "The driver creates them again; the next start takes longer once.", files.c_str() );
        if ( !usage.Folder.empty() ) {
            if ( ImGui::Button( "Open Cache Folder" ) ) {
                ShellExecuteW( nullptr, L"open", usage.Folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL );
            }
            ImGui::SetItemTooltip( "%s", reinterpret_cast<const char*>( usage.Folder.u8string().c_str() ) );
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor( 2 );
}

/** Preset combo + save button, drawn above the tabs so they apply to whatever tab is open. */
void RenderHeader( GothicRendererSettings& settings ) {
    constexpr ListItem<GothicRendererSettings::E_GraphicsPreset> graphicsPresets[] = {
        { "Custom", GothicRendererSettings::E_GraphicsPreset::GRAPHICS_CUSTOM },
        { "Very Low", GothicRendererSettings::E_GraphicsPreset::GRAPHICS_VERY_LOW },
        { "Low", GothicRendererSettings::E_GraphicsPreset::GRAPHICS_LOW },
        { "Medium", GothicRendererSettings::E_GraphicsPreset::GRAPHICS_MEDIUM },
        { "High", GothicRendererSettings::E_GraphicsPreset::GRAPHICS_HIGH },
        { "Very High", GothicRendererSettings::E_GraphicsPreset::GRAPHICS_VERY_HIGH },
    };

    ImText( "Graphics Preset", ImVec2( LabelWidth, 0 ) );
    ImGui::SameLine();
    ImGui::SetNextItemWidth( 250 );
    if ( ImComboBox( "##GraphicsPreset", graphicsPresets, &settings.GraphicsPreset,
        [&settings] { settings.ApplyGraphicsPreset(); } ) ) {
        ImGui::EndCombo();
    }
    ImGui::SameLine();

    const auto worldSettingsPath = Engine::GAPI->GetLoadedWorldSettingsPath( false );
    const bool isInWorld = !worldSettingsPath.empty();
    const bool hasWorldSettings = Toolbox::FileExists( worldSettingsPath );
    const bool saveForWorld = ( ImGui::GetIO().KeyCtrl || hasWorldSettings ) && isInWorld;

    const bool saved = ImGui::Button( "Save Settings", ImVec2( ImGui::GetContentRegionAvail().x, 0 ) );
    if ( saveForWorld ) {
        ImGui::SetItemTooltip( "Save settings to \"%s\"", worldSettingsPath.c_str() );
    } else {
        ImGui::SetItemTooltip( "Save settings.\nCTRL+Click to save just for the current world." );
    }
    if ( saved ) {
        Engine::GraphicsEngine->OnUIEvent( BaseGraphicsEngine::UI_ClosedSettings );
        if ( saveForWorld ) {
            Engine::GAPI->SaveRendererWorldSettings( settings );
        } else {
            Engine::GAPI->SaveRendererWorldSettings( settings, MENU_SETTINGS_FILE );
        }
        Engine::GAPI->SaveMenuSettings( MENU_SETTINGS_FILE );
    }

    ImGui::Separator();
}

} // namespace

void ImGuiSettings::RenderWindow( ImGuiShim& shim ) {
    IM_ASSERT( ImGui::GetCurrentContext() != NULL && "Missing Dear ImGui context!" );
    IMGUI_CHECKVERSION();

    static std::string title;
    if ( title.empty() ) {
        title.append( "GD3D11 " ).append( VERSION_NUMBER );
        if ( Engine::GraphicsEngine ) {
            switch ( Engine::GraphicsEngine->GetBackendAPI() ) {
            case EGraphicsEngineBackend::D3D12: title.append( " - Dx12" ); break;
            case EGraphicsEngineBackend::Vulkan: title.append( " - Vulkan" ); break;
            default: title.append( " - Dx11" ); break;
            }
        }
#ifdef IS_DEV_BUILD
        title.append( " (" BUILD_DATE ")" );
#endif
    }

    // TIP: Don't use ImGui::GetMainViewport for framebuffer sizes since GD3D11 can undersample or
    // oversample the game. Use whatever resolution the engine reports instead.
    const auto windowSize = shim.CurrentResolution;
    ImGui::SetNextWindowPos( ImVec2( windowSize.x / 2.0f, windowSize.y / 2.0f ), ImGuiCond_Once, ImVec2( 0.5f, 0.5f ) );
    ImGui::SetNextWindowSize( ImVec2( 720, 640 ), ImGuiCond_Once );

    ShaderCategory shadersToReload = ShaderCategory::None;
    ImVec2 anchorMin{}, anchorMax{};

    if ( ImGui::Begin( title.c_str(), nullptr, ImGuiWindowFlags_NoCollapse ) ) {
        GothicRendererSettings& settings = Engine::GAPI->GetRendererState().RendererSettings;
        FixupSettings( settings );

        ImGui::PushFont( nullptr, 18 );
        RenderDriverCacheWarning();
        RenderHeader( settings );

        if ( ImGui::BeginTabBar( "##SettingsTabs" ) ) {
            RenderDisplayTab( shim, settings );
            RenderGraphicsTab( settings, shadersToReload );
            RenderEffectsTab( settings, shadersToReload );
            RenderWorldTab( settings );
            RenderSystemTab( shim, settings );

            ImGui::EndTabBar();
        }
        ImGui::PopFont();

        anchorMin = ImGui::GetWindowPos();
        anchorMax = ImVec2( anchorMin.x + ImGui::GetWindowWidth(), anchorMin.y + ImGui::GetWindowHeight() );
    }
    ImGui::End();

    // Separate window, so it has to come after this one's End().
    ImPreview::DrawPinned( anchorMin, anchorMax );

    if ( shadersToReload != ShaderCategory::None ) {
        Engine::GraphicsEngine->ReloadShaders( shadersToReload );
    }
}
