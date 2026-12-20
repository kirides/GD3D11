// Snow as geometry on D3D11; see D3D11SnowShell.h.
#include "pch.h"
#include "D3D11SnowShell.h"
#include "D3D11GraphicsEngine.h"
#include "D3D11CShader.h"
#include "D3D11PShader.h"
#include "D3D11VShader.h"
#include "D3D11ShaderManager.h"
#include "D3D11PipelineStateCache.h"
#include "D3D11_Helpers.h"
#include "ConstantBufferPool.h"
#include "ConstantBufferStructs.h"
#include "GothicAPI.h"
#include "GothicGraphicsState.h"
#include "WorldMeshSection.h"
#include "zCMaterial.h"
#include "zCTexture.h"
#include "TextureHeaders.h"
#include "D3D11Texture.h"
#include "RHI/GpuDebug.h"
#include <algorithm>
#include <cmath>

using Microsoft::WRL::ComPtr;

namespace {
    constexpr UINT kFieldN = 512;               // include/SnowField.hlsl FIELD_N (10 cm texels)
    constexpr UINT kHeightN = 1024;             // HEIGHT_N (5 cm)
    constexpr UINT kPressN = 256;               // PRESS_N
    constexpr UINT kCoarseN = 256;              // COARSE_N: the whole field at 20 cm
    constexpr float kFieldSize = 5120.0f;       // FIELD_SIZE
    constexpr float kHeightAbove = 30000.0f;    // the height map sees this far above the camera
    constexpr float kHeightRange = 60000.0f;    // ...and down to this far below that
    constexpr UINT kGridVertices = 4u * 128u * 128u * 6u;   // SNOW_GRID_VERTICES
    // The field moves in whole metres (20 height texels), so the height map is drawn again only every metre walked;
    // the camera stays within a metre of the centre, well inside the press map (PRESS_BASE) and the coarsest grid level
    constexpr float kOriginSnap = 100.0f;
    constexpr float kTopSnap = 1000.0f;
    constexpr UINT kGridRecords = 4u * 129u * 129u;   // SNOW_GRID_RECORDS: a lattice point per level
    constexpr UINT kGridStride = 48u;                 // SNOW_GRID_STRIDE

    // == CS_SnowField.hlsl SnowFieldCB
    struct alignas( 16 ) FieldCB {
        float cam[3];
        float depth;
        float origin[2];
        float heightTop;
        float heightRange;
        DirectX::XMFLOAT4X4 rainViewProj;
        float cover;
        float printFill;
        int32_t printOrigin[2];
        uint32_t printValid;
        uint32_t pad[3];
        DirectX::XMFLOAT4 heat[8];
    };
    static_assert( sizeof( FieldCB ) == 256, "CS_SnowField.hlsl SnowFieldCB" );

    bool StatsLog() { static const bool s = GpuDebug::CommandLineHas( "-SNOWFIELDLOG" ); return s; }

    bool Skipped( const char* why ) {
        static const char* last = nullptr;
        if ( last != why ) { last = why; Logging::Wrn( "D3D11 snow geometry skipped: {}", why ); }
        return false;
    }

    // Straight down onto the field: x to clip x, z to clip y (row 0 = the far z edge), normal-Z depth 0 = top
    // (as D3D12SnowShell's HeightViewProj)
    DirectX::XMFLOAT4X4 HeightViewProj( const float origin[2], float top ) {
        DirectX::XMFLOAT4X4 m = {};
        m._11 = 2.0f / kFieldSize;
        m._41 = -2.0f * origin[0] / kFieldSize - 1.0f;
        m._32 = 2.0f / kFieldSize;
        m._42 = -2.0f * origin[1] / kFieldSize - 1.0f;
        m._23 = -1.0f / kHeightRange;
        m._43 = top / kHeightRange;
        m._44 = 1.0f;
        DirectX::XMFLOAT4X4 t;
        DirectX::XMStoreFloat4x4( &t, DirectX::XMMatrixTranspose( DirectX::XMLoadFloat4x4( &m ) ) );
        return t;
    }

