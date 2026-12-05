#include "pch.h"
#include "EngineLifetime.h"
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

        struct Slot {
            void* Object = nullptr;
            uint32_t Gen = 1;   // never 0, so a value-initialised handle can't match a slot
            SlotState State = SlotState::Free;
        };

        /** One kind's slots. Slot 0 is reserved (null handle). */
        struct Table {
            std::vector<Slot> Slots = std::vector<Slot>( 1 );
            std::vector<uint32_t> FreeList;
            gtl::flat_hash_map<const void*, uint32_t> ByObject;
            size_t Live = 0;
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
            if ( index == 0 || index >= t.Slots.size() ) return nullptr;
            Slot& s = t.Slots[index];
            if ( s.State == SlotState::Free || s.Gen != h.Gen ) return nullptr;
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
            Slot& s = t.Slots[it->second];
            s.State = SlotState::Live;   // added (again)
            return MakeHandle( kind, it->second, s.Gen );
        }
        uint32_t index;
        if ( !t.FreeList.empty() ) {
            index = t.FreeList.back();
            t.FreeList.pop_back();
        } else {
            index = static_cast<uint32_t>( t.Slots.size() );
            if ( index > kIndexMask ) {
                Logging::Err( "EngineLifetime: out of {} slots", KindName( kind ) );
                return {};
            }
            t.Slots.emplace_back();
        }
        Slot& s = t.Slots[index];
        s.Object = object;
        s.State = SlotState::Live;
        t.ByObject.emplace( object, index );
        ++t.Live;
        return MakeHandle( kind, index, s.Gen );
    }

    Handle Find( Kind kind, const void* object ) {
        if ( !object || !ValidKind( kind ) ) return {};
        Registry& r = R();
        std::scoped_lock lock( r.Mutex );
        const Table& t = r.Tables[static_cast<size_t>( kind )];
        const auto it = t.ByObject.find( object );
        if ( it == t.ByObject.end() ) return {};
        return MakeHandle( kind, it->second, t.Slots[it->second].Gen );
    }

    void* Resolve( Handle handle ) {
        Registry& r = R();
        std::scoped_lock lock( r.Mutex );
        const Slot* s = SlotOf( r, handle );
        return s ? s->Object : nullptr;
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
        Registry& r = R();
        Handle before;
        {
            std::scoped_lock lock( r.Mutex );
            Table& t = r.Tables[static_cast<size_t>( kind )];
            if ( const auto it = t.ByObject.find( object ); it != t.ByObject.end() ) {
                const uint32_t index = it->second;
                Slot& s = t.Slots[index];
                before = MakeHandle( kind, index, s.Gen );
                if ( event == Event::Destroyed ) {
                    // Stale before anyone hears of it: a listener that looks the object up again finds nothing.
                    t.ByObject.erase( it );
                    s.Object = nullptr;
                    s.State = SlotState::Free;
                    if ( ++s.Gen == 0 ) s.Gen = 1;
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
}
