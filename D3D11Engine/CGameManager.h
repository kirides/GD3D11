#pragma once
#include "pch.h"
#include "HookedFunctions.h"
#include "Engine.h"
#include "GothicAPI.h"
#include "BaseGraphicsEngine.h"
#include "AutomationInput.h"

extern bool CreatingThumbnail;

typedef void( __thiscall * CGameManagerWrite_Savegame)(void*, int);
CGameManagerWrite_Savegame original_CGameManagerWrite_Savegame;

typedef void( __thiscall* CGameManagerDone_t )(void*);
CGameManagerDone_t original_CGameManagerDone = nullptr;

typedef int( __thiscall* CGameManagerIntroduceChapter_t )(void*);
CGameManagerIntroduceChapter_t original_CGameManagerIntroduceChapter = nullptr;

typedef void( __cdecl* CGameManagerRunLoop_sysEvent_t )();
CGameManagerRunLoop_sysEvent_t original_CGameManagerRunLoop_sysEvent = nullptr;
DWORD g_CGameManagerRunLoop_ReturnAddr = 0;

/** Runs once per CGameManager::Run() ingame-loop iteration, right where the loop calls
    sysEvent(). Paces out the frame that just finished (Render + chapter-intro code) and
    arms the limiter for the frame about to start, so pacing wraps the whole iteration
    instead of being nested inside D3D11GraphicsEngine::OnEndFrame/OnBeginFrame (i.e.
    inside Render()). */
static void __cdecl CGameManagerRunLoop_PaceFrame() {
    ++g_MainLoopFrameTick;
    if ( Engine::GraphicsEngine ) {
        Engine::GraphicsEngine->FrameLimiterEndFrame();
        Engine::GraphicsEngine->WaitForFrameLatencyWaitable();
        Engine::GraphicsEngine->FrameLimiterBeginFrame();
        FrameMark;
        AutomationInput::BetweenFrames();
    }
}

/** Replaces the `CALL sysEvent` instruction at CGameManager::RunLoopSysEventCallSite via
    PatchJMP - verified via Ghidra to be the single funnel point every loop iteration
    passes through in both Gothic2.exe (2.6_fix) and GothicMod.exe (base 1.08k).

    Entered by JMP, not CALL, so no return address was pushed for us; EBX/ESI/EDI/EBP are
    all live loop-state (EBP holds `this` throughout Run(), the others hold cleanup-guard
    bits/constants) and must come out exactly as they went in. We re-join the function by
    JMP-ing to callsite+5 rather than RET-ing. */
__declspec(naked) static void CGameManagerRunLoop_sysEvent_Trampoline() {
    __asm {
        push ebx
        push esi
        push edi
        call CGameManagerRunLoop_PaceFrame
        call dword ptr [original_CGameManagerRunLoop_sysEvent]
        pop edi
        pop esi
        pop ebx
        jmp dword ptr [g_CGameManagerRunLoop_ReturnAddr]
    }
}

class CGameManager {
public:

    /** Hooks the functions of this Class */

    /*

    public void __thiscall CGameManager::Write_Savegame(int)
    public: void __thiscall CGameManager::Write_Savegame(int)

    void __thiscall CGameManager::Write_Savegame(CGameManager *this,int param_1)
     */

    static void Hook() {
        HookDone();
        HookIntroduceChapter();

#if BUILD_GOTHIC_2_6_fix

        original_CGameManagerWrite_Savegame = reinterpret_cast<CGameManagerWrite_Savegame>(0x0042a2d0);
        // Some plugins or patches override savegame behavior and cause crashing.
        // THIS CRASHES SAVING IN CHRONICLES OF MYRTANA! :/ need a better fix for this.
        // for now we undo 04b215a6e9
        // DetourAttachTyped( &original_CGameManagerWrite_Savegame, hooked_Write_Savegame  );

        HookRunLoopFramePacing();
        DisableApplySettingsTexMaxSizeRefresh();
#elif defined(BUILD_GOTHIC_1_CLASSIC)
        // BUILD_1_12F (the cancelled sequel G1 build) isn't patched here yet: the call-site
        // address hasn't been verified against that binary. D3D11GraphicsEngine falls
        // back to pacing from OnBeginFrame/OnEndFrame in that case.
        HookRunLoopFramePacing();
        DisableApplySettingsTexMaxSizeRefresh();
#endif
    }

