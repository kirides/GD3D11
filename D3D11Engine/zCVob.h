#pragma once
#include "GothicAPI.h"
#include "HookedFunctions.h"
#include "EngineLifetime.h"
#include "zCArray.h"
#include "zCObject.h"
#include "zCPolygon.h"
#include "zCTree.h"
#include "zSTRING.h"

enum EVobType {
    zVOB_TYPE_NORMAL,
    zVOB_TYPE_LIGHT,
    zVOB_TYPE_SOUND,
    zVOB_TYPE_LEVEL_COMPONENT,
    zVOB_TYPE_SPOT,
    zVOB_TYPE_CAMERA,
    zVOB_TYPE_STARTPOINT,
    zVOB_TYPE_WAYPOINT,
    zVOB_TYPE_MARKER,
    zVOB_TYPE_SEPARATOR = 127,
    zVOB_TYPE_MOB,
    zVOB_TYPE_ITEM,
    zVOB_TYPE_NSC
};

enum EVisualCamAlignType {
    zVISUAL_CAM_ALIGN_NONE = 0,
    zVISUAL_CAM_ALIGN_YAW = 1,
    zVISUAL_CAM_ALIGN_FULL = 2
};

/** ZENGIN's packed zCVob flag word, at zCVob + GothicMemoryLocations::zCVob::Offset_Flags
 *  (G1 0xE4, G2 0x104). The engine declares these as `unsigned char` bitfields, so MSVC packs
 *  the first eight into byte 0 and the next four into byte 1 - identical in every supported
 *  build, which is why one struct serves both games. Everything past bit 11 lives in separate
 *  allocation units (sleepingMode, visualCamAlign, ...) and is read through its own offset.
 *
 *  Read as one 16-bit load so a collection pass that needs several flags pays a single
 *  dereference into Gothic's heap instead of one per flag. */
union zTVobFlags {
    struct {
        unsigned short ShowVisual : 1;              // bit 0  - MASK_ShowVisual
        unsigned short DrawBBox3D : 1;              // bit 1
        unsigned short VisualAlphaEnabled : 1;      // bit 2  - MASK_VisualAlpha (ghost/fading vobs)
        unsigned short PhysicsEnabled : 1;          // bit 3
        unsigned short StaticVob : 1;               // bit 4
        unsigned short IgnoredByTraceRay : 1;       // bit 5
        unsigned short CollDetectionStatic : 1;     // bit 6
        unsigned short CollDetectionDynamic : 1;    // bit 7  - MASK_DynColl
        unsigned short CastDynShadow : 2;           // bits 8-9  (zTDynShadowType)
        unsigned short LightColorStatDirty : 1;     // bit 10
        unsigned short LightColorDynDirty : 1;      // bit 11
        unsigned short _unused : 4;                 // padding of the second allocation unit
    };
    unsigned short Packed;
};
static_assert( sizeof( zTVobFlags ) == 2, "zTVobFlags must stay a 2-byte mirror of ZENGIN's bitfield" );

class zCBspLeaf;
class zCVisual;
class zCWorld;
class oCGame;

#if defined(BUILD_GOTHIC_1_CLASSIC)
extern bool haveWindAnimations;
#endif

template<typename T>
concept HasGetStaticClassDef = requires {
    { T::GetStaticClassDef() } -> std::same_as<const zCClassDef*>;
};

/** zCVob::CalcStaticLight is known for these builds (G2 2.6 incl. Spacer.NET, G1 1.08k) */
#if ( defined(BUILD_GOTHIC_2_6_fix) && !defined(BUILD_SPACER) ) || ( defined(BUILD_GOTHIC_1_08k) && !defined(BUILD_1_12F) )
#define GD_HAVE_VOB_CALC_STATIC_LIGHT 1
#else
#define GD_HAVE_VOB_CALC_STATIC_LIGHT 0
#endif

class zCVob {
public:
    /** Hooks the functions of this Class */
    static void Hook() {
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCVobSetVisual, Hooked_SetVisual  );
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCVobDestructor, Hooked_Destructor  );
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCVobEndMovement, Hooked_EndMovement  );
    }
    
    /** Called when this vob got it's world-matrix changed */
