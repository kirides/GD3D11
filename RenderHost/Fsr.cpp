// FSR 2 and 3 inside the render host, through AMD's signed FidelityFX API DLLs. FSR 1 is the renderer's own draws.
#include "../D3D11Engine/pch.h"
#include "../D3D11Engine/D3D12Engine/D3D12Rhi.h"
#include "../D3D11Engine/vendor/D3D12MemoryAllocator/include/D3D12MemAlloc.h"
#include <FidelityFX/api/include/dx12/ffx_api_dx12.h>
#include <FidelityFX/api/include/ffx_api.h>
#ifndef _WINDOWS
#define _WINDOWS   // the loader header fills in nothing without it
#endif
#include <FidelityFX/api/include/ffx_api_loader.h>
#include <FidelityFX/upscalers/include/ffx_upscale.h>
#include <cfloat>
#include <filesystem>
#include <set>
#include <unordered_map>
#include "Fsr.h"

using Microsoft::WRL::ComPtr;

namespace {
    ID3D12Device* g_FfxDevice = nullptr;
    D3D12MA::Allocator* g_FfxAllocator = nullptr;
    std::unordered_map<ID3D12Resource*, ComPtr<D3D12MA::Allocation>> g_Allocations;   // replay thread only
    ffxFunctions g_Ffx = {};

    /** As in the renderer: FFX's textures go through D3D12MA, so its statistics count them. */
    ffxReturnCode_t AllocateResource( uint32_t, D3D12_RESOURCE_STATES state, const D3D12_HEAP_PROPERTIES* heap, const D3D12_RESOURCE_DESC* desc,
        const FfxApiResourceDescription*, const D3D12_CLEAR_VALUE* clear, ID3D12Resource** out ) {
        if ( !heap || !desc || !out ) return FFX_API_RETURN_ERROR_PARAMETER;
        if ( heap->Type != D3D12_HEAP_TYPE_DEFAULT && heap->Type != D3D12_HEAP_TYPE_UPLOAD && heap->Type != D3D12_HEAP_TYPE_READBACK )
            return SUCCEEDED( g_FfxDevice->CreateCommittedResource( heap, D3D12_HEAP_FLAG_NONE, desc, state, clear, IID_PPV_ARGS( out ) ) )
                ? FFX_API_RETURN_OK : FFX_API_RETURN_ERROR_MEMORY;
        D3D12MA::ALLOCATION_DESC allocDesc = {};
        allocDesc.HeapType = heap->Type;
        if ( desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ) allocDesc.Flags = D3D12MA::ALLOCATION_FLAG_COMMITTED;
        ComPtr<D3D12MA::Allocation> allocation;
        if ( FAILED( g_FfxAllocator->CreateResource( &allocDesc, desc, state, clear, allocation.GetAddressOf(), IID_PPV_ARGS( out ) ) ) ) return FFX_API_RETURN_ERROR_MEMORY;
        g_Allocations.emplace( *out, std::move( allocation ) );
        return FFX_API_RETURN_OK;
    }
    ffxReturnCode_t FreeResource( uint32_t, ID3D12Resource* resource ) {
        if ( !resource ) return FFX_API_RETURN_OK;
        g_Allocations.erase( resource );
        resource->Release();
        return FFX_API_RETURN_OK;
    }
    ffxReturnCode_t AllocateHeap( uint32_t, const D3D12_HEAP_DESC* desc, bool, ID3D12Heap** out, uint64_t* offset ) {
        if ( !desc || !out ) return FFX_API_RETURN_ERROR_PARAMETER;
        if ( FAILED( g_FfxDevice->CreateHeap( desc, IID_PPV_ARGS( out ) ) ) ) return FFX_API_RETURN_ERROR_MEMORY;
        if ( offset ) *offset = 0;
        return FFX_API_RETURN_OK;
    }
    ffxReturnCode_t FreeHeap( uint32_t, ID3D12Heap* heap, uint64_t, uint64_t ) {
        if ( heap ) heap->Release();
        return FFX_API_RETURN_OK;
    }

    void Message( uint32_t type, const wchar_t* message ) {
        const std::string text = std::filesystem::path( message ? message : L"" ).string();
        if ( type == FFX_API_MESSAGE_TYPE_ERROR ) Logging::Err( "Render host: FidelityFX: {}", text );
        else Logging::Wrn( "Render host: FidelityFX: {}", text );
    }

}

