#pragma once

/** Read-ahead under vdfs32g for the game's small reads. zCArchiver reads every value with its own
    zFILE::Read, and ASCII archives (savegames of some mods) read strings one byte per call, each one a
    locked vdf_fread. Reads smaller than a block are served from a per-handle 64 KiB buffer instead.
    Handles stay unbuffered for big reads; seeks, ftell and vdf_getfilehandle see the logical position.
    -GVDFVERIFY reads every buffered request again straight from vdfs and compares. */
namespace VdfReadAhead {
    /** Call inside a Detours transaction. */
    void Install();
}
