#pragma once
#include "GdxCore.h"

/** One definition per fix, each in Fixes\<Id>.cpp; GdxFixes.cpp lists them in ini order. */
namespace Gdx::Fixes {
    extern const FixDef VdfsLaaMessage;
    extern const FixDef FreelookSettings;
    extern const FixDef TextureCacheState;
    extern const FixDef IntegerOverflowCrash;
    extern const FixDef LowFpsNaNCheck;
    extern const FixDef ZSpyBroadcast;
    extern const FixDef NpcCleanUpModel;
    extern const FixDef HeroFloorReset;
    extern const FixDef OctreeBuild;
    extern const FixDef VdfReadAhead;
    extern const FixDef SaveWriteBuffer;
    extern const FixDef ArchiveNameLookup;
    extern const FixDef SaveObjectLookup;
    extern const FixDef PurgeCachesProgress;
    extern const FixDef ResourceCacheLock;
    extern const FixDef ProgressThrottle;
    extern const FixDef EnterWorldWait;
    extern const FixDef RemoveVobFromLeafs;
    extern const FixDef RayPolyIntersectionSSE;
    extern const FixDef ReleaseVobLightRefsOnce;
    extern const FixDef FloorCeilSSE;
    extern const FixDef UnpackQuatSSE;
    extern const FixDef WaypointLookup;
    extern const FixDef VobNameLookup;
    extern const FixDef RayCacheRemove;
    extern const FixDef AniNameLookup;
    extern const FixDef VarReferenceReset;
}