    bool OverField( const zTBBox3D& box, const float origin[2] ) {
        return box.Max.x >= origin[0] && box.Min.x <= origin[0] + kFieldSize
            && box.Max.z >= origin[1] && box.Min.z <= origin[1] + kFieldSize;
    }

    // Water, portals, foam and blended materials stay out, as D3D12GpuWorld::IsSpecial
    bool HoldsSnow( const MeshKey& key ) {
        if ( !key.Material ) return false;
        if ( key.Info && ( key.Info->IsWater() || key.Info->MaterialType == MaterialInfo::MT_Portal
            || key.Info->MaterialType == MaterialInfo::MT_WaterfallFoam ) ) return false;
        const int alphaFunc = key.Material->GetAlphaFunc();
        return !( alphaFunc > zMAT_ALPHA_FUNC_NONE && alphaFunc != zMAT_ALPHA_FUNC_TEST );
    }
}

void D3D11SnowShell::Release() {
    m_Height.Reset(); m_Light.Reset(); m_Raw.Reset(); m_Temp.Reset(); m_Snow.Reset(); m_PressTemp.Reset(); m_Press.Reset(); m_Coarse.Reset();
    m_HeightDsv.Reset();
    m_LightRtv.Reset();
    m_HeightSrv.Reset(); m_LightSrv.Reset(); m_RawSrv.Reset(); m_TempSrv.Reset(); m_SnowSrv.Reset(); m_PressTempSrv.Reset(); m_PressSrv.Reset(); m_CoarseSrv.Reset();
    m_RawUav.Reset(); m_TempUav.Reset(); m_SnowUav.Reset(); m_PressTempUav.Reset(); m_PressUav.Reset(); m_CoarseUav.Reset();
    m_Grid.Reset(); m_GridSrv.Reset(); m_GridUav.Reset();
    for ( TimerFrameSlots& f : m_Timers ) f = TimerFrameSlots{};
    m_TimerOpen = false;
    m_Active = false;
    m_HeightValid = false;
}

