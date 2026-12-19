/*  NpcCleanUpModel: oCNpc::CleanUp no longer rebuilds a shrunk NPC's model only to dispose of it.

    What: the call oCNpc::GetModel (0x00738720) in oCNpc::CleanUp at 0x0072E4D2 (the SetInteractMob(NULL) path) goes
    to our GetModel, G2 2.6 only: G1 1.08k's oCNpc::CleanUp (0x0068BED0) doesn't clear the interact mob and never
    calls GetModel (0x00695300) or UnShrink, so it has nothing to skip. It returns the NPC's visual if that is a zCModel (the same zDYNAMIC_CAST walk up
    the class defs to zCModel's, 0x008D8920), else a static scratch buffer.

    Why it is safe: the only thing CleanUp does with the model there is clear its mob-interaction flag
    (model+0x124). A shrunk NPC has no model, and the model it gets back on UnShrink starts with that flag off
    (zCModel::Init), so writing to scratch changes nothing. NPCs that have their model behave exactly as before.
    Patched only while the site still calls oCNpc::GetModel.

    Why it helps: GetModel first calls oCNpc::UnShrink, which rebuilds the whole model (visual, head, AI,
    overlays) for an NPC that is deleted or removed right after. CleanUp runs on every NPC disposal (savegame
    loads, world changes, despawns), so that work is wasted on every inactive NPC.  */
#include "../Fixes.h"

namespace Gdx::Fixes {
    namespace {
        // CALL oCNpc::GetModel (0x00738720)
        constexpr Code kCallSite_G2[] = {
            { 0x0072E4D2, "\xE8\x49\xA2\x00\x00"sv },
        };

        void* __fastcall CleanUpGetModel( void* npc ) {
            static uint8_t s_scratch[0x200];   // CleanUp writes model+0x124
            if ( void* visual = *reinterpret_cast<void**>( static_cast<char*>( npc ) + 0xC8 ) ) {   // zCVob::visual
                using GetClassDef = char* ( __thiscall* )( void* );
                for ( char* cd = ( *reinterpret_cast<GetClassDef**>( visual ) )[0]( visual ); cd; cd = *reinterpret_cast<char**>( cd + 0x3C ) )
                    if ( cd == reinterpret_cast<char*>( 0x008D8920 ) ) return visual;
            }
            return s_scratch;
        }

        FixResult Install( Game ) {
            if ( FixResult check = CheckCode( kCallSite_G2 ); !check.Applied ) return check;
            WriteCall( kCallSite_G2[0].Address, reinterpret_cast<const void*>( &CleanUpGetModel ) );
            return FixResult::Ok();
        }
    }

    extern const FixDef NpcCleanUpModel = {
        "NpcCleanUpModel", "NPC disposal: don't rebuild a shrunk NPC's model just to dispose of it",
        true, GameG2_26, &Install, nullptr };
}
