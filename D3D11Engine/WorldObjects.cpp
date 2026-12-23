#include "pch.h"
#include "AsyncVisualExtractor.h"
#include "WorldObjects.h"
#include "SkeletalNodeAttachments.h"
#include "WorldMeshSection.h"
#include "zCPolygon.h"
#include "GothicAPI.h"
#include "StaticLightFarField.h"
#include "Engine.h"
#include "BaseGraphicsEngine.h"
#include "zCVob.h"
#include "zCMaterial.h"
#include "zCProgMeshProto.h"
#include "oCVisFX.h"
#include "MaterialFx.h"
#include "zCTexture.h"
#include "D3D11_Helpers.h"
#include "SharedVisualRegistry.h"
#include "WorldConverter.h"
#include "MorphGpu.h"
#include "ImGuiShim.h"
#include "RHI/GpuDebug.h"

MeshVisualInfo::~MeshVisualInfo() {
    // Backends that cache this pointer (D3D12's VOB arena retry list) must drop it before anything below
    // or in the base class frees what they would read through it.
    EngineLifetime::Notify( EngineLifetime::Kind::MeshVisualInfo, EngineLifetime::Event::Destroyed, this );
    // Node attachments may be extracted on a worker thread (WorldConverter::ExtractNodeVisualAsync).
    // Never free the target out from under a running job.
    if ( !GetIsReady() ) {
        WaitForPendingNodeVisualExtraction( this );
    }
    // The rest mesh is shared with every other zCMorphMesh resolving to the same rest pose.
    if ( RestVisual ) {
        s_SharedVisualRegistry->Release( RestVisual );
        RestVisual = nullptr;
    }
    if ( MorphMeshVisual ) {
        // Never inline: this can be the last reference, and the zCMorphMesh's destructor re-enters
        // OnVisualDeleted, which walks and deletes out of the very containers our callers are iterating
        // (render loops, ResetVobs, the shared-visual registry).
        s_AsyncVisualExtractor->QueueRelease( MorphMeshVisual );
        MorphMeshVisual = nullptr;
    }
    delete FullMesh;
}

void MeshVisualInfo::operator delete( void* p, size_t size ) {
    static const bool poison = [] {
        const bool on = GpuDebug::CommandLineHas( "-GSTRESSPOISONVISUALS" );
        if ( on ) Logging::Wrn( "-GSTRESSPOISONVISUALS: deleted MeshVisualInfos are poisoned and leaked (lifetime stress test)" );
        return on;
    }();
    if ( !p ) return;
    if ( poison ) {
        // Leaked on purpose: memory that is never reused keeps the poison, so a stale reader can't get lucky.
        memset( p, 0xDD, size );
        return;
    }
    ::operator delete( p, size );
}

SkeletalVobInfo::SkeletalVobInfo() :
    NodeAttachments( std::make_unique<SkeletalNodeAttachments>() ),
    IndoorVob{},
    VisibleInRenderPass{},
    WorldMatrix{},
    ParentBSPNodes{},
    PrevBoneTransforms{},
    PrevWorldMatrix{},
    HasValidPrevTransforms{},
    LastAniUpdateFrame{}
{
}

SkeletalVobInfo::~SkeletalVobInfo() {
    WorldConverter::ReleaseAllNodeAttachments( *NodeAttachments );
}

/** Updates the vobs constantbuffer */
void VobInfo::UpdateVobConstantBuffer(VS_ExConstantBuffer_PerInstance& cb) {
    UpdateState();
    cb.World = WorldMatrix;
    cb.Color = {0.0f, 0.0f, 0.0f, 1.0f};
}

void VobInfo::UpdateState() {
    WorldMatrix = *Vob->GetWorldMatrixPtr();
    LastRenderPosition = Vob->GetPositionWorld();
    LastRenderBBox = Vob->GetBBox();

    // Colorize the vob according to the underlaying polygon
    if ( GetStaticLightFarField().UsesEngineLight() ) {
        const float level = StaticLightFarField::GroundLevel( Vob );
        GroundColor = float4( level, level, level, 1.0f ).ToDWORD();
        if ( !FarFieldColor ) FarFieldColor = StaticLightFarField::VobFarField( Vob );   // new or moved: the bake has none
    } else if ( IsIndoorVob ) {
        // All lightmapped polys have this color, so just use it
        GroundColor = DEFAULT_LIGHTMAP_POLY_COLOR;
    } else {
        // Get the color of the first found feature of the ground poly
        GroundColor = Vob->GetGroundPoly() ? Vob->GetGroundPoly()->getFeatures()[0]->lightStatic : 0xFFFFFFFF;
    }
    UpdateItemEnv();
}