bool D3D11SnowShell::CreateTextures( ID3D11Device* device ) {
    Release();
    auto texture = [&]( UINT size, DXGI_FORMAT format, UINT bind, const char* name, ComPtr<ID3D11Texture2D>& out ) {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = td.Height = size;
        td.MipLevels = td.ArraySize = 1;
        td.Format = format;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = bind;
        if ( FAILED( device->CreateTexture2D( &td, nullptr, out.ReleaseAndGetAddressOf() ) ) ) return false;
        SetDebugName( out.Get(), name );
        return true;
    };
    auto srv = [&]( ID3D11Texture2D* tex, DXGI_FORMAT format, ComPtr<ID3D11ShaderResourceView>& out ) {
        D3D11_SHADER_RESOURCE_VIEW_DESC d = {};
        d.Format = format;
        d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        d.Texture2D.MipLevels = 1;
        return SUCCEEDED( device->CreateShaderResourceView( tex, &d, out.ReleaseAndGetAddressOf() ) );
    };
    auto uav = [&]( ID3D11Texture2D* tex, ComPtr<ID3D11UnorderedAccessView>& out ) {
        return SUCCEEDED( device->CreateUnorderedAccessView( tex, nullptr, out.ReleaseAndGetAddressOf() ) );
    };
    constexpr UINT kSrvUav = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    bool ok = texture( kHeightN, DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, "SnowHeightMap", m_Height )
        && texture( kHeightN, DXGI_FORMAT_R8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, "SnowHeightLight", m_Light )
        && texture( kFieldN, DXGI_FORMAT_R32G32_FLOAT, kSrvUav, "SnowFieldRaw", m_Raw )
        && texture( kFieldN, DXGI_FORMAT_R32G32_FLOAT, kSrvUav, "SnowFieldTemp", m_Temp )
        && texture( kFieldN, DXGI_FORMAT_R32G32B32A32_FLOAT, kSrvUav, "SnowField", m_Snow )
        && texture( kPressN, DXGI_FORMAT_R16_FLOAT, kSrvUav, "SnowPressTemp", m_PressTemp )
        && texture( kPressN, DXGI_FORMAT_R16_FLOAT, kSrvUav, "SnowPress", m_Press )
        && texture( kCoarseN, DXGI_FORMAT_R16_FLOAT, kSrvUav, "SnowPressCoarse", m_Coarse );
    if ( ok ) {
        D3D11_DEPTH_STENCIL_VIEW_DESC dsv = {};
        dsv.Format = DXGI_FORMAT_D32_FLOAT;
        dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        ok = SUCCEEDED( device->CreateDepthStencilView( m_Height.Get(), &dsv, m_HeightDsv.ReleaseAndGetAddressOf() ) )
            && SUCCEEDED( device->CreateRenderTargetView( m_Light.Get(), nullptr, m_LightRtv.ReleaseAndGetAddressOf() ) )
            && srv( m_Height.Get(), DXGI_FORMAT_R32_FLOAT, m_HeightSrv ) && srv( m_Light.Get(), DXGI_FORMAT_R8_UNORM, m_LightSrv )
            && srv( m_Raw.Get(), DXGI_FORMAT_R32G32_FLOAT, m_RawSrv ) && srv( m_Temp.Get(), DXGI_FORMAT_R32G32_FLOAT, m_TempSrv )
            && srv( m_Snow.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT, m_SnowSrv )
            && srv( m_PressTemp.Get(), DXGI_FORMAT_R16_FLOAT, m_PressTempSrv ) && srv( m_Press.Get(), DXGI_FORMAT_R16_FLOAT, m_PressSrv )
            && srv( m_Coarse.Get(), DXGI_FORMAT_R16_FLOAT, m_CoarseSrv )
            && uav( m_Raw.Get(), m_RawUav ) && uav( m_Temp.Get(), m_TempUav ) && uav( m_Snow.Get(), m_SnowUav )
            && uav( m_PressTemp.Get(), m_PressTempUav ) && uav( m_Press.Get(), m_PressUav ) && uav( m_Coarse.Get(), m_CoarseUav );
    }
    if ( ok ) {
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = kGridRecords * kGridStride;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = kSrvUav;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = DXGI_FORMAT_R32_TYPELESS;
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        sd.BufferEx.NumElements = bd.ByteWidth / 4;
        sd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
        ud.Format = DXGI_FORMAT_R32_TYPELESS;
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = bd.ByteWidth / 4;
        ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        ok = SUCCEEDED( device->CreateBuffer( &bd, nullptr, m_Grid.ReleaseAndGetAddressOf() ) )
            && SUCCEEDED( device->CreateShaderResourceView( m_Grid.Get(), &sd, m_GridSrv.ReleaseAndGetAddressOf() ) )
            && SUCCEEDED( device->CreateUnorderedAccessView( m_Grid.Get(), &ud, m_GridUav.ReleaseAndGetAddressOf() ) );
        if ( ok ) SetDebugName( m_Grid.Get(), "SnowGridVertices" );
    }
    if ( !ok ) {
        Release();
        Logging::Wrn( "D3D11 snow geometry: texture creation failed; the snow stays flat." );
        return false;
    }
    Logging::Inf( "D3D11 snow geometry: {}x{} height map, {}x{} snow field over {} m.", kHeightN, kHeightN, kFieldN, kFieldN,
        static_cast<int>( kFieldSize / 100.0f ) );
    return true;
}

