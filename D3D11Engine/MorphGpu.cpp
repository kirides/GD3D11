#include "pch.h"
#include "MorphGpu.h"
#include "MorphBlend.h"
#include "WorldObjects.h"
#include "GothicAPI.h"
#include "Engine.h"
#include "zCMorphMesh.h"

namespace MorphGpu {

    namespace {
        /** Guards the prototype cache and the frame queue. Register() is reachable from the shadow-cascade
            and point-shadow collection, which run on the worker pool. Contention is negligible - a handful
            of instances per frame, and the expensive half (building a prototype's tables) happens once per
            .MMS for the whole session. */
        std::mutex s_Mutex;

        gtl::flat_hash_map<zCMorphMeshProto*, std::unique_ptr<Prototype>> s_Prototypes;
        /** Prototypes displaced by a recycled zCMorphMeshProto address or retired as idle (see BuildPrototype and
            TakeJobs). Not freed here: the backends cache their uploaded GPU tables under the Prototype pointer and
            queued Jobs may still name it. TakeRetired hands them to the backend once no Job does. */
        std::vector<std::unique_ptr<Prototype>> s_Retired;
        size_t s_TableBytes = 0;
        uint64_t s_Tick = 0;   // bumped by TakeJobs, i.e. once per frame
        /** A prototype nobody registered for this many frames is retired: its proto has most likely been freed
            (NPC streaming in multiplayer churns head meshes), and keeping every one would grow without bound. */
        constexpr uint64_t kIdleTicks = 3600;

        void Retire( gtl::flat_hash_map<zCMorphMeshProto*, std::unique_ptr<Prototype>>::iterator it ) {
            Prototype* p = it->second.get();
            s_TableBytes -= p->Positions.size() * sizeof( float3 ) + p->Indices.size() * sizeof( uint32_t );
            s_Retired.push_back( std::move( it->second ) );
            s_Prototypes.erase( it );
        }

        void RecordIdentity( Prototype& p, zCMorphMeshProto* protoObj ) {
            p.IdRefMesh = protoObj->GetMorphRefMesh();
            p.IdRefPos = protoObj->GetMorphRefMeshVertPos();
            const int numAnis = protoObj->GetNumAnis();
            p.IdAnis.clear();
            p.IdAnis.reserve( numAnis > 0 ? numAnis : 0 );
            for ( int i = 0; i < numAnis; i++ ) {
                zCMorphMeshAni* ani = protoObj->GetAni( i );
                p.IdAnis.emplace_back( ani, ani ? ani->GetVertPosMatrix() : nullptr );
            }
        }

        bool IdentityMatches( const Prototype& p, zCMorphMeshProto* protoObj ) {
            if ( p.IdRefMesh != protoObj->GetMorphRefMesh() || p.IdRefPos != protoObj->GetMorphRefMeshVertPos() ) return false;
            const int numAnis = protoObj->GetNumAnis();
            if ( numAnis < 0 || static_cast<size_t>( numAnis ) != p.IdAnis.size() ) return false;
            for ( int i = 0; i < numAnis; i++ ) {
                zCMorphMeshAni* ani = protoObj->GetAni( i );
                if ( p.IdAnis[i].first != ani || p.IdAnis[i].second != ( ani ? ani->GetVertPosMatrix() : nullptr ) ) return false;
            }
            return true;
        }

        std::vector<Job> s_Jobs;
        std::vector<ChannelRecord> s_Channels;
        std::vector<float3> s_Poses;   // finished positions of the instances FoldPose took this frame
        std::vector<MorphBlend::ChannelState> s_Capture;   // scratch, reused (holds its capacity)

        std::atomic<bool> s_BackendAvailable{ false };

        constexpr uint32_t kNoSlot = 0xFFFFFFFFu;