void VobInfo::UpdateItemEnv() {
    ItemEnv = 0;
#ifdef BUILD_GOTHIC_2_6_fix
    if ( Vob->GetVobType() != zVOB_TYPE_ITEM ) return;
    const oCItem* item = Vob->As<oCItem>();
    if ( !item || item->GetMainFlag() == oCItem::kMainFlagMelee ) return;
    const int material = item->GetSoundMaterial();
    if ( material != oCItem::kSoundMaterialMetal && material != oCItem::kSoundMaterialGlass ) return;

    // As ZenGin, plain meshes only (no morph meshes)
    zCVisual* visual = Vob->GetVisual();
    if ( !visual || strcmp( reinterpret_cast<zCObject*>(visual)->_GetClassDef()->className.ToChar(), "zCProgMeshProto" ) != 0 ) return;
    zCProgMeshProto* mesh = static_cast<zCProgMeshProto*>(visual);
    for ( int i = 0; i < mesh->GetNumSubmeshes(); ++i ) MaterialFx::AddItemMaterial( mesh->GetSubmesh( i )->Material );

    ItemEnv = ( material == oCItem::kSoundMaterialMetal ? kItemEnvMetal : kItemEnvGlass ) | ( Vob->IsIndoorVob() ? kItemEnvRoom : 0 );
#endif
}

VobInfo::EngineLightStats VobInfo::s_EngineLightStats;

void VobInfo::UpdateEngineLight() {
    EngineLight = 255;
#if GD_HAVE_VOB_CALC_STATIC_LIGHT
    // -GNODX7VOBLIGHT: light every vob as before (A/B of this rule)
    static const bool disabled = GpuDebug::CommandLineHas( "-GNODX7VOBLIGHT" );
    if ( disabled ) return;
    // How the DX7 renderer lights a mover in a lightmapped room (zCRenderLightContainer::CollectLights): the lights
    // in the BSP leaves it touches whose sphere reaches its bbox become D3D point lights, and its ambient is
    // 0.15 x zCVob::CalcStaticLight, which sums the static lights in range of the bbox center that a ray reaches.
    // With a sample of 0 it gets no ambient: the plates of the trap-plate puzzle in the Adanos temple stay black
    // unless a light spell is near. GD3D11 gave them the full sun/sky/GI ambient. Its point lights already stand
    // in for DX7's, so only the ambient is scaled. Static vobs take the same CalcStaticLight path, but cellar props
    // and lightmapped firs then turn into black silhouettes in GD3D11's lighting, so they are left out.
    if ( IsIndoorVob && Vob && Vob->GetHomeWorld() && Vob->As<zCMover>() ) {
        const auto t0 = std::chrono::steady_clock::now();
        const float3 c = Vob->CalcStaticLight();
        s_EngineLightStats.Seconds += std::chrono::duration<double>( std::chrono::steady_clock::now() - t0 ).count();
        ++s_EngineLightStats.Sampled;
        const float lum = 0.299f * c.x + 0.587f * c.y + 0.114f * c.z;
        constexpr float kFullLightLum = 40.0f;   // full light from about 40 of 255 up, darker below
        if ( lum < kFullLightLum )
            EngineLight = static_cast<uint8_t>( std::max( lum, 0.0f ) / kFullLightLum * 254.0f + 0.5f );
    }
#endif
    if ( EngineLight != 255 ) ++s_EngineLightStats.Limited;
    if ( EngineLight == 0 ) ++s_EngineLightStats.Black;
}

/** Updates the vobs constantbuffer */
void SkeletalVobInfo::UpdateVobConstantBuffer(VS_ExConstantBuffer_PerInstance& cb) {
    UpdateState();
    cb.World = WorldMatrix;
    cb.Color = {0.0f, 0.0f, 0.0f, 1.0f};
}

void SkeletalVobInfo::UpdateState() {
    WorldMatrix = *Vob->GetWorldMatrixPtr();
}

WorldMeshSectionInfo::~WorldMeshSectionInfo() {
    for ( auto& [k, mesh] : WorldMeshes ) {
        delete mesh;
    }

    for ( auto& [k, mesh] : SuppressedMeshes ) {
        delete mesh;
    }

    for ( auto& [texture, meshes] : WorldMeshesByCustomTexture ) {
        delete texture; // Meshes are stored in "WorldMeshes". Only delete the texture
    }

    for ( VobInfo* vob : Vobs ) {
        delete vob;
    }

    for ( zCPolygon* poly : SectionPolygons ) {
        delete poly;
    }

    delete FullStaticMesh;
}

