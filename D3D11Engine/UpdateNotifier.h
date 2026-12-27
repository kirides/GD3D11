#pragma once
#include <string>

/** Tells the player about newer builds and installs them after the game has quit. GDX_Updater.exe does all of the network
    and file work in its own process and reports through GD3D11\Update\update.ini. Main thread only. */
namespace UpdateNotifier {

    enum class EChannel { Stable, Nightly };

    enum class EStatus {
        None,           // nothing newer, or not checked yet
        Skipped,
        Available,
        Downloading,
        Ready,          // installs as soon as the game quits
        Failed,
    };

    struct State {
        EStatus Status = EStatus::None;
        std::string Version;    // the channel's newest build, also when it isn't newer than this one
        std::string Page;       // release notes
        std::string Error;      // why the installation failed
        std::string Problem;    // why the last check failed or GDX_Updater.exe didn't start; whatever the status
        bool CanCancel = false; // not when a previous run of the game started the installation
    };

    /** False in the Spacer and for local builds: only packages from GitHub know which build they are. */
    bool IsSupported();

    /** Once, before the first check: finds out whether this is the first start after an update. */
    void OnGameStart();
    bool WasJustUpdated();

    /** Looks for a newer build in the background. */
    void Check( EChannel channel );

    /** Cheap enough for every frame: re-reads update.ini once a second. Checks again when `channel` is not the one last asked for. */
    const State& GetState( EChannel channel );

    void Install();
    void CancelInstall();
    void SkipVersion( bool skip );
}
