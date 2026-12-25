#pragma once
#include "pch.h"
#include "VdfsLock.h"
#include "HookedFunctions.h"
#include "EngineLifetime.h"
#include "LoadProfiler.h"
#include "Engine.h"
#include "GothicAPI.h"
#include "BaseGraphicsEngine.h"
#include "zCTree.h"
#include "zCCamera.h"
#include "zCVob.h"
#include "zCSkyController_Outdoor.h"
#include "ThreadPool.h"
#include "InventoryRenderer.h"

class zCSkyController_Outdoor;
class zCSkyController;

enum zTWorldLoadMode
{
    zWLD_LOAD_GAME_STARTUP,
    zWLD_LOAD_GAME_SAVED_DYN,
    zWLD_LOAD_GAME_SAVED_STAT,
    zWLD_LOAD_EDITOR_COMPILED,
    zWLD_LOAD_EDITOR_UNCOMPILED,
    zWLD_LOAD_MERGE
};

class zCWorld {
public:
    /** Hooks the functions of this Class */
    static void Hook() {

        if ( HookedFunctions::OriginalFunctions.original_ContainerDraw ) {
            DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_ContainerDraw, hooked_ContainerDraw  );
        }

        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCWorldRender, hooked_Render  );
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCWorldVobAddedToWorld, hooked_VobAddedToWorld  );

        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCWorldLoadWorld, hooked_LoadWorld  );
#ifndef BUILD_SPACER
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCWorldDestructor, hooked_Destructor  );
#endif
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCWorldVobRemovedFromWorld, hooked_zCWorldVobRemovedFromWorld  );
        //DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCWorldDisposeWorld, hooked_zCWorldDisposeWorld  );
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCWorldDisposeVobs, hooked_zCWorldDisposeVobs  );

        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_oCWorldRemoveFromLists, hooked_oCWorldRemoveFromLists  );
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_oCWorldEnableVob, hooked_oCWorldEnableVob  );
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_oCWorldDisableVob, hooked_oCWorldDisableVob  );
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_oCWorldRemoveVob, hooked_oCWorldRemoveVob  );

