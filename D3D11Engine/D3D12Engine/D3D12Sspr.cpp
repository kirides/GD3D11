// D3D12GraphicsEngine — screen-space planar reflections for the reflective ice (Shaders/D3D12/Sspr.hlsl). The
// backdrop above the nearest flat reflective sheet is mirrored across its plane into a half-res texture that
// include/TransparentReflection.hlsl reads instead of marching. Off-screen content stays missing (RT covers it).
#include "../pch.h"
#include "D3D12GraphicsEngine.h"
#include "../Engine.h"
#include "../GothicAPI.h"
#include "../WorldObjects.h"

using Microsoft::WRL::ComPtr;
#include "D3D12EngineCommon.h"

namespace {
    constexpr float kSsprFlatness = 4.0f;   // world units a sheet's height may vary and still count as a plane
    // One adjacent heap range: color SRV, height SRV (the shader reads it at color + 1), then the UAVs
    enum : UINT { kSlotColorSrv, kSlotHeightSrv, kSlotHashUav, kSlotHeightUav, kSlotColorMipUav, kSsprSlots = kSlotColorMipUav + D3D12GraphicsEngine::kSsprMaxMips };

    struct SsprConsts {
        XMFLOAT4X4 InvViewProj;
        UINT FrameIndex, HashIndex, ColorIndex;
        float PlaneY;
        UINT SceneIndex, DepthIndex, HalfSize, HeightIndex;
    };
    static_assert( sizeof( SsprConsts ) == 24 * 4, "Sspr root constants are 24 DWORDs" );
    static_assert( D3D12GraphicsEngine::kSsprMaxMips == 5, "SsrGate.hlsl CSArgs writes the arguments of mips 1..4" );
}

