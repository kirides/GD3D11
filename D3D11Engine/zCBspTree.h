#pragma once
#include "pch.h"
#include "HookedFunctions.h"
#include "LoadProfiler.h"
#include "zCPolygon.h"
#include "Engine.h"
#include "GothicAPI.h"
#include "zCVob.h"
#include "zCVisual.h"
#include "zCArray.h"
#include "zCMesh.h"
#include "zTypes.h"
#include "Logger.h"
#include "BaseGraphicsEngine.h"
#include "BaseLineRenderer.h"
#include "ThreadPool.h"

class zCFileBIN;
class zCVob;
class zCBspLeaf;
class zCBspNode;
class zCBspBase;

enum zTBspNodeType {
    zBSP_LEAF = 1,
    zBSP_NODE = 0
};

enum zTBspMode {
    zBSP_MODE_INDOOR = 0,
    zBSP_MODE_OUTDOOR = 1
};

class zCBspBase {
public:
    zCBspNode* Parent;
    zTBBox3D BBox3D;
    zCPolygon** PolyList;
    int	NumPolys;
    zTBspNodeType NodeType;

    bool IsLeaf() {
        return NodeType == zBSP_LEAF;
    }

    bool IsNode() {
        return NodeType == zBSP_NODE;
    }
};

class zCBspNode : public zCBspBase {
public:

    /** Hooks the functions of this Class */
    static void Hook() {
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCBspNodeRender, hooked_zCBspNodeRender  );

#ifdef BUILD_GOTHIC_1_08k
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCBspBaseCollectPolysInBBox3D, hooked_zCBspBaseCollectPolysInBBox3D  );
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCBspBaseCheckRayAgainstPolys, hooked_zCBspBaseCheckRayAgainstPolys  );
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCBspBaseCheckRayAgainstPolysCache, hooked_zCBspBaseCheckRayAgainstPolysCache  );
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCBspBaseCheckRayAgainstPolysNearestHit, hooked_zCBspBaseCheckRayAgainstPolysNearestHit  );
#endif
    }

