#include "pch.h"
#include "WaterSwim.h"
#include "HookedFunctions.h"
#include "GothicAPI.h"
#include "OceanSpectrum.h"
#include "ShoreField.h"
#include "zCPolygon.h"
#include "zCMaterial.h"
#include "WaterWakes.h"

#ifndef BUILD_SPACER
namespace {
    /** zCCollObjectCharacter::zTSpatialState; the character AI reads the water surface from m_fWaterY. */
    struct SpatialState {
        float FloorY;
        float WaterY;
        float CeilingY;
        float LastFloorY;
        zCPolygon* FloorPoly;
        zCPolygon* WaterPoly;
        zCPolygon* CeilingPoly;
    };

    using FindFloorWaterCeilingFn = void( __fastcall* )(void* self, const XMFLOAT3* testLocation, SpatialState* state);
    FindFloorWaterCeilingFn s_Original = reinterpret_cast<FindFloorWaterCeilingFn>(GothicMemoryLocations::zCCollObjectCharacter::FindFloorWaterCeiling);

    /** On simulated sea: moves the water surface of the spatial state to the waves the player sees. */
    void FollowOcean( const XMFLOAT3* testLocation, SpatialState* state, float depth ) {
        const OceanFFT::Surface& sea = OceanFFT::GetSurface();
        if ( !sea.Active() ) return;

        zCMaterial* material = state->WaterPoly->GetMaterial();
        const MaterialInfo* info = material ? Engine::GAPI->GetMaterialInfoFrom( material ) : nullptr;
        if ( !info || info->MaterialType != MaterialInfo::MT_Ocean ) return;

        // The surface the player sees: calmer in the shallows, never below the floor
        float shoreDistance = 30000.0f, fieldDepth = 0.0f, longWeight, detailWeight;
        const ShoreField* field = Engine::GAPI->GetShoreField();
        if ( field ) field->Sample( testLocation->x, testLocation->z, shoreDistance, fieldDepth );
        OceanFFT::WaveWeightsForShore( depth, shoreDistance, longWeight, detailWeight );
        float height = sea.HeightAt( testLocation->x, testLocation->z, longWeight, detailWeight );
        if ( field ) height += field->SwellAt( testLocation->x, testLocation->z, Engine::GAPI->GetTimeSeconds(), sea.SwellPhase(), sea.SwellHeight() );
        state->WaterY = std::max( state->WaterY + height, state->FloorY + 1.0f );
    }

    void __fastcall HookedFindFloorWaterCeiling( void* self, const XMFLOAT3* testLocation, SpatialState* state ) {
        s_Original( self, testLocation, state );

        if ( !state || !testLocation || !state->WaterPoly ) return;
        const float depth = state->WaterY - state->FloorY;
        if ( depth <= 0.0f ) return;   // no water here

        FollowOcean( testLocation, state, depth );
        // testLocation is the character's vob position; see WaterWakes.h for which calls these are
        WaterWakes::Record( self, *testLocation, state->WaterY, state->FloorY );
    }
}
#endif

void WaterSwim::Hook() {
#ifndef BUILD_SPACER
    DetourAttachTyped( &s_Original, HookedFindFloorWaterCeiling );
#endif
}