#ifdef BUILD_GOTHIC_1_08k
    static void __fastcall Hooked_EndMovement( zCVob* thisptr, void* unknwn ) {
        bool vobHasMoved = false;
        if ( (*reinterpret_cast<unsigned char*>(reinterpret_cast<DWORD>(thisptr) + 0xE8) & 0x03) && thisptr->GetHomeWorld() ) {
            vobHasMoved = (*reinterpret_cast<unsigned char*>(*reinterpret_cast<DWORD*>(reinterpret_cast<DWORD>(thisptr) + 0xFC) + 0x88) & 0x03);
        }

        HookedFunctions::OriginalFunctions.original_zCVobEndMovement( thisptr );

        hook_infunc

            if ( vobHasMoved ) {
                Engine::GAPI->OnVobMoved( thisptr );
            }

        hook_outfunc
    }
#else
    static void __fastcall Hooked_EndMovement( zCVob* thisptr, void* unknwn, int transformChanged_hint ) // G2 has one parameter more
    {
        // The original runs OUTSIDE the exception filter, as on G1: it moves the vob between BSP leaves, and a
        // fault swallowed halfway through would leave the leaf vob lists half updated for the engine to trip
        // over later, far from the cause.
        bool vobHasMoved = false;
        if ( (*reinterpret_cast<unsigned char*>(reinterpret_cast<DWORD>(thisptr) + 0x108) & 0x03) && thisptr->GetHomeWorld() ) {
            // The collision object (+0x11C) is set for a vob in collision-detecting movement, but not for all.
            if ( const DWORD collObj = *reinterpret_cast<DWORD*>(reinterpret_cast<DWORD>(thisptr) + 0x11C) )
                vobHasMoved = (*reinterpret_cast<unsigned char*>(collObj + 0x88) & 0x03);
        }

        HookedFunctions::OriginalFunctions.original_zCVobEndMovement( thisptr, transformChanged_hint );

        hook_infunc

        if ( vobHasMoved && transformChanged_hint )
            Engine::GAPI->OnVobMoved( thisptr );

        hook_outfunc
    }
#endif

    /** Called on destruction */
    static void __fastcall Hooked_Destructor( zCVob* thisptr, void* unknwn ) {
        hook_infunc

            // Every listener (GothicAPI first: OnRemovedVob, then OnVobDestroyed) drops what it holds of the vob.
            EngineLifetime::Notify( EngineLifetime::Kind::Vob, EngineLifetime::Event::Destroyed, thisptr, thisptr->GetHomeWorld() );

        hook_outfunc

        HookedFunctions::OriginalFunctions.original_zCVobDestructor( thisptr );
    }

    /** Called when this vob is about to change the visual */
    static void __fastcall Hooked_SetVisual( zCVob* thisptr, void* unknwn, zCVisual* visual ) {
        // A save takes visuals away and gives them back: only a lasting change matters, checked before the next frame
        const bool saving = Engine::GAPI->IsSavingGameNow();
        if ( saving ) Engine::GAPI->OnSetVisualWhileSaving( thisptr );

        HookedFunctions::OriginalFunctions.original_zCVobSetVisual( thisptr, visual );

        if ( saving ) {
            return;
        }

        hook_infunc

            // Notify the world
            Engine::GAPI->OnSetVisual( thisptr );

        hook_outfunc
    }

#ifndef BUILD_1_12F
    /** Returns the helper-visual for this class
        This actually uses a map to lookup the visual. Beware for performance-issues! */
    zCVisual* GetClassHelperVisual() {
        return reinterpret_cast<zCVisual*( __fastcall* )( zCVob* )>( GothicMemoryLocations::zCVob::GetClassHelperVisual )( this );
    }

    /** zCVob::s_showHelperVisuals ("ZTOGGLE SHOWHELPVERVISUALS") */
    static bool GetShowHelperVisuals() {
        return *reinterpret_cast<int*>(GothicMemoryLocations::zCVob::s_ShowHelperVisuals) != 0;
    }
#endif

#if (defined BUILD_SPACER || defined BUILD_SPACER_NET)
    /** Returns the visual saved in this vob */
    zCVisual* GetVisual() {
        zCVisual* visual = GetMainVisual();
#if BUILD_SPACER_NET
        if ( !visual && Engine::GAPI->GetRendererState().RendererSettings.RunInSpacerNet )
#else
        if ( !visual )
#endif
            visual = GetClassHelperVisual();

        return visual;
    }
#else
    /** Returns the visual saved in this vob */
    zCVisual* GetVisual() const {
        return GetMainVisual();
    }