#ifdef BUILD_GOTHIC_1_08k
    static int _fastcall hooked_zCBspBaseCheckRayAgainstPolysNearestHit( void* thisptr, const XMFLOAT3& start, const XMFLOAT3& end, XMFLOAT3& intersection ) {
        // Get our version of this node
        //Engine::GAPI->Get

#ifdef DEBUG_SHOW_COLLISION
        Engine::GraphicsEngine->GetLineRenderer()->AddLine( LineVertex( start, 0xFF0000FF ), LineVertex( end, 0xFFFFFFFF ) );
#endif

        if ( Engine::GAPI->GetLoadedWorldInfo()->CustomWorldLoaded ) {
            zCBspBase* base = reinterpret_cast<zCBspBase*>(thisptr);
            BspInfo* newNode = Engine::GAPI->GetNewBspNode( base );
            if ( !newNode || newNode->NodePolygons.empty() ) {
                // No rebuilt polygon list for this node: let the engine test its own polys instead of
                // handing it a dangling/empty PolyList.
                return HookedFunctions::OriginalFunctions.original_zCBspBaseCheckRayAgainstPolysNearestHit( thisptr, start, end, intersection );
            }

            zCPolygon** polysOld = base->PolyList;
            int numPolysOld = base->NumPolys;

            base->PolyList = newNode->NodePolygons.data();
            base->NumPolys = newNode->NodePolygons.size();

            // Call original function
            int r = HookedFunctions::OriginalFunctions.original_zCBspBaseCheckRayAgainstPolysNearestHit( thisptr, start, end, intersection );

            base->PolyList = polysOld;
            base->NumPolys = numPolysOld;

#ifdef DEBUG_SHOW_COLLISION
            Engine::GraphicsEngine->GetLineRenderer()->AddPointLocator( intersection, 25.0f );
#endif

            return r;
        } else {
            return HookedFunctions::OriginalFunctions.original_zCBspBaseCheckRayAgainstPolysNearestHit( thisptr, start, end, intersection );
        }
    }

    static int _fastcall hooked_zCBspBaseCheckRayAgainstPolysCache( void* thisptr, const XMFLOAT3& start, const XMFLOAT3& end, XMFLOAT3& intersection ) {
        // Get our version of this node
        //Engine::GAPI->Get

        if ( Engine::GAPI->GetLoadedWorldInfo()->CustomWorldLoaded ) {

#ifdef DEBUG_SHOW_COLLISION
            Engine::GraphicsEngine->GetLineRenderer()->AddLine( LineVertex( start, 0xFF0000FF ), LineVertex( end, 0xFFFFFFFF ) );
#endif

            zCBspBase* base = reinterpret_cast<zCBspBase*>(thisptr);
            BspInfo* newNode = Engine::GAPI->GetNewBspNode( base );
            if ( !newNode || newNode->NodePolygons.empty() ) {
                // No rebuilt polygon list for this node: let the engine test its own polys instead of
                // handing it a dangling/empty PolyList.
                return HookedFunctions::OriginalFunctions.original_zCBspBaseCheckRayAgainstPolysCache( thisptr, start, end, intersection );
            }

            zCPolygon** polysOld = base->PolyList;
            int numPolysOld = base->NumPolys;

            base->PolyList = newNode->NodePolygons.data();
            base->NumPolys = newNode->NodePolygons.size();

            // Call original function
            //int r = HookedFunctions::OriginalFunctions.original_zCBspBaseCheckRayAgainstPolysCache(thisptr, start, end, intersection);
            int r = HookedFunctions::OriginalFunctions.original_zCBspBaseCheckRayAgainstPolysNearestHit( thisptr, start, end, intersection ); // Not supporting cache ATM

            base->PolyList = polysOld;
            base->NumPolys = numPolysOld;

#ifdef DEBUG_SHOW_COLLISION
            Engine::GraphicsEngine->GetLineRenderer()->AddPointLocator( intersection, 25.0f );
#endif
            return r;
        } else {
            return HookedFunctions::OriginalFunctions.original_zCBspBaseCheckRayAgainstPolysCache( thisptr, start, end, intersection );
        }
    }

    static int _fastcall hooked_zCBspBaseCheckRayAgainstPolys( void* thisptr, const XMFLOAT3& start, const XMFLOAT3& end, XMFLOAT3& intersection ) {
#ifdef DEBUG_SHOW_COLLISION
        Engine::GraphicsEngine->GetLineRenderer()->AddLine( LineVertex( start, 0xFF0000FF ), LineVertex( end, 0xFFFFFFFF ) );
#endif

        if ( Engine::GAPI->GetLoadedWorldInfo()->CustomWorldLoaded ) {
            zCBspBase* base = reinterpret_cast<zCBspBase*>(thisptr);
            BspInfo* newNode = Engine::GAPI->GetNewBspNode( base );
            if ( !newNode || newNode->NodePolygons.empty() ) {
                // No rebuilt polygon list for this node: let the engine test its own polys instead of
                // handing it a dangling/empty PolyList.
                return HookedFunctions::OriginalFunctions.original_zCBspBaseCheckRayAgainstPolys( thisptr, start, end, intersection );
            }

            zCPolygon** polysOld = base->PolyList;
            int numPolysOld = base->NumPolys;

            base->PolyList = newNode->NodePolygons.data();
            base->NumPolys = newNode->NodePolygons.size();

            // Call original function
            int r = HookedFunctions::OriginalFunctions.original_zCBspBaseCheckRayAgainstPolys( thisptr, start, end, intersection );

            base->PolyList = polysOld;
            base->NumPolys = numPolysOld;

#ifdef DEBUG_SHOW_COLLISION
            Engine::GraphicsEngine->GetLineRenderer()->AddPointLocator( intersection, 25.0f );
#endif
            return r;
        } else {
            return HookedFunctions::OriginalFunctions.original_zCBspBaseCheckRayAgainstPolys( thisptr, start, end, intersection );
        }
    }

    static int __fastcall hooked_zCBspBaseCollectPolysInBBox3D( void* thisptr, const zTBBox3D& bbox, zCPolygon**& polyList, int& numFound ) {
        if ( Engine::GAPI->GetLoadedWorldInfo()->CustomWorldLoaded ) {
            Engine::GAPI->CollectPolygonsInAABB( bbox, polyList, numFound );
            //HookedFunctions::OriginalFunctions.original_zCBspBaseCollectPolysInBBox3D(thisptr, bbox, polyList, numFound);

#ifdef DEBUG_SHOW_COLLISION
            for ( int i = 0; i < numFound; i++ ) {
                Engine::GraphicsEngine->GetLineRenderer()->AddTriangle( polyList[i]->getVertices()[0]->Position,
                    polyList[i]->getVertices()[1]->Position,
                    polyList[i]->getVertices()[2]->Position );
            }


            Engine::GraphicsEngine->GetLineRenderer()->AddAABBMinMax( bbox.Min, bbox.Max, XMFLOAT4( 1, 0, 0, 1 ) );
#endif

            return numFound != 0;
        } else {
            return HookedFunctions::OriginalFunctions.original_zCBspBaseCollectPolysInBBox3D( thisptr, bbox, polyList, numFound );
        }
    }