        /** Builds the immutable tables for one .MMS. Reads only arrays ZENGIN writes once at load
            (morphRefMeshVertPos, every ani's vertPosMatrix/vertIndexList, the progmesh wedge lists), so it
            is safe from a worker thread - unlike the live position list, which CalcVertPositions deforms.
            Caller holds s_Mutex. */
        Prototype* BuildPrototype( zCMorphMesh* mm ) {
            zCMorphMeshProto* protoObj = mm->GetMorphProto();
            if ( !protoObj ) {
                return nullptr;
            }

            zCProgMeshProto* ref = protoObj->GetMorphRefMesh();
            zCArrayAdapt<float3>* posList = ref ? ref->GetPositionList() : nullptr;
            const int meshNumVert = posList ? posList->NumInArray : 0;

            auto it = s_Prototypes.find( protoObj );
            if ( it != s_Prototypes.end() ) {
                // ZENGIN frees .MMS prototypes (world changes, NPCs streaming out) and hands the same ADDRESS
                // back for a different one - or for the same file loaded again, whose anis then live elsewhere.
                // Identity re-check rather than trusting the pointer: a recycled entry would fold heads against
                // another head's tables, or miss every ani and freeze the face.
                Prototype* cached = it->second.get();
                if ( cached->MeshNumVert == meshNumVert && IdentityMatches( *cached, protoObj ) ) {
                    cached->LastUsed = s_Tick;
                    return cached;
                }
                Retire( it );
            }

            auto owned = std::make_unique<Prototype>();
            Prototype& p = *owned;
            RecordIdentity( p, protoObj );
            p.LastUsed = s_Tick;
            p.MeshNumVert = meshNumVert;   // also for an invalid prototype: part of its identity check
            const char* name = protoObj->GetName() && protoObj->GetName()->ToChar()
                ? protoObj->GetName()->ToChar() : "?";

            const float3* refPos = protoObj->GetMorphRefMeshVertPos();
            if ( !ref || !refPos || meshNumVert <= 0 ) {
                Logging::Wrn( "MorphGpu: {} has no usable rest mesh - folding it on the CPU.", name );
                Prototype* raw = owned.get();
                s_Prototypes.emplace( protoObj, std::move( owned ) );
                return raw;   // Valid stays false
            }

            // --- Positions: the rest base first, then every ani's vertPosMatrix ---
            // A refShape ani's own block doubles as a rest base (CalcVertPositions adds
            // refShapeAni->vertPosMatrix[i] instead of morphRefMeshVertPos[i]), which is why Register can
            // just point RestBase at it - see zCMorphMesh::GetRestPositions.
            const int numAnis = protoObj->GetNumAnis();
            size_t positionCount = static_cast<size_t>( meshNumVert );
            size_t indexCount = 0;
            for ( int i = 0; i < numAnis; i++ ) {
                zCMorphMeshAni* ani = protoObj->GetAni( i );
                if ( !ani ) continue;
                const int aniNumVert = ani->GetNumVert();
                const int numFrames = ani->GetNumFrames();
                if ( aniNumVert <= 0 || numFrames <= 0 || !ani->GetVertPosMatrix() || !ani->GetVertIndexList() ) continue;
                positionCount += static_cast<size_t>( numFrames ) * aniNumVert;
                indexCount += static_cast<size_t>( meshNumVert );
            }
            p.Positions.reserve( positionCount );
            p.Indices.reserve( indexCount );

            p.RestBase = 0;
            p.Positions.insert( p.Positions.end(), refPos, refPos + meshNumVert );

            for ( int i = 0; i < numAnis; i++ ) {
                zCMorphMeshAni* ani = protoObj->GetAni( i );
                if ( !ani ) continue;
                const int aniNumVert = ani->GetNumVert();
                const int numFrames = ani->GetNumFrames();
                const float3* vertPos = ani->GetVertPosMatrix();
                const int* vertIndexList = ani->GetVertIndexList();
                if ( aniNumVert <= 0 || numFrames <= 0 || !vertPos || !vertIndexList ) continue;

                Prototype::AniInfo info{};
                info.NumVert = aniNumVert;
                info.NumFrames = numFrames;
                info.FrameBase = static_cast<uint32_t>( p.Positions.size() );
                p.Positions.insert( p.Positions.end(), vertPos,
                    vertPos + static_cast<size_t>( numFrames ) * aniNumVert );

                // Dense inversion of the sparse vertIndexList. The CPU fold walks slots and scatters; a
                // thread-per-vertex shader has to gather, so it needs the mapping the other way round.
                info.InverseBase = static_cast<uint32_t>( p.Indices.size() );
                p.Indices.resize( p.Indices.size() + meshNumVert, kNoSlot );
                uint32_t* inverse = p.Indices.data() + info.InverseBase;
                bool duplicate = false;
                for ( int j = 0; j < aniNumVert; j++ ) {
                    const int v = vertIndexList[j];
                    if ( v < 0 || v >= meshNumVert ) continue;   // an ani wider than the mesh, as MorphBlend::Apply skips
                    if ( inverse[v] != kNoSlot ) {
                        duplicate = true;
                        break;
                    }
                    inverse[v] = static_cast<uint32_t>( j );
                }
                if ( duplicate ) {
                    // Two slots of one ani touching the same vertex means the CPU fold applies that channel
                    // TWICE to it, which a single-slot gather cannot reproduce. Not observed in shipped
                    // content; refuse the whole prototype rather than render it subtly differently.
                    Logging::Wrn( "MorphGpu: {} ani #{} has a duplicated vertIndexList entry - folding this prototype on the CPU.",
                        name, i );
                    Prototype* raw = owned.get();
                    s_Prototypes.emplace( protoObj, std::move( owned ) );
                    return raw;   // Valid stays false
                }
                p.Anis.emplace( ani, info );
            }

            // --- Per-submesh wedge -> mesh-vertex tables ---
            // The fold writes one vertex per WEDGE, in wedge order, because that is exactly the order
            // Extract3DSMeshFromVisual2 built the vertex buffer in (and morph submeshes deliberately skip
            // the optimizers, so it still holds). Several wedges share a position; each just gathers it.
            const int numSubmeshes = ref->GetNumSubmeshes();
            p.WedgeBase.resize( numSubmeshes, 0 );
            p.WedgeCount.resize( numSubmeshes, 0 );
            for ( int i = 0; i < numSubmeshes; i++ ) {
                zCSubMesh* s = ref->GetSubmesh( i );
                const int numWedges = s ? s->WedgeList.NumInArray : 0;
                p.WedgeBase[i] = static_cast<uint32_t>( p.Indices.size() );
                p.WedgeCount[i] = static_cast<uint32_t>( numWedges );
                for ( int v = 0; v < numWedges; v++ ) {
                    p.Indices.push_back( static_cast<uint32_t>( s->WedgeList.Array[v].position ) );
                }
            }

            p.Valid = !p.Positions.empty() && !p.Indices.empty();
            const size_t bytes = p.Positions.size() * sizeof( float3 ) + p.Indices.size() * sizeof( uint32_t );
            s_TableBytes += bytes;
            Logging::Inf( "MorphGpu: {} tables built - {} verts, {} anis, {} submeshes, {} KB ({} KB over {} prototypes)",
                name, meshNumVert, p.Anis.size(), numSubmeshes, ( bytes / 1024 ), ( s_TableBytes / 1024 ), ( s_Prototypes.size() + 1 ) );

            Prototype* raw = owned.get();
            s_Prototypes.emplace( protoObj, std::move( owned ) );
            return raw;
        }

