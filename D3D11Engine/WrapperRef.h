#pragma once
#include "EngineLifetime.h"
#include <cstdint>

struct BaseVobInfo;
struct VobInfo;
struct SkeletalVobInfo;
struct MeshInfo;
class zCVob;

/** GothicAPI's wrappers for code that keeps them across frames (the editor's selection, hover and gizmo).

    A wrapper is freed when its vob leaves the world (through the retire queue) and all at once when a world or a
    savegame loads (GothicAPI::ResetVobs / ResetWorld / ResetVegetation, which bump GetWorldGeneration). A raw
    wrapper pointer kept across frames therefore dangles unless every holder is told in time. These refs keep what
    identifies the object instead and find the live wrapper on every use, so they need no notification at all:

    - VobWrapperRef<T>: the vob's lifetime handle and the world generation; Get() resolves the handle (a dead vob
      or a new vob at a recycled address gives null) and looks the vob up in GothicAPI's maps (a vob that left the
      world gives null). T is VobInfo, SkeletalVobInfo, or BaseVobInfo for either.
    - WorldMeshRef: a world MeshInfo, valid in the generation it was taken in (world meshes are only ever freed
      wholesale, by ResetWorld).

    Assigning reads the wrapper, so assign only pointers that are live now. Main thread only (GothicAPI's maps). */
template<class T>
class VobWrapperRef {
public:
    VobWrapperRef() = default;
    VobWrapperRef( T* info ) { Set( info ); }
    VobWrapperRef& operator=( T* info ) { Set( info ); return *this; }

    /** The live wrapper, or null once its vob is gone or a world reset freed it. */
    T* Get() const;
    operator T*() const { return Get(); }
    T* operator->() const { return Get(); }

    /** Whether this names `vob`, without resolving (also once it died: only compares addresses). */
    bool Names( const zCVob* vob ) const { return vob && m_Vob == vob; }
    void Reset() { m_Vob = nullptr; m_Handle = {}; m_Generation = 0; }

private:
    void Set( T* info );

    zCVob* m_Vob = nullptr;   // engine-ptr: managed - the map key; only followed after m_Handle resolved to it
    EngineLifetime::Handle m_Handle;
    uint32_t m_Generation = 0;
};

class WorldMeshRef {
public:
    WorldMeshRef() = default;
    WorldMeshRef( MeshInfo* mesh ) { Set( mesh ); }
    WorldMeshRef& operator=( MeshInfo* mesh ) { Set( mesh ); return *this; }

    MeshInfo* Get() const;
    operator MeshInfo*() const { return Get(); }
    MeshInfo* operator->() const { return Get(); }

    /** Address comparison only, never dereferences (for MeshInfo destruction notices). */
    bool Names( const MeshInfo* mesh ) const { return mesh && m_Mesh == mesh; }
    void Reset() { m_Mesh = nullptr; m_Generation = 0; }

private:
    void Set( MeshInfo* mesh );

    MeshInfo* m_Mesh = nullptr;   // wrapper-ptr: managed - only returned while m_Generation is current
    uint32_t m_Generation = 0;
};
