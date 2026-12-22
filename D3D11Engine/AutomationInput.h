#pragma once

/** Test automation: with -GAUTOMATION on the command line, keys written into <exe dir>/auto_keys.bin
    (memory-mapped, 256 bytes, index = DIK scancode, 0x80 = held) are Gothic's whole DirectInput
    keyboard, because Gothic ignores injected SendInput keys. Commands (beam, freecam, lookat, applyini,
    reload, state, ...) come in through <exe dir>/auto_cmd.txt. Driven by tools/gothic_auto.py.

    An automation run stays in the background: the game window never activates or takes focus, the real
    keyboard and mouse are never acquired (so nothing is grabbed or clipped), sound and music are off, and
    the frame rate isn't cut while the window is inactive, and videos are skipped. -GLOADSAVE:<slot> (with -nomenu) loads that
    savegame instead of starting a new game.

    Without -GAUTOMATION none of this runs: IsActive() is false and nothing here hooks or touches the game. */
namespace AutomationInput {
    /** Posted by the driver after writing auto_cmd.txt; GothicAPI::OnWindowMessage serves it on the main thread. */
    constexpr unsigned WM_AUTOMATION = 0x8000 + 0x3D1;  // WM_APP + 0x3D1

    /** -GAUTOMATION is on the command line (never on spacer builds). Cheap; safe to call from DllMain on. */
    bool IsActive();

    /** Automation run without -GAUTOMATIONVIDEOS: Bink videos (logos at startup, the new-game intro, script videos)
        are not opened, which Gothic handles like a missing video file, so the run doesn't sit through them. */
    bool SkipVideos();

    /** Main thread, at DLL init (inside a Detours transaction): window activation block, savegame redirect. */
    void InstallEarly();

    void Init();

    /** Main thread: serves auto_cmd.txt. The per-frame call polls every few frames; force = serve now (WM_AUTOMATION). */
    void Tick( bool force = false );

    /** Main thread, from EndScene with the frame still open and all its 2D UI drawn: serves a queued "quicksave". */
    void BeforeEndFrame();

    /** Main thread, from Gothic's main loop between two frames, before it pumps messages: serves a queued "openmenu",
        and "console", "npcfocus", "takeover" and "inventory". */
    void BetweenFrames();

    /** Marks zCWorld::Render (main world and inventory) on the stack, so work that must run between frames - the
        "loadsave" command's savegame load - is never started from inside a render. */
    struct WorldRenderScope {
        WorldRenderScope();
        ~WorldRenderScope();
    };

    /** Automation only: true when the message must not reach Gothic or the engine (activation, focus); result = its answer. */
    bool FilterWindowMessage( unsigned msg, long& result );
}