        /** Appends s_Capture to s_Channels as buffer offsets into the prototype's tables. False (with a partial
            append the caller drops) if a channel is not covered by them. Caller holds s_Mutex. */
        bool ResolveChannels( const Prototype& proto ) {
            for ( const MorphBlend::ChannelState& c : s_Capture ) {
                auto it = proto.Anis.find( c.Ani );
                if ( it == proto.Anis.end() ) {
                    return false;
                }
                const Prototype::AniInfo& ani = it->second;

                // CaptureChannels resolved the frames as POINTERS into the ani's own vertPosMatrix; recover the
                // frame indices from them so the shader can index the concatenated pool. Deriving them here
                // rather than re-reading the channel keeps this consistent with whatever CaptureChannels decided
                // (notably its single-frame branch, which pins both frames to frame 0).
                const float3* aniBase = c.Ani->GetVertPosMatrix();
                if ( !aniBase || c.NumVert != ani.NumVert ) {
                    return false;
                }
                const ptrdiff_t frameA = ( c.FrameA - aniBase ) / c.NumVert;
                const ptrdiff_t frameB = ( c.FrameB - aniBase ) / c.NumVert;
                if ( frameA < 0 || frameB < 0 || frameA >= ani.NumFrames || frameB >= ani.NumFrames ) {
                    return false;
                }

                ChannelRecord& rec = s_Channels.emplace_back();
                rec.FrameA = ani.FrameBase + static_cast<uint32_t>( frameA ) * static_cast<uint32_t>( ani.NumVert );
                rec.FrameB = ani.FrameBase + static_cast<uint32_t>( frameB ) * static_cast<uint32_t>( ani.NumVert );
                rec.Inverse = ani.InverseBase;
                rec.Frac = c.Frac;
                rec.Weight = c.Weight;
                rec.Weight1M = c.Weight1M;
            }
            return true;
        }

