#pragma once
#include "GdxCore.h"

/** One definition per fix, each in Fixes\<Id>.cpp; GdxFixes.cpp lists them in ini order. */
namespace Gdx::Fixes {
    extern const FixDef NpcCleanUpModel;
    extern const FixDef OctreeBuild;
    extern const FixDef VdfReadAhead;
    extern const FixDef SaveWriteBuffer;
    extern const FixDef PurgeCachesProgress;
    extern const FixDef ResourceCacheLock;
}
