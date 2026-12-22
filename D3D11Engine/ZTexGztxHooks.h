#pragma once

/** ZenGin -C.TEX files with format 90 (a GZTX envelope, see Shared/ZTexGztx.h) on ZenGin's own texture path: hooks on
    zCTextureFileFormatInternal, unless the zZstdTextures Union plugin is loaded (it then does the same). */
namespace ZTexGztxHooks {
    /** Inside the startup Detours transaction. G1 1.08k and G2 2.6 only. */
    void Install();

    /** After a LoadResourceData on this thread: how many top mips the quality setting leaves out, plus 1, if the texture
        lacks mips that TextureMipCache can create; else 0. Resets it. */
    uint32_t TakeMissingMips();

    /** Counts since the last call (textures, of them decoded to 16 bit, failed); nothing if none. Main thread. */
    void LogSummary( const char* reason );

    /** A format-90 load done elsewhere (TextureStreamer); counted in the summary. */
    void NoteStreamed( bool ok );
}
