#pragma once
#include <cstdint>
#include <cstddef>
#include <functional>

/** Central lifetime registry for ZENGIN objects (phase 1 of the lifetime refactor).

    Every engine death and world-removal hook goes through Notify(), which fans the event out to the listeners
    subscribed for that kind, in a fixed order. Renderer code can hold a Handle (slot index + generation) instead
    of a raw engine pointer: once the engine object dies its slot's generation is bumped, so every handle to it
    resolves to null, and a new object at the same address gets a different handle (no ABA).

    Phase 1 changes no behaviour: the existing GothicAPI handlers are simply the first listeners, and nothing
    reads handles yet apart from the -GLIFETIMECHECK cross-checks. Later phases move the wrapper maps onto
    handles and the backends onto listeners.

    Threading: every function is thread safe. Listeners run on the thread that raised the event (in practice the
    main thread; the renderer kinds may also raise from worker threads), outside the registry's lock, so they may re-enter the registry (a listener can cause further
    destructions). Subscribe at startup, before the engine hooks are attached. */
namespace EngineLifetime {
    /** Engine kinds first; then the renderer's own converted objects, which only raise Destroyed (from their
        destructors, on any thread, before any member is freed) so that backend caches keyed by their address
        can drop them. Nothing tracks those, so their handle is always null. */
    enum class Kind : uint8_t { Vob, Visual, Material, ParticleFX, QuadMark, Flash,
                                MeshInfo, SkeletalMeshInfo, MeshVisualInfo, Count };

    enum class Event : uint8_t {
        /** The object left its world (oCWorld::RemoveFromLists). It is still alive and may be added again;
            its handle stays valid. `context` is the world (zCWorld*). */
        RemovedFromWorld,
        /** The engine is destroying the object. Its handle is already stale when listeners run. For Vob, Visual,
            Material and ParticleFX the object is still intact (raised before the engine destructor). For QuadMark
            and Flash it is raised after the engine destructor: listeners may use the address only. */
        Destroyed,
    };

    /** Index 0 is never handed out, so a value-initialised handle is null. */
    struct Handle {
        uint32_t Index = 0;   // bits 0..23 slot, bits 24..31 Kind
        uint32_t Gen = 0;

        explicit operator bool() const { return Index != 0; }
        bool operator==( const Handle& ) const = default;
        Kind GetKind() const { return static_cast<Kind>( Index >> 24 ); }
    };

    /** `handle` is the object's handle as it was before the event (null if the object was never tracked). */
    using Listener = std::function<void( Event event, void* object, Handle handle, void* context )>;

    /** Adds a listener for one kind. Lower `order` runs first; equal orders run in subscription order.
        Orders in use: 0 GothicAPI, 100 the graphics engine. Returns an id for Unsubscribe (0 if refused). */
    uint64_t Subscribe( Kind kind, int order, const char* name, Listener listener );
    /** Removes one listener (an object that subscribed is going away before the registry). */
    void Unsubscribe( uint64_t id );
    /** Drops every listener (shutdown: the objects they call into are going away). */
    void ClearListeners();

    /** Raises an event: updates the object's slot (Destroyed makes its handle stale), then calls the listeners. */
    void Notify( Kind kind, Event event, void* object, void* context = nullptr );

    /** Returns the object's handle, creating a slot on first sight. Null for a null object. */
    Handle Track( Kind kind, void* object );
    /** The object's handle, or null if it is not tracked. Never creates a slot. */
    Handle Find( Kind kind, const void* object );
    /** The object a handle names, or null if the handle is null or stale (the object died). */
    void* Resolve( Handle handle );
    template<class T> T* Resolve( Handle handle ) { return static_cast<T*>( Resolve( handle ) ); }
    /** True if the object was removed from its world and not added again. */
    bool IsDetached( Handle handle );

    size_t LiveCount( Kind kind );

    /** Deferred destruction: `fn` runs at a FrameBoundary() at least kRetireFrames frames later, when no worker
        job or GPU frame from the frame it was queued in can still be using what it frees. Both backends keep at
        most 3 frames in flight (D3D12 kBackBufferCount, D3D11's transient pools), plus the frame being built. */
    constexpr uint64_t kRetireFrames = 4;
    void Retire( std::move_only_function<void()> fn );
    /** Call once per frame from a top-level point (nothing of ours mid-iteration). Runs the retired work that is
        due. Main thread. */
    void FrameBoundary( uint64_t frameNumber );
    /** Runs every queued retire job now (world reset, shutdown: the caller has joined workers and the GPU). */
    void FlushRetired();

    const char* KindName( Kind kind );

    /** The reader gate (phase 5). Background jobs (the shadow cascade culls) read our wrappers, the containers
        that hold them and, through them, engine objects. Instead of every teardown path joining those jobs on
        its own, the backend opens the gate when it launches them and closes it when it joins them, and every
        change that could pull data out from under them passes QuiesceReaders() first:
          - Notify() does, for every kind and event, before any listener runs, so no engine death or removal
            can reach a listener while a job is still reading;
          - GothicAPI does before it changes a container the jobs walk (leaf lists, side lists, the maps);
          - anything else a job reads that dies outside the registry (texture surfaces) does too.
        QuiesceReaders costs one atomic load while no job runs, which is almost always: the jobs run inside the
        renderer's own frame, where the engine rarely destroys anything. */
    /** The backend's join for its readers. Called by QuiesceReaders; it must end with CloseReaders(). */
    void SetReaderJoin( std::function<void()> join );
    /** Launching thread (the main thread), right after the reading jobs were enqueued. */
    void OpenReaders();
    /** Main thread, once the reading jobs have been joined. */
    void CloseReaders();
    bool ReadersOpen();
    /** Joins running readers if the gate is open. Only on the thread that opened it (a pool thread joining the
        jobs could wait for itself); anywhere else it is a no-op. */
    void QuiesceReaders();
    /** Debug check for a change made without passing the gate: logs an error (and breaks under -GFAILFAST) if
        readers are running while `what` changes. Use it next to the change itself, after QuiesceReaders. */
    void AssertNoReaders( const char* what );
}