        /** Folds s_Capture on the CPU and appends the finished positions to s_Poses. Copied right away because a
            plugin's ani is rewritten or freed as it likes. Caller holds s_Mutex. */
        bool FoldPose( zCMorphMesh* mm, const Prototype& proto ) {
            // A channel frame outside its own ani: the engine would read there too, but nothing vouches for the memory
            for ( const MorphBlend::ChannelState& c : s_Capture ) {
                const float3* first = c.Ani->GetVertPosMatrix();
                const float3* last = first + static_cast<ptrdiff_t>( std::max( c.Ani->GetNumFrames(), 1 ) - 1 ) * c.NumVert;
                if ( c.FrameA < first || c.FrameA > last || c.FrameB < first || c.FrameB > last ) {
                    return false;
                }
            }

            int restCount = 0;
            const float3* rest = mm->GetRestPositions( restCount );
            if ( !rest || restCount < proto.MeshNumVert ) {
                return false;
            }
            const size_t first = s_Poses.size();
            if ( first + proto.MeshNumVert > kMaxPosePositions ) {
                static bool logged = false;   // under s_Mutex
                if ( !logged ) {
                    logged = true;
                    Logging::Wrn( "MorphGpu: more than {} CPU-folded positions in a frame; the remaining heads keep their last pose.",
                        kMaxPosePositions );
                }
                return false;
            }
            static bool logged = false;
            if ( !logged ) {
                logged = true;
                Logging::Inf( "MorphGpu: a plugin plays its own face animations (e.g. lip sync); those heads are folded on the CPU." );
            }
            s_Poses.resize( first + proto.MeshNumVert );
            MorphBlend::Apply( s_Capture, rest, proto.MeshNumVert, s_Poses.data() + first );
            return true;
        }
    }

    void SetBackendAvailable( bool available ) {
        s_BackendAvailable.store( available, std::memory_order_release );
    }

    bool IsActive() {
        // Frozen on first query. WorldConverter picks a morph submesh's buffer USAGE from this (DEFAULT+UAV
        // for the fold vs DYNAMIC+CA_WRITE for the CPU deform), so an answer that changed mid-session would
        // leave already-converted heads with a buffer the active path cannot write.
        // A function-local static, because Extract3DSMeshFromVisual2 (and therefore this) runs on the worker
        // pool - ExtractNodeVisualAsync - so the freeze has to be race-free, not just once.
        static const bool active = []() {
            const bool a = s_BackendAvailable.load( std::memory_order_acquire )
                && Engine::GAPI->GetRendererState().RendererSettings.UseGpuMorphFold;
            Logging::Inf( "MorphGpu: GPU morph fold {} (backend {} it)",
                ( a ? "ACTIVE" : "off" ), ( s_BackendAvailable.load( std::memory_order_relaxed ) ? "supports" : "does not support" ) );
            return a;
        }();
        return active;
    }

