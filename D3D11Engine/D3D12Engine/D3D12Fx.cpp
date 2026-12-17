// D3D12GraphicsEngine — Gothic FX geometry: quad marks, poly strips and mesh-shaped particle effects.
// CPU-built ExVertexStruct triangle lists with a per-material blend mode, sharing one root signature, one
// shader (Shaders/D3D12/Fx.hlsl) and one blend-keyed PSO cache (D3D12PipelineState::CreateFx).
//
// Geometry sources differ: quad marks own a per-mark static GfxVertexBuffer (already a D3D12VertexBuffer,
// bind it directly), poly strips are rebuilt every frame and stream through m_FxVertexBuffer.
//
// Quad marks follow D3D11's shader split - lit PS_World for opaque/add/blend, unlit Fx PS_Simple for
// MUL/MUL2. Poly strips are always unlit.
#include "../pch.h"
#include "D3D12GraphicsEngine.h"
#include "D3D12Texture.h"
#include "D3D12VertexBuffer.h"
#include "D3D12PipelineState.h"
#include "../Engine.h"
#include "../GothicAPI.h"
#include "../WorldObjects.h"
#include "../VertexTypes.h"
#include "../zCMaterial.h"
#include "../zCTexture.h"
#include "../zCPolygon.h"
#include "../zCMesh.h"
#include "../zCQuadMark.h"
#include "../zCParticleFX.h"
#include "../zCVob.h"
#include "../zCCamera.h"
#include "../oCGame.h"
#include "../Frustum.h"
#include "../D3D7/MyDirectDrawSurface7.h"

using Microsoft::WRL::ComPtr;
#include "D3D12EngineCommon.h"
#include "../TransparencyQueue.h"
#include "../MaterialFx.h"

namespace {
    // b2 Flags — must match Fx.hlsl's FX_* defines. Each D3D11 pass binds a different pixel shader; these
    // pick the matching behaviour. Never combined: PS_World alpha-tests and ignores the vertex color for RGB,
    // PS_Simple modulates by the vertex color and does not alpha-test.
    constexpr uint32_t kFxAlphaTest = 1;     // PS_World's unconditional DoAlphaTest(color.a)
    constexpr uint32_t kFxVertexColor = 2;   // PS_Simple's `color *= Input.vDiffuse`
    constexpr uint32_t kFxFogModeShift = 2;  // bits 2-3: TF_MODE_* (Fx.hlsl FX_FOG_MODE)

    // b2 payload: { diffuse SRV slot, flags, alpha ref, TransparencyFrameData CBV slot }.
    struct FxMaterialConsts { uint32_t DiffuseIndex; uint32_t Flags; float AlphaRef; uint32_t TransparencyFrameIndex; };

    // PS_Simple semantics (vertex color, no alpha test), plus self-fog / gamma-space add by fog mode.
    FxMaterialConsts SimpleFxConsts( UINT diffuseSlot, uint32_t fogMode, UINT transparencyFrame ) {
        return { diffuseSlot, kFxVertexColor | ( fogMode << kFxFogModeShift ), 0.0f, transparencyFrame };
    }
    static_assert( sizeof( FxMaterialConsts ) == 4 * sizeof( uint32_t ), "FxMaterialCB is 4 root constants" );

    // The material a quad mark actually draws with: the first polygon's, falling back to the mark's own.
    // Verbatim from both D3D11 passes (and from WorldConverter::UpdateQuadMarkInfo, which builds the verts).
    zCMaterial* QuadMarkMaterial( zCQuadMark* mark ) {
        zCMesh* mesh = mark->GetQuadMesh();
        if ( !mesh ) return mark->GetMaterial();
        const int numPolys = mesh->GetNumPolygons();
        zCPolygon** polys = mesh->GetPolygons();
        return ( numPolys > 0 && polys ) ? polys[0]->GetMaterial() : mark->GetMaterial();
    }

