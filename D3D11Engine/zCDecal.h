#pragma once

#include "HookedFunctions.h"
#include "zCMaterial.h"
#include "zCVisual.h"

struct DecalSettings {
    zCMaterial* DecalMaterial;
    XMFLOAT2 DecalSize;
    XMFLOAT2 DecalOffset;
    BOOL DecalTwoSided;
    BOOL IgnoreDayLight;
    BOOL DecalOnTop;
};

class zCDecal : public zCVisual {
public:
    DecalSettings* GetDecalSettings() {
        return reinterpret_cast<DecalSettings*>(THISPTR_OFFSET( GothicMemoryLocations::zCDecal::Offset_DecalSettings ));
    }

    /** Multiplies the surface it lies on (MUL/MUL2), so it has to draw before the fog that covers both. */
    bool IsMultiply() {
        zCMaterial* material = GetDecalSettings()->DecalMaterial;
        if ( !material ) return false;
        const int alphaFunc = material->GetAlphaFunc();
        return alphaFunc == zMAT_ALPHA_FUNC_MUL || alphaFunc == zMAT_ALPHA_FUNC_MUL2;
    }

    bool GetAlphaTestEnabled() {
        int alphaFunc = GetDecalSettings()->DecalMaterial->GetAlphaFunc();
        return alphaFunc == zMAT_ALPHA_FUNC_NONE || alphaFunc == zMAT_ALPHA_FUNC_TEST;
    }
};