#endif

    static void __fastcall hooked_zCBspNodeRender( void* thisptr, void* unkwn ) {
        // Start world rendering here
        Engine::GraphicsEngine->FlushUI2D();
        // Spacer.NET renders while a world loads (geometry in, vobs not collected yet). Our world state is
        // half reset then: skip the world for that frame, the next one after OnWorldLoaded draws it.
        if ( !Engine::GAPI->IsBspMirrorBuilt() ) return;
        if ( Engine::GraphicsEngine->IsWorldDrawSkipped() ) return;   // the save screen
        ZenGinVobToggleScope vobToggles;
        Engine::GraphicsEngine->OnStartWorldRendering();
    }

    zTPlane	Plane;
    zCBspBase* Front;
    zCBspBase* Back;
    zCBspLeaf* LeafList;
    int NumLeafs;
    char PlaneSignbits;
};

class zCVobLight;
class zCBspLeaf : public zCBspBase {
public:
    int LastTimeLighted;
    zCArray<zCVob*>	LeafVobList;
    zCArray<zCVobLight*> LightVobList;

    UINT				lastTimeActivated;		// last time activated by portal
    short					sectorIndex;			// sector this leaf was activated by
};

/** One room of a portal-compiled world. The world-compiler emits these for every "S:.."-named
    sector; they own the BSP-leafs their polys live in plus the portal polys leading out of them.
    Layout is identical for G1 and G2 - see GothicMemoryLocations::zCBspSector. */
class zCBspSector {
public:
    /** Leafs that contain at least one poly of this sector */
    zCArray<zCBspBase*>& GetSectorNodes() {
        return *reinterpret_cast<zCArray<zCBspBase*>*>(THISPTR_OFFSET( GothicMemoryLocations::zCBspSector::Offset_SectorNodes ));
    }

    /** Portal polys leading out of this sector. For each, the material's front/back sector says
        where it leads; a null front means "outdoor". */
    zCArray<zCPolygon*>& GetSectorPortals() {
        return *reinterpret_cast<zCArray<zCPolygon*>*>(THISPTR_OFFSET( GothicMemoryLocations::zCBspSector::Offset_SectorPortals ));
    }

    unsigned long GetSectorIndex() const {
        return *reinterpret_cast<unsigned long*>(THISPTR_OFFSET( GothicMemoryLocations::zCBspSector::Offset_SectorIndex ));
    }
};