namespace HostFfx {
    /** The loader finds amd_fidelityfx_*_dx12.dll next to itself. */
    const ffxFunctions* Load() {
        static const bool ok = [] {
            wchar_t exe[MAX_PATH] = {};
            GetModuleFileNameW( nullptr, exe, MAX_PATH );
            const std::filesystem::path path = std::filesystem::path( exe ).parent_path() / L"amd_fidelityfx_loader_dx12.dll";
            const HMODULE dll = LoadLibraryExW( path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS );
            if ( !dll ) { Logging::Wrn( "Render host: amd_fidelityfx_loader_dx12.dll was not loaded (error {}); no FSR 2/3.", GetLastError() ); return false; }
            ffxLoadFunctions( &g_Ffx, dll );
            if ( g_Ffx.CreateContext && g_Ffx.DestroyContext && g_Ffx.Query && g_Ffx.Dispatch && g_Ffx.Configure ) return true;
            Logging::Wrn( "Render host: amd_fidelityfx_loader_dx12.dll lacks the FidelityFX entry points; no FSR 2/3." );
            return false;
        }();
        return ok ? &g_Ffx : nullptr;
    }

    uint64_t FindVersion( ID3D12Device* device, uint64_t createDescType, uint32_t major ) {
        uint64_t count = 0;
        ffxQueryDescGetVersions query = {};
        query.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
        query.createDescType = createDescType;
        query.device = device;
        query.outputCount = &count;
        if ( g_Ffx.Query( nullptr, &query.header ) != FFX_API_RETURN_OK || !count ) return 0;
        std::vector<uint64_t> ids( count );
        std::vector<const char*> names( count );
        query.versionIds = ids.data();
        query.versionNames = names.data();
        if ( g_Ffx.Query( nullptr, &query.header ) != FFX_API_RETURN_OK ) return 0;
        uint64_t best = 0;
        std::array<uint32_t, 3> bestVersion = {};
        std::string all;
        for ( uint64_t i = 0; i < std::min<uint64_t>( count, ids.size() ); ++i ) {
            const std::string name = names[i] ? names[i] : "";
            all += ( all.empty() ? "" : ", " ) + name;
            std::array<uint32_t, 3> v = {};
            const size_t digit = name.find_first_of( "0123456789" );
            if ( digit == std::string::npos || sscanf_s( name.c_str() + digit, "%u.%u.%u", &v[0], &v[1], &v[2] ) < 1 ) continue;
            const bool fromDriver = ( ids[i] & 0x80000000ull ) != 0 || name.ends_with( " *" );
            if ( v[0] != major || fromDriver || ( best && v <= bestVersion ) ) continue;
            best = ids[i];
            bestVersion = v;
        }
        static std::set<uint64_t> logged;
        if ( logged.insert( createDescType ).second )
            Logging::Inf( "Render host: FidelityFX offers {} {}.", createDescType == FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE ? "upscaling" : "frame generation", all );
        return best;
    }
}

namespace {
    class FsrContextImpl final : public Rhi::FsrContext {
    public:
        ~FsrContextImpl() override { if ( m_Context ) g_Ffx.DestroyContext( &m_Context, nullptr ); }   // the game waited for the GPU before it let go
        ffxContext m_Context = nullptr;
    };

    FfxApiResource Wrap( Rhi::Resource* resource, FfxApiResourceState state ) {
        return resource ? ffxApiGetResourceDX12( D3D12Rhi::Native( resource ), state ) : FfxApiResource{};
    }

    /** Legacy, like FFX's own barriers on this texture. */
    void OutputBarrier( ID3D12GraphicsCommandList* list, ID3D12Resource* output, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after ) {
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = { output, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after };
        list->ResourceBarrier( 1, &b );
    }
}

