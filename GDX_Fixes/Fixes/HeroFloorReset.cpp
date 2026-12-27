/*  HeroFloorReset: the hero forgets the floor of the previous world when entering a new one.

    What: the call oCGame::SetupPlayers (0x006C3FA0) in oCGame::EnterWorld at 0x006C983B goes to our SetupPlayers,
    G2 2.6 only. After the engine's function it calls zCCollObjectCharacter::MarkSpatialStateAsUninited (0x00551100)
    on the hero's collision object, if that is a zCCollObjectCharacter (vtable 0x0083B5A8).

    Why it is safe: it is the call oCNpc::Enable (0x00745E26) makes for every other NPC it puts into a world. It looks
    up floor, water and ceiling at the NPC's position and has zCAIPlayer::CalcStateVars do the same on the next step.

    Why it helps: the hero is not enabled but carried over, collision object included, and that still points to the
    floor polygon (+0xD0) it stood on in the old world. If the engine doesn't happen to refresh the state before the
    hero's first step, zCAIPlayer::CheckFloorSliding (0x0050D4D0) reads the normal of a polygon that was freed with
    the old world and the game crashes at 0x0050D5D2.  */
#include "../Fixes.h"

namespace Gdx::Fixes {
    namespace {
        // CALL oCGame::SetupPlayers (0x006C3FA0)
        constexpr Code kCallSite_G2[] = {
            { 0x006C983B, "\xE8\x60\xA7\xFF\xFF"sv },
        };

        void __fastcall SetupPlayers( void* game, void*, void* player, const void* startPoint ) {
            reinterpret_cast<void( __thiscall* )( void*, void*, const void* )>( 0x006C3FA0 )( game, player, startPoint );
            char* hero = *reinterpret_cast<char**>( 0x00AB2684 );   // oCNpc::player
            if ( !hero || !*reinterpret_cast<void**>( hero + 0xB8 ) ) return;   // zCVob::homeWorld
            void* collision = reinterpret_cast<void*( __thiscall* )( void* )>( 0x0061E650 )( hero );   // zCVob::GetCollisionObject
            if ( collision && *static_cast<uintptr_t*>( collision ) == 0x0083B5A8 )
                reinterpret_cast<void( __thiscall* )( void*, int )>( 0x00551100 )( collision, 1 );
        }

        FixResult Install( Game ) {
            if ( FixResult check = CheckCode( kCallSite_G2 ); !check.Applied ) return check;
            WriteCall( kCallSite_G2[0].Address, reinterpret_cast<const void*>( &SetupPlayers ) );
            return FixResult::Ok();
        }
    }

    extern const FixDef HeroFloorReset = {
        "HeroFloorReset", "World change: the hero no longer stands on a floor polygon of the world that was just freed (crash)",
        true, GameG2_26, &Install, nullptr };
}
