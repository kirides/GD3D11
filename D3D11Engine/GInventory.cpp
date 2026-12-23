#include "pch.h"
#include "GInventory.h"
#include "Engine.h"
#include "GothicAPI.h"
#include "zCMaterial.h"
#include "zCModel.h"
#include "BaseGraphicsEngine.h"

GInventory::GInventory() {}

GInventory::~GInventory() {}

/** Called when a VOB got added to the BSP-Tree or the world */
void GInventory::OnAddVob( VobInfo* vob, zCWorld* world ) {
    std::unique_ptr<VobInfo>& slot = StaticVobs[world];
    // A plugin's own world can hold several vobs, an inventory world has one at a time
    if ( slot && slot->Vob != vob->Vob ) Engine::GAPI->EraseFromVobsByVisual( slot->Vob );
    slot.reset( vob );
    CurrentVobs[world] = { vob, false };
}

void GInventory::OnAddVob( SkeletalVobInfo* vob, zCWorld* world ) {
    SkeletalEntry& entry = SkeletalVobs[vob->Vob];
    entry.Info.reset( vob );
    entry.Visual = vob->Vob->GetVisual();
    entry.LastUsed = ++UseCounter;

    CurrentVobs[world] = { vob, true };
    TrimSkeletalCache();
}

SkeletalVobInfo* GInventory::FindSkeletal( zCVob* vob, zCWorld* world ) {
    auto it = SkeletalVobs.find( vob );
    // The visual check is what makes a recycled zCVob* address safe to key on.
    // A stale handle means the vob we built this for died and the address now names another one.
    if ( it == SkeletalVobs.end() || !it->second.Info || it->second.Visual != vob->GetVisual()
        || ( it->second.Info->VobHandle && !it->second.Info->IsVobAlive() ) )
        return nullptr;

    it->second.LastUsed = ++UseCounter;
    CurrentVobs[world] = { it->second.Info.get(), true };
    return it->second.Info.get();
}

SkeletalVobInfo* GInventory::GetOrCreateSkeletal( zCVob* vob ) {
    SkeletalEntry& entry = SkeletalVobs[vob];
    if ( entry.Info && entry.Visual == vob->GetVisual() && ( !entry.Info->VobHandle || entry.Info->IsVobAlive() ) ) {
        entry.LastUsed = ++UseCounter;
        return entry.Info.get();
    }

    // Pending UI item draws may still point into the info being replaced.
    if ( entry.Info ) Engine::GraphicsEngine->FlushUI2D();

    SkeletalVobInfo* vi = new SkeletalVobInfo;
    vi->VobHandle = EngineLifetime::Track( EngineLifetime::Kind::Vob, vob );
    vi->Vob = vob;
    vi->VisualInfo = Engine::GAPI->LoadzCModelData( static_cast<zCModel*>(vob->GetVisual()) );
    XMStoreFloat4x4( &vi->WorldMatrix, vob->GetWorldMatrixXM() );

    entry.Info.reset( vi );
    entry.Visual = vob->GetVisual();
    entry.LastUsed = ++UseCounter;
    TrimSkeletalCache();
    return vi;
}

/** Called when a VOB got removed from the world */
bool GInventory::OnRemovedVob( zCVob* vob, zCWorld* world ) {
    // By vob: a plugin's own world can hold more than the one its slot remembers
    auto it = CurrentVobs.find( world );
    const bool current = it != CurrentVobs.end() && it->second.Info && it->second.Info->Vob == vob;

    // The skeletal info itself stays in the cache for the next add (see FindSkeletal); only its
    // "this slot is showing an item" state goes away.
    if ( current ) CurrentVobs.erase( it );
    if ( auto slot = StaticVobs.find( world ); slot != StaticVobs.end() && slot->second && slot->second->Vob == vob )
        StaticVobs.erase( slot );
    return current;
}

