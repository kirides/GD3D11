/*  SpawnSpread: people and creatures that come into range enter the world one per frame instead of all in one frame.

    What: once per second oCSpawnManager::CheckInsertNpc (0x007780B0) enables everybody who came within the insert
    range, first the spawn list, then the people with a daily routine. G2 2.6 only. The pass that oCSpawnManager::
    CheckInsertNpcs starts (JMP at 0x00777C5C) goes to RunPass: it lets the engine enable one, skips the others at the
    two places that enable (0x00778766 and 0x0077885D) and has the pass run again on the next frame while somebody
    waits. A repeated pass runs with a pass interval (0x008BACCC) of 0, because the pass takes that interval off every
    respawn delay.

    Why it is safe: whoever is skipped is just not in the world yet, as in every frame before the pass, and the next
    pass repeats all of the engine's checks. Everybody still enters at once where the engine expects a full pass or
    where nobody may pop up in front of the player: SpawnImmediately (0x00777BA7: level change, time change, BeamTo),
    the first pass after entering a world (0x006C8726) and the first pass after the hero moved more than 30 m.

    Why it helps: enabling one NPC builds its model, dresses it and calls its scripts, 4-6 ms each in Archolos on a
    slow core. Walking towards a crowd gave frames of 40-80 ms, now the same people cost one frame each.
    The idea is from Rebrond's UnionSpawnSpread plugin.  */
#include "../Fixes.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace Gdx::Fixes {
    namespace {
        constexpr Code kSites_G2[] = {
            { 0x006C8726, "\xE8\xB5\xF4\x0A\x00"sv },                       // CALL CheckInsertNpcs (oCGame::Render, world just entered)
            { 0x00777BA7, "\xE8\x04\x05\x00\x00"sv },                       // CALL CheckInsertNpc (SpawnImmediately)
            { 0x00777C5C, "\xE9\x4F\x04\x00\x00"sv },                       // JMP CheckInsertNpc (CheckInsertNpcs, once per second)
            { 0x00778766, "\x8B\x03\x55\x8D\x8C\x24\xB8\x00\x00\x00"sv },   // spawn list: in range, about to enable
            { 0x0077885D, "\xFF\x90\xCC\x00\x00\x00\xEB\x0B"sv },           // daily routines: CALL Enable / JMP
        };

        struct Vec3 {
            float X, Y, Z;
        };

        struct SpawnManager {   // oCSpawnManager
            void* Nodes[3];     // zCArray<oTSpawnNode*>
            int SpawningEnabled;
            Vec3 CameraPosition;
            float InsertTime;
        };
        static_assert( sizeof( SpawnManager ) == 0x20 );

        using PassFn = void( __fastcall* )( SpawnManager* );
        const auto g_checkInsertNpc = reinterpret_cast<PassFn>( 0x007780B0 );
        const auto g_checkInsertNpcs = reinterpret_cast<PassFn>( 0x00777BE0 );
        constexpr float kTeleport = 3000.0f;

        std::vector<const void*> g_tried;   // people enabled since somebody waits: once each, Enable may refuse
        bool g_limited = false;             // in a pass that enables only one
        bool g_enabledOne = false;
        bool g_someWait = false;
        bool g_knowsPlace = false;
        Vec3 g_place{};
        float g_interval = 0.0f;            // the engine's pass interval while a limited pass runs

        float& PassInterval() { return *reinterpret_cast<float*>( 0x008BACCC ); }

        void RunWithInterval( SpawnManager* manager, float interval ) {
            const float before = std::exchange( PassInterval(), interval );
            g_checkInsertNpc( manager );
            PassInterval() = before;
        }

        void __fastcall RunFullPass( SpawnManager* manager ) {
            g_tried.clear();
            g_someWait = false;
            const bool limited = std::exchange( g_limited, false );
            RunWithInterval( manager, g_interval > 0.0f ? g_interval : PassInterval() );
            g_limited = limited;
        }

        void __fastcall EnteringWorld( SpawnManager* manager ) {
            g_knowsPlace = false;
            g_checkInsertNpcs( manager );
        }

        bool HasJumped( const Vec3& place ) {
            const float x = place.X - g_place.X, y = place.Y - g_place.Y, z = place.Z - g_place.Z;
            g_place = place;
            return !std::exchange( g_knowsPlace, true ) || x * x + y * y + z * z > kTeleport * kTeleport;
        }

        void __fastcall RunPass( SpawnManager* manager ) {
            if ( HasJumped( manager->CameraPosition ) ) return RunFullPass( manager );
            if ( !g_someWait ) g_tried.clear();
            const bool repeated = std::exchange( g_someWait, false );
            g_interval = PassInterval();
            g_enabledOne = false;
            g_limited = true;
            RunWithInterval( manager, repeated ? 0.0f : g_interval );
            g_limited = false;
            const float interval = std::exchange( g_interval, 0.0f );
            if ( g_someWait ) manager->InsertTime += interval;
        }

        /** Daily routines: replaces the virtual call of oCNpc::Enable. */
        void __fastcall EnableRoutineNpc( void* npc, void*, const Vec3* position ) {
            const auto enable = ( *reinterpret_cast<void( __thiscall*** )( void*, const Vec3* )>( npc ) )[0xCC / 4];
            if ( !g_limited ) return enable( npc, position );
            if ( std::find( g_tried.begin(), g_tried.end(), npc ) != g_tried.end() ) return;
            if ( g_enabledOne ) {
                g_someWait = true;
                return;
            }
            g_enabledOne = true;
            g_tried.push_back( npc );
            g_limited = false;
            enable( npc, position );
            g_limited = true;
        }

        bool __fastcall ListedMustWait() {
            if ( !g_limited ) return false;
            if ( g_enabledOne ) return g_someWait = true;
            g_enabledOne = true;
            return false;
        }

        /** Spawn list: EBX = NPC, EBP = its position in the node. Goes on to Enable, or to the next node. */
        __declspec( naked ) void EnableListedNpc() {
            __asm {
                call ListedMustWait
                test al, al
                jne later
                mov eax, [ebx]
                push ebp
                lea ecx, [esp + 0xB8]
                mov edx, 0x00778770
                jmp edx
            later:
                mov edx, 0x007787A4
                jmp edx
            }
        }

        FixResult Install( Game ) {
            if ( FixResult check = CheckCode( kSites_G2 ); !check.Applied ) return check;
            WriteCall( 0x006C8726, reinterpret_cast<const void*>( &EnteringWorld ) );
            WriteCall( 0x00777BA7, reinterpret_cast<const void*>( &RunFullPass ) );
            WriteJump( 0x00777C5C, reinterpret_cast<const void*>( &RunPass ), 5 );
            WriteJump( 0x00778766, reinterpret_cast<const void*>( &EnableListedNpc ), 10 );
            uint8_t call[6] = { 0xE8, 0, 0, 0, 0, 0x90 };
            const uintptr_t offset = reinterpret_cast<uintptr_t>( &EnableRoutineNpc ) - ( 0x0077885D + 5 );
            memcpy( call + 1, &offset, sizeof( offset ) );
            WriteBytes( 0x0077885D, call, sizeof( call ) );
            return FixResult::Ok();
        }
    }

    extern const FixDef SpawnSpread = {
        "SpawnSpread", "NPCs that come into range enter the world one per frame instead of all in one frame",
        true, GameG2_26, &Install, nullptr };
}
