// D3D12GraphicsEngine — post-FX: bloom pyramid, luminance auto-exposure, SMAA, sharpen.
#include "../pch.h"
#include "D3D12GraphicsEngine.h"
#include "D3D12LineRenderer.h"
#include "D3D12VertexBuffer.h"
#include "D3D12Texture.h"
#include "../Engine.h"
#include "../GothicAPI.h"
#include "../WorldObjects.h"
#include "../zCMorphMesh.h"
#include "../zCTexture.h"
#include "../D3D7/MyDirectDrawSurface7.h"
#include "../zCView.h"
#include "../zCModel.h"
#include "../zCMaterial.h"
#include "../zCVob.h"
#include "../zCVobLight.h"
#include "../zCDecal.h"
#include "../zCWorld.h"
#include "../WorldConverter.h"
#include "../VertexTypes.h"
#include "../ImGuiShim.h"
#include "../zFont.h"
#include "../zCCamera.h"
#include "../oCGame.h"
#include "../oCVisFX.h"
#include "../DXGIHelpers.h"
#include "../WindAnimation.h"
#include "../GVegetationBox.h"
#include "../GMeshSimple.h"
#include "../Toolbox.h"

#include "D3D12RenderQueue.h"
#include "D3D12RenderGraph.h"
#include "InstancingUtils.h"
#include "../RHI/GpuDebug.h"
#include <memory>

// CAS constant setup (ffxCasSetup) for RenderSharpen — the same CPU-side call D3D11PFX_CAS::Apply makes.
// ConstantBufferStructs.h (pulled in above) already includes ffx_core.h with FFX_CPU defined.
//
// ffx_cas.h declares one function WITHOUT FFX_STATIC (ffxCasSupportScaling), so including it in a second
// translation unit collides at link time with D3D11PFX_CAS.obj. Rename that one symbol for this TU rather
// than hand-copying ffxCasSetup's math — the constant packing stays shared verbatim with the D3D11 path.
#define ffxCasSupportScaling ffxCasSupportScaling_D3D12
#include "../Shaders/FidelityFX/cas/ffx_cas.h"
#undef ffxCasSupportScaling

// imgui_impl_dx12 calls CreateDXGIFactory1 directly (for tearing detection). dxgi.dll is present on
// every Windows 7+ and the D3D11 fallback swapchain already needs it at runtime, so a load-time link
// here is safe — it does NOT reintroduce the D3D12 soft-dependency that lets old systems fall back.
#pragma comment(lib, "dxgi.lib")

using Microsoft::WRL::ComPtr;
#include "D3D12EngineCommon.h"