    /** Kills the "Textur-Detail" block of CGameManager::ApplySomeSettings().

        Vanilla derives a texture size from the texDetailIndex slider (32/64/128/256/512/16384
        - nothing in between), compares it against the zTexMaxSize option and, on any mismatch,
        does zCTexture::RefreshTexMaxSize() + zresMan->PurgeCaches(zCTexture) - throwing away
        every cached texture. Our zCOption::ReadInt hook forces zTexMaxSize to the renderer's
        own textureMaxSize, so the two sides can never agree for a size ZENGIN cannot express
        (1024, 2048, ...) and every menu close purges the whole texture cache. zCOption.h's
        texDetailIndex ReadReal hack exists only to paper over that.

        Texture quality is ours now (settings window -> GothicAPI::UpdateTextureMaxSize, which
        refreshes and purges when the size actually changes), so the vanilla path has nothing
        left to do: we make its "nothing changed" branch unconditional. Patching the `CMP
        ECX,EDI` / `JZ skip` pair (8 bytes) with `JMP skip` + 3 NOPs jumps straight past the
        refresh, the purge and the zERR_MESSAGE that follow it.

        Stage two - should ZENGIN's slider ever need to drive texture quality again - is to put
        a naked trampoline here instead that compares zCTexture's live max size against
        RendererSettings.textureMaxSize and re-joins at ApplySettingsTexMaxSizeCheck + 8. */
    static void DisableApplySettingsTexMaxSizeRefresh() {
        const unsigned int checkAddr = GothicMemoryLocations::CGameManager::ApplySettingsTexMaxSizeCheck;
        const unsigned int skipAddr = GothicMemoryLocations::CGameManager::ApplySettingsTexMaxSizeSkip;
        if ( !checkAddr || !skipAddr )
            return; // Not located in this binary - leave the vanilla behavior alone.

        // CMP ECX,EDI ; JZ rel32 - bail out rather than corrupt code if this isn't the build we mapped.
        static const unsigned char expected[] = { 0x3B, 0xCF, 0x0F, 0x84 };
        if ( memcmp( reinterpret_cast<const void*>(checkAddr), expected, sizeof( expected ) ) != 0 ) {
            Logging::Wrn( "CGameManager::ApplySomeSettings texture-detail check not found at {:x} - texture cache will still be purged when closing the menu",
                checkAddr );
            return;
        }

        PatchJMP( checkAddr, skipAddr );
        PatchAddr( checkAddr + 5, "\x90\x90\x90" );
    }

    /** CGameManager::Done() ends in exit(), whose static destructors tear down ZenGin's class-defs before our
        ExitProcess hook runs. Releasing the last reference to an engine visual after that deletes it into freed
        bookkeeping (AV in ~zCOBBox3D / zCClassDef::ObjectDeleted). So the world is released here instead. */
    static void HookDone() {
        if ( !GothicMemoryLocations::CGameManager::Done )
            return;
        original_CGameManagerDone = reinterpret_cast<CGameManagerDone_t>(GothicMemoryLocations::CGameManager::Done);
        DetourAttachTyped( &original_CGameManagerDone, hooked_Done );
    }

    static void __fastcall hooked_Done( void* thisptr, void* /*edx*/ ) {
        Engine::OnGameManagerDone();
        original_CGameManagerDone( thisptr );
    }

    /** The chapter screen draws no world: Gothic expects the last frame's image to be in the backbuffer still. */
    static void HookIntroduceChapter() {
        if ( !GothicMemoryLocations::CGameManager::IntroduceChapter )
            return;
        original_CGameManagerIntroduceChapter = reinterpret_cast<CGameManagerIntroduceChapter_t>(GothicMemoryLocations::CGameManager::IntroduceChapter);
        DetourAttachTyped( &original_CGameManagerIntroduceChapter, hooked_IntroduceChapter );
    }

    static int __fastcall hooked_IntroduceChapter( void* thisptr, void* /*edx*/ ) {
        // Called every loop. Vid_Blit has already opened (and cleared) the frame the screen draws into.
        if ( *reinterpret_cast<const bool*>(GothicMemoryLocations::CGameManager::ChapterPending) && Engine::GraphicsEngine )
            Engine::GraphicsEngine->ShowPreviousWorldImage();
        return original_CGameManagerIntroduceChapter( thisptr );
    }

    static void HookRunLoopFramePacing() {
        original_CGameManagerRunLoop_sysEvent = reinterpret_cast<CGameManagerRunLoop_sysEvent_t>(GothicMemoryLocations::GlobalObjects::sysEvents);
        g_CGameManagerRunLoop_ReturnAddr = GothicMemoryLocations::CGameManager::RunLoopSysEventCallSite + 5;
        PatchJMP( GothicMemoryLocations::CGameManager::RunLoopSysEventCallSite, reinterpret_cast<DWORD>(&CGameManagerRunLoop_sysEvent_Trampoline) );
        g_MainLoopFramePacingInstalled = true;
    }

    static void __fastcall hooked_Write_Savegame( void* thisptr, void* unknwn, int slot ) {
        original_CGameManagerWrite_Savegame( thisptr, slot );
    }
    
    /*
    static int __fastcall hooked_ExitGame( void* thisptr, void* unknwn ) {
        HookedFunctions::OriginalFunctions.original_CGameManagerExitGame( thisptr );

        Engine::OnShutDown();

        return 1;
    }
    */
};
