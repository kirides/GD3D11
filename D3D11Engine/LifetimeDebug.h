#pragma once
#include <cstddef>

/** Switches for hunting lifetime bugs (use-after-free, stale engine pointers, address reuse). All off by default;
    each is a command-line flag, so automation runs can turn them on without touching the ini.

    -GFAILFAST       A fault inside a hook is not swallowed by hook_infunc: it reaches the crash handler and
                     writes a dump at its source, instead of leaving engine or renderer state half updated.
    -GQUARANTINE     Freed renderer wrappers (vob / visual / light infos) are filled with 0xDD and parked for a
                     while before the memory goes back to the heap: a stale pointer reads poison instead of a
                     recycled object, and a recycled address can't make a dangling key look valid again.
    -GLIFETIMECHECK  Once per frame, walks every container holding wrappers or engine objects and logs the
                     first poisoned, duplicated or orphaned entry, and any NULL in the engine's BSP leaf vob
                     lists (the corruption seen in the multiplayer crash dumps).
    -GSTRESSREADD    Every frame, takes a few random vobs and lights out of the renderer and puts them back,
                     the way oCWorld::DisableVob/EnableVob do: churns wrapper allocation, address reuse and
                     every removal path.
    -GSTRESSTEX      Every 30 frames, caches out every texture (zCResourceManager::PurgeCaches), as a texture
                     quality change does: exercises texture/surface/descriptor teardown under in-flight frames.

    Related, parsed in WorldConverter.cpp: -GSTRESSSLOWEXTRACT delays every background visual extraction job, so
    visuals die while their extraction is still pending. */
namespace LifetimeDebug {
    bool FailFast();
    bool QuarantineEnabled();
    bool CheckEnabled();
    /** Debug builds: container validation also runs without -GLIFETIMECHECK, sampled (see RunLifetimeDebug). */
    constexpr bool DebugBuildChecks() {
#ifdef _DEBUG
        return true;
#else
        return false;
#endif
    }
    bool StressReAdd();
    bool StressTextures();

    /** Logs which of the switches above are on. Once, at startup. */
    void LogActiveSwitches();

    /** operator delete for the tracked wrapper types: poisons and parks the block with -GQUARANTINE, frees it
        otherwise. Thread safe. */
    void Free( void* p, std::size_t size );

    /** True if the object's first word holds the quarantine poison: it was freed. Only meaningful with
        -GQUARANTINE (otherwise the memory may already be reused). Never faults on a null pointer. */
    bool IsPoisoned( const void* p );
}

/** Routes a wrapper type's deletion through LifetimeDebug::Free. For types no more aligned than the default
    new alignment (checked where used). */
#define LIFETIME_TRACKED_DELETE \
    static void operator delete( void* p, std::size_t size ) { LifetimeDebug::Free( p, size ); }