#ifdef BUILD_SPACER_NET
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCWorldCompileWorld, hooked_zCWorldCompileWorld  );
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCWorldGenerateStaticWorldLighting, hooked_zCWorldGenerateStaticWorldLighting  );
#endif
    }

    inline static bool isDrawingContainers = false;
    inline static int s_disposeDepth = 0; // nesting of zCWorld::DisposeVobs
    inline static int s_auditOuter = 0, s_auditCalls = 0;
    inline static const bool s_audit = strstr( GetCommandLineA(), "-GDXFIXESAUDIT" ) != nullptr;
    static void __cdecl hooked_ContainerDraw() {
        ZoneScoped;
        isDrawingContainers = true;

        auto _ = Engine::GraphicsEngine->RecordGraphicsEvent( GE_NAME( "Draw Inventory World" ) );

        // Tiles and labels batch with the item previews only if they are recorded too.
        const bool native = InventoryRenderer::IsActive();
        if ( native ) Engine::GraphicsEngine->BeginUI2DScope();

        HookedFunctions::OriginalFunctions.original_ContainerDraw();

        if ( native ) {
            Engine::GraphicsEngine->EndUI2DScope();
            Engine::GraphicsEngine->FlushUI2D();
        }

        isDrawingContainers = false;
    }

    static void __fastcall hooked_oCWorldEnableVob( zCWorld* thisptr, void* unknwn, zCVob* vob, zCVob* parent ) {
        HookedFunctions::OriginalFunctions.original_oCWorldEnableVob( thisptr, vob, parent );

        hook_infunc

            // Re-Add it
            Engine::GAPI->OnAddVob( vob, thisptr );

        hook_outfunc
    }

    static void __fastcall hooked_oCWorldDisableVob( zCWorld* thisptr, void* unknwn, zCVob* vob ) {
        hook_infunc

            // Disable is a temporary hide, not destruction - the same zCVob* can come back via
            // oCWorldEnableVob, so don't tear down its VobLightInfo/shadow buffers (tearDownLight=false).
            Engine::GAPI->OnRemovedVob( vob, thisptr, /*tearDownLight*/ false );

        hook_outfunc
            
        HookedFunctions::OriginalFunctions.original_oCWorldDisableVob( thisptr, vob );
    }

    static void __fastcall hooked_oCWorldRemoveVob( void* thisptr, void* unknwn, zCVob* vob ) {
        //Engine::GAPI->SetCanClearVobsByVisual(); // TODO: #8
        HookedFunctions::OriginalFunctions.original_oCWorldRemoveVob( thisptr, vob );
        //Engine::GAPI->SetCanClearVobsByVisual(false); // TODO: #8
    }

    // Not a thiscall: the compiler emitted RemoveFromLists with register args (this = ECX, vob = EDX, plain ret).
    // Verified in the G2 2.6 fix (0x00780990, only caller oCWorld::RemoveVob at 0x007802fa) and G1 1.08k (0x006D7750).
    static void __fastcall hooked_oCWorldRemoveFromLists( zCWorld* thisptr, zCVob* vob ) {
        hook_infunc

            // Remove it (GothicAPI::OnRemovedVob is the first listener)
            EngineLifetime::Notify( EngineLifetime::Kind::Vob, EngineLifetime::Event::RemovedFromWorld, vob, thisptr );

        hook_outfunc
            
        HookedFunctions::OriginalFunctions.original_oCWorldRemoveFromLists( thisptr, vob );
    }

    /*
    static void __fastcall hooked_zCWorldDisposeWorld( void* thisptr, void* unknwn ) {
        //Engine::GAPI->ResetWorld();
        HookedFunctions::OriginalFunctions.original_zCWorldDisposeWorld( thisptr );
    }
    */

    static int __fastcall hooked_zCWorldDisposeVobs( zCWorld* thisptr, void* unknwn, zCTree<zCVob>* tree ) {
        ZoneScoped;
        // DisposeVobs recurses once per vob tree node; only the outermost call resets.
        // Reset only if this is the main world, inventory worlds are handled differently
        if ( s_disposeDepth == 0 && thisptr == Engine::GAPI->GetLoadedWorldInfo()->MainWorld ) {
            LoadProfiler::Scope p( "ours: ResetVobs" );
            Engine::GAPI->ResetVobs();
        }

        LoadProfiler::Scope p( "game: zCWorld::DisposeVobs" );
        ++s_disposeDepth;
        ++s_auditCalls;
        // Pass the zBOOL on: the engine restarts its child loop when the node was deleted.
        const int deleted = HookedFunctions::OriginalFunctions.original_zCWorldDisposeVobs( thisptr, tree );
        if ( --s_disposeDepth == 0 && s_audit ) // matched against GDX_Fixes' count (-GDXFIXESAUDIT)
            Logging::Inf( "Audit: DisposeVobs #{} done, {} calls through this hook", ++s_auditOuter, std::exchange( s_auditCalls, 0 ) );
        return deleted;
    }

    static void __fastcall hooked_zCWorldVobRemovedFromWorld( zCWorld* thisptr, void* unknwn, zCVob* vob ) {
        hook_infunc

            // Remove it first, before it becomes invalid
            Engine::GAPI->OnRemovedVob( vob, thisptr );

        hook_outfunc
            
        HookedFunctions::OriginalFunctions.original_zCWorldVobRemovedFromWorld( thisptr, vob );
    }

#ifndef BUILD_SPACER
    static void __fastcall hooked_Destructor( zCWorld* thisptr, void* unknwn ) {
        // The address may be reused for an inventory world, and the converted world holds this one's materials
        if ( thisptr == Engine::GAPI->GetLoadedWorldInfo()->MainWorld )
            Engine::GAPI->SetMainWorld( nullptr );
        thisptr->ReleaseActiveSkyController();
        HookedFunctions::OriginalFunctions.original_zCWorldDestructor( thisptr );
    }
