#include "pch.h"
#include "WrapperRef.h"
#include "Engine.h"
#include "GothicAPI.h"
#include "WorldObjects.h"

namespace {
    uint32_t CurrentGeneration() { return Engine::GAPI ? Engine::GAPI->GetWorldGeneration() : 0; }

    template<class T> T* Lookup( zCVob* vob );
    template<> VobInfo* Lookup<VobInfo>( zCVob* vob ) { return Engine::GAPI->GetVobByVob( vob ); }
    template<> SkeletalVobInfo* Lookup<SkeletalVobInfo>( zCVob* vob ) { return Engine::GAPI->GetSkeletalVobByVob( vob ); }
    template<> BaseVobInfo* Lookup<BaseVobInfo>( zCVob* vob ) {
        if ( VobInfo* v = Engine::GAPI->GetVobByVob( vob ) ) return v;
        return Engine::GAPI->GetSkeletalVobByVob( vob );
    }
}

template<class T>
void VobWrapperRef<T>::Set( T* info ) {
    if ( !info || !info->Vob || !Engine::GAPI ) { Reset(); return; }
    m_Vob = info->Vob;
    m_Handle = info->VobHandle;
    m_Generation = CurrentGeneration();
}

template<class T>
T* VobWrapperRef<T>::Get() const {
    if ( !m_Vob || !Engine::GAPI || m_Generation != CurrentGeneration() ) return nullptr;
    // A wrapper created without Track has no handle (a bug -GLIFETIMECHECK reports); the generation and the map
    // still keep it from dangling, only a recycled address within one world could pass.
    if ( m_Handle && EngineLifetime::Resolve( m_Handle ) != m_Vob ) return nullptr;
    return Lookup<T>( m_Vob );
}

template class VobWrapperRef<BaseVobInfo>;
template class VobWrapperRef<VobInfo>;
template class VobWrapperRef<SkeletalVobInfo>;

void WorldMeshRef::Set( MeshInfo* mesh ) {
    m_Mesh = mesh;
    m_Generation = mesh ? CurrentGeneration() : 0;
}

MeshInfo* WorldMeshRef::Get() const {
    return m_Mesh && m_Generation == CurrentGeneration() ? m_Mesh : nullptr;
}
