#include "pch.h"
#include "EngineLifetime.h"
#include "LifetimeDebug.h"
#include <algorithm>
#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

namespace EngineLifetime {
    namespace {
        constexpr uint32_t kIndexBits = 24;
        constexpr uint32_t kIndexMask = ( 1u << kIndexBits ) - 1;
        constexpr size_t kKinds = static_cast<size_t>( Kind::Count );

        enum class SlotState : uint8_t { Free, Live, Detached };

        /** Written under the registry mutex; Object and Gen are also read lock-free by Resolve(). */
        struct Slot {
            std::atomic<void*> Object{ nullptr };
            std::atomic<uint32_t> Gen{ 1 };   // never 0, so a value-initialised handle can't match a slot
            SlotState State = SlotState::Free;
        };

        /** Slots live in fixed chunks that are never moved or freed, so Resolve() can index them without the
            lock while Track() adds more. 4096 chunks of 4096 cover the whole 24-bit index. */
        constexpr uint32_t kChunkBits = 12;
        constexpr uint32_t kChunkSize = 1u << kChunkBits;
        constexpr uint32_t kChunkCount = 1u << ( kIndexBits - kChunkBits );

        /** One kind's slots. Slot 0 is reserved (null handle). */
        struct Table {
            std::atomic<Slot*> Chunks[kChunkCount] = {};
            uint32_t Size = 1;   // slots handed out so far, slot 0 included
            std::vector<uint32_t> FreeList;
            gtl::flat_hash_map<const void*, uint32_t> ByObject;
            size_t Live = 0;

            /** Lock-free; null if the slot was never created. */
            Slot* Peek( uint32_t index ) const {
                Slot* chunk = Chunks[index >> kChunkBits].load( std::memory_order_acquire );
                return chunk ? &chunk[index & ( kChunkSize - 1 )] : nullptr;
            }
            /** Caller holds the registry mutex. Creates the chunk on first use. */
            Slot& At( uint32_t index ) {
                std::atomic<Slot*>& c = Chunks[index >> kChunkBits];
                Slot* chunk = c.load( std::memory_order_relaxed );
                if ( !chunk ) {
                    chunk = new Slot[kChunkSize];   // leaked with the registry
                    c.store( chunk, std::memory_order_release );
                }
                return chunk[index & ( kChunkSize - 1 )];
            }
        };

        struct Subscription {
            int Order;
            uint64_t Seq;
            const char* Name;
            Listener Fn;
        };
        using ListenerList = std::vector<Subscription>;

        struct Registry {
            std::mutex Mutex;
            Table Tables[kKinds];

            std::mutex SubMutex;
            uint64_t SubSeq = 0;
            // Read without a lock on every event; replaced whole on (startup-time) subscription changes.
            std::atomic<std::shared_ptr<const ListenerList>> Listeners[kKinds];

            struct Retired { uint64_t Frame; std::move_only_function<void()> Fn; };
            std::mutex RetireMutex;
            std::deque<Retired> RetireQueue;
            std::atomic<uint64_t> Frame{ 0 };
        };

        Registry& R() {
            // Leaked on purpose: engine destructors can still fire during static destruction at exit.
            static Registry* s = new Registry();
            return *s;
        }

        Handle MakeHandle( Kind kind, uint32_t index, uint32_t gen ) {
            return Handle{ index | ( static_cast<uint32_t>( kind ) << kIndexBits ), gen };
        }

        bool ValidKind( Kind kind ) { return static_cast<size_t>( kind ) < kKinds; }

        /** Caller holds the registry mutex. */
        Slot* SlotOf( Registry& r, Handle h ) {
            if ( !h ) return nullptr;
            const Kind kind = h.GetKind();
            if ( !ValidKind( kind ) ) return nullptr;
            Table& t = r.Tables[static_cast<size_t>( kind )];
            const uint32_t index = h.Index & kIndexMask;
            if ( index == 0 || index >= t.Size ) return nullptr;
            Slot& s = t.At( index );
            if ( s.State == SlotState::Free || s.Gen.load( std::memory_order_relaxed ) != h.Gen ) return nullptr;
            return &s;
        }
    }

    const char* KindName( Kind kind ) {
        switch ( kind ) {
        case Kind::Vob: return "Vob";
        case Kind::Visual: return "Visual";
        case Kind::Material: return "Material";
        case Kind::ParticleFX: return "ParticleFX";
        case Kind::QuadMark: return "QuadMark";
        case Kind::Flash: return "Flash";
        case Kind::MeshInfo: return "MeshInfo";
        case Kind::SkeletalMeshInfo: return "SkeletalMeshInfo";
        case Kind::MeshVisualInfo: return "MeshVisualInfo";
        default: return "?";
        }
    }