#endif

    void _EndMovement( int p = 1 ) {
#ifdef BUILD_GOTHIC_1_08k
        reinterpret_cast<void( __fastcall* )( zCVob* )>( GothicMemoryLocations::zCVob::EndMovement )( this );
#else
        reinterpret_cast<void( __fastcall* )( zCVob*, int, int )>( GothicMemoryLocations::zCVob::EndMovement )( this, 0, p );
#endif
    }

    /** Updates the vobs transforms */
    void EndMovement() {
        _EndMovement();
    }

    /** Returns the visual saved in this vob */
    zCVisual* GetMainVisual() const {
        return reinterpret_cast<zCVisual*( __fastcall* )( const zCVob* )>( GothicMemoryLocations::zCVob::GetVisual )( this );
    }

    /** Returns the name of this vob */
    std::string GetName() const {
        return GetObjectName().ToChar();
    }

    /** Returns the world-position of this vob */
    XMFLOAT3 GetPositionWorld() const {
        // Get the data right off the memory to save a function call
        return XMFLOAT3( *reinterpret_cast<float*>(THISPTR_OFFSET( GothicMemoryLocations::zCVob::Offset_WorldPosX )),
            *reinterpret_cast<float*>(THISPTR_OFFSET( GothicMemoryLocations::zCVob::Offset_WorldPosY )),
            *reinterpret_cast<float*>(THISPTR_OFFSET( GothicMemoryLocations::zCVob::Offset_WorldPosZ )) );
    }

    /** Returns the world-position of this vob */
    XMVECTOR XM_CALLCONV GetPositionWorldXM() const {
        // Get the data right off the memory to save a function call
        XMVECTOR pos = XMVectorSet( *reinterpret_cast<float*>(THISPTR_OFFSET( GothicMemoryLocations::zCVob::Offset_WorldPosX )),
            *reinterpret_cast<float*>(THISPTR_OFFSET( GothicMemoryLocations::zCVob::Offset_WorldPosY )),
            *reinterpret_cast<float*>(THISPTR_OFFSET( GothicMemoryLocations::zCVob::Offset_WorldPosZ )), 0 );
        return pos;
    }

    /** Sets this vobs position */
    void SetPositionWorld( const XMFLOAT3& v ) {
#ifdef BUILD_SPACER
        reinterpret_cast<void( __fastcall* )( zCVob*, int, const XMFLOAT3& )>
            ( GothicMemoryLocations::zCVob::SetPositionWorld )( this, 0, v );
#endif
    }
    /** Sets this vobs position */
    void SetPositionWorldDX( const XMFLOAT3& v ) {
#ifdef BUILD_SPACER
        reinterpret_cast<void( __fastcall* )( zCVob*, int, const XMFLOAT3& )>
            ( GothicMemoryLocations::zCVob::SetPositionWorld )( this, 0, v );
#endif
    }
    /** Sets this vobs position */
    void XM_CALLCONV SetPositionWorldXM( FXMVECTOR v ) {
        XMFLOAT3 store; XMStoreFloat3( &store, v );
        SetPositionWorldDX( store );
    }

    /** Returns the local bounding box */
    zTBBox3D GetBBoxLocal() const {
        zTBBox3D box;
        reinterpret_cast<void( __fastcall* )( const zCVob*, int, zTBBox3D& )>( GothicMemoryLocations::zCVob::GetBBoxLocal )( this, 0, box );
        return box;
    }

    /** Return the world/global bbox of the vob */
    const zTBBox3D& GetBBox() const {
        return *reinterpret_cast<zTBBox3D*>(THISPTR_OFFSET( GothicMemoryLocations::zCVob::Offset_WorldBBOX ));
    }

    /** Returns a pointer to this vobs world-matrix */
    XMFLOAT4X4* GetWorldMatrixPtr() const {
        return reinterpret_cast<XMFLOAT4X4*>(THISPTR_OFFSET( GothicMemoryLocations::zCVob::Offset_WorldMatrixPtr ));
    }

    /** Copys the world matrix into the given memory location */
    void GetWorldMatrix( XMFLOAT4X4& m ) const {
        m = *GetWorldMatrixPtr();
    }

    /** Returns a copy of the world matrix */
    XMMATRIX GetWorldMatrixXM() const {
        return XMLoadFloat4x4( reinterpret_cast<XMFLOAT4X4*>(THISPTR_OFFSET( GothicMemoryLocations::zCVob::Offset_WorldMatrixPtr )) );
    }

    /** Returns the world-polygon right under this vob */
    zCPolygon* GetGroundPoly() const {
        return *reinterpret_cast<zCPolygon**>(THISPTR_OFFSET( GothicMemoryLocations::zCVob::Offset_GroundPoly ));
    }

    /** Returns whether this vob is currently in an indoor-location or not */
    bool IsIndoorVob() const {
        if ( !GetGroundPoly() )
            return false;

        return GetGroundPoly()->GetLightmap() != nullptr;
    }

    bool IsStaticVob() const {
        return reinterpret_cast<const zTVobFlags*>( THISPTR_OFFSET( GothicMemoryLocations::zCVob::Offset_Flags ) )->StaticVob;
    }

