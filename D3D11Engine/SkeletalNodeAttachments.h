#pragma once
#include "pch.h"

struct MeshVisualInfo;

/** Visuals attached to a skeletal vob's model nodes, by node index (SkeletalVobInfo::NodeAttachments).
    Its own header so WorldObjects.h, which ~130 TUs include, doesn't instantiate the map. */
struct SkeletalNodeAttachments : gtl::flat_hash_map<int, std::vector<MeshVisualInfo*>> {};
