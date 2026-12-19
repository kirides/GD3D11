/*  LowFpsNaNCheck: a NaN position no longer walks the whole BSP tree and is no longer filed into BSP leafs.

    What: two guards, G2 2.6 and G1 1.08k. Both compare one float with the two common quiet-NaN bit patterns
    (0xFFC00000, 0x7FC00000).
    - zCBspBase::RayIntersection (G2 0x005322A2, G1 0x0051F682): the start of the "ray is cut by the split plane"
      branch jumps to RayCutThunk. If the ray end's x is NaN it takes the "both behind" path (G2 0x00532299,
      G1 0x0051F679), else it replays the two moved instructions and returns.
    - zCVob::EndMovement (G2 0x0061E412, G1 0x005F0EAA): the call to zCBspTree::AdjustVob goes to AdjustVobThunk,
      which skips AdjustVob (jumps to its RET 4) while the new bbox mins.y is NaN.
    The thunks live in this DLL. GD3D11 used to put them in exe caves, but G2's cave was live debug code of
    oCNpc::OnDamage_Script (console "DEBUG DAMAGE 1"), which then crashed.

    Why it is safe: for every finite value the replayed code is the original instructions, with the same FPU stack
    depth at each target. Only NaN inputs, which have no meaningful result, take another path. Patched only while
    all sites hold their original bytes.

    Why it helps: with a NaN coordinate every split-plane test fails both ways, so one ray recurses into both
    children of every node, so one ray walks the whole BSP tree and the framerate collapses. A vob with a NaN
    bbox is also no longer filed into BSP leafs with meaningless bounds on every move.  */
#include "../Fixes.h"

namespace Gdx::Fixes {
    namespace {
        // RayIntersection: FLD [EBP] / LEA EAX,[ESP+ECX*4+20h]; EndMovement: CALL zCBspTree::AdjustVob
        constexpr Code kSites_G2[] = {
            { 0x005322A2, "\xD9\x45\x00\x8D\x44\x8C\x20"sv },
            { 0x0061E412, "\xE8\x89\x2C\xF1\xFF"sv },
        };
        // RayIntersection: FLD [EBX] / LEA EAX,[ESP+ECX*4+1Ch]; EndMovement: CALL zCBspTree::AdjustVob
        constexpr Code kSites_G1[] = {
            { 0x0051F682, "\xD9\x03\x8D\x44\x8C\x1C"sv },
            { 0x005F0EAA, "\xE8\xA1\xD8\xF2\xFF"sv },
        };

        uintptr_t s_rayBothBehind, s_rayResume, s_adjustVob, s_adjustVobRet;

        // G2: EDX = ray end
        __declspec( naked ) void RayCutThunk_G2() {
            __asm {
                cmp dword ptr [edx], 0FFC00000h
                je found_nan
                cmp dword ptr [edx], 07FC00000h
                je found_nan
                fld dword ptr [ebp]
                lea eax, [esp + ecx * 4 + 20h]
                jmp dword ptr [s_rayResume]
            found_nan:
                jmp dword ptr [s_rayBothBehind]
            }
        }

        // G1: EBX = ray end
        __declspec( naked ) void RayCutThunk_G1() {
            __asm {
                cmp dword ptr [ebx], 0FFC00000h
                je found_nan
                cmp dword ptr [ebx], 07FC00000h
                je found_nan
                fld dword ptr [ebx]
                lea eax, [esp + ecx * 4 + 1Ch]
                jmp dword ptr [s_rayResume]
            found_nan:
                jmp dword ptr [s_rayBothBehind]
            }
        }

        // [ESP+20h] = the caller's new bbox mins.y (past our return address)
        __declspec( naked ) void AdjustVobThunk() {
            __asm {
                cmp dword ptr [esp + 20h], 0FFC00000h
                je found_nan
                cmp dword ptr [esp + 20h], 07FC00000h
                je found_nan
                jmp dword ptr [s_adjustVob]
            found_nan:
                jmp dword ptr [s_adjustVobRet]
            }
        }

        FixResult Install( Game game ) {
            // Union.patch ([LOW_FPS_NaN_check] / [LOW_FPS_FIX]) writes the same check after us
            if ( UnderUnion() ) return FixResult::Skip( "Union.patch applies the same check" );
            const auto sites = PerGame( game, kSites_G2, kSites_G1 );
            if ( FixResult check = CheckCode( sites ); !check.Applied ) return check;
            const bool g2 = game == GameG2_26;
            s_rayBothBehind = g2 ? 0x00532299 : 0x0051F679;
            s_rayResume = g2 ? 0x005322A9 : 0x0051F688;
            s_adjustVob = g2 ? 0x005310A0 : 0x0051E750;
            s_adjustVobRet = g2 ? 0x005310F6 : 0x0051E7A6;   // RET 4
            WriteJump( sites[0].Address, g2 ? &RayCutThunk_G2 : &RayCutThunk_G1, sites[0].Bytes.size() );
            WriteCall( sites[1].Address, &AdjustVobThunk );
            return FixResult::Ok();
        }
    }

    extern const FixDef LowFpsNaNCheck = {
        "LowFpsNaNCheck", "NaN positions: no full BSP walk per ray, no BSP filing of NaN bboxes",
        true, GameG2_26 | GameG1_108k, &Install, nullptr };
}
