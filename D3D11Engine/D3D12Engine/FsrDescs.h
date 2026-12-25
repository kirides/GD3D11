#pragma once
// What the renderer asks of FFX in-process (D3D12Fsr.cpp). RenderHost/Fsr.cpp asks the same of AMD's signed FidelityFX API: keep both alike.
// Temporal flags mirror D3D11PFX_FSR3::Init: reversed-Z infinite projection, linear HDR, no pre-exposure.
#include <cfloat>
#include <FidelityFX/upscalers/fsr1/include/ffx_fsr1.h>
#include <FidelityFX/upscalers/fsr3/include/ffx_fsr2.h>
#include <FidelityFX/upscalers/fsr3/include/ffx_fsr3upscaler.h>

namespace FsrDescs {
    /** `hdr11`: the output is R11G11B10_FLOAT, else R16G16B16A16_FLOAT. */
    inline FfxFsr1ContextDescription Context1( const FfxApiDimensions2D& render, const FfxApiDimensions2D& display, bool hdr11, const FfxInterface& backend ) {
        FfxFsr1ContextDescription desc = {};
        // EASU + RCAS straight on linear HDR, like D3D11PFX_FSR1. The late order has its own draws and no context.
        desc.flags = FFX_FSR1_ENABLE_RCAS;
        desc.outputFormat = hdr11 ? FFX_API_SURFACE_FORMAT_R11G11B10_FLOAT : FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
        desc.maxRenderSize = render;
        desc.displaySize = display;
        desc.backendInterface = backend;
        return desc;
    }
    inline FfxFsr2ContextDescription Context2( const FfxApiDimensions2D& render, const FfxApiDimensions2D& display, const FfxInterface& backend ) {
        FfxFsr2ContextDescription desc = {};
        desc.flags = FFX_FSR2_ENABLE_HIGH_DYNAMIC_RANGE | FFX_FSR2_ENABLE_AUTO_EXPOSURE
            | FFX_FSR2_ENABLE_DEPTH_INVERTED | FFX_FSR2_ENABLE_DEPTH_INFINITE | FFX_FSR2_ENABLE_DYNAMIC_RESOLUTION;
        desc.maxRenderSize = render;
        desc.displaySize = display;
        desc.backendInterface = backend;
        return desc;
    }
    inline FfxFsr3UpscalerContextDescription Context3( const FfxApiDimensions2D& render, const FfxApiDimensions2D& display, const FfxInterface& backend ) {
        FfxFsr3UpscalerContextDescription desc = {};
        desc.flags = FFX_FSR3UPSCALER_ENABLE_HIGH_DYNAMIC_RANGE | FFX_FSR3UPSCALER_ENABLE_AUTO_EXPOSURE
            | FFX_FSR3UPSCALER_ENABLE_DEPTH_INVERTED | FFX_FSR3UPSCALER_ENABLE_DEPTH_INFINITE
            | FFX_FSR3UPSCALER_ENABLE_DYNAMIC_RESOLUTION;
        desc.maxRenderSize = render;
        desc.maxUpscaleSize = display;
        desc.backendInterface = backend;
        return desc;
    }

    /** One frame's input. Exposure stays null (AUTO_EXPOSURE) and so does transparency-and-composition (nothing writes one). */
    struct Frame {
        FfxCommandList CommandList = {};
        FfxApiResource Color = {}, Depth = {}, Velocity = {}, Reactive = {}, Output = {}, Shared[3] = {};   // Shared in kSharedNames order
        FfxApiDimensions2D RenderSize = {}, UpscaleSize = {};
        FfxApiFloatCoords2D Jitter = {};    // pixels
        bool  Sharpen = false, Reset = false;
        float Sharpness = 0.0f, FrameTimeDelta = 0.0f, CameraFar = 0.0f, FovY = 0.0f;
    };