#endif

    static int __fastcall hooked_LoadWorld( zCWorld* thisptr, void* unknwn, const zSTRING& fileName, const int loadMode ) {
        ZoneScoped;
        VdfsLock::Install();   // before extraction workers read VDFS beside the loading main thread
#if !defined(BUILD_SPACER) && !defined(BUILD_SPACER_NET)
        if ( Engine::GAPI->IsLoadBesideSession( thisptr ) ) {
            Logging::Wrn( "A plugin loads {} beside the running game's world. It won't be drawn.", fileName.ToChar() );
            return HookedFunctions::OriginalFunctions.original_zCWorldLoadWorld( thisptr, fileName, loadMode );
        }
#endif
        // Before the load: OnAddVob and DisposeVobs have to know whose vobs these are
        Engine::GAPI->SetMainWorld( thisptr );
        {
            LoadProfiler::Scope p( "ours: OnLoadWorld" );
            Engine::GAPI->OnLoadWorld( fileName.ToChar(), loadMode );
        }

        static const char* const kModeNames[] = { "game: zCWorld::LoadWorld STARTUP", "game: zCWorld::LoadWorld SAVED_DYN",
            "game: zCWorld::LoadWorld SAVED_STAT", "game: zCWorld::LoadWorld mode 3", "game: zCWorld::LoadWorld mode 4" };
        LoadProfiler::Scope p( kModeNames[std::clamp( loadMode, 0, 4 )] );
        return HookedFunctions::OriginalFunctions.original_zCWorldLoadWorld( thisptr, fileName, loadMode ); // zBOOL, oCWorld::LoadWorld passes it on
    }

    static void __fastcall hooked_VobAddedToWorld( zCWorld* thisptr, void* unknwn, zCVob* vob ) {
        HookedFunctions::OriginalFunctions.original_zCWorldVobAddedToWorld( thisptr, vob );

        hook_infunc

            if ( vob->GetVisual() ) {
                //Logging::Inf( "{}", vob->GetVisual()->GetFileExtension(0) );
                Engine::GAPI->OnAddVob( vob, thisptr );
            }

        hook_outfunc
    }

#ifdef BUILD_SPACER_NET
    static void __fastcall hooked_zCWorldCompileWorld( zCWorld* thisptr, void* unknwn, int& a2, float a3, int a4, int a5, void* a6 ) {
        HookedFunctions::OriginalFunctions.original_zCWorldCompileWorld( thisptr, a2, a3, a4, a5, a6 );

        // Make sure worker thread don't work on any point light
        Engine::WorkerThreadPool->clearAndFlush();

        Logging::Inf( "Loading world!" );
        Engine::GAPI->GetLoadedWorldInfo()->MainWorld = thisptr;
        Engine::GAPI->OnGeometryLoaded( thisptr->GetBspTree() );
    }

    static void __fastcall hooked_zCWorldGenerateStaticWorldLighting( zCWorld* thisptr, void* unknwn, int& a2, void* a3 ) {
        HookedFunctions::OriginalFunctions.original_zCWorldGenerateStaticWorldLighting( thisptr, a2, a3 );

        // Make sure worker thread don't work on any point light
        Engine::WorkerThreadPool->clearAndFlush();

        Logging::Inf( "Loading world!" );
        Engine::GAPI->GetLoadedWorldInfo()->MainWorld = thisptr;
        Engine::GAPI->OnGeometryLoaded( thisptr->GetBspTree() );
    }
