#pragma once

/** The engine's global zFILE_VDFS lock (s_criticalSection), which some setups (Archolos) leave NULL. */
namespace VdfsLock {
    /** Puts our lock there if the engine has none; safe to call again later (DLL load, before each world load). */
    void Install();

    /** Logs whose lock zFILE_VDFS ended up using; call once VDFS is initialized. */
    void LogState();
}