    bool Register( zCMorphMesh* mm, MeshVisualInfo* mvi ) {
        if ( !mm || !mvi ) {
            return false;
        }
        zCProgMeshProto* morphMesh = mm->GetMorphMesh();
        if ( !morphMesh ) {
            return false;
        }

        std::scoped_lock lock( s_Mutex );

        Prototype* proto = BuildPrototype( mm );
        if ( !proto || !proto->Valid ) {
            return false;
        }

        // This instance's rest base. A refShape ani replaces morphRefMeshVertPos as the base the deltas are
        // added to, and it must therefore cover every mesh vertex - anything narrower cannot be indexed by
        // mesh vertex.
        MorphBlend::CaptureChannels( mm, s_Capture );
        const size_t channelFirst = s_Channels.size();
        uint32_t restBase = proto->RestBase;
        bool fromPose = false;
        if ( zCMorphMeshAni* shape = mm->GetRefShapeAni() ) {
            auto it = proto->Anis.find( shape );
            if ( it == proto->Anis.end() || it->second.NumVert < proto->MeshNumVert ) {
                fromPose = true;
            } else {
                restBase = it->second.FrameBase;
            }
        }
        // All channels or none: dropping a single one would silently change the fold, since every later channel
        // attenuates what the earlier ones left behind.
        if ( !fromPose && !ResolveChannels( *proto ) ) {
            s_Channels.resize( channelFirst );
            fromPose = true;
        }
        const size_t poseFirst = s_Poses.size();
        if ( fromPose ) {
            if ( !FoldPose( mm, *proto ) ) {
                return false;
            }
            restBase = static_cast<uint32_t>( poseFirst );
        }
        const uint32_t channelCount = static_cast<uint32_t>( s_Channels.size() - channelFirst );

        // One job per submesh. A submesh whose converted vertex count disagrees with its wedge count is not
        // the mesh these tables describe (nothing in the current conversion path can produce that, but the
        // fold would write the wrong vertices if it ever did) - fall back for the whole instance.
        const size_t jobFirst = s_Jobs.size();
        for ( auto& [material, meshes] : mvi->Meshes ) {
            for ( auto& mi : meshes ) {
                if ( !mi || mi->Vertices.empty() ) continue;
                const unsigned int sub = mi->MeshIndex;
                if ( sub >= proto->WedgeCount.size()
                    || proto->WedgeCount[sub] != mi->Vertices.size() ) {
                    s_Jobs.resize( jobFirst );
                    s_Channels.resize( channelFirst );
                    s_Poses.resize( poseFirst );
                    return false;
                }
                Job& job = s_Jobs.emplace_back();
                job.Mesh = mi.get();
                job.Proto = proto;
                job.RestBase = restBase;
                job.WedgeBase = proto->WedgeBase[sub];
                job.OutVertexCount = proto->WedgeCount[sub];
                job.ChannelFirst = static_cast<uint32_t>( channelFirst );
                job.ChannelCount = channelCount;
                job.FromPose = fromPose;
            }
        }

        if ( s_Jobs.size() == jobFirst ) {
            s_Channels.resize( channelFirst );   // nothing to fold (all submeshes empty) - not a failure
            s_Poses.resize( poseFirst );
        }
        // Flagged only once the instance is committed, so a rolled-back registration never costs ~MeshInfo a lock.
        for ( size_t i = jobFirst; i < s_Jobs.size(); ++i ) {
            s_Jobs[i].Mesh->MorphFoldQueued = true;
        }
        return true;
    }

    void TakeJobs( std::vector<Job>& outJobs, std::vector<ChannelRecord>& outChannels, std::vector<float3>& outPoses ) {
        std::scoped_lock lock( s_Mutex );
        ++s_Tick;
        // Idle prototypes go: their zCMorphMeshProto is most likely freed, and a later Register of a live one
        // simply rebuilds it.
        if ( ( s_Tick & 63u ) == 0u ) {
            for ( auto it = s_Prototypes.begin(); it != s_Prototypes.end(); ) {
                auto next = std::next( it );
                if ( s_Tick - it->second->LastUsed > kIdleTicks ) Retire( it );
                it = next;
            }
        }
        // Every queued mesh is alive here (Forget purged the dying ones), so clearing through the pointer is safe.
        for ( const Job& job : s_Jobs ) {
            job.Mesh->MorphFoldQueued = false;
        }
        outJobs.clear();
        outChannels.clear();
        outPoses.clear();
        s_Jobs.swap( outJobs );
        s_Channels.swap( outChannels );
        s_Poses.swap( outPoses );
    }

    void Forget( MeshInfo* mesh ) {
        std::scoped_lock lock( s_Mutex );
        // Channels and poses stay: survivors index them, and TakeJobs clears the orphans next frame.
        std::erase_if( s_Jobs, [mesh]( const Job& job ) { return job.Mesh == mesh; } );
        mesh->MorphFoldQueued = false;
    }

    size_t ResidentTableBytes() { return s_TableBytes; }

    void TakeRetired( std::vector<std::unique_ptr<Prototype>>& out ) {
        std::scoped_lock lock( s_Mutex );
        for ( auto it = s_Retired.begin(); it != s_Retired.end(); ) {
            const Prototype* p = it->get();
            if ( std::ranges::any_of( s_Jobs, [p]( const Job& job ) { return job.Proto == p; } ) ) { ++it; continue; }
            out.push_back( std::move( *it ) );
            it = s_Retired.erase( it );
        }
    }
}