#endif

    // Get around C2712
    static void Do_hooked_Render( zCWorld* thisptr, zCCamera& camera ) {
        Engine::GAPI->SetTextureTestBindMode( false, "" );

        //HookedFunctions::OriginalFunctions.original_zCWorldRender(thisptr, camera);
        if ( thisptr == Engine::GAPI->GetLoadedWorldInfo()->MainWorld ) {
            Engine::GAPI->EnsurePluginWorldCollected();
            Engine::GAPI->OnWorldUpdate();
        } else {
            // Inventory
            Engine::GAPI->DrawInventory( thisptr, camera );
        }
    }

    static void __fastcall hooked_Render( zCWorld* thisptr, void* unknwn, zCCamera* cam ) {
        if ( cam == nullptr ) {
            return;
        }
        auto& camera = *cam;

        if ( thisptr != Engine::GAPI->GetLoadedWorldInfo()->MainWorld ) {
            // A plugin's level beside the game's (GothicAPI::IsLoadBesideSession), not an item preview
            if ( GothicAPI::IsLevelWorld( thisptr ) ) return;

            // Inventory. ZenGin draws every single item slot by spinning up a throwaway pseudo-world and running
            // a *full* zCWorld::Render on it (oCItem::RenderItem: zNEW camvob -> AddVob -> Render -> RemoveVobSubtree),
            // once per slot per frame. We draw the item ourselves in DrawVobSingle below, so all that world render
            // buys us is the camera setup - everything else is pure overhead paid N times per frame:
            //   zCCacheBase::S_PurgeCaches()      - drops *all* frame-to-frame coherence caches, globally
            //   GetActiveSkyControler()->Activate(), zCPolygon::PrepareRendering(), bspTree.Render(),
            //   zrenderer->FlushPolys(), MoveVobs(), zCVertex::ResetVertexTransforms()
            //   zCTexAniCtrl::IncMasterFrameCtr() - bumps the *global* texture-ani counter once per slot,
            //                                       which is why animated item textures run N times too fast
            // zCCamera::Activate() is the only part DrawVobSingle depends on: it pushes the view + projection
            // transforms and the slot viewport through zrenderer, which lands in our renderer state.
            // The PresentPending-Guard still stops the world geometry from being drawn into a cell if the
            // original path is taken.
            if ( Engine::GAPI->GetRendererState().RendererSettings.FastInventoryRendering ) {
                camera.UpdateViewport();
                camera.Activate();
            } else {
                HookedFunctions::OriginalFunctions.original_zCWorldRender( thisptr, camera );
            }
        }

        const bool pluginWorld = thisptr == Engine::GAPI->GetLoadedWorldInfo()->MainWorld && Engine::GAPI->IsPluginWorld();
        if ( pluginWorld ) Engine::GAPI->SetPluginSceneCamera( cam );

        hook_infunc
            Do_hooked_Render( thisptr, camera );
        hook_outfunc

        if ( thisptr == Engine::GAPI->GetLoadedWorldInfo()->MainWorld ) {
            Engine::GAPI->GetRendererState().RendererInfo.RenderStage = STAGE_DRAW_UNKNOWN;
            if ( !Engine::GAPI->GetRendererState().RendererSettings.AtmosphericScattering ) {
                camera.SetFarPlane( 25000.0f );
            }
            HookedFunctions::OriginalFunctions.original_zCWorldRender( thisptr, camera );

            // Dead effects found while rendering leave the world here, outside every loop of ours and outside
            // the exception filter: a fault inside zCWorld::RemoveVob must not be swallowed with the BSP half
            // updated.
            Engine::GAPI->FlushPendingVobRemovals();
        }
        if ( pluginWorld ) Engine::GAPI->SetPluginSceneCamera( nullptr );
    }

    zCTree<zCVob>* GetGlobalVobTree() {
        return reinterpret_cast<zCTree<zCVob>*>(THISPTR_OFFSET( GothicMemoryLocations::zCWorld::Offset_GlobalVobTree ));
    }

    void Render( zCCamera& camera ) {
        reinterpret_cast<void( __fastcall* )( zCWorld*, int, zCCamera& )>( GothicMemoryLocations::zCWorld::Render )( this, 0, camera );
    }

    /** zCWorld::Render makes its sky controller the engine's active one and nothing takes that back, so
        CGameManager::ApplySomeSettings (closing a menu) would call into a deleted controller. */
    void ReleaseActiveSkyController();

    /** skyControlerIndoor is the member before skyControlerOutdoor */
    zCSkyController* GetSkyControllerIndoor() {
        return reinterpret_cast<zCSkyController**>(THISPTR_OFFSET( GothicMemoryLocations::zCWorld::Offset_SkyControllerOutdoor ))[-1];
    }

    zCSkyController_Outdoor* GetSkyControllerOutdoor() {
        return *reinterpret_cast<zCSkyController_Outdoor**>(THISPTR_OFFSET( GothicMemoryLocations::zCWorld::Offset_SkyControllerOutdoor ));
    }

    zCBspTree* GetBspTree() {
        return reinterpret_cast<zCBspTree*>(THISPTR_OFFSET( GothicMemoryLocations::zCWorld::Offset_BspTree ));
    }

    void RemoveVob( zCVob* vob ) {
        reinterpret_cast<void( __fastcall* )( zCWorld*, int, zCVob* )>( GothicMemoryLocations::zCWorld::RemoveVob )( this, 0, vob );
    }

    /** What ZenGin's own virtual RemoveVob call does for the game world: oCWorld::RemoveVob, which also clears
        oCWorld's object lists before zCWorld::RemoveVob. Called through the patched entry, so other mods that
        hook it (multiplayer clients tracking effect vobs) see the removal too. Only for the main world, which is
        always an oCWorld in the game. */
    void RemoveVobLikeEngine( zCVob* vob ) {
#ifdef BUILD_SPACER
        RemoveVob( vob );
#else
        reinterpret_cast<void( __fastcall* )( zCWorld*, int, zCVob* )>( GothicMemoryLocations::oCWorld::RemoveVob )( this, 0, vob );
#endif
    }
};
