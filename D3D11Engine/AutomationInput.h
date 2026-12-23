#pragma once

/** Test automation: with -GAUTOMATION on the command line GothicAutomation.dll (see its README.md) drives the game in the
    background, and this registers GD3D11 with it as the renderer: the renderer's own steps (applyini, reload, pick, ...),
    the frame ticks, the inactive window, no sound, no videos. Driven by tools/gothic_auto.py.

    Without -GAUTOMATION none of this runs: IsActive() is false, the DLL isn't loaded and nothing here touches the game. */
namespace AutomationInput {
    /** Posted by the driver after writing auto_cmd.txt; GothicAPI::OnWindowMessage serves it on the main thread. */
    constexpr unsigned WM_AUTOMATION = 0x8000 + 0x3D1;  // WM_APP + 0x3D1

    /** -GAUTOMATION is on the command line (never on spacer builds). Cheap; safe to call from DllMain on. */
    bool IsActive();

    /** Automation run without -GAUTOMATIONVIDEOS: Bink videos (logos at startup, the new-game intro, script videos)
        are not opened, which Gothic handles like a missing video file, so the run doesn't sit through them. */
    bool SkipVideos();

    /** Main thread, at DLL init: loads GothicAutomation.dll and registers with it. Ends the process if that fails. */
    void InstallEarly();

    /** Before the graphics device exists: RenderDoc (-RENDERDOCLOAD). */
    void Init();

    /** Main thread, once per frame; force = WM_AUTOMATION arrived, serve auto_cmd.txt now. */
    void Tick( bool force = false );

    /** Main thread, from EndScene with the frame still open and all its 2D UI drawn: serves a queued "quicksave". */
    void BeforeEndFrame();

    /** Main thread, from Gothic's main loop between two frames, before it pumps messages: loads, saves, console, ... */
    void BetweenFrames();

    /** Automation only: true when the message must not reach Gothic or the engine (activation, focus); result = its answer. */
    bool FilterWindowMessage( unsigned msg, long& result );
}
