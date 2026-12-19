#pragma once

/** Savegame writes in memory. zCArchiverGeneric patches every chunk's length in afterwards (ftell, fseek back,
    write 4 bytes, fseek forward), and each fseek flushes the CRT buffer: several kernel calls per object, ~90% of a
    save. Files the game creates for writing (zFILE_FILE::Create) under Saves\ are kept as a list of pooled 64 KiB blocks
    instead and written out with large writes when the game closes them, before fclose returns.
    -GNOSAVEBUFFER turns it off, -GSAVEVERIFY replays every operation on a "<file>.verify" copy through the
    game's own CRT and compares the two files at close. */
namespace SaveWriteBuffer {
    /** Call inside a Detours transaction. Gothic 2 only. */
    void Install();
}