SectionInstanceCache::~SectionInstanceCache() {
    InstanceCache.clear();
}

MeshInfo::~MeshInfo() {
    //Engine::GAPI->GetRendererState().RendererInfo.VOBVerticesDataSize -= Indices.size() * sizeof(VERTEX_INDEX);
    //Engine::GAPI->GetRendererState().RendererInfo.VOBVerticesDataSize -= Vertices.size() * sizeof(ExVertexStruct);

    // Drop any raw MeshInfo* a backend cached outside this object's own owner (D3D12's VOB arena
    // mega-buffer) BEFORE Vertices/Indices below are torn down - see OnMeshInfoDestroyed's comment.
    EngineLifetime::Notify( EngineLifetime::Kind::MeshInfo, EngineLifetime::Event::Destroyed, this );
    if ( Engine::ImGuiHandle ) Engine::ImGuiHandle->OnMeshInfoDestroyed( this );   // the editor's selection
    // Queued morph-fold jobs hold this pointer; the flag keeps every other mesh off MorphGpu's lock.
    if ( MorphFoldQueued ) MorphGpu::Forget( this );

    MeshVertexBuffer.reset();
    MeshPositionBuffer.reset();
    MeshTessBuffer.reset();
    MeshIndexBuffer.reset();
    MeshShadowIndexBuffer.reset();
}

void WorldMeshInfo::ShrinkCpuVertices() {
    if ( Vertices.empty() ) {
        return;
    }

    CpuVertices.resize( Vertices.size() );
    for ( size_t i = 0; i < Vertices.size(); ++i ) {
        CpuVertices[i].Position = Vertices[i].Position;
    }

    // clear() alone keeps the capacity, which is the whole 60-bytes-per-vertex allocation we are here to
    // give back. Swap with a temporary is the only way to actually release it.
    std::vector<ExVertexStruct>().swap( Vertices );
}

SkeletalMeshInfo::~SkeletalMeshInfo() {
    // Before Vertices/Indices go: a backend arena may still re-upload from them.
    EngineLifetime::Notify( EngineLifetime::Kind::SkeletalMeshInfo, EngineLifetime::Event::Destroyed, this );

    Engine::GAPI->GetRendererState().RendererInfo.SkeletalVerticesDataSize -= Indices.size() * sizeof( VERTEX_INDEX );
    Engine::GAPI->GetRendererState().RendererInfo.SkeletalVerticesDataSize -= Vertices.size() * sizeof( ExSkelVertexStruct );

    MeshVertexBuffer.reset();
    MeshIndexBuffer.reset();
}

/** Clears the cache for the given progmesh */
void SectionInstanceCache::ClearCacheForStatic( MeshVisualInfo* pm ) {
    if ( InstanceCache.contains( pm ) ) {
        InstanceCache[pm].reset();
        InstanceCacheData[pm].clear();
    }
}

/** Saves this sections mesh to a file */
void WorldMeshSectionInfo::SaveSectionMeshToFile( const std::string& name ) {
    FILE* f;
    fopen_s( &f, name.c_str(), "wb" );

    if ( !f )
        return;
}

/** Creates buffers for this mesh info */
XRESULT MeshInfo::Create( ExVertexStruct* vertices, unsigned int numVertices, VERTEX_INDEX* indices, unsigned int numIndices ) {
    Vertices.resize( numVertices );
    memcpy( &Vertices[0], vertices, numVertices * sizeof( ExVertexStruct ) );

    Indices.resize( numIndices );
    memcpy( &Indices[0], indices, numIndices * sizeof( VERTEX_INDEX ) );

    // Create the buffers
    Engine::GraphicsEngine->CreateVertexBuffer( MeshVertexBuffer );
    Engine::GraphicsEngine->CreateVertexBuffer( MeshIndexBuffer );

    // Init and fill it
    MeshVertexBuffer->Init( vertices, numVertices * sizeof( ExVertexStruct ) );
    MeshIndexBuffer->Init( indices, numIndices * sizeof( VERTEX_INDEX ), D3D11VertexBuffer::B_INDEXBUFFER );

    Engine::GAPI->GetRendererState().RendererInfo.VOBVerticesDataSize += numVertices * sizeof( ExVertexStruct );
    Engine::GAPI->GetRendererState().RendererInfo.VOBVerticesDataSize += numIndices * sizeof( VERTEX_INDEX );

    return XR_SUCCESS;
}
