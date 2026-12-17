#pragma once
#include <DirectXMath.h>
#include "Engine.h"
#include "GothicAPI.h"
#include "GSky.h"

// Host side of the alpha-blended particles' weather (Shaders/include/ParticleWeather.hlsl), shared by the D3D11
// (DrawFrameParticles) and D3D12/Vulkan (D3D12Fog.cpp) renderers. Taken from GSky directly rather than from a
// backend's atmosphere block, which only the fog pass refreshes.
namespace ParticleWeather {
    struct State {
        float RainFx = 0.0f;            // GetRainFXWeight: rain or snow falling now
        float Overcast = 0.0f;          // GSky overcast (AC_Weather.x)
        float SunHeight = 0.0f;         // AC_LightPos.y
        DirectX::XMFLOAT3 Tint = { 0.0f, 0.0f, 0.0f };   // GSky weather tint (AC_Weather.yzw)
        bool Active = false;            // outdoor world with a sky; false = leave particles alone
    };

    inline State Gather() {
        State s;
        s.RainFx = Engine::GAPI->GetRainFXWeight();
        GSky* sky = Engine::GAPI->GetSky();
        if ( sky && !Engine::GAPI->IsIndoorWorld() ) {
            const AtmosphereConstantBuffer& atmo = sky->GetAtmosphereCB();
            s.Overcast = atmo.AC_Weather.x;
            s.SunHeight = atmo.AC_LightPos.y;
            s.Tint = DirectX::XMFLOAT3( atmo.AC_Weather.y, atmo.AC_Weather.z, atmo.AC_Weather.w );
            s.Active = true;
        }
        return s;
    }
}