void D3D11SnowShell::DrawHeightMap( D3D11GraphicsEngine& engine ) {
    MeshInfo* wm = Engine::GAPI->GetWrappedWorldMesh();
    auto _scope = engine.RecordGraphicsEvent( GE_NAME( "Snow height map" ) );
    TimerBegin( engine, kTimerHeight );
    ID3D11DeviceContext1* ctx = engine.GetContext().Get();
    ID3D11RenderTargetView* rtv = m_LightRtv.Get();
    ctx->OMSetRenderTargets( 1, &rtv, m_HeightDsv.Get() );
    ctx->ClearDepthStencilView( m_HeightDsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0 );
    const float black[4] = {};
    ctx->ClearRenderTargetView( rtv, black );
    const D3D11_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( kHeightN ), static_cast<float>( kHeightN ), 0.0f, 1.0f };
    ctx->RSSetViewports( 1, &vp );

    // The topmost surface: nearest = highest, both faces (the up test is the pixel shader's)
    auto& state = Engine::GAPI->GetRendererState();
    state.RasterizerState.SetDefault();
    state.RasterizerState.CullMode = GothicRasterizerStateInfo::CM_CULL_NONE;
    state.RasterizerState.DepthClipEnable = true;
    state.RasterizerState.SetDirty();
    state.DepthState.SetDefault();
    state.DepthState.DepthBufferCompareFunc = GothicDepthBufferStateInfo::CF_COMPARISON_LESS;
    state.DepthState.SetDirty();
    state.BlendState.SetDefault();
    state.BlendState.SetDirty();
    engine.UpdateRenderStates();

    engine.SetActiveVertexShader( VShaderID::VS_SnowHeight );
    engine.GetActiveVS()->Apply();
    const DirectX::XMFLOAT4X4 viewProj = HeightViewProj( m_Origin, m_HeightTop );
    engine.GetActiveVS()->UpdateBuffer( 0u, &viewProj, sizeof( viewProj ) );
    engine.SetActivePixelShader( PShaderID::PS_SnowHeight );
    engine.GetActivePS()->Apply();
    engine.BindWrappedWorldMeshPacked( wm );
    D3D11PipelineStateCache::SetPrimitiveTopology( ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
    // Alpha-tested materials are alpha-tested here too (PS_SnowHeight; include/SnowField.hlsl SnowHeightAlphaKeep)
    ConstantBufferPool* pool = engine.GetConstantBufferPool();
    const uint32_t alphaOff[4] = { 0u, 0u, 0u, 0u }, alphaOn[4] = { 1u, 0u, 0u, 0u };
    const ConstantBufferAllocation cbOff = pool->Allocate( alphaOff, sizeof( alphaOff ) ), cbOn = pool->Allocate( alphaOn, sizeof( alphaOn ) );
    pool->BindPS( 0, cbOff );
    ID3D11SamplerState* wrap = engine.GetLinearSamplerState();   // leaf UVs tile past 0..1
    ctx->PSSetSamplers( 0, 1, &wrap );
    bool alphaBound = false;
    uint32_t draws = 0, waiting = 0;
    for ( auto& [x, row] : Engine::GAPI->GetWorldSections() ) {
        for ( auto& [y, section] : row ) {
            if ( !OverField( section.BoundingBox, m_Origin ) ) continue;
            for ( auto const& [key, mesh] : section.WorldMeshes ) {
                if ( !mesh || mesh->Indices.empty() || !HoldsSnow( key ) ) continue;
                if ( mesh->HasBoundingBox && !OverField( mesh->BoundingBox, m_Origin ) ) continue;
                zCTexture* tex = key.Material->GetAniTexture();   // as D3D12 (D3D12Scene MaterialFor)
                const bool alpha = tex && ( TextureHeaders::HasAlpha( tex ) || key.Material->HasAlphaTest() );
                // An alpha-tested mesh waits for its texture (whole, it would lay a slab over a leaf card)
                if ( alpha ) {
                    tex->CacheIn( 0.6f );
                    if ( !tex->IsReadyForDraw() || !tex->GetSurface()->GetEngineTexture() ) { ++waiting; continue; }
                    ID3D11ShaderResourceView* srv = D3D11Texture::From( tex->GetSurface()->GetEngineTexture() )->GetShaderResourceView().Get();
                    ctx->PSSetShaderResources( 0, 1, &srv );
                }
                if ( alpha != alphaBound ) { pool->BindPS( 0, alpha ? cbOn : cbOff ); alphaBound = alpha; }
                engine.DrawVertexBufferIndexedUINT( nullptr, nullptr, static_cast<unsigned int>( mesh->Indices.size() ), mesh->BaseIndexLocation );
                ++draws;
            }
        }
    }
    m_HeightMeshes = draws;
    m_HeightWaiting = waiting;
    m_HeightRetry = 30;
    ctx->OMSetRenderTargets( 0, nullptr, nullptr );
    engine.SetDefaultStates( true );
    engine.SetViewport( ViewportInfo( 0, 0, engine.GetResolution() ) );
    TimerEnd( engine );
    ++m_HeightDraws;
}

