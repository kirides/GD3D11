#pragma once
// Shared by ddraw (UpdateNotifier.cpp) and GDX_Updater.exe. The rest goes through update.ini, see GDX_Updater/README.md.
#include <cstdint>

namespace UpdaterProtocol {
    /** What GDX_Updater.exe ends with. */
    enum EExitCode : uint32_t {
        Done = 0,
        Failed = 1,             // the reason is in update.ini
        WrongArguments = 2,
        AlreadyRunning = 3,
        FolderNotWritable = 4,  // so there is no reason in update.ini
    };
}
