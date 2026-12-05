#include "pch.h"
#include "SharedVisualRegistry.h"
#include "WorldObjects.h"

SharedVisualRegistry* s_SharedVisualRegistry = new SharedVisualRegistry();

SharedVisualRegistry::~SharedVisualRegistry() {
    Clear();
}

MeshVisualInfo* SharedVisualRegistry::Acquire( const void* key, bool& outNeedsFill ) {
    std::scoped_lock lock( m_mutex );
    m_TotalAcquires++;

    auto it = m_Visuals.find( key );
    if ( it != m_Visuals.end() ) {
        MeshVisualInfo* mvi = it->second;
        mvi->SharedRefs++;

        // A cancelled extraction leaves a finished-but-empty entry. Hand it out for a refill, or it
        // stays empty forever - the "visual changed" check just lands back here on the same dead object.
        outNeedsFill = mvi->GetIsReady() && !mvi->Visual;
        if ( outNeedsFill ) {
            mvi->Ready.store( false, std::memory_order_release );
        }
        return mvi;
    }

    MeshVisualInfo* mvi = new MeshVisualInfo;
    mvi->SharedKey = key;
    mvi->SharedRefs = 1;
    mvi->NodeAttachment = true;
    // Not ready until filled, or a second acquirer could draw it mid-write.
    mvi->Ready.store( false, std::memory_order_release );
    m_Visuals[key] = mvi;
    m_TotalConversions++;
    m_PeakSize = std::max( m_PeakSize, m_Visuals.size() );

    outNeedsFill = true;
    return mvi;
}

void SharedVisualRegistry::AddRef( MeshVisualInfo* mvi ) {
    std::scoped_lock lock( m_mutex );
    mvi->SharedRefs++;
}

void SharedVisualRegistry::Release( MeshVisualInfo* mvi ) {
    if ( !mvi ) {
        return;
    }

    {
        std::scoped_lock lock( m_mutex );
        if ( mvi->SharedRefs > 1 ) {
            mvi->SharedRefs--;
            return;
        }

        mvi->SharedRefs = 0;
        if ( mvi->SharedKey ) {   // null if Unregister() already dropped the mapping
            auto it = m_Visuals.find( mvi->SharedKey );
            if ( it != m_Visuals.end() && it->second == mvi ) {
                m_Visuals.erase( it );
            }
            mvi->SharedKey = nullptr;
        }
    }

    // Outside the lock: ~MeshVisualInfo waits on any in-flight extraction job for this visual.
    delete mvi;
}

void SharedVisualRegistry::Unregister( const void* key ) {
    std::scoped_lock lock( m_mutex );

    auto it = m_Visuals.find( key );
    if ( it == m_Visuals.end() ) {
        return;
    }

    it->second->SharedKey = nullptr;
    // The visual is being destroyed. Holders compare node->NodeVisual against this to notice a changed
    // attachment; left as is, a new visual allocated at the same address would pass that check and keep
    // drawing the dead visual's meshes and materials. Null never matches a node visual, so they re-extract.
    it->second->Visual = nullptr;
    m_Visuals.erase( it );
}

void SharedVisualRegistry::Clear() {
    std::vector<MeshVisualInfo*> doomed;
    {
        std::scoped_lock lock( m_mutex );
        doomed.reserve( m_Visuals.size() );
        for ( auto const& it : m_Visuals ) {
            if ( it.second->SharedRefs != 0 ) {
                Logging::Wrn( "SharedVisualRegistry: dropping attachment visual '{}' that still has {} reference(s)",
                    it.second->VisualName, it.second->SharedRefs );
            }
            it.second->SharedKey = nullptr;
            it.second->SharedRefs = 0;
            doomed.emplace_back( it.second );
        }
        m_Visuals.clear();

        if ( m_TotalAcquires ) {
            Logging::Inf( "SharedVisualRegistry: {} attachment(s) served by {} converted mesh(es), peak {} resident",
                m_TotalAcquires, m_TotalConversions, m_PeakSize );
        }
        m_TotalAcquires = 0;
        m_TotalConversions = 0;
        m_PeakSize = 0;
    }

    for ( MeshVisualInfo* mvi : doomed ) {
        delete mvi;
    }
}

size_t SharedVisualRegistry::Size() const {
    std::scoped_lock lock( m_mutex );
    return m_Visuals.size();
}