bool D3D12GraphicsEngine::CreateBloomResources( INT2 size ) {
	// Bloom pyramid (mirrors D3D11PFX_Bloom's mip-chain sizing exactly): mip i is size >> (i+1), stop once the
	// shorter side drops below kBloomMinMipSize. Recreated on every resize; SRV/UAV heap slots are allocated
	// ONCE (persist across resizes, like m_SceneColorSrvSlot) and just get their views re-pointed at the fresh
	// resource. Non-fatal on failure — RenderBloom() checks m_BloomMipCount > 0 before doing anything.
	m_BloomMipCount = 0;
	m_BloomFoldSlot = UINT_MAX;      // the new mips start in UNORDERED_ACCESS
	m_BloomFoldPending = nullptr;
	if ( size.x < 4 || size.y < 4 ) return false;
	Rhi::Device* device = m_Rhi.Get();
	if ( !device ) return false;

	int mipCount = 0;
	for ( int i = 0; i < kBloomMaxMips; ++i ) {
		int mw = size.x >> (i + 1);
		int mh = size.y >> (i + 1);
		if ( mw < kBloomMinMipSize || mh < kBloomMinMipSize ) break;
		mipCount++;
	}
	if ( mipCount < 1 ) return false;

	// Integrated GPUs: half the bandwidth of the whole pyramid. Applies at the next resize or restart.
	m_BloomFormat = Engine::GAPI->GetRendererState().RendererSettings.DebugSettings.FeatureSet.IntegratedGpuTuning
		&& m_DeviceCapabilities.TypedUAVLoadAdditionalFormats && !GpuDebug::NoBloomR11()
		? DXGI_FORMAT_R11G11B10_FLOAT : kPostFxDownsampledFormat;

	D3D12MA::ALLOCATION_DESC heapDefault = {};
	heapDefault.HeapType = D3D12_HEAP_TYPE_DEFAULT;

	auto makeTex = [&]( int w, int h, ComPtr<Rhi::Resource>& out, const wchar_t* name ) -> bool {
		D3D12_RESOURCE_DESC dd = {};
		dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		dd.Width = static_cast<UINT64>( w );
		dd.Height = static_cast<UINT>( h );
		dd.DepthOrArraySize = 1;
		dd.MipLevels = 1;
		dd.Format = m_BloomFormat;
		dd.SampleDesc.Count = 1;
		dd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
		dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		if ( FAILED( m_Rhi->CreateResource( heapDefault.HeapType, &dd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, out.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) {
			Logging::Wrn( "D3D12: failed to create a bloom pyramid texture ({}x{}).", w, h );
			return false;
		}
		out->SetName( name );
		return true;
		};

	auto ensureSlot = [&]( UINT& slot ) -> bool {
		if ( slot == UINT_MAX ) slot = AllocateSrvSlot();
		return slot != UINT_MAX;
		};

	D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
	srvDesc.Format = m_BloomFormat;
	srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srvDesc.Texture2D.MipLevels = 1;
	D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
	uavDesc.Format = m_BloomFormat;
	uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;

	for ( int i = 0; i < mipCount; ++i ) {
		const int mw = std::max( 1, size.x >> (i + 1) );
		const int mh = std::max( 1, size.y >> (i + 1) );
		m_BloomMipSize[i] = { mw, mh };

		wchar_t nameBuf[32];
		swprintf_s( nameBuf, L"BloomDown%d", i );
		if ( !makeTex( mw, mh, m_BloomDown[i], nameBuf ) ) return false;
		if ( !ensureSlot( m_BloomDownSrvSlot[i] ) || !ensureSlot( m_BloomDownUavSlot[i] ) ) return false;
		device->CreateShaderResourceView( m_BloomDown[i].Get(), &srvDesc, GetSrvCpuHandle( m_BloomDownSrvSlot[i] ) );
		device->CreateUnorderedAccessView( m_BloomDown[i].Get(), nullptr, &uavDesc, GetSrvCpuHandle( m_BloomDownUavSlot[i] ) );

		if ( i < mipCount - 1 ) {
			swprintf_s( nameBuf, L"BloomUp%d", i );
			if ( !makeTex( mw, mh, m_BloomUp[i], nameBuf ) ) return false;
			if ( !ensureSlot( m_BloomUpUavSlot[i] ) || !ensureSlot( m_BloomUpSrvSlot[i] ) ) return false;
			device->CreateUnorderedAccessView( m_BloomUp[i].Get(), nullptr, &uavDesc, GetSrvCpuHandle( m_BloomUpUavSlot[i] ) );
			device->CreateShaderResourceView( m_BloomUp[i].Get(), &srvDesc, GetSrvCpuHandle( m_BloomUpSrvSlot[i] ) );

			// Upsample SRV table for level i needs 2 CONTIGUOUS slots (t0=source, rewritten per-frame in
			// RenderBloom; t1=down[i], fixed here). One pair PER IN-FLIGHT FRAME (see the header comment on
			// m_BloomUpSrvPairSlot) — allocate each frame's pair together so bump-allocation guarantees
			// contiguity, then write that copy's t1 (down[i]) now — it never changes until the next resize.
			for ( UINT frame = 0; frame < kBackBufferCount; ++frame ) {
				if ( m_BloomUpSrvPairSlot[frame][i] == UINT_MAX ) {
					const UINT base = AllocateSrvSlot();
					const UINT next = AllocateSrvSlot();
					if ( base == UINT_MAX || next == UINT_MAX || next != base + 1 ) return false;
					m_BloomUpSrvPairSlot[frame][i] = base;
				}
				device->CreateShaderResourceView( m_BloomDown[i].Get(), &srvDesc, GetSrvCpuHandle( m_BloomUpSrvPairSlot[frame][i] + 1 ) );
			}
		}
	}

	// Upsample t0 (the level's source) never changes between resizes either: down[last] for the innermost level,
	// up[i+1] otherwise. Write it here, once, after every up[] exists, so RenderBloom writes NO descriptors per
	// frame. CPU descriptor writes are not ordered against GPU execution, so a per-frame rewrite of a slot an
	// earlier, still-in-flight frame reads is a race even when the content is identical; with nothing written
	// per frame there is nothing to race, however many frames are in flight.
	for ( int i = 0; i < mipCount - 1; ++i ) {
		Rhi::Resource* source = ( i == mipCount - 2 ) ? m_BloomDown[mipCount - 1].Get() : m_BloomUp[i + 1].Get();
		for ( UINT frame = 0; frame < kBackBufferCount; ++frame )
			device->CreateShaderResourceView( source, &srvDesc, GetSrvCpuHandle( m_BloomUpSrvPairSlot[frame][i] ) );
	}

	m_BloomMipCount = mipCount;
	return true;
}


void D3D12GraphicsEngine::RenderBloom() {
	// Prefilter (bright-pass) -> downsample chain -> upsample chain -> additive composite onto the HDR scene
	// color. Mirrors D3D11PFX_Bloom::Render pass-for-pass. Called from OnStartWorldRendering right before
	// ResolveSceneToBackBuffer, while m_SceneColor is still bound as the world pass's render target.
	auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
	m_BloomFoldSlot = UINT_MAX;
	if ( !settings.EnableBloom ) return;
	if ( m_BloomMipCount < 1 || !m_Pipelines.Bloom.PrefilterPSO || !m_Pipelines.Bloom.DownsamplePSO
		|| !m_Pipelines.Bloom.UpsamplePSO || !m_Pipelines.Bloom.CompositePSO || !m_SceneColor )
		return;

	DX_ZONE( m_CmdList.Get(), "Bloom" );
	const int mipCount = m_BloomMipCount;
	// Quarter-resolution start ([Debug] QuarterResBloomOverride): the bright-pass reads the full image with its taps
	// spread 2x (the inner four cover the 4x4 block exactly) and writes level 1; level 0 is skipped.
	const int first = ( settings.DebugSettings.FeatureSet.QuarterResBloom && mipCount >= 2 ) ? 1 : 0;
	// Every level carries about the same energy, so the composite makes up for the one skipped.
	const float strength = settings.BloomStrength * ( first ? static_cast<float>( mipCount ) / ( mipCount - 1 ) : 1.0f );

	struct BloomCB { float texelSizeX, texelSizeY, threshold, knee, intensity, filterRadius, padX, padY; };
	BloomCB cb = { 0, 0, settings.BloomThreshold, settings.BloomKnee, strength, settings.BloomRadius, 0, 0 };

	// The scene may still be RENDER_TARGET (bound by BindSceneColorTarget for the world pass) — flip it to a
	// shader-resource state so the prefilter can sample it, then unbind it as an RTV (compute can't run with it
	// bound). The prefilter is a COMPUTE shader, so this must be NON_PIXEL_SHADER_RESOURCE, not
	// PIXEL_SHADER_RESOURCE — reading a resource through an SRV while it is in the wrong state returns garbage on
	// real hardware (this, plus the bloom-mip UAV-vs-SRV state bug below, was the flickering-black-screen cause).
	// Only the prefilter dispatch below consumes this, so the "after" sync is narrowed to compute.
	TransitionFinalScene( m_CmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_BARRIER_SYNC_COMPUTE_SHADING );
	m_CmdList->OMSetRenderTargets( 0, nullptr, FALSE, nullptr );

	// A compute pass writes each bloom mip through a UAV; the next pass reads it through an SRV. That REQUIRES a
	// real state transition (UNORDERED_ACCESS -> shader-resource), NOT just a UAV barrier — a UAV barrier only
	// orders UAV<->UAV access and performs no cache flush / decompress, so the SRV read of a still-UAV-state
	// texture is undefined. Combined NON_PIXEL|PIXEL so both the compute chain (t0/t1) and the graphics composite
	// can read it. The bloom mips start each frame in UNORDERED_ACCESS (created that way, and reset back at the
	// end of this function) so "before" is always UNORDERED_ACCESS here.
	//
	// Not sync-scope-hinted: every intermediate mip is read by the next compute step, but the mip that ends up
	// as finalBloomSrvSlot is also read by the composite pixel shader below, so a compute-only hint here would
	// under-synchronize that read.
	constexpr D3D12_RESOURCE_STATES kBloomRead =
		D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
	auto toBloomRead = [&]( Rhi::Resource* res ) {
		m_CmdList->TransitionBarrier( res, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kBloomRead );
		};
	// Last frame's folded level stayed readable for the tonemap and the screenshot re-tonemap.
	if ( m_BloomFoldPending ) {
		m_CmdList->TransitionBarrier( m_BloomFoldPending, kBloomRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS );
		m_BloomFoldPending = nullptr;
	}

	// --- Prefilter: scene color -> down[first] ---
	{
		m_CmdList->SetPipelineState( m_Pipelines.Bloom.PrefilterPSO.Get() );
		m_CmdList->SetComputeRootSignature( m_Pipelines.Bloom.DownRootSig.Get() );
		cb.texelSizeX = ( first ? 2.0f : 1.0f ) / m_Resolution.x;
		cb.texelSizeY = ( first ? 2.0f : 1.0f ) / m_Resolution.y;
		m_CmdList->SetComputeRoot32BitConstants( 0, 8, &cb, 0 );
		m_CmdList->SetComputeRootDescriptorTable( 1, GetSrvGpuHandle( FinalSceneSrvSlot() ) );
		m_CmdList->SetComputeRootDescriptorTable( 2, GetSrvGpuHandle( m_BloomDownUavSlot[first] ) );
		const UINT gx = (m_BloomMipSize[first].x + 7) / 8, gy = (m_BloomMipSize[first].y + 7) / 8;
		m_CmdList->Dispatch( gx, gy, 1 );
		toBloomRead( m_BloomDown[first].Get() );
	}

	// --- Downsample chain: down[i-1] -> down[i] ---
	m_CmdList->SetPipelineState( m_Pipelines.Bloom.DownsamplePSO.Get() );
	for ( int i = first + 1; i < mipCount; ++i ) {
		cb.texelSizeX = 1.0f / m_BloomMipSize[i - 1].x;
		cb.texelSizeY = 1.0f / m_BloomMipSize[i - 1].y;
		m_CmdList->SetComputeRoot32BitConstants( 0, 8, &cb, 0 );
		m_CmdList->SetComputeRootDescriptorTable( 1, GetSrvGpuHandle( m_BloomDownSrvSlot[i - 1] ) );
		m_CmdList->SetComputeRootDescriptorTable( 2, GetSrvGpuHandle( m_BloomDownUavSlot[i] ) );
		const UINT gx = (m_BloomMipSize[i].x + 7) / 8, gy = (m_BloomMipSize[i].y + 7) / 8;
		m_CmdList->Dispatch( gx, gy, 1 );
		toBloomRead( m_BloomDown[i].Get() );
	}

	// --- Upsample chain: current = down[mipCount-1]; for i = mipCount-2..0: up[i] = down[i] + tent(current) ---
	// Both halves of each level's SRV pair (t0 = source, t1 = down[i]) and up[i]'s own SRV are written once at
	// creation (CreateBloomResources); nothing is written to the descriptor heap here.
	UINT finalBloomSrvSlot = m_BloomDownSrvSlot[first];
	Rhi::Resource* finalBloom = m_BloomDown[first].Get();
	if ( mipCount - first >= 2 ) {
		m_CmdList->SetPipelineState( m_Pipelines.Bloom.UpsamplePSO.Get() );
		m_CmdList->SetComputeRootSignature( m_Pipelines.Bloom.UpRootSig.Get() );
		for ( int i = mipCount - 2; i >= first; --i ) {
			const bool firstStep = (i == mipCount - 2);
			const UINT pairSlot = m_BloomUpSrvPairSlot[m_FrameIndex][i];

			const int srcW = firstStep ? m_BloomMipSize[mipCount - 1].x : m_BloomMipSize[i + 1].x;
			const int srcH = firstStep ? m_BloomMipSize[mipCount - 1].y : m_BloomMipSize[i + 1].y;
			cb.texelSizeX = 1.0f / srcW;
			cb.texelSizeY = 1.0f / srcH;
			m_CmdList->SetComputeRoot32BitConstants( 0, 8, &cb, 0 );
			m_CmdList->SetComputeRootDescriptorTable( 1, GetSrvGpuHandle( pairSlot ) );
			m_CmdList->SetComputeRootDescriptorTable( 2, GetSrvGpuHandle( m_BloomUpUavSlot[i] ) );
			const UINT gx = (m_BloomMipSize[i].x + 7) / 8, gy = (m_BloomMipSize[i].y + 7) / 8;
			m_CmdList->Dispatch( gx, gy, 1 );
			toBloomRead( m_BloomUp[i].Get() );
		}
		finalBloomSrvSlot = m_BloomUpSrvSlot[first];
		finalBloom = m_BloomUp[first].Get();
	}

	// Fold: the tonemap resolve and the exposure meter add the final level themselves, which saves a full-screen
	// read-modify-write of the scene colour. Not when an FSR upscale reads the HDR scene before the tonemap.
	const bool fold = BloomFoldsIntoTonemap();
	if ( fold ) {
		m_BloomFoldSlot = finalBloomSrvSlot;
		m_BloomFoldIntensity = strength;
		m_BloomFoldPending = finalBloom;
	}

	// --- Composite: additively blend the (upsampled) bloom onto the HDR scene color ---
	if ( !fold ) {
		m_CmdList->SetPipelineState( m_Pipelines.Bloom.CompositePSO.Get() );
		m_CmdList->SetGraphicsRootSignature( m_Pipelines.Bloom.CompositeRootSig.Get() );
		m_CmdList->SetGraphicsRootDescriptorTable( 0, GetSrvGpuHandle( finalBloomSrvSlot ) );
		m_CmdList->SetGraphicsRoot32BitConstant( 1, *reinterpret_cast<const UINT*>( &strength ), 0 );

		TransitionSceneColor( m_CmdList, D3D12_RESOURCE_STATE_RENDER_TARGET );

		const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>(m_Resolution.x), static_cast<float>(m_Resolution.y), 0.0f, 1.0f };
		const D3D12_RECT     sc = { 0, 0, m_Resolution.x, m_Resolution.y };
		m_CmdList->RSSetViewports( 1, &vp );
		m_CmdList->RSSetScissorRects( 1, &sc );
		m_CmdList->OMSetRenderTargets( 1, &m_SceneColorRtv, FALSE, nullptr );
		m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
		m_CmdList->IASetVertexBuffers( 0, 0, nullptr );
		m_CmdList->DrawInstanced( 3, 1, 0, 0 );
		m_ColorTargetIsHDR = true;
	}

	// Return every written bloom mip to UNORDERED_ACCESS so next frame's compute passes can write them again and
	// so the "before" state is deterministic at the top of the next RenderBloom (the toBloomRead transitions
	// above all assume UNORDERED_ACCESS). Done AFTER the composite, which still reads the final mip as an SRV.
	{
		D3D12ResourceTransition resets[2 * kBloomMaxMips];
		UINT n = 0;
		for ( int i = first; i < mipCount; ++i )
			if ( m_BloomDown[i].Get() != m_BloomFoldPending )
				resets[n++] = { m_BloomDown[i].Get(), kBloomRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
		for ( int i = first; i < mipCount - 1; ++i )
			if ( m_BloomUp[i].Get() != m_BloomFoldPending )
				resets[n++] = { m_BloomUp[i].Get(), kBloomRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
		m_CmdList->TransitionBarriers( resets, n );
	}
}

bool D3D12GraphicsEngine::BloomFoldsIntoTonemap() const {
	return GpuDebug::BloomInTonemap() && ( m_Fsr1LateFrame || !IsFsrEnabled() );
}


bool D3D12GraphicsEngine::CreateLumAdaptedBuffer() {
	// One-time, fixed-size persistent buffer (dynamic exposure): holds the temporally-adapted average scene
	// luminance CS_LumAdapt writes every frame and Tonemap's PS reads unconditionally. DEFAULT heap (UAV
	// requires it); the buffer's initial content is never read as history — CS_LumAdapt's FirstFrame flag
	// makes the very first dispatch snap directly to that frame's luminance instead of blending against it.
	D3D12MA::ALLOCATION_DESC heapDefault = {};
	heapDefault.HeapType = D3D12_HEAP_TYPE_DEFAULT;

	D3D12_RESOURCE_DESC bd = {};
	bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bd.Width = sizeof( float );
	bd.Height = 1;
	bd.DepthOrArraySize = 1;
	bd.MipLevels = 1;
	bd.SampleDesc.Count = 1;
	bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	// Created directly in the SRV-read state (not UNORDERED_ACCESS): if CreateLumPartialBuffer ever fails on a
	// resize (RenderLuminanceAdapt then bails at its guard every frame, never touching this buffer), Tonemap's
	// root SRV read must still see a valid state — PIXEL_SHADER_RESOURCE is exactly that, and is otherwise the
	// state RenderLuminanceAdapt itself always leaves the buffer in at the end of a successful frame.
	if ( FAILED( m_Rhi->CreateResource( heapDefault.HeapType, &bd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, m_LumAdaptedBuffer.ReleaseAndGetAddressOf() ) ) ) {
		Logging::Wrn( "D3D12: failed to create the dynamic-exposure adapted-luminance buffer." );
		return false;
	}
	m_LumAdaptedBuffer->SetName( L"AdaptedLuminance" );
	m_LumAdaptedBufferState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
	m_LumAdaptInitialized = false;
	return true;
}


bool D3D12GraphicsEngine::CreateLumPartialBuffer( INT2 size ) {
	// Resolution-dependent (recreated on resize, like the bloom pyramid): one {sum,count} float2 per 16x16
	// reduce-pass thread group. Always fully written by CS_LumReduce and fully consumed by CS_LumAdapt within
	// the same frame, so — unlike m_LumAdaptedBuffer — it needs no persistent cross-frame value.
	if ( size.x <= 0 || size.y <= 0 ) return false;
	m_LumGroupsX = (static_cast<UINT>(size.x) + 15) / 16;
	m_LumGroupsY = (static_cast<UINT>(size.y) + 15) / 16;
	const UINT numGroups = m_LumGroupsX * m_LumGroupsY;
	if ( numGroups == 0 ) return false;

	D3D12MA::ALLOCATION_DESC heapDefault = {};
	heapDefault.HeapType = D3D12_HEAP_TYPE_DEFAULT;

	D3D12_RESOURCE_DESC bd = {};
	bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bd.Width = static_cast<UINT64>(numGroups) * (sizeof( float ) * 2);   // float2 {sum, count}
	bd.Height = 1;
	bd.DepthOrArraySize = 1;
	bd.MipLevels = 1;
	bd.SampleDesc.Count = 1;
	bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	if ( FAILED( m_Rhi->CreateResource( heapDefault.HeapType, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, m_LumPartialBuffer.ReleaseAndGetAddressOf() ) ) ) {
		Logging::Wrn( "D3D12: failed to create the dynamic-exposure partial-sum buffer ({}x{}).", size.x, size.y );
		m_LumPartialCapacity = 0;
		return false;
	}
	m_LumPartialBuffer->SetName( L"LumPartialSums" );
	m_LumPartialCapacity = numGroups;
	return true;
}


void D3D12GraphicsEngine::RenderLuminanceAdapt() {
	// Dynamic exposure (auto-exposure): reduces the finished HDR scene color (post-bloom) to one average
	// luminance, temporally adapts it toward last frame's value (CS_LumReduce -> CS_LumAdapt), and leaves the
	// result in m_LumAdaptedBuffer for Tonemap's PS to read. Called after RenderBloom(), before
	// ResolveSceneToBackBuffer().
	if ( !m_FrameOpen || !m_Pipelines.LumReduce.PSO || !m_Pipelines.LumReduce.RootSig
		|| !m_Pipelines.LumAdapt.PSO || !m_Pipelines.LumAdapt.RootSig
		|| !m_SceneColor || !m_LumAdaptedBuffer || !m_LumPartialBuffer
		|| m_LumGroupsX == 0 || m_LumGroupsY == 0 )
		return;

	DX_ZONE( m_CmdList.Get(), "Dynamic Exposure (luminance reduce+adapt)" );

	// Batch both flips into one Barrier() call instead of two - neither depends on the other.
	{
		D3D12ResourceTransition entry[2];
		UINT n = 0;
		if ( FinalSceneTransition( D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, entry[n] ) ) ++n;
		entry[n++] = { m_LumAdaptedBuffer.Get(), m_LumAdaptedBufferState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
		m_LumAdaptedBufferState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		m_CmdList->TransitionBarriers( entry, n );
	}
	m_CmdList->OMSetRenderTargets( 0, nullptr, FALSE, nullptr );

	// --- Level 1: reduce scene color -> per-group partial sums ---
	// The 4x4-block variant meters each 2x2 quad with one bilinear tap (its exact mean): 1/16 of the groups, same
	// average. -GPUNOLUMBLOCK4 / automation `igpufixes lum=off` = one load per pixel.
	const bool block4 = m_Pipelines.LumReduceBlock4.PSO && GpuDebug::LumReduceBlock4();
	const UINT groupsX = block4 ? ( static_cast<UINT>( m_Resolution.x ) + 63 ) / 64 : m_LumGroupsX;
	const UINT groupsY = block4 ? ( static_cast<UINT>( m_Resolution.y ) + 63 ) / 64 : m_LumGroupsY;
	struct LumReduceCB { UINT Width, Height, NumGroupsX, _pad; float BloomIntensity; UINT BloomIndex, _pad2[2]; };
	LumReduceCB reduceCb = { static_cast<UINT>(m_Resolution.x), static_cast<UINT>(m_Resolution.y), groupsX, 0,
		m_BloomFoldSlot != UINT_MAX ? m_BloomFoldIntensity : 0.0f, m_BloomFoldSlot != UINT_MAX ? m_BloomFoldSlot : 0u, { 0, 0 } };
	m_CmdList->SetPipelineState( block4 ? m_Pipelines.LumReduceBlock4.PSO.Get() : m_Pipelines.LumReduce.PSO.Get() );
	m_CmdList->SetComputeRootSignature( m_Pipelines.LumReduce.RootSig.Get() );
	m_CmdList->SetComputeRoot32BitConstants( 0, 8, &reduceCb, 0 );
	m_CmdList->SetComputeRootDescriptorTable( 1, GetSrvGpuHandle( FinalSceneSrvSlot() ) );
	m_CmdList->SetComputeRootUnorderedAccessView( 2, m_LumPartialBuffer->GetGPUVirtualAddress() );
	m_CmdList->Dispatch( groupsX, groupsY, 1 );

	// The scene color stays readable: FSR or the tonemap resolve reads it next. PartialSums: UAV write (above) ->
	// SRV read (below) needs a real state transition, not just a UAV barrier.
	m_CmdList->TransitionBarrier( m_LumPartialBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE );

	// --- Level 2: reduce partial sums -> one temporally-adapted luminance value ---
	struct LumAdaptCB { UINT NumPartials; float DeltaTime; UINT FirstFrame; float Tau; };
	LumAdaptCB adaptCb = { groupsX * groupsY, Engine::GAPI->GetDeltaTime(), m_LumAdaptInitialized ? 0u : 1u,
		std::max( Engine::GAPI->GetRendererState().RendererSettings.AutoExposureSpeed, 0.0f ) };
	m_CmdList->SetPipelineState( m_Pipelines.LumAdapt.PSO.Get() );
	m_CmdList->SetComputeRootSignature( m_Pipelines.LumAdapt.RootSig.Get() );
	m_CmdList->SetComputeRoot32BitConstants( 0, 4, &adaptCb, 0 );
	m_CmdList->SetComputeRootShaderResourceView( 1, m_LumPartialBuffer->GetGPUVirtualAddress() );
	m_CmdList->SetComputeRootUnorderedAccessView( 2, m_LumAdaptedBuffer->GetGPUVirtualAddress() );
	m_CmdList->Dispatch( 1, 1, 1 );
	m_LumAdaptInitialized = true;

	// Reset PartialSums to UNORDERED_ACCESS for next frame's reduce write; AdaptedLum to a PS-readable state for
	// Tonemap (both ResolveSceneToBackBuffer and the thumbnail/screenshot re-tonemap read it later this frame).
	m_CmdList->TransitionBarriers( {
		{ m_LumPartialBuffer.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS },
		{ m_LumAdaptedBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE },
	} );
	m_LumAdaptedBufferState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
}


bool D3D12GraphicsEngine::LoadSmaaTextures() {
	// One-time load of the two precomputed SMAA LUTs through the shared D3D12Texture DDS loader (which now
	// resolves the area LUT's 32-bit RGBA and the search LUT's 8-bit luminance correctly from their channel
	// masks — no bespoke parsing needed). The area LUT lands as R8G8B8A8 and the search LUT as R8; the SMAA
	// shader samples areaTex.rg / searchTex.r, so both work as-is. Non-fatal: RenderSMAA guards on both being
	// present, so a missing/unreadable file just leaves SMAA unavailable (the game still renders, no AA).
	if ( m_SmaaTexturesLoaded ) return m_SmaaAreaTex && m_SmaaAreaTex->HasSRV() && m_SmaaSearchTex && m_SmaaSearchTex->HasSRV();
	m_SmaaTexturesLoaded = true;   // attempt once; don't retry every resize even on failure

	const std::string base = Engine::GAPI->GetStartDirectory() + "\\system\\GD3D11\\Textures\\";

	m_SmaaAreaTex = std::make_unique<D3D12Texture>();
	if ( m_SmaaAreaTex->Init( base + "SMAA_AreaTexDX10.dds" ) != XR_SUCCESS || !m_SmaaAreaTex->HasSRV() ) {
		Logging::Wrn( "D3D12: SMAA area LUT not found/loadable ({}SMAA_AreaTexDX10.dds) — SMAA disabled.", base );
		m_SmaaAreaTex.reset();
		return false;
	}

	m_SmaaSearchTex = std::make_unique<D3D12Texture>();
	if ( m_SmaaSearchTex->Init( base + "SMAA_SearchTex.dds" ) != XR_SUCCESS || !m_SmaaSearchTex->HasSRV() ) {
		Logging::Wrn( "D3D12: SMAA search LUT not found/loadable ({}SMAA_SearchTex.dds) — SMAA disabled.", base );
		m_SmaaAreaTex.reset();
		m_SmaaSearchTex.reset();
		return false;
	}

	Logging::Inf( "D3D12: SMAA LUTs loaded (area {}x{}, search {}x{}).",
		m_SmaaAreaTex->GetSize().x, m_SmaaAreaTex->GetSize().y, m_SmaaSearchTex->GetSize().x, m_SmaaSearchTex->GetSize().y );
	return true;
}


bool D3D12GraphicsEngine::CreateLdrCopyResource( INT2 size ) {
	// (Re)builds LDR display-chain scratch 0; PlanDisplayChain adds scratch 1 when two passes run. SRV heap slots are
	// allocated ONCE and re-pointed on resize; the RTVs live in fixed heap slots. Rest in RENDER_TARGET.
	m_LdrCopyReady = false;
	for ( auto& scratch : m_LdrScratch ) scratch.Reset();
	if ( size.x < 4 || size.y < 4 || !CreateLdrScratch( 0 ) ) return false;

	m_DisplaySlot = -1;
	m_DisplayChainRemaining = 0;
	m_DisplayChainSrc = -1;
	m_LdrCopyReady = true;
	return true;
}

bool D3D12GraphicsEngine::CreateLdrScratch( UINT i ) {
	const INT2 size = m_BackbufferResolution;
	Rhi::Device* device = m_Rhi.Get();
	if ( !device || !m_RtvHeap ) return false;

	D3D12MA::ALLOCATION_DESC heapDefault = {};
	heapDefault.HeapType = D3D12_HEAP_TYPE_DEFAULT;

	D3D12_RESOURCE_DESC dd = {};
	dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	dd.Width = static_cast<UINT64>( size.x );
	dd.Height = static_cast<UINT>( size.y );
	dd.DepthOrArraySize = 1;
	dd.MipLevels = 1;
	// Must match the display target byte-for-byte - a scratch stands in for it; with real HDR output that
	// target is the FP16 extended-sRGB buffer rather than the swapchain.
	dd.Format = m_Pipelines.DisplayFormat;
	dd.SampleDesc.Count = 1;
	dd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

	D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
	srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Texture2D.MipLevels = 1;
	srv.Format = m_Pipelines.DisplayFormat;

	if ( m_LdrScratchSrvSlot[i] == UINT_MAX ) m_LdrScratchSrvSlot[i] = AllocateSrvSlot();
	if ( m_LdrScratchSrvSlot[i] == UINT_MAX ) return false;
	if ( FAILED( m_Rhi->CreateResource( heapDefault.HeapType, &dd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, m_LdrScratch[i].ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) {
		Logging::Wrn( "D3D12: failed to create LDR display-chain scratch {} (SMAA/sharpen/underwater will be unavailable).", i );
		return false;
	}
	m_LdrScratch[i]->SetName( i == 0 ? L"LdrDisplayScratch0" : L"LdrDisplayScratch1" );
	device->CreateShaderResourceView( m_LdrScratch[i].Get(), &srv, GetSrvCpuHandle( m_LdrScratchSrvSlot[i] ) );

	// RTV heap slots kBackBufferMax+6 / +7; see CreateFrameResources rtvHeapDesc.NumDescriptors.
	m_LdrScratchRtv[i] = m_RtvHeap->GetCPUDescriptorHandleForHeapStart();
	m_LdrScratchRtv[i].ptr += static_cast<SIZE_T>( kBackBufferMax + 6 + i ) * m_RtvDescriptorSize;
	device->CreateRenderTargetView( m_LdrScratch[i].Get(), nullptr, m_LdrScratchRtv[i] );
	m_CmdList.InvalidateRenderTargets();   // descriptor rewritten in place
	m_LdrScratchNeedsDiscard = true;
	return true;
}

// The guards of the three display-chain passes, factored out so PlanDisplayChain counts exactly the passes
// that will run. Nothing they read changes during graph execution.
bool D3D12GraphicsEngine::WillRunSMAA() const {
	auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
	return settings.AntiAliasingMode == GothicRendererSettings::AA_SMAA
		&& m_CmdList && m_SwapChainReady && m_LdrCopyReady
		&& m_SmaaAreaTex && m_SmaaAreaTex->HasSRV() && m_SmaaSearchTex && m_SmaaSearchTex->HasSRV()
		&& m_Pipelines.Smaa.RootSig && m_Pipelines.Smaa.EdgePSO && m_Pipelines.Smaa.BlendPSO && m_Pipelines.Smaa.NeighborPSO;
}

bool D3D12GraphicsEngine::WillRunSharpen() const {
	auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
	// FSR sharpens with RCAS off the same SharpenFactor: inside the FFX dispatch, or as this step of the late FSR 1 order.
	if ( m_FsrRanThisFrame && m_FsrContextKind != GothicRendererSettings::UPSCALER_DLSS ) return m_Fsr1LateFrame && settings.SharpenFactor >= 0.001f && m_LdrCopyReady && m_Pipelines.Fsr1.RcasPSO;
	if ( settings.SharpeningMode == GothicRendererSettings::SHARPEN_NONE || settings.SharpenFactor <= 0.0f ) return false;
	if ( !m_CmdList || !m_SwapChainReady || !m_LdrCopyReady || !m_Pipelines.Sharpen.RootSig ) return false;
	return ( settings.SharpeningMode == GothicRendererSettings::SHARPEN_CAS )
		? m_Pipelines.Sharpen.CasPSO != nullptr
		: m_Pipelines.Sharpen.SimplePSO != nullptr;
}


// Edges/blend USED to be built here as resolution-dependent members (see the header comment on RenderSMAA);
// both are purely single-frame scratch (written then read once then dead, no cross-frame data dependency),
// so they are now D3D12RenderGraph-managed transient textures acquired fresh every call inside RenderSMAA
// instead — same conversion DoF's/the god-ray/the underwater scratch textures got.
namespace {
    // Root constants b0: float4 RT_METRICS (1/w,1/h,w,h) + 5 bindless SRV heap indices. Lives on the heap
    // (shared_ptr) because EdgesIdx/BlendIdx are filled in by two passes and read by a third, all of which
    // run later, deferred inside the shared graph's Execute() — see D3D12DoF.cpp's file header for why a
    // stack local captured by reference can't be used here any more.
    struct SmaaConsts {
        float RTMetrics[4];
        UINT ColorIdx, EdgesIdx, BlendIdx, AreaIdx, SearchIdx;
    };
    constexpr float kSmaaClearZero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
}

void D3D12GraphicsEngine::RenderSMAA( D3D12RenderGraph& graph ) {
	// 3-pass SMAA on the tonemapped LDR swapchain image (mirrors D3D11SMAA::Render). Called from
	// OnStartWorldRendering right after ResolveSceneToBackBuffer, while the swapchain backbuffer is bound as the
	// RENDER_TARGET and holds the tonemapped frame — before Gothic's 2D UI/HUD draws on top (so the HUD stays
	// crisp). Runtime toggle: only runs when AntiAliasingMode == AA_SMAA and every resource/PSO is present.
	auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
	if ( settings.AntiAliasingMode != GothicRendererSettings::AA_SMAA ) return;
	if ( !WillRunSMAA() ) return;

	// --- Open the display-chain step: the finished frame becomes the SMAA color SRV and the neighborhood
	// blend renders into the next slot. ---
	AddSmaaPasses( graph, m_BackbufferResolution,
		[this]( D3D12CmdList& cmdList ) { return BeginDisplayChainStep( cmdList ); },
		[this]( D3D12CmdList& cmdList ) { EndDisplayChainStep( cmdList ); } );
}


/** Integrated GPUs: SMAA's edge and blend-weight passes with the preset capped at MEDIUM ([Debug] ReducedSmaaOverride,
    automation `reducedsmaa`). The blend-weight pass is the expensive one (0.8-1.0 ms ULTRA on a 680M at 1080p); MEDIUM
    drops the diagonal and corner searches and raises the edge threshold. Decided per pass at execute time. */
bool D3D12GraphicsEngine::UseReducedSmaa() const {
	const auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
	return settings.DebugSettings.FeatureSet.ReducedSmaa && settings.SmaaQuality > GothicRendererSettings::SMAA_QUALITY_MEDIUM
		&& m_Pipelines.Smaa.ReducedEdgePSO && m_Pipelines.Smaa.ReducedBlendPSO;
}


void D3D12GraphicsEngine::AddSmaaPasses( D3D12RenderGraph& graph, INT2 size, std::function<DisplayChainStep( D3D12CmdList& )> begin,
	std::function<void( D3D12CmdList& )> end ) {
	auto consts = std::make_shared<SmaaConsts>( SmaaConsts{
		{ 1.0f / size.x, 1.0f / size.y, static_cast<float>( size.x ), static_cast<float>( size.y ) },
		UINT_MAX, 0, 0,
		m_SmaaAreaTex->GetSrvSlot(), m_SmaaSearchTex->GetSrvSlot()
		} );
	// Filled by the chain step below and read by the neighborhood-blend pass, both at execute time - hence a
	// shared_ptr (see D3D12DoF.cpp's file header).
	auto step = std::make_shared<DisplayChainStep>();
	// Plain locals (not shared_ptr): a handle is only ever written once, synchronously, inside a pass's own
	// setup lambda — never during the deferred Execute() — so by-value capture in any later lambda already
	// sees the final value. See D3D12DoF.cpp's file header for the full explanation.
	RGResourceHandle edgesHandle = RG_INVALID_HANDLE;
	RGResourceHandle blendHandle = RG_INVALID_HANDLE;

	// --- Open the display-chain step: the finished frame becomes the SMAA color SRV and the neighborhood
	// blend further down renders into the next slot. ---
	graph.AddPass( RG_PASS_NAME( "SMAA Begin" ), [&]( D3D12RGBuilder&, D3D12RenderPass& pass ) {
		pass.m_executeCallback = [this, consts, step, begin]( const D3D12RenderGraph&, D3D12CmdList& cmdList ) {
			DX_ZONE( cmdList.Get(), "SMAA" );
			*step = begin( cmdList );
			consts->ColorIdx = step->SrcSrvSlot;
			};
		} );

	// --- Edge detection (color -> edges). --- CreateTexture()'s state param gets edges into RENDER_TARGET
	// automatically; the Blend Weight pass's Read() below transitions it to shader-read afterward — neither
	// needs a manual check/transition here.
	graph.AddPass( RG_PASS_NAME( "SMAA Edge Detection" ), [&]( D3D12RGBuilder& builder, D3D12RenderPass& pass ) {
		edgesHandle = builder.CreateTexture( { static_cast<uint32_t>( size.x ), static_cast<uint32_t>( size.y ),
			static_cast<int>( DXGI_FORMAT_R8G8B8A8_UNORM ), L"SmaaEdges", 0u }, D3D12_RESOURCE_STATE_RENDER_TARGET );

		pass.m_executeCallback = [this, consts, step, edgesHandle, size]( const D3D12RenderGraph& g, D3D12CmdList& cmdList ) {
			D3D12RenderTarget* edges = g.GetPhysicalTexture( edgesHandle );
			if ( !edges || !step->Valid() ) return;   // no chain step means no color SRV to detect edges in

			consts->EdgesIdx = edges->GetSrvSlot();
			const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( size.x ), static_cast<float>( size.y ), 0.0f, 1.0f };
			const D3D12_RECT     sc = { 0, 0, size.x, size.y };
			cmdList.RSSetViewports( 1, &vp );
			cmdList.RSSetScissorRects( 1, &sc );
			cmdList.IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
			cmdList.IASetVertexBuffers( 0, 0, nullptr );
			cmdList.SetGraphicsRootSignature( m_Pipelines.Smaa.RootSig.Get() );
			cmdList.SetPipelineState( UseReducedSmaa() ? m_Pipelines.Smaa.ReducedEdgePSO.Get() : m_Pipelines.Smaa.EdgePSO.Get() );
			cmdList.SetGraphicsRoot32BitConstants( 0, 9, consts.get(), 0 );
			const D3D12_CPU_DESCRIPTOR_HANDLE rtv = edges->GetRTV();
			cmdList.OMSetRenderTargets( 1, &rtv, FALSE, nullptr );
			// The edge pass writes every pixel (SMAA_EDGE_NO_DISCARD), so no clear; on Vulkan a clear before the draw
			// costs its own render pass. -GPUSMAACLEAR / `igpufixes smaaclear=on` clears anyway (A/B).
			if ( GpuDebug::SmaaClear() ) cmdList.ClearRenderTargetView( rtv, kSmaaClearZero, 0, nullptr );
			cmdList.DrawInstanced( 3, 1, 0, 0 );
			};
		} );

	// --- Blend-weight calculation (edges + area + search -> blend). --- CreateTexture()'s state param gets
	// blend into RENDER_TARGET automatically; nothing ever Read()s blendHandle (the neighborhood-blend pass
	// consumes it via consts->BlendIdx, a side channel), so its final transition to PIXEL_SHADER_RESOURCE
	// stays manual — there's no Read() to hang it off.
	graph.AddPass( RG_PASS_NAME( "SMAA Blend Weight" ), [&]( D3D12RGBuilder& builder, D3D12RenderPass& pass ) {
		builder.Read( edgesHandle, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
		blendHandle = builder.CreateTexture( { static_cast<uint32_t>( size.x ), static_cast<uint32_t>( size.y ),
			static_cast<int>( DXGI_FORMAT_R8G8B8A8_UNORM ), L"SmaaBlend", 0u }, D3D12_RESOURCE_STATE_RENDER_TARGET );
		// The neighborhood-blend pass further down reads this pass's result via consts->BlendIdx, a plain
		// shared value — not a graph Read(), so mark the side effect explicitly.
		builder.MarkExternalEffect();

		pass.m_executeCallback = [this, consts, step, blendHandle, size]( const D3D12RenderGraph& g, D3D12CmdList& cmdList ) {
			D3D12RenderTarget* blend = g.GetPhysicalTexture( blendHandle );
			if ( !blend || !step->Valid() ) return;

			consts->BlendIdx = blend->GetSrvSlot();
			const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( size.x ), static_cast<float>( size.y ), 0.0f, 1.0f };
			const D3D12_RECT     sc = { 0, 0, size.x, size.y };
			cmdList.RSSetViewports( 1, &vp );
			cmdList.RSSetScissorRects( 1, &sc );
			cmdList.IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
			cmdList.IASetVertexBuffers( 0, 0, nullptr );
			cmdList.SetGraphicsRootSignature( m_Pipelines.Smaa.RootSig.Get() );
			cmdList.SetPipelineState( UseReducedSmaa() ? m_Pipelines.Smaa.ReducedBlendPSO.Get() : m_Pipelines.Smaa.BlendPSO.Get() );
			cmdList.SetGraphicsRoot32BitConstants( 0, 9, consts.get(), 0 );
			const D3D12_CPU_DESCRIPTOR_HANDLE rtv = blend->GetRTV();
			cmdList.OMSetRenderTargets( 1, &rtv, FALSE, nullptr );
			if ( GpuDebug::SmaaClear() ) cmdList.ClearRenderTargetView( rtv, kSmaaClearZero, 0, nullptr );   // writes every pixel
			cmdList.DrawInstanced( 3, 1, 0, 0 );

			cmdList.TransitionBarrier( blend->GetResource(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
			blend->State = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
			};
		} );

	// --- Neighborhood blending (color + blend -> the chain's next slot). ---
	graph.AddPass( RG_PASS_NAME( "SMAA Neighborhood Blend" ), [&]( D3D12RGBuilder&, D3D12RenderPass& pass ) {
		pass.m_executeCallback = [this, consts, step, size, end]( const D3D12RenderGraph&, D3D12CmdList& cmdList ) {
			if ( !step->Valid() ) return;
			D3D12_CPU_DESCRIPTOR_HANDLE backRtv = step->DstRtv;
			const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( size.x ), static_cast<float>( size.y ), 0.0f, 1.0f };
			const D3D12_RECT     sc = { 0, 0, size.x, size.y };
			cmdList.RSSetViewports( 1, &vp );
			cmdList.RSSetScissorRects( 1, &sc );
			cmdList.IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
			cmdList.IASetVertexBuffers( 0, 0, nullptr );
			cmdList.SetGraphicsRootSignature( m_Pipelines.Smaa.RootSig.Get() );
			cmdList.SetPipelineState( m_Pipelines.Smaa.NeighborPSO.Get() );
			cmdList.SetGraphicsRoot32BitConstants( 0, 9, consts.get(), 0 );
			cmdList.OMSetRenderTargets( 1, &backRtv, FALSE, nullptr );
			cmdList.DrawInstanced( 3, 1, 0, 0 );

			// Source scratch back to RENDER_TARGET so it can be the next step's destination. Edges/blend need
			// no explicit reset - D3D12RenderTarget::State is caller-maintained and self-correcting.
			end( cmdList );
			};
		} );
}


void D3D12GraphicsEngine::RenderSharpen() {
	// Post-tonemap sharpening of the LDR swapchain image — port of D3D11's "Sharpen" render-graph pass
	// (D3D11GraphicsEngine.cpp, right after the HDR->backbuffer resolve). Called from OnStartWorldRendering
	// after RenderSMAA (so SMAA's smoothing happens first, D3D11's order) and before Gothic's 2D UI/HUD draws,
	// so the HUD is never sharpened. Two modes, both shipped by D3D11 and driven by the same shared settings:
	//   SHARPEN_SIMPLE — unsharp mask (D3D11PfxRenderer::RenderSimpleSharpen)
	//   SHARPEN_CAS    — AMD FidelityFX CAS (D3D11PFX_CAS::Apply); the DEFAULT mode on both backends
	// DLSS does not sharpen, so this runs after it. Skipped entirely when FSR upscaled this frame — its final RCAS pass already sharpened, off the SAME
	// SharpenFactor, and doing both would double-sharpen (late FSR 1 runs that RCAS here). D3D11's pass has the identical guard (its
	// `!isUpscaling` condition). A FAILED FSR dispatch leaves m_FsrRanThisFrame false, so the frame that fell
	// back to a bilinear resolve still gets sharpened here.
	if ( !WillRunSharpen() ) return;
	if ( m_Fsr1LateFrame && m_FsrRanThisFrame ) {
		RenderFsr1Rcas();
		return;
	}
	auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
	Rhi::PipelineState* pso = ( settings.SharpeningMode == GothicRendererSettings::SHARPEN_CAS )
		? m_Pipelines.Sharpen.CasPSO.Get()
		: m_Pipelines.Sharpen.SimplePSO.Get();

	DX_ZONE( m_CmdList.Get(), "Sharpen" );

	// A texture can't be its own SRV and RTV, so one display-chain step: read the current image, render the
	// sharpened result into the next slot.
	const DisplayChainStep step = BeginDisplayChainStep( m_CmdList );
	if ( !step.Valid() ) return;
	D3D12_CPU_DESCRIPTOR_HANDLE backRtv = step.DstRtv;

	// b0: { uint4 CasConst0; uint4 CasConst1; uint SrcIndex; float SharpenStrength; float2 TextureSize }.
	// The CAS constants come from ffxCasSetup with input == output size (sharpening-only mode), exactly as
	// D3D11PFX_CAS::Apply calls it; SharpenFactor is clamped to [0,1] there too (D3D11PFX_CAS::SetSharpness).
	struct SharpenConsts {
		FfxUInt32x4 CasConst0;
		FfxUInt32x4 CasConst1;
		UINT  SrcIndex;
		float SharpenStrength;
		float TextureSize[2];
	} consts = {};
	ffxCasSetup( consts.CasConst0, consts.CasConst1,
		std::clamp( settings.SharpenFactor, 0.0f, 1.0f ),
		static_cast<FfxFloat32>( m_BackbufferResolution.x ), static_cast<FfxFloat32>( m_BackbufferResolution.y ),
		static_cast<FfxFloat32>( m_BackbufferResolution.x ), static_cast<FfxFloat32>( m_BackbufferResolution.y ) );
	consts.SrcIndex = step.SrcSrvSlot;
	consts.SharpenStrength = settings.SharpenFactor;
	consts.TextureSize[0] = static_cast<float>( m_BackbufferResolution.x );
	consts.TextureSize[1] = static_cast<float>( m_BackbufferResolution.y );
	static_assert( sizeof( SharpenConsts ) == 12 * sizeof( UINT ), "SharpenCB must match the 12 root constants in CreateSharpen" );

	const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( m_BackbufferResolution.x ), static_cast<float>( m_BackbufferResolution.y ), 0.0f, 1.0f };
	const D3D12_RECT     sc = { 0, 0, m_BackbufferResolution.x, m_BackbufferResolution.y };
	m_CmdList->RSSetViewports( 1, &vp );
	m_CmdList->RSSetScissorRects( 1, &sc );
	m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
	m_CmdList->IASetVertexBuffers( 0, 0, nullptr );
	m_CmdList->SetGraphicsRootSignature( m_Pipelines.Sharpen.RootSig.Get() );
	m_CmdList->SetPipelineState( pso );
	m_CmdList->SetGraphicsRoot32BitConstants( 0, 12, &consts, 0 );
	m_CmdList->OMSetRenderTargets( 1, &backRtv, FALSE, nullptr );
	m_CmdList->DrawInstanced( 3, 1, 0, 0 );

	// Source scratch back to RENDER_TARGET so it can serve as the next step's destination.
	EndDisplayChainStep( m_CmdList );
}


/** The brightness/contrast sliders. A slider within 0.01 of 1.0 counts as untouched; with both there the correction is
	off, its target is released and the frame draws straight into the display target. */
D3D12GraphicsEngine::DisplayCorrection D3D12GraphicsEngine::GetDisplayCorrection() {
	const float brightness = std::max( Engine::GAPI->GetBrightnessValue(), 0.0f );
	const float gamma = std::max( Engine::GAPI->GetGammaValue(), 0.01f );
	auto isOne = []( float v ) { return v > 0.99f && v < 1.01f; };
	if ( isOne( brightness ) && isOne( gamma ) ) return {};
	return { brightness, gamma, true };
}

bool D3D12GraphicsEngine::CreateCorrectionInput() {
	m_DrawToCorrectionInput = false;
	m_CorrectionInput.Reset();
	const Rhi::Resource* display = RealDisplayTarget();
	if ( !display || !m_RtvHeap ) return false;

	// The display target's real size: a Vulkan swapchain image can differ from m_BackbufferResolution, and the menu
	// backdrop is copied between the two.
	const D3D12_RESOURCE_DESC displayDesc = display->GetDesc();
	D3D12_RESOURCE_DESC dd = {};
	dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	dd.Width = displayDesc.Width;
	dd.Height = displayDesc.Height;
	dd.DepthOrArraySize = 1;
	dd.MipLevels = 1;
	dd.Format = m_Pipelines.DisplayFormat;
	dd.SampleDesc.Count = 1;
	dd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	D3D12_CLEAR_VALUE clearValue = {};
	clearValue.Format = dd.Format;
	memcpy( clearValue.Color, m_ClearColor, sizeof( clearValue.Color ) );

	if ( m_CorrectionInputSrvSlot == UINT_MAX ) m_CorrectionInputSrvSlot = AllocateSrvSlot();
	if ( m_CorrectionInputSrvSlot == UINT_MAX
		|| FAILED( m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &dd, D3D12_RESOURCE_STATE_RENDER_TARGET, &clearValue,
			m_CorrectionInput.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) {
		m_CorrectionInput.Reset();
		Logging::Wrn( "D3D12: failed to create the brightness/contrast target ({}x{}); both sliders have no effect.", dd.Width, dd.Height );
		return false;
	}
	m_CorrectionInput->SetName( L"DisplayCorrectionInput" );

	m_CorrectionInputRtv = m_RtvHeap->GetCPUDescriptorHandleForHeapStart();
	m_CorrectionInputRtv.ptr += static_cast<SIZE_T>( kBackBufferMax + 14 ) * m_RtvDescriptorSize;
	m_Rhi->CreateRenderTargetView( m_CorrectionInput.Get(), nullptr, m_CorrectionInputRtv );
	m_CmdList.InvalidateRenderTargets();   // descriptor rewritten in place

	D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
	srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Texture2D.MipLevels = 1;
	srv.Format = dd.Format;
	m_Rhi->CreateShaderResourceView( m_CorrectionInput.Get(), &srv, GetSrvCpuHandle( m_CorrectionInputSrvSlot ) );
	return true;
}

void D3D12GraphicsEngine::ApplyDisplayGammaCorrection() {
	// Final brightness/contrast — port of D3D11's last swapchain blit (PS_PFX_GammaCorrectInv, applied in
	// D3D11GraphicsEngine::Present). Called from Present after Gothic's 2D UI/HUD and before the ImGui overlay,
	// which is exactly where D3D11 applies it, so the HUD is corrected along with the scene but ImGui is not.
	// The frame drew into m_CorrectionInput, so one draw from there into the display target does it, without a copy.
	if ( !m_DrawToCorrectionInput ) return;
	DrawDisplayGammaCorrection( m_HdrDisplay ? m_HdrDisplayRtv : BackBufferRtv( m_BackBufferIndex ) );
	m_DrawToCorrectionInput = false;   // from here on (ImGui, the HDR encode) the display target is the real one again
}

void D3D12GraphicsEngine::DrawDisplayGammaCorrection( D3D12_CPU_DESCRIPTOR_HANDLE target ) {
	DX_ZONE( m_CmdList.Get(), "Gamma correct" );

	m_CmdList->TransitionBarrier( m_CorrectionInput.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );

	const DisplayCorrection correction = GetDisplayCorrection();
	struct GammaConsts { UINT SrcIndex; float Brightness; float Gamma; float EncodedMax; } consts = {};
	consts.SrcIndex = m_CorrectionInputSrvSlot;
	consts.Brightness = correction.Brightness;
	consts.Gamma = correction.Gamma;
	// SDR stores plain [0,1]; the HDR display buffer stores extended-sRGB with headroom, so hand the shader that
	// ceiling (encoded) to normalize against. The sRGB encode of 1.0 is 1.0, so SDR reduces to D3D11's math.
	if ( m_HdrOutputActive ) {
		const float headroom = std::max( 1.0f, GetHdrMaxBrightnessNits() / GetHdrPaperWhiteNits() );
		consts.EncodedMax = 1.055f * std::pow( headroom, 1.0f / 2.4f ) - 0.055f;
	} else {
		consts.EncodedMax = 1.0f;
	}
	static_assert( sizeof( GammaConsts ) == 4 * sizeof( UINT ), "GammaCorrectCB must match the 4 root constants in CreateGammaCorrect" );

	// All of the target: nothing else wrote to it this frame.
	const D3D12_RESOURCE_DESC desc = m_CorrectionInput->GetDesc();
	const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( desc.Width ), static_cast<float>( desc.Height ), 0.0f, 1.0f };
	const D3D12_RECT     sc = { 0, 0, static_cast<LONG>( desc.Width ), static_cast<LONG>( desc.Height ) };
	m_CmdList->RSSetViewports( 1, &vp );
	m_CmdList->RSSetScissorRects( 1, &sc );
	m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
	m_CmdList->IASetVertexBuffers( 0, 0, nullptr );
	m_CmdList->SetGraphicsRootSignature( m_Pipelines.GammaCorrect.RootSig.Get() );
	m_CmdList->SetPipelineState( m_Pipelines.GammaCorrect.PSO.Get() );
	m_CmdList->SetGraphicsRoot32BitConstants( 0, 4, &consts, 0 );
	// The HDR display buffer is not cleared in such a frame and must be initialized before its first draw.
	if ( m_HdrDisplay ) m_CmdList->DiscardResource( m_HdrDisplay.Get() );
	m_CmdList->OMSetRenderTargets( 1, &target, FALSE, nullptr );
	m_CmdList->DrawInstanced( 3, 1, 0, 0 );

	m_CmdList->TransitionBarrier( m_CorrectionInput.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET );
}
