/*  PurgeCachesProgress: zCResourceManager::PurgeCaches can no longer spin forever on a resource it cannot remove.

    What: a Detours hook on zCResourceManager::PurgeCaches (G2 2.6: 0x005DCA30, G1 1.08k: 0x005B5720). It parks the
    resource-loader thread (goToSuspend, bounded wait), sets the cacheOutLock bit on every resource in scope that
    CacheOut could not unlink, calls the original, then clears exactly the bits it set.

    Why it is safe: the original PurgeCaches still does the purge. Its per-class-cache loop already honours
    cacheOutLock and advances to nextRes (G2: 0x005DCBD1/0x005DCBD8); we only add bits, never clear one ZenGin set
    (sounds and lightmaps pin themselves with it), and clear ours again by re-walking the lists, so a resource that
    the purge freed is never dereferenced. The walk is cycle-safe; a cyclic class cache is left out of the purge.
    If the loader thread does not park within ~2 s the purge is skipped: zCResourceManager::Evict still reclaims
    over-budget caches every frame.

    Why it helps: PurgeCaches restarts from the list head after every CacheOut ("nextRes kann schon rekursiv
    beseitigt worden sein") and never checks that the head moved. CacheOut only unlinks a CACHED_IN resource
    with managedByResMan (zCClassCache::RemoveRes is wrapped in `if (managedByResMan)`); a QUEUED, CACHED_OUT or
    unmanaged one at the head pins the loop, and the loader thread it suspended never resumes. That hangs the
    game on texture quality changes, "reload textures" and similar purges.  */
#include "../Fixes.h"
#include "ResourceManager.h"

#include <algorithm>
#include <unordered_set>
#include <vector>

namespace Gdx::Fixes {
    namespace {
        using PurgeFn = void( __thiscall* )( void* mgr, uintptr_t classDef );
        PurgeFn g_purgeCaches = nullptr;

        /** Parks the loader thread the way PurgeCaches does, but bounded. */
        bool ParkResourceThread( void* mgr ) {
            ResMan::SetGoToSuspend( mgr, true );
            for ( int i = 0; i < 2000; ++i ) {
                if ( !ResMan::IsThreadRunning( mgr ) || ResMan::SuspendCount( mgr ) != 0 ) return true;
                Sleep( 1 );
            }
            Wrn( "PurgeCachesProgress: resource thread did not suspend in time" );
            return false;
        }

        /** goToSuspend must not stay set on any exit path: the loader thread would park for good. */
        struct ClearGoToSuspend {
            void* Mgr;
            ~ClearGoToSuspend() { ResMan::SetGoToSuspend( Mgr, false ); }
        };

        /** Calls fn(res) for every resource PurgeCaches(classDef) would visit; cyclic lists go to corrupted. */
        template<class F>
        void ForEachResource( void* mgr, uintptr_t classDef, std::vector<int>* corrupted, F&& fn ) {
            constexpr size_t kMaxPerCache = 1u << 20;
            const int count = ResMan::NumClassCaches( mgr );
            for ( int i = 0; i < count; ++i ) {
                char* cache = ResMan::ClassCache( mgr, i );
                if ( !cache ) break;
                if ( classDef != 0 && classDef != ResMan::ClassDefOf( cache ) ) continue;
                std::unordered_set<void*> seen;
                bool cyclic = false;
                for ( void* res = ResMan::ListHead( cache ); res; ) {
                    if ( !seen.insert( res ).second || seen.size() > kMaxPerCache ) { cyclic = true; break; }
                    void* next = ResMan::NextRes( res );
                    fn( res );
                    res = next;
                }
                if ( cyclic ) {
                    Wrn( "PurgeCachesProgress: class cache {} (\"{}\") has a corrupted resource list, left out of this purge",
                        i, ResMan::ClassName( ResMan::ClassDefOf( cache ) ) );
                    if ( corrupted ) corrupted->push_back( i );
                }
            }
        }

        void PurgeWithProgress( void* mgr, uintptr_t classDef ) {
            const bool parked = ParkResourceThread( mgr );
            ClearGoToSuspend clear{ mgr };
            if ( !parked ) {
                Wrn( "PurgeCachesProgress: purge skipped, the class cache lists can't be walked while the resource thread runs" );
                return;
            }

            std::unordered_set<void*> lockedByUs;
            std::vector<int> corrupted;
            ForEachResource( mgr, classDef, &corrupted, [&]( void* res ) {
                ResMan::StateLock lock( res );   // cacheOutLock shares its byte with cacheState
                if ( ResMan::RemovableFromClassCache( res ) || ResMan::CacheOutLock( res ) ) return;
                ResMan::SetCacheOutLock( res, true );
                lockedByUs.insert( res );
            } );

            if ( corrupted.empty() ) {
                g_purgeCaches( mgr, classDef );
            } else {   // per class, without the cyclic ones
                const int count = ResMan::NumClassCaches( mgr );
                for ( int i = 0; i < count; ++i ) {
                    char* cache = ResMan::ClassCache( mgr, i );
                    if ( !cache ) break;
                    const uintptr_t def = ResMan::ClassDefOf( cache );
                    if ( classDef != 0 && classDef != def ) continue;
                    if ( std::find( corrupted.begin(), corrupted.end(), i ) != corrupted.end() ) continue;
                    g_purgeCaches( mgr, def );
                }
            }

            // Re-walk instead of using the recorded pointers: the purge may have freed some of them
            if ( lockedByUs.empty() ) return;
            ForEachResource( mgr, classDef, nullptr, [&]( void* res ) {
                if ( !lockedByUs.contains( res ) ) return;
                ResMan::StateLock lock( res );
                ResMan::SetCacheOutLock( res, false );
            } );
        }

        void __fastcall HookedPurgeCaches( void* mgr, void*, uintptr_t classDef ) {
            PurgeWithProgress( mgr, classDef );
        }

        FixResult Install( Game game ) {
            const Code& f = ResMan::Functions( game )[ResMan::PurgeCaches];
            g_purgeCaches = reinterpret_cast<PurgeFn>( f.Address );
            HookTransaction tx( "PurgeCachesProgress" );
            tx.Attach( reinterpret_cast<void**>( &g_purgeCaches ), reinterpret_cast<void*>( &HookedPurgeCaches ), f.Bytes );
            return tx.Commit();
        }
    }

    extern const FixDef PurgeCachesProgress = {
        "PurgeCachesProgress", "Resource manager: PurgeCaches can't hang on a resource it can't remove",
        true, GameG2_26 | GameG1_108k, &Install, nullptr };
}