void D3D11SnowShell::Build( D3D11GraphicsEngine& engine, const GothicRendererSettings& settings, const SnowConstantBuffer& sn,
                            ID3D11ShaderResourceView* rainSrv, ID3D11ShaderResourceView* printSrv ) {
    m_Active = false;
    if ( !settings.SnowGeometry || !settings.GroundSnow || FeatureLevel10Compatibility ) {
        if ( m_Snow ) Release();
        m_TexturesFailed = false;
        return;
    }
    if ( settings.SnowGeometryDepth <= 0.0f || sn.SN_Cover <= 0.0f || !sn.SN_RainValid || !rainSrv || m_TexturesFailed ) return;
    auto& sm = engine.GetShaderManager();
    for ( CShaderID id : { CShaderID::CS_SnowFieldRaw, CShaderID::CS_SnowFieldBlurX, CShaderID::CS_SnowFieldBlurY,
              CShaderID::CS_SnowPressX, CShaderID::CS_SnowPressY, CShaderID::CS_SnowPressCoarse, CShaderID::CS_SnowGrid } ) {
        if ( !sm.GetCShader( id ) ) { Skipped( "compute shaders missing (see CS_SnowField.hlsl errors above)" ); return; }
    }
    if ( !sm.GetVShader( VShaderID::VS_SnowHeight ) || !sm.GetVShader( VShaderID::VS_SnowGrid ) || !sm.GetVShader( VShaderID::VS_SnowGridCaster )
        || !sm.GetPShader( PShaderID::PS_SnowHeight ) || !sm.GetPShader( PShaderID::PS_SnowGrid ) ) {
        Skipped( "shaders missing (see the snow grid / height shader errors above)" );
        return;
    }
    MeshInfo* wm = Engine::GAPI->GetWrappedWorldMesh();
    if ( !wm || !wm->MeshVertexBuffer || !wm->MeshIndexBuffer ) return;
    if ( !m_Snow ) {
        m_TexturesFailed = !CreateTextures( engine.GetDevice().Get() );
        if ( m_TexturesFailed ) return;
    }
    TimerFrame( engine );
    auto _scope = engine.RecordGraphicsEvent( GE_NAME( "Snow geometry" ) );

    // The field in whole metres around the camera; the height map again when it moved or the world changed
    m_Cam = Engine::GAPI->GetCameraPosition();
    const float origin[2] = { std::floor( ( m_Cam.x - kFieldSize * 0.5f ) / kOriginSnap ) * kOriginSnap,
                              std::floor( ( m_Cam.z - kFieldSize * 0.5f ) / kOriginSnap ) * kOriginSnap };
    const float top = std::ceil( ( m_Cam.y + kHeightAbove ) / kTopSnap ) * kTopSnap;
    const size_t sections = Engine::GAPI->GetWorldSections().size();
    if ( !m_HeightValid || origin[0] != m_Origin[0] || origin[1] != m_Origin[1] || top != m_HeightTop
        || m_HeightWorld != wm || m_HeightSectionCount != sections || ( m_HeightWaiting && --m_HeightRetry == 0 ) ) {
        m_Origin[0] = origin[0];
        m_Origin[1] = origin[1];
        m_HeightTop = top;
        m_HeightWorld = wm;
        m_HeightSectionCount = sections;
        DrawHeightMap( engine );
        m_HeightValid = true;
    }

    // The depth field: raw, blurred across, blurred down into (surface, depth, light); then the prints, smoothed
    TimerBegin( engine, kTimerBuild );
    FieldCB cb = {};
    cb.cam[0] = m_Cam.x; cb.cam[1] = m_Cam.y; cb.cam[2] = m_Cam.z;
    cb.depth = settings.SnowGeometryDepth;
    cb.origin[0] = m_Origin[0];
    cb.origin[1] = m_Origin[1];
    cb.heightTop = m_HeightTop;
    cb.heightRange = kHeightRange;
    cb.rainViewProj = sn.SN_RainViewProj;
    cb.cover = sn.SN_Cover;
    cb.printFill = sn.SN_PrintFill;
    cb.printOrigin[0] = sn.SN_PrintOrigin[0];
    cb.printOrigin[1] = sn.SN_PrintOrigin[1];
    cb.printValid = sn.SN_PrintValid && printSrv ? 1u : 0u;
    std::copy_n( sn.SN_Heat, 8, cb.heat );
    ConstantBufferPool* pool = engine.GetConstantBufferPool();
    pool->BindCS( 0, pool->Allocate( &cb, sizeof( cb ) ) );

    ID3D11DeviceContext1* ctx = engine.GetContext().Get();
    // t0 heights, t1 light, t2 rain map, t3 prints, t4 the field's (depth, ground), t5 the press map across,
    // t6 the final field, t7 the press map, t8 the coarse press map
    auto run = [&]( CShaderID id, ID3D11UnorderedAccessView* out, ID3D11ShaderResourceView* const ( &srvs )[9], UINT gx, UINT gy ) {
        ctx->CSSetUnorderedAccessViews( 0, 1, &out, nullptr );   // first: an SRV of the last pass's output may follow
        ctx->CSSetShaderResources( 0, 9, srvs );
        sm.GetCShader( id )->Apply();
        ctx->Dispatch( gx, gy, 1 );   // D3D11 orders the writes before the next pass reads them
    };
    ID3D11ShaderResourceView* print = cb.printValid ? printSrv : nullptr;
    const UINT fieldGroups = kFieldN / 8, pressGroups = kPressN / 8;
    run( CShaderID::CS_SnowFieldRaw, m_RawUav.Get(), { m_HeightSrv.Get(), nullptr, rainSrv }, fieldGroups, fieldGroups );
    run( CShaderID::CS_SnowFieldBlurX, m_TempUav.Get(), { nullptr, nullptr, nullptr, nullptr, m_RawSrv.Get() }, fieldGroups, fieldGroups );
    run( CShaderID::CS_SnowFieldBlurY, m_SnowUav.Get(), { nullptr, m_LightSrv.Get(), nullptr, nullptr, m_TempSrv.Get() }, fieldGroups, fieldGroups );
    run( CShaderID::CS_SnowPressX, m_PressTempUav.Get(), { m_HeightSrv.Get(), nullptr, nullptr, print }, pressGroups, pressGroups );
    run( CShaderID::CS_SnowPressY, m_PressUav.Get(), { nullptr, nullptr, nullptr, nullptr, nullptr, m_PressTempSrv.Get() }, pressGroups, pressGroups );
    run( CShaderID::CS_SnowPressCoarse, m_CoarseUav.Get(), { m_HeightSrv.Get(), nullptr, nullptr, print }, kCoarseN / 8, kCoarseN / 8 );
    // The grid's vertices, once for the G-buffer pass and the cascades
    run( CShaderID::CS_SnowGrid, m_GridUav.Get(), { nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, m_SnowSrv.Get(), m_PressSrv.Get(),
        m_CoarseSrv.Get() },
        ( kGridRecords + 63u ) / 64u, 1 );
    ID3D11UnorderedAccessView* nullUav = nullptr;
    ID3D11ShaderResourceView* nullSrvs[9] = {};
    ctx->CSSetUnorderedAccessViews( 0, 1, &nullUav, nullptr );
    ctx->CSSetShaderResources( 0, 9, nullSrvs );
    ctx->CSSetShader( nullptr, nullptr, 0 );
    TimerEnd( engine );
    m_Active = true;
}