    uint64_t Subscribe( Kind kind, int order, const char* name, Listener listener ) {
        if ( !ValidKind( kind ) || !listener ) return 0;
        Registry& r = R();
        std::scoped_lock lock( r.SubMutex );
        auto& slot = r.Listeners[static_cast<size_t>( kind )];
        auto next = std::make_shared<ListenerList>();
        if ( auto cur = slot.load() ) *next = *cur;
        const uint64_t id = ++r.SubSeq;   // never 0
        next->push_back( Subscription{ order, id, name, std::move( listener ) } );
        std::ranges::stable_sort( *next, []( const Subscription& a, const Subscription& b ) { return a.Order < b.Order; } );
        slot.store( std::move( next ) );
        return id;
    }

    void Unsubscribe( uint64_t id ) {
        if ( !id ) return;
        Registry& r = R();
        std::scoped_lock lock( r.SubMutex );
        for ( auto& slot : r.Listeners ) {
            const auto cur = slot.load();
            if ( !cur || std::ranges::none_of( *cur, [id]( const Subscription& s ) { return s.Seq == id; } ) ) continue;
            auto next = std::make_shared<ListenerList>( *cur );
            std::erase_if( *next, [id]( const Subscription& s ) { return s.Seq == id; } );
            slot.store( std::move( next ) );
        }
    }

    void ClearListeners() {
        Registry& r = R();
        std::scoped_lock lock( r.SubMutex );
        for ( auto& l : r.Listeners ) l.store( nullptr );
    }

    Handle Track( Kind kind, void* object ) {
        if ( !object || !ValidKind( kind ) ) return {};
        Registry& r = R();
        std::scoped_lock lock( r.Mutex );
        Table& t = r.Tables[static_cast<size_t>( kind )];
        if ( const auto it = t.ByObject.find( object ); it != t.ByObject.end() ) {
            Slot& s = t.At( it->second );
            s.State = SlotState::Live;   // added (again)
            return MakeHandle( kind, it->second, s.Gen.load( std::memory_order_relaxed ) );
        }
        uint32_t index;
        if ( !t.FreeList.empty() ) {
            index = t.FreeList.back();
            t.FreeList.pop_back();
        } else {
            index = t.Size;
            if ( index > kIndexMask ) {
                Logging::Err( "EngineLifetime: out of {} slots", KindName( kind ) );
                return {};
            }
            ++t.Size;
        }
        Slot& s = t.At( index );
        // The generation was bumped when the slot was freed, so no older handle matches the new object.
        s.Object.store( object, std::memory_order_release );
        s.State = SlotState::Live;
        t.ByObject.emplace( object, index );
        ++t.Live;
        return MakeHandle( kind, index, s.Gen.load( std::memory_order_relaxed ) );
    }

    Handle Find( Kind kind, const void* object ) {
        if ( !object || !ValidKind( kind ) ) return {};
        Registry& r = R();
        std::scoped_lock lock( r.Mutex );
        const Table& t = r.Tables[static_cast<size_t>( kind )];
        const auto it = t.ByObject.find( object );
        if ( it == t.ByObject.end() ) return {};
        return MakeHandle( kind, it->second, t.Peek( it->second )->Gen.load( std::memory_order_relaxed ) );
    }

    void* Resolve( Handle handle ) {
        // Lock-free: cheap enough for per-vob checks in render loops. Notify() bumps Gen before it clears
        // Object, and Track() sets Object only on a slot whose Gen already moved on, so reading Gen on both
        // sides of Object rules out returning an object the handle never named.
        if ( !handle ) return nullptr;
        const Kind kind = handle.GetKind();
        if ( !ValidKind( kind ) ) return nullptr;
        const uint32_t index = handle.Index & kIndexMask;
        if ( index == 0 ) return nullptr;
        const Slot* s = R().Tables[static_cast<size_t>( kind )].Peek( index );
        if ( !s || s->Gen.load( std::memory_order_acquire ) != handle.Gen ) return nullptr;
        void* object = s->Object.load( std::memory_order_acquire );
        if ( s->Gen.load( std::memory_order_acquire ) != handle.Gen ) return nullptr;
        return object;
    }

    bool IsDetached( Handle handle ) {
        Registry& r = R();
        std::scoped_lock lock( r.Mutex );
        const Slot* s = SlotOf( r, handle );
        return s && s->State == SlotState::Detached;
    }

    size_t LiveCount( Kind kind ) {
        if ( !ValidKind( kind ) ) return 0;
        Registry& r = R();
        std::scoped_lock lock( r.Mutex );
        return r.Tables[static_cast<size_t>( kind )].Live;
    }

