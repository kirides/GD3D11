#pragma once
#include "Engine.h"
#include "GothicAPI.h"
#include "HookedFunctions.h"
#include "EngineLifetime.h"
#include "zSTRING.h"

class zCVisual {
public:
    enum EVisualType {
        VT_OTHER,
        VT_PROGMESHPROTO,
        VT_MODEL,
        VT_PARTICLE_FX,
        VT_MORPHMESH,
        VT_DECAL,
    };

    /** Hooks the functions of this Class */
    static void Hook() {
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCVisualDestructor, Hooked_Destructor  );
    }

    static void __fastcall Hooked_Destructor( zCVisual* thisptr, void* unknwn ) {
        hook_infunc

            // Notify the world (GothicAPI::OnVisualDeleted is the first listener)
            EngineLifetime::Notify( EngineLifetime::Kind::Visual, EngineLifetime::Event::Destroyed, thisptr );

        hook_outfunc

        HookedFunctions::OriginalFunctions.original_zCVisualDestructor( thisptr );
    }

    /** File extension this visual uses. Handy for finding out what class this is */
    const char* GetFileExtension( int i ) {
        const zSTRING* extension = __GetFileExtension( i );
        if ( extension )
            return extension->ToChar();

        return "";
    }

    const char* GetObjectName() const {
        return __GetObjectName().ToChar();
    }

    const std::string_view GetObjectNameView() const {
        return __GetObjectName().ToView();
    }

    /** Returns the class-type of this visual */
    EVisualType GetVisualType() {
        std::vector<std::string> extv;

        int e = 0;
        while ( strlen( GetFileExtension( e ) ) > 0 ) {
            extv.push_back( GetFileExtension( e ) );
            e++;
        }

        for ( unsigned int i = 0; i < extv.size(); i++ ) {
            const std::string& ext = extv[i];

            if ( ext == ".3DS" )
                return VT_PROGMESHPROTO;
            else if ( ext == ".MMS" )
                return VT_MORPHMESH;
            else if ( ext == ".MDS" || ext == ".ASC" )
                return VT_MODEL;
            else if ( ext == ".PFX" )
                return VT_PARTICLE_FX;
            else if ( ext == ".TGA" )
                return VT_DECAL;
        }

        return VT_OTHER;
    }

private:
    const zSTRING& __GetObjectName() const {
        return reinterpret_cast<const zSTRING&( __fastcall* )( const zCVisual* )>( GothicMemoryLocations::zCObject::GetObjectName )( this );
    }

    const zSTRING* __GetFileExtension( int i ) const {
        DWORD* vtbl = reinterpret_cast<DWORD*>(*reinterpret_cast<const DWORD*>(this));

        zCVisualGetFileExtension fn = reinterpret_cast<zCVisualGetFileExtension>(vtbl[GothicMemoryLocations::zCVisual::VTBL_GetFileExtension]);
        return fn( this, i );
    }
};
