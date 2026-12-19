/*  ResourceCacheLock: serializes zCResourceManager::zCClassCache::InsertRes / TouchRes / RemoveRes.

    What: Detours hooks on the three zCClassCache list functions (G2 2.6: 0x005DE390 / 0x005DE460 / 0x005DE3F0,
    G1 1.08k: 0x005B6E40 / 0x005B6F10 / 0x005B6EA0). Each runs the original under one process-wide recursive mutex.

    Why it is safe: the originals still do all the work, unchanged; the lock only orders whole calls. It is
    recursive because InsertRes calls TouchTimeStamp -> TouchRes on the same thread. Nothing else takes this lock,
    and the functions never wait on another thread while holding it, so it cannot deadlock.

    Why it helps: the three functions edit the same unlocked doubly linked list (resListHead/Tail, prevRes/nextRes)
    of a class cache. ZenGin calls InsertRes on its resource-loader thread (LoadResource) and TouchRes on the game
    thread (zCResource::TouchTimeStamp from CacheIn on an already cached-in resource) at the same time, for
    different resources of the same class. The interleaving corrupts the list into a cycle, which later hangs
    PurgeCaches or crashes in CacheOut (seen with multithreaded texture loading).  */
#include "../Fixes.h"
#include "ResourceManager.h"

#include <mutex>

namespace Gdx::Fixes {
    namespace {
        using ListFn = void( __thiscall* )( void* cache, void* res );
        ListFn g_insertRes = nullptr, g_touchRes = nullptr, g_removeRes = nullptr;

        std::recursive_mutex g_listMutex;

        void __fastcall HookedInsertRes( void* cache, void*, void* res ) {
            std::scoped_lock lock( g_listMutex );
            g_insertRes( cache, res );
        }

        void __fastcall HookedTouchRes( void* cache, void*, void* res ) {
            std::scoped_lock lock( g_listMutex );
            g_touchRes( cache, res );
        }

        void __fastcall HookedRemoveRes( void* cache, void*, void* res ) {
            std::scoped_lock lock( g_listMutex );
            g_removeRes( cache, res );
        }

        FixResult Install( Game game ) {
            const Code* f = ResMan::Functions( game );
            g_insertRes = reinterpret_cast<ListFn>( f[ResMan::InsertRes].Address );
            g_touchRes = reinterpret_cast<ListFn>( f[ResMan::TouchRes].Address );
            g_removeRes = reinterpret_cast<ListFn>( f[ResMan::RemoveRes].Address );
            HookTransaction tx( "ResourceCacheLock" );
            tx.Attach( reinterpret_cast<void**>( &g_insertRes ), reinterpret_cast<void*>( &HookedInsertRes ), f[ResMan::InsertRes].Bytes );
            tx.Attach( reinterpret_cast<void**>( &g_touchRes ), reinterpret_cast<void*>( &HookedTouchRes ), f[ResMan::TouchRes].Bytes );
            tx.Attach( reinterpret_cast<void**>( &g_removeRes ), reinterpret_cast<void*>( &HookedRemoveRes ), f[ResMan::RemoveRes].Bytes );
            return tx.Commit();
        }
    }

    extern const FixDef ResourceCacheLock = {
        "ResourceCacheLock", "Resource manager: lock the class cache lists against the loader thread",
        true, GameG2_26 | GameG1_108k, &Install, nullptr };
}