    // Resolve a material's diffuse texture to a bindless SRV heap slot, caching it in on the way (mirrors the
    // CacheIn -> GetSurface -> GetEngineTexture -> D3D12Texture::From chain every other D3D12 pass uses).
    // Returns UINT_MAX when there is nothing to draw with — the caller skips rather than drawing black.
    UINT ResolveDiffuseSlot( zCTexture* tex ) {
        D3D12GraphicsEngine::ResidentTexture r;
        if ( !D3D12GraphicsEngine::ResolveResidentTexture( tex, true, r ) ) return UINT_MAX;
        D3D12Texture* d = D3D12Texture::From( r.Diffuse );
        return d->HasSRV() ? d->GetSrvSlot() : UINT_MAX;
    }

    UINT ResolveDiffuseSlot( zCMaterial* mat ) {
        return mat ? MaterialFx::PackDiffuseIndex( ResolveDiffuseSlot( mat->GetAniTexture() ), mat ) : UINT_MAX;
    }
}


bool D3D12GraphicsEngine::CreateFxVertexBuffers() {
    return CreateUploadRing( UploadRing::Fx );
}


/** One run of quad marks. Replaces the old DrawQuadMarks/DrawMQuadMarks split: the two blend classes still
    use different pipelines (lit World.RootSig vs the unlit Fx one for MUL/MUL2) but a mark is no longer
    deferred to a later pass for its blend mode - the class switches inside the run, in depth order. */