    inline FfxFsr1DispatchDescription Dispatch1( const Frame& f ) {
        FfxFsr1DispatchDescription dd = {};
        dd.commandList = f.CommandList;
        dd.color = f.Color;
        dd.output = f.Output;
        dd.renderSize = f.RenderSize;
        dd.enableSharpening = f.Sharpen;
        dd.sharpness = f.Sharpness;
        return dd;
    }
    /** The fields FSR 2 and 3 have in common. */
    template <typename T>
    void Temporal( T& dd, const Frame& f ) {
        dd.commandList = f.CommandList;
        dd.color = f.Color;
        dd.depth = f.Depth;
        dd.motionVectors = f.Velocity;
        dd.reactive = f.Reactive;
        dd.output = f.Output;
        dd.jitterOffset = f.Jitter;
        dd.motionVectorScale = { static_cast<float>( f.RenderSize.width ), static_cast<float>( f.RenderSize.height ) };   // velocity is in UVs
        dd.renderSize = f.RenderSize;
        dd.enableSharpening = f.Sharpen;
        dd.sharpness = f.Sharpness;
        dd.frameTimeDelta = f.FrameTimeDelta;
        dd.preExposure = 1.0f;              // exposure is applied by the tonemap, after the upscale
        dd.reset = f.Reset;
        dd.cameraNear = FLT_MAX;            // DEPTH_INVERTED | DEPTH_INFINITE: "near" is at infinity, "far" the real near plane
        dd.cameraFar = f.CameraFar;
        dd.cameraFovAngleVertical = f.FovY;
        dd.viewSpaceToMetersFactor = 0.01f; // ZENGIN world units are centimetres
    }
    inline FfxFsr2DispatchDescription Dispatch2( const Frame& f ) {
        FfxFsr2DispatchDescription dd = {};
        Temporal( dd, f );
        return dd;
    }
    inline FfxFsr3UpscalerDispatchDescription Dispatch3( const Frame& f ) {
        FfxFsr3UpscalerDispatchDescription dd = {};
        Temporal( dd, f );
        dd.dilatedDepth = f.Shared[0];
        dd.dilatedMotionVectors = f.Shared[1];
        dd.reconstructedPrevNearestDepth = f.Shared[2];
        dd.upscaleSize = f.UpscaleSize;
        return dd;
    }

    /** DXGI format of an FSR 3 shared resource; anything new means the SDK changed and is reported. */
    inline DXGI_FORMAT DxgiFormat( uint32_t fmt ) {
        switch ( fmt ) {
        case FFX_API_SURFACE_FORMAT_R32_FLOAT:    return DXGI_FORMAT_R32_FLOAT;      // dilatedDepth
        case FFX_API_SURFACE_FORMAT_R16G16_FLOAT: return DXGI_FORMAT_R16G16_FLOAT;   // dilatedMotionVectors
        case FFX_API_SURFACE_FORMAT_R32_UINT:     return DXGI_FORMAT_R32_UINT;       // reconstructedPrevNearestDepth
        default:                                  return DXGI_FORMAT_UNKNOWN;
        }
    }
    /** The three textures FSR 3 makes the application own, in kSharedNames order. */
    inline void SharedDescs( const FfxFsr3UpscalerSharedResourceDescriptions& shared, D3D12_RESOURCE_DESC out[3] ) {
        const FfxCreateResourceDescription* descs[3] = { &shared.dilatedDepth, &shared.dilatedMotionVectors, &shared.reconstructedPrevNearestDepth };
        for ( int i = 0; i < 3; ++i ) {
            const FfxApiResourceDescription& src = descs[i]->resourceDescription;
            D3D12_RESOURCE_DESC& dd = out[i] = {};
            dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            dd.Width = src.width;
            dd.Height = src.height;
            dd.DepthOrArraySize = 1;
            dd.MipLevels = src.mipCount ? static_cast<UINT16>( src.mipCount ) : UINT16( 1 );
            dd.Format = DxgiFormat( src.format );
            dd.SampleDesc.Count = 1;
            dd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        }
    }
    constexpr const wchar_t* kSharedNames[3] = { L"Fsr3DilatedDepth", L"Fsr3DilatedMotionVectors", L"Fsr3ReconstructedPrevNearestDepth" };
}