#if GD_HAVE_VOB_CALC_STATIC_LIGHT
    /** zCVob::CalcStaticLight: the static light (0..255 per channel) the original renderer lights this vob
        with. For a static vob or mover in a lightmapped room it sums the static zCVobLights that reach the
        bbox center, with an occlusion ray per light; otherwise it samples the ground poly. Traces rays:
        main thread only, and not every frame for many vobs. */
    float3 CalcStaticLight() const {
        float3 color = {};
        reinterpret_cast<int( __fastcall* )( const zCVob*, float3* )>( GothicMemoryLocations::zCVob::CalcStaticLight )( this, &color );
        return color;
    }
#endif

    /** Returns the world this vob resists in */
    zCWorld* GetHomeWorld() const {
        return *reinterpret_cast<zCWorld**>(THISPTR_OFFSET( GothicMemoryLocations::zCVob::Offset_HomeWorld ));
    }

    /** Returns whether this vob is currently in sleeping state or not. Sleeping state is something like a waiting (cached out) NPC */
    int GetSleepingMode() const {
        unsigned int flags = *reinterpret_cast<unsigned int*>(THISPTR_OFFSET( GothicMemoryLocations::zCVob::Offset_SleepingMode ));
        return (flags & GothicMemoryLocations::zCVob::MASK_SkeepingMode);
    }
    void SetSleeping( int on ) {
        reinterpret_cast<void( __fastcall* )( zCVob*, int, int )>( GothicMemoryLocations::zCVob::SetSleeping )( this, 0, on );
    }

#if !defined(BUILD_SPACER) && !defined(BUILD_1_12F)
    /** zCVob::s_renderVobs ("ZTOGGLE RENDERVOB"): false hides every vob visual */
    static bool GetRenderVobs() {
        return *reinterpret_cast<int*>(GothicMemoryLocations::zCVob::s_renderVobs) != 0;
    }
#endif

#if defined(BUILD_SPACER) || defined(BUILD_SPACER_NET)
    /** Spacer builds draw a vob without its own visual through its class helper visual. */
    bool IsHelperOnly() const { return GetMainVisual() == nullptr; }

    /** Gothic's vob render rule (zCBspTree::RenderVobList): a vob with its own visual shows by its
        ShowVisual flag, a helper-only vob only while helper visuals are toggled on. */
    bool IsVisualShown( zTVobFlags flags ) const {
        return IsHelperOnly() ? GetShowHelperVisuals() : flags.ShowVisual != 0;
    }
#else
    bool IsHelperOnly() const { return false; }
    bool IsVisualShown( zTVobFlags flags ) const { return flags.ShowVisual != 0; }