void D3D12GraphicsEngine::DrawQuadMarkRun( std::span<const TransparentItem> items ) {
    if ( items.empty() ) return;
    if ( !m_FrameOpen || !m_Pipelines.World.RootSig || !m_Pipelines.Fx.RootSig || !m_DepthBuffer ) return;

    DX_ZONE( m_CmdList.Get(), "Draw quad marks" );

    const TransparencyQueue& queue = Engine::GAPI->GetTransparencyQueue();

    XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
    Engine::GAPI->SetViewTransformXM( view );
    Engine::GAPI->ResetWorldTransform();
    const XMFLOAT4X4& viewM = Engine::GAPI->GetRendererState().TransformState.TransformView;
    const XMFLOAT4X4& projM = Engine::GAPI->GetProjectionMatrix();
    XMFLOAT4X4 viewProj;
    XMStoreFloat4x4( &viewProj, XMMatrixMultiply( XMLoadFloat4x4( &projM ), XMLoadFloat4x4( &viewM ) ) );

    const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( m_Resolution.x ), static_cast<float>( m_Resolution.y ), 0.0f, 1.0f };
    const D3D12_RECT     sc = { 0, 0, m_Resolution.x, m_Resolution.y };
    m_CmdList->RSSetViewports( 1, &vp );
    m_CmdList->RSSetScissorRects( 1, &sc );
    m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );

    // Follow the current material's alpha func, but only re-create the PSO when it changes.
    GothicBlendStateInfo blend;
    blend.SetDefault();
    int alphaFunc = -1;
    int litClass = -1;   // -1 = nothing bound yet, 1 = lit World pipeline, 0 = unlit Fx pipeline

    unsigned int drawnVertices = 0;
    for ( const TransparentItem& item : items ) {
        const TransparentQuadMark& entry = queue.GetQuadMark( item );
        zCQuadMark* mark = entry.Mark;
        const QuadMarkInfo& info = *entry.Info;
        if ( !mark->GetConnectedVob() ) continue;
        if ( !info.Mesh || info.NumVertices <= 0 ) continue;

        zCMaterial* mat = QuadMarkMaterial( mark );
        if ( !mat ) continue;

        // Modulate marks stay unlit (PS_Simple), everything else is lit.
        const int wantLit = ( mat->GetAlphaFunc() == zMAT_ALPHA_FUNC_MUL
            || mat->GetAlphaFunc() == zMAT_ALPHA_FUNC_MUL2 ) ? 0 : 1;

        if ( wantLit != litClass ) {
            if ( wantLit ) {
                // A mark lies on the surface the ray-traced mask was traced for, so it takes that mask
                const UINT maskSlot = m_RtShadowMaskSlot;
                m_RtShadowMaskSlot = m_RtShadowMaskFrameSlot;
                BindWorldFrameRootState( viewProj );
                m_RtShadowMaskSlot = maskSlot;
            } else {
                m_CmdList->SetGraphicsRootSignature( m_Pipelines.Fx.RootSig.Get() );
                m_CmdList->SetGraphicsRoot32BitConstants( 0, 16, &viewProj, 0 );
            }
            litClass = wantLit;
            alphaFunc = -1;   // the PSO belongs to the other pipeline family, force a re-select
        }

        if ( alphaFunc != mat->GetAlphaFunc() ) {
            switch ( mat->GetAlphaFunc() ) {
            case zMAT_ALPHA_FUNC_ADD:
                blend.SetAdditiveBlending();
                break;
            case zMAT_ALPHA_FUNC_BLEND:
                blend.SetAlphaBlending();
                break;
            case zMAT_ALPHA_FUNC_NONE:
            case zMAT_ALPHA_FUNC_TEST:
                blend.SetDefault();
                break;
            case zMAT_ALPHA_FUNC_MUL:
                blend.SetModulateBlending();
                break;
            case zMAT_ALPHA_FUNC_MUL2:
                blend.SetModulate2Blending();
                break;
            default:
                continue;
            }
            // Opaque marks keep writing depth; blended ones must not, or they would depth-reject the
            // transparent geometry drawn after them.
            const int wantAlphaFunc = mat->GetAlphaFunc();
            const bool depthWrite = ( wantAlphaFunc == zMAT_ALPHA_FUNC_NONE || wantAlphaFunc == zMAT_ALPHA_FUNC_TEST );
            Rhi::PipelineState* next = litClass
                ? m_Pipelines.GetOrCreateQuadMarkPipeline( blend, depthWrite )
                : m_Pipelines.GetOrCreateFxPipeline( blend, false );
            if ( !next ) {
                // Do NOT commit alphaFunc here: leaving it stale is what makes the next mark of the
                // same alpha func skip this block entirely and draw with whatever pipeline happened to
                // be bound - or, on the first mark of the run, with none at all.
                static bool warned = false;
                if ( !warned ) {
                    warned = true;
                    Logging::Wrn( "D3D12: no quad-mark pipeline for alpha func {} (lit={}) - these marks (blood splats, ground marks) will not draw.",
                        wantAlphaFunc, litClass );
                }
                continue;
            }
            alphaFunc = wantAlphaFunc;
            m_CmdList->SetPipelineState( next );
        }

        const UINT diffuseSlot = ResolveDiffuseSlot( mat );
        if ( diffuseSlot == UINT_MAX ) continue;

        D3D12VertexBuffer* vb = D3D12VertexBuffer::From( info.Mesh.get() );
        if ( !vb->GetResource() ) continue;

        const XMFLOAT4X4 world = *mark->GetConnectedVob()->GetWorldMatrixPtr();
        if ( litClass ) {
            // b4: rows 0-2 of the mark's world matrix (see World.hlsl's QuadMarkCB for why only three, and
            // why this borrows the wind slot). Uploaded verbatim like every other matrix here — the vob
            // matrix is column-vector form, translation at _14/_24/_34.
            m_CmdList->SetGraphicsRoot32BitConstants( 11, 12, &world, 0 );

            // b6 MaterialCB, the same four root constants the world ExecuteIndirect commands push per draw:
            // no normal map (0xFFFFFFFF -> PSMain skips the perturb), the 1x1 default ORM (AO 1 / rough .5 /
            // metal 0, channel layout 0 = full RGB ORM), the mark's diffuse, and a zero normal strength.
            const uint32_t matCb[4] = { 0xFFFFFFFFu, GetDefaultOrmSrvSlot(), diffuseSlot, 0u };
            m_CmdList->SetGraphicsRoot32BitConstants( 10, 4, matCb, 0 );
        } else {
            m_CmdList->SetGraphicsRoot32BitConstants( 1, 16, &world, 0 );

            // PS_Simple semantics (what D3D11's DrawMQuadMarks binds): modulate by the vertex color, no alpha
            // test. UpdateQuadMarkInfo forces the vertex color to white for MUL/MUL2 materials anyway, so this
            // is a no-op multiply in practice — kept because it is what the D3D11 shader does.
            const FxMaterialConsts matCb = SimpleFxConsts( diffuseSlot, TransparencyFogModeForAlphaFunc( mat->GetAlphaFunc() ),
                m_TransparencyFrameIndex );
            m_CmdList->SetGraphicsRoot32BitConstants( 2, 4, &matCb, 0 );
        }

        const UINT numVerts = static_cast<UINT>( info.NumVertices );
        const D3D12_VERTEX_BUFFER_VIEW vbv = { vb->GetGpuVirtualAddress(), vb->GetSizeInBytes(), sizeof( ExVertexStruct ) };
        m_CmdList->IASetVertexBuffers( 0, 1, &vbv );
        m_CmdList->DrawInstanced( numVerts, 1, 0, 0 );
        drawnVertices += numVerts;
    }

    Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles += drawnVertices / 3;
}