void D3D11SnowShell::BindGrid( D3D11GraphicsEngine& engine, bool caster ) {
    engine.SetActiveVertexShader( caster ? VShaderID::VS_SnowGridCaster : VShaderID::VS_SnowGrid );
    engine.GetActiveVS()->Apply();
    engine.SetupVS_ExConstantBuffer();   // b0: this pass's camera (a cascade's while the cascades draw)
    ID3D11ShaderResourceView* records = m_GridSrv.Get();
    ID3D11DeviceContext1* ctx = engine.GetContext().Get();
    ctx->VSSetShaderResources( 0, 1, &records );
    D3D11PipelineStateCache::SetPrimitiveTopology( ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
}

void D3D11SnowShell::UnbindGrid( D3D11GraphicsEngine& engine ) {
    ID3D11ShaderResourceView* none = nullptr;
    engine.GetContext()->VSSetShaderResources( 0, 1, &none );
}

void D3D11SnowShell::DrawGBuffer( D3D11GraphicsEngine& engine ) {
    if ( !m_Active ) return;
    auto _scope = engine.RecordGraphicsEvent( GE_NAME( "Snow geometry G-buffer" ) );
    TimerBegin( engine, kTimerDraw );
    auto& state = Engine::GAPI->GetRendererState();
    state.RasterizerState.SetDefault();
    state.RasterizerState.CullMode = GothicRasterizerStateInfo::CM_CULL_NONE;   // the sheet is seen from both sides at its edges
    state.RasterizerState.SetDirty();
    state.DepthState.SetDefault();
    state.DepthState.SetDirty();
    state.BlendState.SetDefault();
    state.BlendState.SetDirty();
    engine.UpdateRenderStates();
    BindGrid( engine, false );
    engine.SetActivePixelShader( PShaderID::PS_SnowGrid );
    engine.GetActivePS()->Apply();
    engine.GetContext()->Draw( kGridVertices, 0 );
    UnbindGrid( engine );
    engine.SetDefaultStates( true );
    TimerEnd( engine );
}

void D3D11SnowShell::DrawCaster( D3D11GraphicsEngine& engine ) {
    if ( !m_Active ) return;
    auto _scope = engine.RecordGraphicsEvent( GE_NAME( "Snow geometry caster" ) );
    TimerBegin( engine, kTimerCaster );
    ID3D11DeviceContext1* ctx = engine.GetContext().Get();
    ComPtr<ID3D11PixelShader> previousPs;
    ctx->PSGetShader( previousPs.GetAddressOf(), nullptr, nullptr );
    // Both faces, with the cascade's slope bias: a one-layer surface that faces the sun (as the sun blockers)
    auto& rasterizer = Engine::GAPI->GetRendererState().RasterizerState;
    const auto previousCull = rasterizer.CullMode;
    rasterizer.CullMode = GothicRasterizerStateInfo::CM_CULL_NONE;
    rasterizer.SetDirty();
    engine.UpdateRenderStates();
    D3D11PipelineStateCache::SetPixelShader( ctx, nullptr );
    BindGrid( engine, true );
    ctx->Draw( kGridVertices, 0 );
    UnbindGrid( engine );
    // The world shadow pass goes on with VS_Ex (as after ShadowPass_DrawSunBlockers)
    engine.SetActiveVertexShader( VShaderID::VS_Ex );
    engine.GetActiveVS()->Apply();
    D3D11PipelineStateCache::SetPixelShader( ctx, previousPs.Get() );
    rasterizer.CullMode = previousCull;
    rasterizer.SetDirty();
    engine.UpdateRenderStates();
    TimerEnd( engine );
}

// ---- GPU timings (-SNOWFIELDLOG) ------------------------------------------------------------------------------------

void D3D11SnowShell::TimerFrame( D3D11GraphicsEngine& engine ) {
    if ( !StatsLog() ) return;
    const size_t frame = Engine::GAPI->GetFrameNumber();
    if ( frame == m_TimerFrameNumber ) return;
    m_TimerFrameNumber = frame;
    m_TimerFrame = ( m_TimerFrame + 1 ) % kTimerFrames;
    // The slot about to be reused: kTimerFrames frames old, done on the GPU by now in practice; never wait for it
    TimerFrameSlots& f = m_Timers[m_TimerFrame];
    if ( f.pending ) {
        ID3D11DeviceContext1* ctx = engine.GetContext().Get();
        double ms[kTimerCount] = {};
        bool ok = true;
        for ( uint32_t i = 0; i < f.used && ok; ++i ) {
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
            UINT64 t0 = 0, t1 = 0;
            ok = ctx->GetData( f.disjoint[i].Get(), &dj, sizeof( dj ), D3D11_ASYNC_GETDATA_DONOTFLUSH ) == S_OK
                && ctx->GetData( f.begin[i].Get(), &t0, sizeof( t0 ), D3D11_ASYNC_GETDATA_DONOTFLUSH ) == S_OK
                && ctx->GetData( f.end[i].Get(), &t1, sizeof( t1 ), D3D11_ASYNC_GETDATA_DONOTFLUSH ) == S_OK;
            if ( ok && !dj.Disjoint && dj.Frequency > 0 && t1 >= t0 ) ms[f.timer[i]] += double( t1 - t0 ) * 1000.0 / double( dj.Frequency );
        }
        if ( ok ) {
            for ( uint32_t t = 0; t < kTimerCount; ++t ) m_TimerSum[t] += ms[t];
            if ( ++m_TimerSamples >= 120u ) {
                const double n = m_TimerSamples;
                Logging::Inf( "D3D11 snow geometry GPU ms/frame over {} frames: field {:.3f}, height map {:.3f} ({} redraws, {} meshes, {} waiting for textures), "
                    "G-buffer grid {:.3f}, casters {:.3f}", m_TimerSamples, m_TimerSum[kTimerBuild] / n, m_TimerSum[kTimerHeight] / n,
                    m_HeightDraws, m_HeightMeshes, m_HeightWaiting, m_TimerSum[kTimerDraw] / n, m_TimerSum[kTimerCaster] / n );
                std::fill_n( m_TimerSum, kTimerCount, 0.0 );
                m_TimerSamples = 0;
                m_HeightDraws = 0;
            }
        }
    }
    f.used = 0;
    f.pending = false;
}

void D3D11SnowShell::TimerBegin( D3D11GraphicsEngine& engine, Timer timer ) {
    if ( !StatsLog() || m_TimerOpen || m_TimerFrameNumber != Engine::GAPI->GetFrameNumber() ) return;
    TimerFrameSlots& f = m_Timers[m_TimerFrame];
    if ( f.used >= kTimerSlots ) return;
    const uint32_t i = f.used;
    if ( !f.disjoint[i] ) {
        ID3D11Device* device = engine.GetDevice().Get();
        D3D11_QUERY_DESC qd = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
        D3D11_QUERY_DESC td = { D3D11_QUERY_TIMESTAMP, 0 };
        if ( FAILED( device->CreateQuery( &qd, f.disjoint[i].ReleaseAndGetAddressOf() ) )
            || FAILED( device->CreateQuery( &td, f.begin[i].ReleaseAndGetAddressOf() ) )
            || FAILED( device->CreateQuery( &td, f.end[i].ReleaseAndGetAddressOf() ) ) ) {
            f.disjoint[i].Reset();
            return;
        }
    }
    ID3D11DeviceContext1* ctx = engine.GetContext().Get();
    ctx->Begin( f.disjoint[i].Get() );
    ctx->End( f.begin[i].Get() );
    f.timer[i] = timer;
    m_TimerOpen = true;
}

void D3D11SnowShell::TimerEnd( D3D11GraphicsEngine& engine ) {
    if ( !m_TimerOpen ) return;
    m_TimerOpen = false;
    TimerFrameSlots& f = m_Timers[m_TimerFrame];
    const uint32_t i = f.used++;
    ID3D11DeviceContext1* ctx = engine.GetContext().Get();
    ctx->End( f.end[i].Get() );
    ctx->End( f.disjoint[i].Get() );
    f.pending = true;
}