bool D3D12GraphicsEngine::CreateSsprResources( INT2 fullSize ) {
    m_SsprHash.Reset();
    m_SsprColor.Reset();
    m_SsprHeight.Reset();
    const INT2 size( std::max( 1, fullSize.x / 2 ), std::max( 1, fullSize.y / 2 ) );
    if ( size.x < 4 || size.y < 4 || fullSize.x > 4096 || fullSize.y > 4096 || !m_Rhi ) return false;   // keys hold 12-bit full-res texels
    UINT mips = 1;
    while ( mips < kSsprMaxMips && ( std::min( size.x, size.y ) >> mips ) >= 4 ) ++mips;

    auto make = [&]( DXGI_FORMAT format, UINT mipLevels, D3D12_RESOURCE_STATES state, ComPtr<Rhi::Resource>& out, const wchar_t* name ) -> bool {
        D3D12_RESOURCE_DESC dd = {};
        dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        dd.Width = static_cast<UINT64>( size.x );
        dd.Height = static_cast<UINT>( size.y );
        dd.DepthOrArraySize = 1;
        dd.MipLevels = static_cast<UINT16>( mipLevels );
        dd.Format = format;
        dd.SampleDesc.Count = 1;
        dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if ( FAILED( m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &dd, state, nullptr,
            out.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) return false;
        out->SetName( name );
        return true;
        };
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = static_cast<UINT64>( size.x ) * size.y * 4u;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    // The keys stay in UAV state; the results rest readable by the transparent pixel shaders
    const bool created = SUCCEEDED( m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
            m_SsprHash.ReleaseAndGetAddressOf() ) )
        && make( DXGI_FORMAT_R16G16B16A16_FLOAT, mips, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, m_SsprColor, L"SsprColor" )
        && make( DXGI_FORMAT_R16_FLOAT, 1, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, m_SsprHeight, L"SsprHeight" );
    if ( created ) m_SsprHash->SetName( L"SsprHash" );
    if ( created && m_SsprSlotBase == UINT_MAX ) m_SsprSlotBase = AllocateSrvRange( kSsprSlots );
    if ( !created || m_SsprSlotBase == UINT_MAX ) {
        Logging::Wrn( "D3D12: failed to create the planar reflection targets ({}x{}) - the ice marches the screen instead.", size.x, size.y );
        m_SsprHash.Reset();
        m_SsprColor.Reset();
        m_SsprHeight.Reset();
        return false;
    }

    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Format = DXGI_FORMAT_UNKNOWN;
    uav.Buffer.NumElements = static_cast<UINT>( size.x ) * size.y;
    uav.Buffer.StructureByteStride = 4;
    m_Rhi->CreateUnorderedAccessView( m_SsprHash.Get(), nullptr, &uav, GetSrvCpuHandle( m_SsprSlotBase + kSlotHashUav ) );
    uav = {};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = DXGI_FORMAT_R16_FLOAT;
    m_Rhi->CreateUnorderedAccessView( m_SsprHeight.Get(), nullptr, &uav, GetSrvCpuHandle( m_SsprSlotBase + kSlotHeightUav ) );
    uav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    for ( UINT m = 0; m < kSsprMaxMips; ++m ) {   // unused mip slots repeat the last mip so no descriptor is stale
        uav.Texture2D.MipSlice = std::min( m, mips - 1 );
        m_Rhi->CreateUnorderedAccessView( m_SsprColor.Get(), nullptr, &uav, GetSrvCpuHandle( m_SsprSlotBase + kSlotColorMipUav + m ) );
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = mips;
    srv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    m_Rhi->CreateShaderResourceView( m_SsprColor.Get(), &srv, GetSrvCpuHandle( m_SsprSlotBase + kSlotColorSrv ) );
    srv.Texture2D.MipLevels = 1;
    srv.Format = DXGI_FORMAT_R16_FLOAT;
    m_Rhi->CreateShaderResourceView( m_SsprHeight.Get(), &srv, GetSrvCpuHandle( m_SsprSlotBase + kSlotHeightSrv ) );
    m_SsprSize = size;
    m_SsprMips = mips;
    return true;
}

UINT D3D12GraphicsEngine::SsprSrvSlot() const {
    return m_SsprThisFrame ? m_SsprSlotBase + kSlotColorSrv : UINT_MAX;
}

/** The flat reflective sheet nearest the camera among this frame's world transparency; false leaves the ice to the
    march. Recomputed every frame: the meshes are GothicAPI wrappers, freed on world load. */
bool D3D12GraphicsEngine::PickSsprPlane() {
    m_SsprThisFrame = false;
    if ( !m_FrameTransparentReflections || !m_TransparencyBackdropDepthValid || !m_Pipelines.Sspr.RootSig ) return false;
    // Ray-traced reflections take precedence in the shader, so the mirror would go unread
    const auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    if ( m_RayTracing && m_Pipelines.WorldTransparency.EnvRayQuery && settings.WaterRayTracing != GothicRendererSettings::WATER_RT_OFF ) return false;

    float bestDistSq = FLT_MAX;
    for ( const WorldTransparencyMesh& entry : g_FrameWorldTransparency ) {
        if ( !entry.Mesh || entry.DistanceSq >= bestDistSq || !IsReflectiveTransparency( entry.Material ) ) continue;
        float lo = FLT_MAX, hi = -FLT_MAX;
        if ( const std::vector<WorldVertexCPU>* cpu = entry.Mesh->GetCpuVertices() ) {   // world meshes drop Vertices once uploaded
            for ( const WorldVertexCPU& v : *cpu ) { lo = std::min( lo, v.Position.y ); hi = std::max( hi, v.Position.y ); }
        } else {
            for ( const ExVertexStruct& v : entry.Mesh->Vertices ) { lo = std::min( lo, v.Position.y ); hi = std::max( hi, v.Position.y ); }
        }
        if ( lo > hi || hi - lo > kSsprFlatness ) continue;
        bestDistSq = entry.DistanceSq;
        m_SsprPlaneY = ( lo + hi ) * 0.5f;
    }
    if ( bestDistSq == FLT_MAX ) return false;

    if ( !m_SsprColor && !m_SsprAttempted ) {
        m_SsprAttempted = true;
        CreateSsprResources( m_Resolution );
    }
    m_SsprThisFrame = m_SsprColor != nullptr;
    return m_SsprThisFrame;
}

/** Clear, mirror, resolve and mip. After PrepareTransparencyFrame, whose CBV carries the camera; the backdrop
    copies must be this frame's. */
void D3D12GraphicsEngine::RenderSspr( UINT backdropSlot ) {
    if ( !m_SsprThisFrame ) return;
    if ( backdropSlot == UINT_MAX || m_TransparencyFrameIndex == UINT_MAX ) { m_SsprThisFrame = false; return; }
    DX_ZONE( m_CmdList.Get(), "Planar reflections" );
    TracyD3D12ZoneCGX( m_CmdList.Get(), "Planar reflections" );
    DispatchSspr( m_TransparencyFrameIndex, backdropSlot, m_TransparencyBackdropDepthSrvSlot, m_SsprPlaneY );
}

namespace {
    // Per water mesh: its height range and xz box, cached until the world mesh changes (the meshes are freed with it)
    struct WaterSsprBox { float Lo, Hi; XMFLOAT2 Min, Max; };
    std::unordered_map<const MeshInfo*, WaterSsprBox> g_WaterSsprBoxes;
    const void* g_WaterSsprWorld = nullptr;

    const WaterSsprBox& WaterBoxOf( MeshInfo* mesh ) {
        auto it = g_WaterSsprBoxes.find( mesh );
        if ( it != g_WaterSsprBoxes.end() ) return it->second;
        WaterSsprBox b = { FLT_MAX, -FLT_MAX, XMFLOAT2( FLT_MAX, FLT_MAX ), XMFLOAT2( -FLT_MAX, -FLT_MAX ) };
        auto add = [&]( const XMFLOAT3& p ) {
            b.Lo = std::min( b.Lo, p.y ); b.Hi = std::max( b.Hi, p.y );
            b.Min.x = std::min( b.Min.x, p.x ); b.Min.y = std::min( b.Min.y, p.z );
            b.Max.x = std::max( b.Max.x, p.x ); b.Max.y = std::max( b.Max.y, p.z );
        };
        if ( const std::vector<WorldVertexCPU>* cpu = mesh->GetCpuVertices() ) { for ( const WorldVertexCPU& v : *cpu ) add( v.Position ); }
        else { for ( const ExVertexStruct& v : mesh->Vertices ) add( v.Position ); }
        return g_WaterSsprBoxes.emplace( mesh, b ).first->second;
    }
}

/** The nearest flat water plane among this frame's water surfaces, mirrored from the water's pre-water copies. */
bool D3D12GraphicsEngine::RenderWaterSspr( UINT sceneSlot, UINT depthSlot ) {
    if ( !m_Pipelines.Sspr.RootSig || sceneSlot == UINT_MAX || depthSlot == UINT_MAX || Engine::GAPI->IsUnderWater() ) return false;
    const auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    if ( !settings.WaterSSPR || settings.WaterSSRQuality == GothicRendererSettings::WATER_SSR_DISABLED ) return false;
    if ( m_RayTracing && settings.WaterRayTracing != GothicRendererSettings::WATER_RT_OFF ) return false;   // RT reads first

    const void* world = Engine::GAPI->GetWrappedWorldMesh();
    if ( world != g_WaterSsprWorld ) { g_WaterSsprBoxes.clear(); g_WaterSsprWorld = world; }
    const XMFLOAT3 cam = Engine::GAPI->GetCameraPosition();
    float bestDistSq = FLT_MAX;
    for ( auto& bucket : g_FrameWaterSurfaces ) {
        for ( auto const& [tex, meshes] : bucket ) {
            for ( MeshInfo* mesh : meshes ) {
                if ( !mesh ) continue;
                const WaterSsprBox& b = WaterBoxOf( mesh );
                if ( b.Lo > b.Hi || b.Hi - b.Lo > kSsprFlatness ) continue;
                const float dx = std::max( { b.Min.x - cam.x, 0.0f, cam.x - b.Max.x } );
                const float dz = std::max( { b.Min.y - cam.z, 0.0f, cam.z - b.Max.y } );
                const float plane = ( b.Lo + b.Hi ) * 0.5f;
                const float dy = cam.y - plane;
                if ( dy <= 0.0f ) continue;   // a plane above the eye mirrors nothing it sees
                const float d = dx * dx + dz * dz + dy * dy;
                if ( d < bestDistSq ) { bestDistSq = d; m_WaterSsprPlaneY = plane; }
            }
        }
    }
    if ( bestDistSq == FLT_MAX ) return false;
    if ( !m_SsprColor && !m_SsprAttempted ) {
        m_SsprAttempted = true;
        CreateSsprResources( m_Resolution );
    }
    if ( !m_SsprColor ) return false;
    const UINT frameCbv = WriteTransparencyCameraToFrame();
    if ( frameCbv == UINT_MAX ) return false;

    DX_ZONE( m_CmdList.Get(), "Water planar reflections" );
    TracyD3D12ZoneCGX( m_CmdList.Get(), "Water planar reflections" );
    // No visible water pixel: the gate wrote zero groups (SsrGate.hlsl [64])
    const bool gated = m_WaterVisibilityTested && m_SsrGatedThisFrame && !m_OpaqueSceneCapturedThisFrame;
    DispatchSspr( frameCbv, sceneSlot, depthSlot, m_WaterSsprPlaneY, gated );
    return true;
}

void D3D12GraphicsEngine::DispatchSspr( UINT frameCbv, UINT sceneSlot, UINT depthSlot, float planeY, bool gated ) {
    Engine::GAPI->SetViewTransformXM( Engine::GAPI->GetViewMatrixXM() );   // as PrepareTransparencyFrame
    const XMFLOAT4X4& viewM = Engine::GAPI->GetRendererState().TransformState.TransformView;
    const XMFLOAT4X4& projM = Engine::GAPI->GetProjectionMatrix();
    SsprConsts c = {};
    XMStoreFloat4x4( &c.InvViewProj, XMMatrixInverse( nullptr, XMMatrixMultiply( XMLoadFloat4x4( &projM ), XMLoadFloat4x4( &viewM ) ) ) );
    c.FrameIndex = frameCbv;
    c.HashIndex = m_SsprSlotBase + kSlotHashUav;
    c.ColorIndex = m_SsprSlotBase + kSlotColorMipUav;
    c.PlaneY = planeY;
    c.SceneIndex = sceneSlot;
    c.DepthIndex = depthSlot;
    c.HalfSize = static_cast<UINT>( m_SsprSize.x ) | ( static_cast<UINT>( m_SsprSize.y ) << 16 );
    c.HeightIndex = m_SsprSlotBase + kSlotHeightUav;

    m_CmdList->OMSetRenderTargets( 0, nullptr, FALSE, nullptr );
    m_CmdList->TransitionBarrier( m_SsprColor.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS );
    m_CmdList->TransitionBarrier( m_SsprHeight.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS );
    // Dispatch `index` of SsrGate.hlsl's SSPR arguments when gated, else the given groups
    auto dispatch = [&]( UINT index, UINT x, UINT y ) {
        if ( gated ) m_CmdList->ExecuteIndirect( m_SsrGateDispatchSig.Get(), 1, m_SsrGate.Get(), kSsrGateSsprArgsOffset + index * sizeof( D3D12_DISPATCH_ARGUMENTS ), nullptr, 0 );
        else m_CmdList->Dispatch( x, y, 1 );
    };
    if ( gated ) m_CmdList->TransitionBarrier( m_SsrGate.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT );
    m_CmdList->SetComputeRootSignature( m_Pipelines.Sspr.RootSig.Get() );
    m_CmdList->SetComputeRoot32BitConstants( 0, 24, &c, 0 );
    const UINT gx = ( static_cast<UINT>( m_SsprSize.x ) + 7 ) / 8, gy = ( static_cast<UINT>( m_SsprSize.y ) + 7 ) / 8;
    m_CmdList->SetPipelineState( m_Pipelines.Sspr.ClearPSO.Get() );
    dispatch( 0, gx, gy );
    m_CmdList->UAVBarrier( m_SsprHash.Get() );
    m_CmdList->SetPipelineState( m_Pipelines.Sspr.ProjectPSO.Get() );   // one thread per full-res source texel
    dispatch( 1, ( static_cast<UINT>( m_Resolution.x ) + 7 ) / 8, ( static_cast<UINT>( m_Resolution.y ) + 7 ) / 8 );
    m_CmdList->UAVBarrier( m_SsprHash.Get() );
    m_CmdList->SetPipelineState( m_Pipelines.Sspr.ResolvePSO.Get() );
    dispatch( 0, gx, gy );

    // The blur chain: each mip a 2x2 box of the one above, read and written as UAVs
    m_CmdList->SetPipelineState( m_Pipelines.Sspr.DownsamplePSO.Get() );
    for ( UINT m = 1; m < m_SsprMips; ++m ) {
        m_CmdList->UAVBarrier( m_SsprColor.Get() );
        const UINT w = std::max( 1u, static_cast<UINT>( m_SsprSize.x ) >> m ), h = std::max( 1u, static_cast<UINT>( m_SsprSize.y ) >> m );
        const UINT mip[3] = { m_SsprSlotBase + kSlotColorMipUav + m, m_SsprSlotBase + kSlotColorMipUav + m - 1, w | ( h << 16 ) };
        m_CmdList->SetComputeRoot32BitConstants( 0, 1, &mip[0], offsetof( SsprConsts, ColorIndex ) / 4 );
        m_CmdList->SetComputeRoot32BitConstants( 0, 1, &mip[1], offsetof( SsprConsts, SceneIndex ) / 4 );
        m_CmdList->SetComputeRoot32BitConstants( 0, 1, &mip[2], offsetof( SsprConsts, HalfSize ) / 4 );
        dispatch( 1 + m, ( w + 7 ) / 8, ( h + 7 ) / 8 );
    }
    if ( gated ) m_CmdList->TransitionBarrier( m_SsrGate.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS );
    m_CmdList->TransitionBarrier( m_SsprColor.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
    m_CmdList->TransitionBarrier( m_SsprHeight.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
}
