// Targets that exist only while a setting reads them: AO, XeGTAO depth, motion G-buffer, TAA, SSGI (render resolution)
// and the brightness/contrast input (display resolution).
// With the default settings none of them is read, and together they are about 40 bytes per pixel.
#include "../pch.h"
#include "D3D12GraphicsEngine.h"
#include "../Engine.h"
#include "../GothicAPI.h"
#include "../Logger.h"

namespace {
    // A target is released after this many frames without a reader, so flipping through a setting stays cheap.
    constexpr uint32_t kReleaseAfterFrames = 120;
}

uint32_t D3D12GraphicsEngine::WantedOptionalTargets() const {
    const auto& s = Engine::GAPI->GetRendererState().RendererSettings;
    uint32_t wanted = 0;
    if ( s.AoMode != AOMode::AO_NONE ) wanted |= OPT_AO;
    if ( s.AoMode == AOMode::AO_ASSAO ) wanted |= OPT_GTAO | OPT_MOTION;
    if ( s.AntiAliasingMode == GothicRendererSettings::AA_TAA ) wanted |= OPT_TAA | OPT_MOTION;
    if ( s.SsgiSettings.Enabled ) wanted |= OPT_SSGI | OPT_MOTION;
    if ( GothicRendererSettings::IsTemporalUpscaler( static_cast<GothicRendererSettings::E_Upscaler>( WantedFsrKind() ) ) ) wanted |= OPT_MOTION;
    if ( FrameGenerationWanted() != Rhi::FrameGen::None ) wanted |= OPT_MOTION;
    if ( m_Pipelines.VisBuffer || s.DebugSettings.TAA.DisplayVelocity || s.DebugSettings.TAA.DisplayNormals ) wanted |= OPT_MOTION;
    if ( m_Pipelines.GammaCorrect.PSO && GetDisplayCorrection().Active ) wanted |= OPT_DISPLAY_CORRECTION;
    return wanted;
}

void D3D12GraphicsEngine::CreateOptionalTargets( uint32_t targets ) {
    if ( targets & ( OPT_AO | OPT_GTAO ) ) {
        const INT2 aoSize = GetAoTargetResolution( m_Resolution );
        if ( targets & OPT_AO ) CreateAOResources( aoSize );
        if ( targets & OPT_GTAO ) CreateGtaoResources( aoSize );
        m_AoResourceSize = aoSize;
        m_AppliedAoResolution = Engine::GAPI->GetRendererState().RendererSettings.AoResolution;
    }
    if ( targets & OPT_MOTION ) CreateMotionResources( m_Resolution );
    if ( targets & OPT_TAA ) CreateTaaResources( m_Resolution );
    if ( targets & OPT_SSGI ) CreateSsgiResources( m_Resolution );
    if ( targets & OPT_DISPLAY_CORRECTION ) CreateCorrectionInput();
    m_OptionalTargets |= targets;
}

void D3D12GraphicsEngine::ReleaseOptionalTargets( uint32_t targets ) {
    // Heap slots stay allocated; the next create points them at the new resources.
    if ( targets & OPT_AO ) {
        m_AOResourcesReady = false;
        m_AOMask.Reset();
        m_AOBlurTemp.Reset();
        m_AOMaskInPixelState = false;
        m_ActiveAOMaskSrvSlot = m_WhiteTexture ? m_WhiteTexture->GetSrvSlot() : UINT_MAX;   // menus may still bind it
    }
    if ( targets & OPT_GTAO ) {
        m_GtaoResourcesReady = false;
        m_GtaoWorkingDepth.Reset();
    }
    if ( targets & OPT_MOTION ) {
        m_MotionResourcesReady = false;
        m_VelocityBuffer.Reset();
        m_NormalBuffer.Reset();
        m_VisBuffer.Reset();
        m_VelocityInPixelState = false;
        m_VisBufferReadable = false;
    }
    if ( targets & OPT_TAA ) {
        m_TaaResourcesReady = false;
        for ( auto& history : m_TaaHistory ) history.Reset();
        m_TaaSceneOut.Reset();
        m_TaaResult = nullptr;
        m_TaaPrevDepth.Reset();
        m_TaaHistoryValid = false;
        m_TaaPrevDepthValid = false;
    }
    if ( targets & OPT_SSGI ) {
        m_SsgiResourcesReady = false;
        for ( auto& texture : m_SsgiTextures ) texture.Reset();
        m_SsgiHistoryValid = false;
        m_ActiveSsgiSrvSlot = UINT_MAX;
    }
    if ( targets & OPT_DISPLAY_CORRECTION ) {
        m_DrawToCorrectionInput = false;
        m_CorrectionInput.Reset();
    }
    m_OptionalTargets &= ~targets;
}

void D3D12GraphicsEngine::UpdateOptionalTargets() {
    if ( !m_SwapChainReady ) return;
    const uint32_t wanted = WantedOptionalTargets();
    if ( const uint32_t missing = wanted & ~m_OptionalTargets ) {
        // The heap slots may still be read by frames in flight.
        WaitForGpuIdle();
        CreateOptionalTargets( missing );
        Logging::Inf( "D3D12: optional render targets 0x{:x} created.", missing );
    }
    const uint32_t unused = m_OptionalTargets & ~wanted;
    if ( !unused ) {
        m_OptionalUnusedFrames = 0;
        return;
    }
    if ( ++m_OptionalUnusedFrames < kReleaseAfterFrames ) return;
    m_OptionalUnusedFrames = 0;
    WaitForGpuIdle();
    ReleaseOptionalTargets( unused );
    Logging::Inf( "D3D12: optional render targets 0x{:x} released.", unused );
}