/** One run of poly strips. CollectTransparencyQueue rebuilds the strip/flash meshes before sorting. */
void D3D12GraphicsEngine::DrawPolyStripRun( std::span<const TransparentItem> items ) {
    if ( items.empty() ) return;
    if ( !m_FrameOpen || !m_Pipelines.Fx.RootSig || !m_FxVertexBuffer[m_FrameIndex] ) return;

    const TransparencyQueue& queue = Engine::GAPI->GetTransparencyQueue();

    DX_ZONE( m_CmdList.Get(), "Draw poly strips" );
    TracyD3D12ZoneCGX( m_CmdList.Get(), "Draw poly strips" );

    // Strip vertices are already in world space (GothicAPI builds them that way), so the world matrix is
    // identity — D3D11 uploads an identity Matrices_PerInstances for exactly this reason.
    XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
    Engine::GAPI->SetViewTransformXM( view );
    Engine::GAPI->ResetWorldTransform();
    const XMFLOAT4X4& viewM = Engine::GAPI->GetRendererState().TransformState.TransformView;
    const XMFLOAT4X4& projM = Engine::GAPI->GetProjectionMatrix();
    XMFLOAT4X4 viewProj, identity;
    XMStoreFloat4x4( &viewProj, XMMatrixMultiply( XMLoadFloat4x4( &projM ), XMLoadFloat4x4( &viewM ) ) );
    XMStoreFloat4x4( &identity, XMMatrixIdentity() );

    m_CmdList->SetGraphicsRootSignature( m_Pipelines.Fx.RootSig.Get() );
    m_CmdList->SetGraphicsRoot32BitConstants( 0, 16, &viewProj, 0 );
    m_CmdList->SetGraphicsRoot32BitConstants( 1, 16, &identity, 0 );
    m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );

    const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( m_Resolution.x ), static_cast<float>( m_Resolution.y ), 0.0f, 1.0f };
    const D3D12_RECT     sc = { 0, 0, m_Resolution.x, m_Resolution.y };
    m_CmdList->RSSetViewports( 1, &vp );
    m_CmdList->RSSetScissorRects( 1, &sc );

    // Depth-tested, never depth-writing (oCBarrier::Render does SetZBufferWriteEnabled(FALSE)).
    GothicBlendStateInfo blend;
    blend.SetDefault();
    int lastAlphaFunc = -1;
    constexpr bool depthWrite = false;
    Rhi::PipelineState* pso = m_Pipelines.GetOrCreateFxPipeline( blend, depthWrite );
    if ( !pso ) return;
    m_CmdList->SetPipelineState( pso );
    const UINT frame = m_FrameIndex;
    unsigned int drawnVertices = 0;
    for ( const TransparentItem& item : items ) {
        const TransparentPolyStrip& strip = queue.GetPolyStrip( item );
        zCMaterial* mat = strip.Info->material;
        const std::vector<ExVertexStruct>& vertices = strip.Info->vertices;
        if ( !mat || vertices.empty() ) continue;

        // The MAP KEY is the texture to draw with, not mat->GetAniTexture() — CalcPolyStripMeshes falls back
        // to GetTextureSingle() when a strip material has no animated texture, and keys the map on the result.
        // D3D11 does the same (`zCTexture* tx = it->first`). It also skips strips whose texture is not cached
        // in yet ("Don't draw if texture is not yet cached").
        const UINT diffuseSlot = MaterialFx::PackDiffuseIndex( ResolveDiffuseSlot( strip.Texture ), mat );
        if ( diffuseSlot == UINT_MAX ) continue;

        const int matAlphaFunc = mat->GetAlphaFunc();
        const bool blendAdd = matAlphaFunc == zMAT_ALPHA_FUNC_ADD;
        const bool blendBlend = matAlphaFunc == zMAT_ALPHA_FUNC_BLEND;
        // Per material, not latched on the first blended one - an ADD strip after a BLEND one (or the
        // reverse) used to get the wrong mode. PSOs are cached, so the extra switches are noise.
        if ( matAlphaFunc != lastAlphaFunc ) {
            if ( blendAdd )        blend.SetAdditiveBlending();
            else if ( blendBlend ) blend.SetAlphaBlending();
            else                   blend.SetDefault();
            lastAlphaFunc = matAlphaFunc;
            Rhi::PipelineState* next = m_Pipelines.GetOrCreateFxPipeline( blend, depthWrite );
            if ( !next ) continue;
            m_CmdList->SetPipelineState( next );
        }

        const UINT bytes = static_cast<UINT>( vertices.size() * sizeof( ExVertexStruct ) );
        if ( m_FxVertexBufferOffset + bytes > m_FxVertexBufferCapacity ) {
            if ( !m_FxOverflowLogged ) {
                Logging::Wrn( "D3D12: poly-strip vertex ring overflow ({} bytes/frame). Some trails/flashes dropped this frame.",
                    m_FxVertexBufferCapacity );
                m_FxOverflowLogged = true;
            }
            break;
        }
        memcpy( m_FxVertexBufferPtr[frame] + m_FxVertexBufferOffset, vertices.data(), bytes );
        const D3D12_GPU_VIRTUAL_ADDRESS gpuVA = m_FxVertexBuffer[frame]->GetGPUVirtualAddress() + m_FxVertexBufferOffset;
        m_FxVertexBufferOffset += bytes;

        // PS_Simple semantics (BindShaderForTexture resolves to it for every strip): modulate by the vertex
        // color, no alpha test — the trails' translucency comes from their blend mode, not a cutout.
        const FxMaterialConsts matCb = SimpleFxConsts( diffuseSlot, TransparencyFogModeForAlphaFunc( matAlphaFunc ),
            m_TransparencyFrameIndex );
        m_CmdList->SetGraphicsRoot32BitConstants( 2, 4, &matCb, 0 );

        const D3D12_VERTEX_BUFFER_VIEW vbv = { gpuVA, bytes, sizeof( ExVertexStruct ) };
        m_CmdList->IASetVertexBuffers( 0, 1, &vbv );
        m_CmdList->DrawInstanced( static_cast<UINT>( vertices.size() ), 1, 0, 0 );
        drawnVertices += static_cast<unsigned int>( vertices.size() );
    }

    Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles += drawnVertices / 3;
}