/** Drops every entry built from this visual - Gothic frees it once we return */
void GInventory::OnVisualDeleted( zCVisual* visual ) {
    // Pending UI item draws hold raw mesh pointers.
    Engine::GraphicsEngine->FlushUI2D();

    for ( auto it = SkeletalVobs.begin(); it != SkeletalVobs.end(); ) {
        if ( it->second.Visual != visual ) { ++it; continue; }

        for ( auto cur = CurrentVobs.begin(); cur != CurrentVobs.end(); ) {
            cur = (cur->second.Info == it->second.Info.get()) ? CurrentVobs.erase( cur ) : std::next( cur );
        }
        it = SkeletalVobs.erase( it );
    }
}

bool GInventory::UsesSkeletalVisualInfo( const BaseVisualInfo* info ) const {
    return std::ranges::any_of( SkeletalVobs, [info]( const auto& e ) { return e.second.Info && e.second.Info->VisualInfo == info; } );
}

void GInventory::OnSkeletalVisualInfoDeleted( const BaseVisualInfo* info ) {
    bool any = false;
    for ( auto it = SkeletalVobs.begin(); it != SkeletalVobs.end(); ) {
        if ( !it->second.Info || it->second.Info->VisualInfo != info ) { ++it; continue; }
        if ( !any ) Engine::GraphicsEngine->FlushUI2D();   // pending UI item draws hold raw mesh pointers
        any = true;
        for ( auto cur = CurrentVobs.begin(); cur != CurrentVobs.end(); ) {
            cur = (cur->second.Info == it->second.Info.get()) ? CurrentVobs.erase( cur ) : std::next( cur );
        }
        it = SkeletalVobs.erase( it );
    }
}

void GInventory::OnStaticVisualInfoDeleted( const BaseVisualInfo* info ) {
    if ( !info ) return;
    bool any = false;
    for ( auto it = StaticVobs.begin(); it != StaticVobs.end(); ) {
        if ( !it->second || it->second->VisualInfo != info ) { ++it; continue; }
        if ( !any ) Engine::GraphicsEngine->FlushUI2D();   // pending UI item draws hold raw mesh pointers
        any = true;
        // The slot shows nothing until the next add: DrawInventory must not reach the freed info, and D3D12's
        // DrawVobSingle would queue its meshes into the VOB arena again (OnInventoryVisualUsed).
        for ( auto cur = CurrentVobs.begin(); cur != CurrentVobs.end(); ) {
            cur = (cur->second.Info == it->second.get()) ? CurrentVobs.erase( cur ) : std::next( cur );
        }
        it = StaticVobs.erase( it );
    }
}

void GInventory::Reset() {
    if ( !SkeletalVobs.empty() || !StaticVobs.empty() ) Engine::GraphicsEngine->FlushUI2D();
    CurrentVobs.clear();
    StaticVobs.clear();
    SkeletalVobs.clear();
}

void GInventory::TrimSkeletalCache() {
    while ( SkeletalVobs.size() > MaxCachedSkeletals ) {
        auto oldest = SkeletalVobs.end();
        for ( auto it = SkeletalVobs.begin(); it != SkeletalVobs.end(); ++it ) {
            // Never evict what a slot is currently showing - CurrentVobs borrows the pointer.
            const bool live = std::ranges::any_of( CurrentVobs,
                [&]( const auto& cur ) { return cur.second.Info == it->second.Info.get(); } );
            if ( live ) continue;

            if ( oldest == SkeletalVobs.end() || it->second.LastUsed < oldest->second.LastUsed )
                oldest = it;
        }
        if ( oldest == SkeletalVobs.end() )
            break; // Everything in there is live

        Engine::GraphicsEngine->FlushUI2D();
        Engine::GAPI->EraseFromVobsByVisual( oldest->first );   // still filed if it stands in a plugin's own world
        SkeletalVobs.erase( oldest );
    }
}

/** Draws the inventory for the given world */
void GInventory::DrawInventory( zCWorld* world, zCCamera& camera ) {
    auto it = CurrentVobs.find( world );
    if ( it == CurrentVobs.end() || !it->second.Info )
        return;

    if ( it->second.Skeletal ) {
        Engine::GraphicsEngine->DrawVobSingle( static_cast<SkeletalVobInfo*>(it->second.Info), camera );
    } else {
        Engine::GraphicsEngine->DrawVobSingle( static_cast<VobInfo*>(it->second.Info), camera );
    }
}
