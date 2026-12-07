#pragma once
#include "zCVob.h"

class zCVobLight : public zCVob {
public:
    static const zCClassDef* GetStaticClassDef() {
        return reinterpret_cast<const zCClassDef*>(GothicMemoryLocations::zCClassDef::zCVobLight);
    }

    struct LightInfoFlags {
        uint8_t isStatic : 1;
        uint8_t rangeAniSmooth : 1;
        uint8_t rangeAniLoop : 1;
        uint8_t colorAniSmooth : 1;
        uint8_t colorAniLoop : 1;
        uint8_t isTurnedOn : 1;
        uint8_t lightQuality : 4;
        uint8_t lightType : 4;
        uint8_t m_bCanMove : 1;
    };

    DWORD GetLightColor() const {
        return *reinterpret_cast<DWORD*>(THISPTR_OFFSET( GothicMemoryLocations::zCVobLight::Offset_LightColor ));
    }

    float GetLightRange() const {
        return *reinterpret_cast<float*>(THISPTR_OFFSET( GothicMemoryLocations::zCVobLight::Offset_Range ));
    }

    /** Ranges above this are ignored by every renderer (never registered, never drawn, never baked). Vanilla
        Gothic 2 tops out at 3000 (99.9% of static lights stay at or below 2500); a mod light of range 25000 lit and
        shadowed half the world, and its far-field bake alone needed ~700 MB of a 32-bit address space. */
    static constexpr float kMaxSupportedRange = 4000.0f;
    bool IsRangeTooLarge() const { return GetLightRange() > kMaxSupportedRange; }

    LightInfoFlags& GetLightInfoFlags() const {
        LightInfoFlags& flags = *reinterpret_cast<LightInfoFlags*>(THISPTR_OFFSET( GothicMemoryLocations::zCVobLight::Offset_LightInfo ));
        return flags;
    }

    bool IsEnabled() const {
        return *reinterpret_cast<DWORD*>(THISPTR_OFFSET( GothicMemoryLocations::zCVobLight::Offset_LightInfo )) & GothicMemoryLocations::zCVobLight::Mask_LightEnabled;
    }

    void DoAnimation() {
        reinterpret_cast<void( __fastcall* )( zCVobLight* )>( GothicMemoryLocations::zCVobLight::DoAnimation )( this );
    }

    bool IsStatic() const {
        int flags = *reinterpret_cast<int*>(THISPTR_OFFSET( GothicMemoryLocations::zCVobLight::Offset_LightInfo ));
        return (flags & 1) != 0;
    }

#ifndef PUBLIC_RELEASE
    byte data1[0x140];
    float flt[10];
#endif
};