namespace {
    /** The mesh emitter's shape (its local box under the emitter vob's world matrix) against the scene camera's
        frustum. True when unknown: no camera, or a box the extraction never filled. */
    bool ParticleMeshInFrustum( zCVob* vob, const MeshVisualInfo& mesh ) {
        zCCamera* cam = oCGame::GetGame() ? reinterpret_cast<zCCamera*>( oCGame::GetGame()->_zCSession_camera ) : nullptr;
        if ( !cam ) return true;
        const XMVECTOR bmin = XMLoadFloat3( &mesh.BBox.Min ), bmax = XMLoadFloat3( &mesh.BBox.Max );
        if ( !XMVector3Less( bmin, bmax ) ) return true;   // degenerate or never filled
        // Gothic's world matrix keeps the translation in _14/_24/_34: transposed for DirectXMath's row vectors
        const XMMATRIX world = XMMatrixTranspose( vob->GetWorldMatrixXM() );
        XMVECTOR wmin = XMVectorReplicate( FLT_MAX ), wmax = XMVectorReplicate( -FLT_MAX );
        for ( int c = 0; c < 8; ++c ) {
            const XMVECTOR corner = XMVectorSelect( bmin, bmax, XMVectorSelectControl( c & 1, ( c >> 1 ) & 1, ( c >> 2 ) & 1, 0 ) );
            const XMVECTOR p = XMVector3Transform( corner, world );
            wmin = XMVectorMin( wmin, p );
            wmax = XMVectorMax( wmax, p );
        }
        zTBBox3D box;
        XMStoreFloat3( &box.Min, wmin );
        XMStoreFloat3( &box.Max, wmax );
        int clipFlags = EGothicCullFlags::CullSides;
        return cam->BBox3DInFrustum( box, clipFlags ) != ZTCAM_CLIPTYPE_OUT;
    }
}