#endif

    /** Helper visuals never cast shadows (Gothic draws them fullbright, outside the lighting). */
    bool IsShadowCaster( zTVobFlags flags ) const { return flags.ShowVisual && !IsHelperOnly(); }

    /** Returns whether the visual of this vob is visible */
    bool GetShowVisual() const {
        return IsVisualShown( GetFlags() );
    }

    /** Reads the whole packed flag word in one go. Prefer this over the single-flag accessors
        below whenever more than one flag is needed - each of those is its own dereference into
        Gothic's heap, which is a cache miss the collection loops used to pay repeatedly. */
    zTVobFlags GetFlags() const {
        return *reinterpret_cast<zTVobFlags*>(THISPTR_OFFSET( GothicMemoryLocations::zCVob::Offset_Flags ));
    }

    /** Returns whether to show the main visual or not. Only used for the spacer */
    bool GetShowMainVisual() const {
        return GetFlags().ShowVisual != 0;
    }

    /** Returns whether vob is transparent */
    bool GetVisualAlpha() const {
        return GetFlags().VisualAlphaEnabled != 0;
    }

    /** Returns dynamic collision of the vob */
    bool GetDynColl() const {
        return GetFlags().CollDetectionDynamic != 0;
    }

    /** Vob transparency */
    float GetVobTransparency() const {
        return *reinterpret_cast<float*>(THISPTR_OFFSET( GothicMemoryLocations::zCVob::Offset_VobAlpha ));
    }

    /** Vob type */
    EVobType GetVobType() const {
        return *reinterpret_cast<EVobType*>(THISPTR_OFFSET( GothicMemoryLocations::zCVob::Offset_Type ));
    }

    /** This vob's node in the world's vob tree (parent, children, siblings), or null outside a world. */
    zCTree<zCVob>* GetVobTreeNode() const {
        return *reinterpret_cast<zCTree<zCVob>**>(THISPTR_OFFSET( GothicMemoryLocations::zCVob::Offset_VobTree ));
    }

    /** Vob parent */
    zCVob* GetVobParent() const {
        if ( DWORD vobTree = *reinterpret_cast<DWORD*>(THISPTR_OFFSET( GothicMemoryLocations::zCVob::Offset_VobTree )) ) {
            if ( ( vobTree = *reinterpret_cast<DWORD*>(vobTree + 0x00) ) != 0 ) { // Read parent from vobtree
                return *reinterpret_cast<zCVob**>(vobTree + 0x10);
            }
        }
        return nullptr;
    }

    /** Alignemt to the camera */
    EVisualCamAlignType GetAlignment() const {
        unsigned int flags = *reinterpret_cast<unsigned int*>(THISPTR_OFFSET( GothicMemoryLocations::zCVob::Offset_CameraAlignment ));

        //.text:00601652                 shl     eax, 1Eh
        //.text:00601655                 sar     eax, 1Eh

        flags <<= GothicMemoryLocations::zCVob::SHIFTLR_CameraAlignment;
        flags >>= GothicMemoryLocations::zCVob::SHIFTLR_CameraAlignment;

        return static_cast<EVisualCamAlignType>(flags);
    }

    zTAnimationMode GetVisualAniMode() const {
#ifdef BUILD_GOTHIC_1_08k
#ifdef BUILD_1_12F
        return zVISUAL_ANIMODE_NONE;
#else
        return (haveWindAnimations ? *reinterpret_cast<zTAnimationMode*>(THISPTR_OFFSET( GothicMemoryLocations::zCVob::Offset_WindAniMode )) : zVISUAL_ANIMODE_NONE);
#endif
#else
        return *reinterpret_cast<zTAnimationMode*>(THISPTR_OFFSET( GothicMemoryLocations::zCVob::Offset_WindAniMode ));
#endif
    };

    float GetVisualAniModeStrength() {
#ifdef BUILD_GOTHIC_1_08k
#ifdef BUILD_1_12F
        return 0.f;
#else
        return (haveWindAnimations ? *reinterpret_cast<float*>(THISPTR_OFFSET( GothicMemoryLocations::zCVob::Offset_WindAniModeStrength )) : 0.f);
#endif
#else
        return *reinterpret_cast<float*>(THISPTR_OFFSET( GothicMemoryLocations::zCVob::Offset_WindAniModeStrength ));
#endif
    };
    
    /** Checks the inheritance chain and casts to T* if possible. Returns nullptr otherwise */
    template<HasGetStaticClassDef T>
    T* As() {
        zCClassDef* classDef = reinterpret_cast<zCObject*>(this)->_GetClassDef();
        if ( CheckInheritance( classDef, T::GetStaticClassDef() ) ) {
            return reinterpret_cast<T*>(this);
        }
        return nullptr;
    }
    
    template<HasGetStaticClassDef T>
    const T* As() const {
        const zCClassDef* classDef = reinterpret_cast<const zCObject*>(this)->_GetClassDef();
        if ( CheckInheritance( classDef, T::GetStaticClassDef() ) ) {
            return reinterpret_cast<const T*>(this);
        }
        return nullptr;
    }
protected:

    bool CheckInheritance( const zCClassDef* def, const zCClassDef* target ) const {
        while ( def ) {
            if ( def == target ) {
                return true;
            }
            def = def->baseClassDef;
        }
        return false;
    }
public:
    zSTRING& GetObjectName() const {
        return reinterpret_cast<zSTRING&( __fastcall* )( const zCVob* )>( GothicMemoryLocations::zCObject::GetObjectName )( this );
    }
};

#if GD_HAVE_VOB_CALC_STATIC_LIGHT
class zCMover : public zCVob {
public:
    static const zCClassDef* GetStaticClassDef() {
        return reinterpret_cast<const zCClassDef*>(GothicMemoryLocations::zCClassDef::zCMover);
    }
};
#endif