namespace HostFsr {
    HRESULT Create( Rhi::Device* device, const Rhi::FsrContextDesc& desc, Rhi::FsrContext** out ) {
        g_FfxDevice = D3D12Rhi::NativeDevice( device );
        g_FfxAllocator = D3D12Rhi::NativeAllocator( device );
        if ( !HostFfx::Load() ) return E_NOTIMPL;
        const uint64_t version = HostFfx::FindVersion( g_FfxDevice, FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, desc.Version );
        if ( !version ) {
            Logging::Err( "Render host: the FidelityFX library has no FSR {} for this GPU.", desc.Version );
            return E_NOTIMPL;
        }

        ffxCreateBackendDX12AllocationCallbacksDesc callbacks = {};
        callbacks.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12_ALLOCATION_CALLBACKS;
        callbacks.pfnFfxResourceAllocator = &AllocateResource;
        callbacks.pfnFfxResourceDeallocator = &FreeResource;
        callbacks.pfnFfxHeapAllocator = &AllocateHeap;
        callbacks.pfnFfxHeapDeallocator = &FreeHeap;
        ffxCreateBackendDX12Desc backend = {};
        backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
        backend.header.pNext = &callbacks.header;
        backend.device = g_FfxDevice;
        ffxCreateContextDescUpscaleVersion api = {};
        api.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
        api.header.pNext = &backend.header;
        api.version = FFX_UPSCALER_VERSION;
        ffxOverrideVersion wanted = {};
        wanted.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
        wanted.header.pNext = &api.header;
        wanted.versionId = version;
        ffxCreateContextDescUpscale create = {};   // the same input as FsrDescs::Context2/Context3
        create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        create.header.pNext = &wanted.header;
        create.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE | FFX_UPSCALE_ENABLE_DEPTH_INVERTED
            | FFX_UPSCALE_ENABLE_DEPTH_INFINITE | FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION;
        create.maxRenderSize = { desc.RenderWidth, desc.RenderHeight };
        create.maxUpscaleSize = { desc.UpscaleWidth, desc.UpscaleHeight };
        create.fpMessage = &Message;

        auto context = std::make_unique<FsrContextImpl>();
        const ffxReturnCode_t err = g_Ffx.CreateContext( &context->m_Context, &create.header, nullptr );
        if ( err != FFX_API_RETURN_OK || !context->m_Context ) {
            Logging::Err( "Render host: creating the FSR {} context failed ({}).", desc.Version, static_cast<int>( err ) );
            return E_FAIL;
        }
        ffxQueryGetProviderVersion provider = {};
        provider.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        const bool known = g_Ffx.Query( &context->m_Context, &provider.header ) == FFX_API_RETURN_OK && provider.versionName;
        Logging::Inf( "Render host: FSR {} ready ({}x{} -> {}x{}).", known ? provider.versionName : std::to_string( desc.Version ).c_str(),
            desc.RenderWidth, desc.RenderHeight, desc.UpscaleWidth, desc.UpscaleHeight );
        *out = context.release();
        return S_OK;
    }

    int32_t Dispatch( Rhi::CommandList* list, Rhi::FsrContext* object, const Rhi::FsrDispatch& d ) {
        ID3D12GraphicsCommandList* native = D3D12Rhi::Native( list );
        ffxDispatchDescUpscale u = {};   // the same input as FsrDescs::Temporal
        u.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
        u.commandList = native;
        u.color = Wrap( d.Color, FFX_API_RESOURCE_STATE_COMPUTE_READ );
        u.depth = Wrap( d.Depth, FFX_API_RESOURCE_STATE_COMPUTE_READ );
        u.motionVectors = Wrap( d.Velocity, FFX_API_RESOURCE_STATE_COMPUTE_READ );
        u.reactive = Wrap( d.Reactive, FFX_API_RESOURCE_STATE_COMPUTE_READ );
        u.output = Wrap( d.Output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS );
        u.jitterOffset = { d.JitterX, d.JitterY };
        u.motionVectorScale = { static_cast<float>( d.RenderWidth ), static_cast<float>( d.RenderHeight ) };   // velocity is in UVs
        u.renderSize = { d.RenderWidth, d.RenderHeight };
        u.upscaleSize = { d.UpscaleWidth, d.UpscaleHeight };
        u.enableSharpening = d.Sharpen != 0;
        u.sharpness = d.Sharpness;
        u.frameTimeDelta = d.FrameTimeDelta;
        u.preExposure = 1.0f;
        u.reset = d.Reset != 0;
        u.cameraNear = FLT_MAX;            // inverted and infinite: "near" is at infinity, "far" the real near plane
        u.cameraFar = d.CameraFar;
        u.cameraFovAngleVertical = d.FovY;
        u.viewSpaceToMetersFactor = 0.01f; // world units are centimetres

        ID3D12Resource* output = D3D12Rhi::Native( d.Output );
        OutputBarrier( native, output, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS );
        const ffxReturnCode_t err = g_Ffx.Dispatch( &static_cast<FsrContextImpl*>( object )->m_Context, &u.header );
        OutputBarrier( native, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
        return static_cast<int32_t>( err );
    }
}