void D3D12GraphicsEngine::DrawFrameParticleMeshes( std::unordered_map<zCVob*, std::unique_ptr<MeshVisualInfo>>& progMeshes ) {
    // Port of D3D11GraphicsEngine::DrawFrameParticleMeshes (:9066) — the mesh-shaped particle effects, i.e.
    // emitters whose visShpType is 5 (a prog-mesh visual) instead of the usual billboard quad. GothicAPI
    // calls this from inside DrawParticlesSimple, so it runs in the middle of DrawParticleEffects, before
    // that pass binds its own root signature — nothing here has to be restored.
    //
    // Same shape as the poly-strip pass: ExVertexStruct geometry drawn unlit (D3D11 binds PS_Simple) with a
    // per-emitter blend mode and depth-write off. The one difference is the geometry source — these are the
    // visual's own static, INDEXED sub-meshes, so they bind directly out of MeshInfo instead of streaming
    // through the FX vertex ring.
    if ( progMeshes.empty() ) return;
    if ( !m_FrameOpen || !m_Pipelines.Fx.RootSig || !m_DepthBuffer ) return;

    DX_ZONE( m_CmdList.Get(), "Draw particle meshes" );
    TracyD3D12ZoneCGX( m_CmdList.Get(), "Draw particle meshes" );

    XMMATRIX view = Engine::GAPI->GetViewMatrixXM();
    Engine::GAPI->SetViewTransformXM( view );
    Engine::GAPI->ResetWorldTransform();
    const XMFLOAT4X4& viewM = Engine::GAPI->GetRendererState().TransformState.TransformView;
    const XMFLOAT4X4& projM = Engine::GAPI->GetProjectionMatrix();
    XMFLOAT4X4 viewProj;
    XMStoreFloat4x4( &viewProj, XMMatrixMultiply( XMLoadFloat4x4( &projM ), XMLoadFloat4x4( &viewM ) ) );

    m_CmdList->SetGraphicsRootSignature( m_Pipelines.Fx.RootSig.Get() );
    m_CmdList->SetGraphicsRoot32BitConstants( 0, 16, &viewProj, 0 );
    m_CmdList->IASetPrimitiveTopology( D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST );

    const D3D12_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>( m_Resolution.x ), static_cast<float>( m_Resolution.y ), 0.0f, 1.0f };
    const D3D12_RECT     sc = { 0, 0, m_Resolution.x, m_Resolution.y };
    m_CmdList->RSSetViewports( 1, &vp );
    m_CmdList->RSSetScissorRects( 1, &sc );

    // D3D11's starting state: SetDefaultStates() (no blending, CM_CULL_BACK) with depth-write explicitly
    // turned off for the whole pass, then one blend switch per CHANGE of the emitter's render type. lastBlend
    // starts at NONE, which is what SetDefaultStates already gives, so a run of unblended emitters costs no
    // PSO switch at all.
    GothicBlendStateInfo blend;
    blend.SetDefault();
    Rhi::PipelineState* pso = m_Pipelines.GetOrCreateFxPipeline( blend, false, true );
    if ( !pso ) return;
    m_CmdList->SetPipelineState( pso );
    int lastBlend = zRND_ALPHA_FUNC_NONE;

    const float vfxRadius = Engine::GAPI->GetRendererState().RendererSettings.VisualFXDrawRadius;
    const XMVECTOR vVfxRadiusSq = XMVectorReplicate( vfxRadius * vfxRadius );
    const XMVECTOR camPos = Engine::GAPI->GetCameraPositionXM();

    unsigned int drawnIndices = 0;
    for ( auto const& it : progMeshes ) {
        if ( XMVector3Greater( XMVector3LengthSq( it.first->GetPositionWorldXM() - camPos ), vVfxRadiusSq ) )
            continue;

        zCParticleFX* particle = reinterpret_cast<zCParticleFX*>( it.first->GetVisual() );
        if ( !particle ) continue;
        zCParticleEmitter* emitter = particle->GetEmitter();
        if ( !emitter ) continue;

        // visShpType 5 is the mesh shape; everything else is a billboard already handled by DrawParticleFX.
        // renderType 0 means the emitter draws nothing at all.
        const int renderType = emitter->GetVisShpRender();
        if ( !renderType || emitter->GetVisShpType() != 5 )
            continue;

        int currentBlend = zRND_ALPHA_FUNC_NONE;
        if ( renderType == 2 )      currentBlend = zRND_ALPHA_FUNC_ADD;
        else if ( renderType == 3 ) currentBlend = zRND_ALPHA_FUNC_MUL;
        else if ( renderType == 4 ) currentBlend = zRND_ALPHA_FUNC_BLEND;

        if ( lastBlend != currentBlend ) {
            switch ( currentBlend ) {
            case zRND_ALPHA_FUNC_ADD:   blend.SetAdditiveBlending(); break;
            case zRND_ALPHA_FUNC_MUL:   blend.SetModulateBlending(); break;
            case zRND_ALPHA_FUNC_BLEND: blend.SetAlphaBlending();    break;
            default:                    blend.SetDefault();          break;
            }
            lastBlend = currentBlend;
            Rhi::PipelineState* next = m_Pipelines.GetOrCreateFxPipeline( blend, false, true );
            if ( !next ) continue;
            m_CmdList->SetPipelineState( next );
        }

        // b1: the emitter vob's world matrix, verbatim — D3D11 uploads the very same pointer as its
        // Matrices_PerInstances CB. Column-vector form (translation at _14/_24/_34), which is what
        // Fx.hlsl's `mul( float4( pos, 1 ), World )` expects.
        const XMFLOAT4X4 world = *it.first->GetWorldMatrixPtr();
        m_CmdList->SetGraphicsRoot32BitConstants( 1, 16, &world, 0 );
        // A backdrop reader only when it can land on screen: these draw by VFX radius alone, not by the frustum
        const bool addReader = TransparencyFogModeForAlphaFunc( currentBlend ) == kTransparencyFogAdd
            && ParticleMeshInFrustum( it.first, *it.second );
        bool addCounted = false;

        for ( auto const& mat : it.second->Meshes ) {
            const UINT diffuseSlot = ResolveDiffuseSlot( mat.first );
            if ( diffuseSlot == UINT_MAX ) continue;   // D3D11 skips the material until it is cached in

            // PS_Simple semantics: modulate by the vertex color, no alpha test.
            const FxMaterialConsts matCb = SimpleFxConsts( diffuseSlot, TransparencyFogModeForAlphaFunc( currentBlend ),
                m_TransparencyFrameIndex );
            m_CmdList->SetGraphicsRoot32BitConstants( 2, 4, &matCb, 0 );

            for ( auto const& mesh : mat.second ) {
                if ( !mesh || mesh->Indices.empty() || !mesh->GetMeshVertexBuffer() || !mesh->GetMeshIndexBuffer() )
                    continue;
                D3D12VertexBuffer* mvb = D3D12VertexBuffer::From( mesh->GetMeshVertexBuffer() );
                D3D12VertexBuffer* mib = D3D12VertexBuffer::From( mesh->GetMeshIndexBuffer() );
                if ( !mvb->GetResource() || !mib->GetResource() ) continue;

                const D3D12_VERTEX_BUFFER_VIEW vbv = { mvb->GetGpuVirtualAddress(), mvb->GetSizeInBytes(), sizeof( ExVertexStruct ) };
                m_CmdList->IASetVertexBuffers( 0, 1, &vbv );
                // Prog-mesh sub-mesh index buffers are 16-bit (VERTEX_INDEX), same as the VOB/attachment paths.
                const D3D12_INDEX_BUFFER_VIEW ibv = { mib->GetGpuVirtualAddress(), mib->GetSizeInBytes(), DXGI_FORMAT_R16_UINT };
                m_CmdList->IASetIndexBuffer( &ibv );

                const UINT numIndices = static_cast<UINT>( mesh->Indices.size() );
                m_CmdList->DrawIndexedInstanced( numIndices, 1, 0, 0, 0 );
                drawnIndices += numIndices;
                if ( addReader && !addCounted ) {
                    NoteParticleAddReader( it.first, nullptr );
                    addCounted = true;
                }
            }
        }
    }

    Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles += drawnIndices / 3;
}