    void Notify( Kind kind, Event event, void* object, void* context ) {
        if ( !object || !ValidKind( kind ) ) return;
        // The gate: nothing a background reader can reach dies or leaves while it runs.
        QuiesceReaders();
        Registry& r = R();
        Handle before;
        {
            std::scoped_lock lock( r.Mutex );
            Table& t = r.Tables[static_cast<size_t>( kind )];
            if ( const auto it = t.ByObject.find( object ); it != t.ByObject.end() ) {
                const uint32_t index = it->second;
                Slot& s = t.At( index );
                const uint32_t gen = s.Gen.load( std::memory_order_relaxed );
                before = MakeHandle( kind, index, gen );
                if ( event == Event::Destroyed ) {
                    // Stale before anyone hears of it: a listener that looks the object up again finds nothing.
                    // Gen first, then Object - the order Resolve() relies on.
                    t.ByObject.erase( it );
                    s.Gen.store( gen + 1 == 0 ? 1 : gen + 1, std::memory_order_release );
                    s.Object.store( nullptr, std::memory_order_release );
                    s.State = SlotState::Free;
                    t.FreeList.push_back( index );
                    --t.Live;
                } else {
                    s.State = SlotState::Detached;
                }
            }
        }
        // Outside the lock: listeners re-enter the registry and the engine.
        const auto listeners = r.Listeners[static_cast<size_t>( kind )].load();
        if ( !listeners ) return;
        for ( const Subscription& sub : *listeners )
            sub.Fn( event, object, before, context );
    }

    void Retire( std::move_only_function<void()> fn ) {
        if ( !fn ) return;
        Registry& r = R();
        std::scoped_lock lock( r.RetireMutex );
        r.RetireQueue.push_back( { r.Frame.load( std::memory_order_relaxed ), std::move( fn ) } );
    }

    void FrameBoundary( uint64_t frameNumber ) {
        // No reader gate here: what is due was retired kRetireFrames ago, off every list the gate protects, so a
        // job running now cannot have found it (FlushRetired, which frees everything, does pass the gate).
        Registry& r = R();
        r.Frame.store( frameNumber, std::memory_order_relaxed );
        std::vector<std::move_only_function<void()>> due;
        {
            std::scoped_lock lock( r.RetireMutex );
            while ( !r.RetireQueue.empty() && r.RetireQueue.front().Frame + kRetireFrames <= frameNumber ) {
                due.push_back( std::move( r.RetireQueue.front().Fn ) );
                r.RetireQueue.pop_front();
            }
        }
        // Outside the lock: a job may retire more work.
        for ( auto& fn : due ) fn();
    }

    void FlushRetired() {
        QuiesceReaders();
        Registry& r = R();
        for ( ;; ) {
            std::deque<Registry::Retired> all;
            {
                std::scoped_lock lock( r.RetireMutex );
                if ( r.RetireQueue.empty() ) return;
                all.swap( r.RetireQueue );
            }
            for ( auto& e : all ) e.Fn();
        }
    }

    namespace {
        struct ReaderGate {
            std::atomic<bool> Open{ false };
            std::atomic<DWORD> Opener{ 0 };
            std::function<void()> Join;   // set at engine init, before any job runs
            bool Joining = false;         // opener thread only
        };
        ReaderGate& Gate() {
            static ReaderGate g;
            return g;
        }
    }

    void SetReaderJoin( std::function<void()> join ) { Gate().Join = std::move( join ); }

    void OpenReaders() {
        ReaderGate& g = Gate();
        g.Opener.store( GetCurrentThreadId(), std::memory_order_relaxed );
        g.Open.store( true, std::memory_order_release );
    }

    void CloseReaders() { Gate().Open.store( false, std::memory_order_release ); }

    bool ReadersOpen() { return Gate().Open.load( std::memory_order_acquire ); }

    void QuiesceReaders() {
        ReaderGate& g = Gate();
        if ( !g.Open.load( std::memory_order_acquire ) ) return;
        if ( g.Opener.load( std::memory_order_relaxed ) != GetCurrentThreadId() ) return;
        if ( g.Joining ) return;   // the join itself raised an event (a job's last reference let go)
        g.Joining = true;
        if ( g.Join ) g.Join();
        g.Joining = false;
        // Whatever the backend's join did, nothing reads any more.
        g.Open.store( false, std::memory_order_release );
    }

    void AssertNoReaders( const char* what ) {
        ReaderGate& g = Gate();
        if ( !g.Open.load( std::memory_order_acquire ) || g.Joining ) return;
        Logging::Err( "EngineLifetime: {} changed while background readers run (a path that skipped QuiesceReaders)", what );
        if ( LifetimeDebug::FailFast() ) {
            Logging::Flush();
            __debugbreak();
        }
        // Not fatal in normal play: join now so the change at least does not race on from here.
        QuiesceReaders();
    }
}