/** BspTree-Object which holds the world */
class zCBspTree {
public:
    /** Hooks the functions of this Class */
    static void Hook() {
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCBspTreeLoadBIN, hooked_LoadBIN  );
        //DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCBspTreeAddVob, hooked_AddVob  );
    }

    /** Called when a vob gets added to a bsp-tree */
    static void __fastcall hooked_AddVob( void* thisptr, void* unknwn, zCVob* vob ) {
        HookedFunctions::OriginalFunctions.original_zCBspTreeAddVob( thisptr, vob );
    }

    /** Called on level load. */
    static int __fastcall hooked_LoadBIN( void* thisptr, void* unknwn, zCFileBIN& file, int skip ) {
        if ( !Engine::GAPI->IsSceneBspTree( static_cast<zCBspTree*>(thisptr) ) )   // see GothicAPI::IsLoadBesideSession
            return HookedFunctions::OriginalFunctions.original_zCBspTreeLoadBIN( thisptr, file, skip );

        Logging::Inf( "Loading world!" );

        // Make sure worker thread don't work on any point light
        Engine::WorkerThreadPool->clearAndFlush();

        int r;
        {
            LoadProfiler::Scope p( "game: zCBspTree::LoadBIN" );
            r = HookedFunctions::OriginalFunctions.original_zCBspTreeLoadBIN( thisptr, file, skip );
        }
        LoadProfiler::Scope p( "ours: OnGeometryLoaded" );
        Engine::GAPI->OnGeometryLoaded( reinterpret_cast<zCBspTree*>(thisptr) );

        return r;
    }

    /** Returns only the polygons used in LOD0 of the world */
    void GetLOD0Polygons( std::vector<zCPolygon*>& target ) {
        int num = GetNumLeafes();
        target.reserve( num * 3 ); // preallocate a little space

        for ( int i = 0; i < num; i++ ) {
            zCBspLeaf* leaf = GetLeaf( i );

            for ( int j = 0; j < leaf->NumPolys; j++ ) {
                target.push_back( leaf->PolyList[j] );
            }
        }
    }

    int GetNumLeafes() {
        return *reinterpret_cast<int*>(THISPTR_OFFSET( GothicMemoryLocations::zCBspTree::Offset_NumLeafes ));
    }

    zTBspMode GetBspTreeMode() {
        return *reinterpret_cast<zTBspMode*>(THISPTR_OFFSET( GothicMemoryLocations::zCBspTree::Offset_BspTreeMode ));
    }

    zCBspLeaf* GetLeaf( int i ) {
        char* list = *reinterpret_cast<char**>(THISPTR_OFFSET( GothicMemoryLocations::zCBspTree::Offset_LeafList ));
        return reinterpret_cast<zCBspLeaf*>(list + GothicMemoryLocations::zCBspLeaf::Size * i);
    }

    zCBspBase* GetRootNode() {
        return *reinterpret_cast<zCBspBase**>(THISPTR_OFFSET( GothicMemoryLocations::zCBspTree::Offset_RootNode ));
    }

    int GetNumPolys() {
        return *reinterpret_cast<int*>(THISPTR_OFFSET( GothicMemoryLocations::zCBspTree::Offset_NumPolys ));
    }

    zCPolygon** GetPolygons() {
        return *reinterpret_cast<zCPolygon***>(THISPTR_OFFSET( GothicMemoryLocations::zCBspTree::Offset_PolyArray ));
    }

    zCMesh* GetMesh() {
        return *reinterpret_cast<zCMesh**>(THISPTR_OFFSET( GothicMemoryLocations::zCBspTree::Offset_WorldMesh ));
    }

    /** Sectors of this world. Empty on worlds that were compiled without portals. */
    zCArray<zCBspSector*>& GetSectorList() {
        return *reinterpret_cast<zCArray<zCBspSector*>*>(THISPTR_OFFSET( GothicMemoryLocations::zCBspTree::Offset_SectorList ));
    }

    /** All portal polys of this world, two entries (front/back) per portal. */
    zCArray<zCPolygon*>& GetPortalList() {
        return *reinterpret_cast<zCArray<zCPolygon*>*>(THISPTR_OFFSET( GothicMemoryLocations::zCBspTree::Offset_PortalList ));
    }

private:

};

