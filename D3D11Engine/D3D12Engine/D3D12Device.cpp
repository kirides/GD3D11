#include "../pch.h"
#include "D3D12Device.h"
#include "D3D12TracyDebug.h"
#include "../RHI/GpuDebug.h"

#include <map>

using Microsoft::WRL::ComPtr;

namespace {

    UINT agilitySdkVersion = 0;
    const char* agilitySdkDeployPath = "GD3D11\\D3D12\\";

    UINT GetD3D12CoreSDKVersion( const std::string& dllDirectory ) {
        std::string coreDllPath = dllDirectory + "d3d12Core.dll";

        // Load your custom d3d12Core.dll temporarily to read its metadata
        HMODULE hCore = LoadLibraryExA( coreDllPath.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS );
        if ( !hCore ) {
            return 0; // File not found or failed to load
        }

        // Retrieve the exported version symbol
        auto pSDKVersion = reinterpret_cast<const UINT*>(GetProcAddress( hCore, "D3D12SDKVersion" ));
        UINT version = pSDKVersion ? *pSDKVersion : 0;

        FreeLibrary( hCore );
        return version;
    }

    std::string GetAgilitySdkPath() {
        std::string sdkPath;
        sdkPath.resize( MAX_PATH );
        sdkPath.resize( GetModuleFileNameA( nullptr, sdkPath.data(), sdkPath.size() - 1 ) );
        auto lastTerminator = sdkPath.find_last_of( '\\' );
        if ( lastTerminator != std::string::npos ) {
            sdkPath.erase( lastTerminator+1 ); // keep the \, so we can just append agilitySdkDeployPath
        }
        sdkPath.append( agilitySdkDeployPath );
        return sdkPath;
    }

    void InitAgilitySdkVersion() {
        agilitySdkVersion = GetD3D12CoreSDKVersion( GetAgilitySdkPath() );
    }

    ID3D12DeviceFactory* agilityDeviceFactory = nullptr;
    void InitAgilitySdkOnce() {
        InitAgilitySdkVersion();
        if ( agilitySdkVersion != 0 ) {

            if ( auto hD3d12 = LoadLibraryA( "d3d12.dll" ) ) {
                auto pfnD3D12GetInterface = reinterpret_cast<PFN_D3D12_GET_INTERFACE>(GetProcAddress( hD3d12, "D3D12GetInterface" ));

                if ( pfnD3D12GetInterface ) {
                    Microsoft::WRL::ComPtr<ID3D12SDKConfiguration1> sdkConfig;
                    HRESULT hr = pfnD3D12GetInterface( CLSID_D3D12SDKConfiguration, IID_PPV_ARGS( &sdkConfig ) );
                    if ( SUCCEEDED( hr ) && sdkConfig ) {
                        hr = sdkConfig->CreateDeviceFactory( agilitySdkVersion, agilitySdkDeployPath, IID_PPV_ARGS(&agilityDeviceFactory));
                        if ( !SUCCEEDED( hr ) ) {
                            Logging::Wrn( "D3D12: failed to initialize the Agility SDK (version {}, result 0x{:08X}); using the system D3D12.", agilitySdkVersion, static_cast<uint32_t>( hr ) );
                        } else {
                            Logging::Inf( "D3D12 Agility SDK {} activated from {}", agilitySdkVersion, agilitySdkDeployPath );

                            // CreateDeviceFactory only redirects devices made through the factory — the
                            // process-global runtime (and with it every exported free function) stays on
                            // the OS D3D12. That split breaks root signature serialization: we serialize
                            // through the exported D3D12SerializeVersionedRootSignature (see
                            // D3D12RootLayout.cpp — we don't link d3d12.lib), so on an OS whose runtime
                            // predates SM6.6 dynamic resources the old serializer rejects the
                            // CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED flag ("Unsupported bit-flag set (root
                            // signature flags 401)") even though the Agility device supports it.
                            // ApplyToGlobalState points the global state - hence the exports - at the
                            // loaded core. Must happen before any device is created, which it does: this
                            // runs once, from the first IsAvailable()/Init() call.
                            HRESULT applyHr = agilityDeviceFactory->ApplyToGlobalState();
                            if ( FAILED( applyHr ) ) {
                                Logging::Wrn( "D3D12: ID3D12DeviceFactory::ApplyToGlobalState failed (0x{:08X}); the exported "
                                    "root signature serializer stays on the OS runtime, which may reject SM6.6 bindless "
                                    "root signatures.", static_cast<uint32_t>( applyHr ) );
                            }
                        }
                    }
                }
            }
        } else {
            Logging::Inf( "D3D12 Agility SDK core not deployed; using the system D3D12 runtime." );
        }
    }

    // Runtime SDK version per device; the SDK version argument may not exceed it (E_INVALIDARG).
    UINT FeatureQuerySdkVersion( ID3D12Device* device ) {
        ComPtr<ID3D12DeviceConfiguration> config;
        if ( SUCCEEDED( device->QueryInterface( IID_PPV_ARGS( config.GetAddressOf() ) ) ) ) {
            const UINT runtime = config->GetDesc().SDKVersion;
            if ( runtime != 0 ) return std::min<UINT>( D3D12_SDK_VERSION, runtime );
        }
        return D3D12_SDK_VERSION;
    }

    // Called from both IsAvailable() and Init(); the SDK may only be activated once per process
    // (a second CreateDeviceFactory would leak the first factory, and ApplyToGlobalState would fail
    // once a device exists).
    void InitAgilitySdk() {
        static bool s_once = [] { InitAgilitySdkOnce(); return true; }();
        (void)s_once;
    }

    // dxgi.dll factory-creation function pointers (dynamically resolved, like the D3D11 backend).
    typedef HRESULT( WINAPI* PFN_CREATE_DXGI_FACTORY1 )( REFIID riid, void** ppFactory );
    typedef HRESULT( WINAPI* PFN_CREATE_DXGI_FACTORY2 )( UINT flags, REFIID riid, void** ppFactory );

    
    HRESULT WINAPI D3D12CreateDeviceAgilitySdk(
    _In_opt_ IUnknown* pAdapter,
    D3D_FEATURE_LEVEL MinimumFeatureLevel,
    _In_ REFIID riid, // Expected: ID3D12Device
    _COM_Outptr_opt_ void** ppDevice )
    {
        HRESULT hr = agilityDeviceFactory->CreateDevice(pAdapter, MinimumFeatureLevel, riid, ppDevice);
        if (FAILED(hr)) {
            HMODULE d3d12 = LoadLibraryA( "d3d12.dll" );
            if ( !d3d12 ) return E_FAIL;
            return reinterpret_cast<PFN_D3D12_CREATE_DEVICE>( GetProcAddress( d3d12, "D3D12CreateDevice" ) )(pAdapter, MinimumFeatureLevel, riid, ppDevice);
        }
        return hr;
    }
    
    /** Dynamically loads d3d12.dll and resolves D3D12CreateDevice. Returns nullptr if the DLL or
        the entry point is missing (i.e. the OS has no D3D12), so the caller can fall back. */
    PFN_D3D12_CREATE_DEVICE LoadD3D12CreateDevice() {
        if (agilityDeviceFactory) {
            return D3D12CreateDeviceAgilitySdk;
        }
        
        HMODULE d3d12 = LoadLibraryA( "d3d12.dll" );
        if ( !d3d12 ) return nullptr;
        return reinterpret_cast<PFN_D3D12_CREATE_DEVICE>( GetProcAddress( d3d12, "D3D12CreateDevice" ) );
    }

    /** Creates a DXGI factory via dynamically-resolved dxgi.dll exports (CreateDXGIFactory2, else
        CreateDXGIFactory1). Returns false if dxgi.dll or both entry points are unavailable. */
    bool CreateFactory( ComPtr<IDXGIFactory4>& outFactory ) {
        HMODULE dxgi = LoadLibraryA( "dxgi.dll" );
        if ( !dxgi ) return false;

        auto CreateDXGIFactory1Func = reinterpret_cast<PFN_CREATE_DXGI_FACTORY1>( GetProcAddress( dxgi, "CreateDXGIFactory1" ) );
        auto CreateDXGIFactory2Func = reinterpret_cast<PFN_CREATE_DXGI_FACTORY2>( GetProcAddress( dxgi, "CreateDXGIFactory2" ) );
        if ( !CreateDXGIFactory1Func && !CreateDXGIFactory2Func ) return false;

        UINT flags = 0;
#ifdef DEBUG_D3D11
        flags |= DXGI_CREATE_FACTORY_DEBUG;
#endif
        HRESULT hr = CreateDXGIFactory2Func
            ? CreateDXGIFactory2Func( flags, IID_PPV_ARGS( outFactory.ReleaseAndGetAddressOf() ) )
            : CreateDXGIFactory1Func( IID_PPV_ARGS( outFactory.ReleaseAndGetAddressOf() ) );
        return SUCCEEDED( hr );
    }

    // Every scene root signature in this backend sets CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED and the
    // shaders reach their material textures through SM6.6 ResourceDescriptorHeap[...], so a device
    // without tier-3 binding / SM6.6 can't run the backend at all. Reject it here rather than in the
    // middle of PSO creation, so the engine falls back to D3D11 with a readable reason.
    bool DeviceSupportsBindless( ID3D12Device* device, std::string* outReason ) {
        D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
        if ( FAILED( D3D12CheckFeature( device, D3D12_FEATURE_D3D12_OPTIONS, options ) )
            || options.ResourceBindingTier < D3D12_RESOURCE_BINDING_TIER_3 ) {
            if ( outReason ) *outReason = "the GPU does not support resource binding tier 3 (required for bindless)";
            return false;
        }

        // The query clamps HighestShaderModel down to what is supported, and fails outright
        // on a runtime that doesn't even know the 6_6 enumerant — both mean "no dynamic resources".
        D3D12_FEATURE_DATA_SHADER_MODEL shaderModel = { D3D_SHADER_MODEL_6_6 };
        if ( FAILED( D3D12CheckFeature( device, D3D12_FEATURE_SHADER_MODEL, shaderModel ) )
            || shaderModel.HighestShaderModel < D3D_SHADER_MODEL_6_6 ) {
            if ( outReason ) *outReason = "the driver does not support shader model 6.6 (required for bindless resources)";
            return false;
        }
        return true;
    }

    // SV_RenderTargetArrayIndex straight out of a vertex shader - lets the shadow cascades render
    // layered instead of once per cascade.
    bool DeviceSupportsLayeredRendering( ID3D12Device* device ) {
        D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
        return SUCCEEDED( D3D12CheckFeature( device, D3D12_FEATURE_D3D12_OPTIONS, options ) )
            && options.VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation;
    }

    bool DeviceSupportsEnhancedBarriers( ID3D12Device* device, std::string* outReason ) {
        if ( GpuDebug::CommandLineHas( "-D3D12LEGACYBARRIERS" ) ) {
            if ( outReason ) *outReason = "-D3D12LEGACYBARRIERS turns them off";
            return false;
        }
        D3D12_FEATURE_DATA_D3D12_OPTIONS12 options12 = {};
        if ( FAILED( D3D12CheckFeature( device, D3D12_FEATURE_D3D12_OPTIONS12, options12 ) )
            || !options12.EnhancedBarriersSupported ) {
            if ( outReason ) *outReason = "the driver/runtime does not report D3D12_OPTIONS12.EnhancedBarriersSupported";
            return false;
        }
        return true;
    }

    /** Returns true if the adapter supports a FL12_0 D3D12 device that can also do SM6.6 bindless
        (capability check only — the temporary device is dropped again). */
    bool AdapterSupportsD3D12( PFN_D3D12_CREATE_DEVICE createDevice, IDXGIAdapter1* adapter,
        std::string* outReason = nullptr ) {
        Microsoft::WRL::ComPtr<ID3D12Device> tempDevice;

        // Actually attempt to create a temporary device instance
        HRESULT hr = createDevice(
            adapter,
            D3D_FEATURE_LEVEL_12_0,
            __uuidof(ID3D12Device),
            IID_PPV_ARGS_Helper( &tempDevice )
        );

        if ( FAILED( hr ) ) {
            if ( outReason ) *outReason = "no Feature-Level-12_0 D3D12 device could be created";
            return false;
        }
        return DeviceSupportsBindless( tempDevice.Get(), outReason );
    }

    std::string DescriptionToNarrow( const DXGI_ADAPTER_DESC1& desc ) {
        std::wstring w( desc.Description );
        return std::string( w.begin(), w.end() );
    }

    /** Selects the best FL12_0-capable, non-software adapter. Prefers the high-performance GPU via
        IDXGIFactory6 when available, else rates candidates by VRAM + vendor (NVIDIA > AMD > Intel),
        mirroring the D3D11 backend's adapter heuristic. Fills outDescription on success, and on
        failure outReason with why the last candidate was rejected. */
    bool SelectAdapter( IDXGIFactory4* factory, PFN_D3D12_CREATE_DEVICE createDevice,
        ComPtr<IDXGIAdapter1>& outAdapter, std::string& outDescription, std::string* outReason = nullptr ) {
        ComPtr<IDXGIAdapter1> adapter;

        ComPtr<IDXGIFactory6> factory6;
        if ( SUCCEEDED( factory->QueryInterface( IID_PPV_ARGS( factory6.ReleaseAndGetAddressOf() ) ) ) ) {
            for ( UINT i = 0; factory6->EnumAdapterByGpuPreference( i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                IID_PPV_ARGS( adapter.ReleaseAndGetAddressOf() ) ) != DXGI_ERROR_NOT_FOUND; ++i ) {
                DXGI_ADAPTER_DESC1 desc;
                adapter->GetDesc1( &desc );
                if ( desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE ) continue;
                if ( AdapterSupportsD3D12( createDevice, adapter.Get(), outReason ) ) {
                    Logging::Dbg( "D3D12: adapter {} ({}) accepted by GPU preference.", i, DescriptionToNarrow( desc ) );
                    outAdapter = adapter;
                    outDescription = DescriptionToNarrow( desc );
                    if ( outReason ) outReason->clear();   // drop any earlier candidate's rejection reason
                    return true;
                }
            }
        }

        // Fallback: rate by dedicated VRAM + vendor and pick the best that supports D3D12.
        std::map<uint64_t, ComPtr<IDXGIAdapter1>> candidates;
        std::map<uint64_t, std::string> descriptions;
        for ( UINT i = 0; factory->EnumAdapters1( i, adapter.ReleaseAndGetAddressOf() ) != DXGI_ERROR_NOT_FOUND; ++i ) {
            DXGI_ADAPTER_DESC1 desc;
            adapter->GetDesc1( &desc );
            if ( desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE ) continue;
            if ( !AdapterSupportsD3D12( createDevice, adapter.Get(), outReason ) ) {
                Logging::Dbg( "D3D12: adapter {} ({}) rejected: {}.", i, DescriptionToNarrow( desc ),
                    outReason ? outReason->c_str() : "unsupported" );
                continue;
            }

            uint64_t rating = static_cast<uint64_t>( desc.DedicatedVideoMemory );
            if ( desc.VendorId == 0x10DE ) rating += 0x200000000; // NVIDIA
            else if ( desc.VendorId == 0x1002 ) rating += 0x100000000; // AMD > Intel IGPU
            Logging::Dbg( "D3D12: adapter {} ({}) rated 0x{:X}, {} MiB dedicated VRAM.", i, DescriptionToNarrow( desc ),
                rating, desc.DedicatedVideoMemory / (1024ull * 1024ull) );
            candidates.emplace( rating, adapter );
            descriptions.emplace( rating, DescriptionToNarrow( desc ) );
        }

        if ( candidates.empty() ) return false;
        outAdapter = candidates.rbegin()->second;
        outDescription = descriptions.rbegin()->second;
        if ( outReason ) outReason->clear();
        return true;
    }

} // namespace

bool D3D12Device::IsAvailable( std::string* outDescription, std::string* outReason ) {
    InitAgilitySdk();

    auto setReason = [&]( const char* r ) { if ( outReason ) *outReason = r; };

    PFN_D3D12_CREATE_DEVICE createDevice = LoadD3D12CreateDevice();
    if ( !createDevice ) {
        setReason( "d3d12.dll is not available (Windows 10 or newer with a D3D12 driver is required)" );
        return false;
    }

    ComPtr<IDXGIFactory4> factory;
    if ( !CreateFactory( factory ) ) {
        setReason( "failed to create a DXGI factory" );
        return false;
    }

    ComPtr<IDXGIAdapter1> adapter;
    std::string description;
    std::string rejectReason;
    if ( !SelectAdapter( factory.Get(), createDevice, adapter, description, &rejectReason ) ) {
        // SelectAdapter reports why the last candidate was turned down (no FL12_0 device, or no
        // SM6.6/tier-3 bindless support); fall back to a generic message when nothing was enumerated.
        if ( outReason )
            *outReason = rejectReason.empty() ? "no Feature-Level-12_0-capable GPU was found" : rejectReason;
        return false;
    }

    if ( outDescription ) *outDescription = description;
    return true;
}

bool D3D12Device::Init() {
    InitAgilitySdk();
    
    PFN_D3D12_CREATE_DEVICE createDevice = LoadD3D12CreateDevice();
    if ( !createDevice ) {
        Logging::Wrn( "D3D12Device::Init: d3d12.dll / D3D12CreateDevice unavailable." );
        return false;
    }

#ifdef DEBUG_D3D11
    constexpr bool kDebugBuild = true;
#else
    constexpr bool kDebugBuild = false;
#endif
    // -D3D12GBV: debug layer + GPU-based validation in any build (needs D3D12SDKLayers.dll).
    const bool gbv = GpuDebug::D3D12Gbv();
    const bool debugLayer = kDebugBuild || gbv || GpuDebug::CommandLineHas( "-D3D12DEBUGLAYER" );

    // Debug layer + DRED must be configured before device creation. A factory-made (Agility) device reads
    // them from the factory's configuration interfaces, not the global D3D12GetDebugInterface state.
    auto getConfig = [getDebug = PFN_D3D12_GET_DEBUG_INTERFACE( nullptr )]( REFCLSID clsid, REFIID iid, void** out ) mutable -> HRESULT {
        if ( agilityDeviceFactory ) return agilityDeviceFactory->GetConfigurationInterface( clsid, iid, out );
        if ( !getDebug ) {
            if ( HMODULE d3d12 = GetModuleHandleA( "d3d12.dll" ) )
                getDebug = reinterpret_cast<PFN_D3D12_GET_DEBUG_INTERFACE>( GetProcAddress( d3d12, "D3D12GetDebugInterface" ) );
            if ( !getDebug ) return E_NOINTERFACE;
        }
        return getDebug( iid, out );
        };

    ComPtr<ID3D12Debug> debug;
    if ( debugLayer && SUCCEEDED( getConfig( CLSID_D3D12Debug, IID_PPV_ARGS( debug.ReleaseAndGetAddressOf() ) ) ) ) {
        debug->EnableDebugLayer();
        Logging::Inf( "D3D12 debug layer enabled." );
    }

    ComPtr<ID3D12Debug1> debug1;
    if ( debugLayer && debug && SUCCEEDED( debug.As( &debug1 ) ) ) {
        debug1->SetEnableGPUBasedValidation( gbv ? TRUE : FALSE );   // REALLY expensive; only for hard crashes
        if ( gbv ) {
            // The game is a 32-bit process: full GBV (per-subresource state tracking, guarded shader patches) ran it
            // out of address space while the world loaded (E_OUTOFMEMORY, then a fail-fast inside d3d12SDKLayers).
            // Default to the lean mode; -D3D12GBVFULL keeps state tracking. The patch mode is set on the device below.
            const bool full = GpuDebug::D3D12GbvFull();
            const bool stateTracking = full || GpuDebug::D3D12GbvState();
            ComPtr<ID3D12Debug3> debug3;
            if ( !stateTracking && SUCCEEDED( debug.As( &debug3 ) ) )
                debug3->SetGPUBasedValidationFlags( D3D12_GPU_BASED_VALIDATION_FLAGS_DISABLE_STATE_TRACKING );
            Logging::Wrn( "D3D12: -D3D12GBV: GPU-based validation on ({}); expect a large slowdown.",
                full ? "full"
                : stateTracking ? "state: resource-state tracking, unguarded shader patches"
                : "lean: no resource-state tracking, unguarded shader patches; -D3D12GBVSTATE adds state tracking, -D3D12GBVFULL for full" );
        }
    } else if ( gbv ) {
        Logging::Wrn( "D3D12: -D3D12GBV requested but the debug layer is unavailable (D3D12SDKLayers.dll missing?)." );
    }

    // Auto-breadcrumbs + context are always on (DiagnoseErrors dumps them on device removal); page faults debug-only.
    ComPtr<ID3D12DeviceRemovedExtendedDataSettings1> pDredSettings;
    if ( SUCCEEDED( getConfig( CLSID_D3D12DeviceRemovedExtendedData, IID_PPV_ARGS( pDredSettings.ReleaseAndGetAddressOf() ) ) ) ) {
        pDredSettings->SetAutoBreadcrumbsEnablement( D3D12_DRED_ENABLEMENT_FORCED_ON );
        pDredSettings->SetBreadcrumbContextEnablement( D3D12_DRED_ENABLEMENT_FORCED_ON );
        if ( debugLayer ) {
            pDredSettings->SetPageFaultEnablement( D3D12_DRED_ENABLEMENT_FORCED_ON );
        }
        Logging::Inf( "D3D12: DRED auto-breadcrumbs enabled ({}).", agilityDeviceFactory ? "Agility device factory" : "global" );
    } else {
        Logging::Wrn( "D3D12: DRED settings unavailable; device-removal breadcrumbs will be empty." );
    }

    if ( !CreateFactory( m_Factory ) ) {
        Logging::Wrn( "D3D12Device::Init: failed to create the DXGI factory." );
        return false;
    }

    std::string rejectReason;
    if ( !SelectAdapter( m_Factory.Get(), createDevice, m_Adapter, m_DeviceDescription, &rejectReason ) ) {
        Logging::Wrn( "D3D12Device::Init: no usable GPU found ({}).",
            rejectReason.empty() ? "no Feature-Level-12_0-capable GPU" : rejectReason.c_str() );
        return false;
    }

    HRESULT hr = createDevice( m_Adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS( m_Device.ReleaseAndGetAddressOf() ) );
    if ( FAILED( hr ) ) {
        Logging::Wrn( "D3D12Device::Init: D3D12CreateDevice failed with code 0x{:08X}.", static_cast<uint32_t>( hr ) );
        return false;
    }
    Logging::Inf( "D3D12 device created on: {}", m_DeviceDescription );

    // Debug-layer messages otherwise only reach OutputDebugString; a CPU-side validation removal leaves DRED empty.
    ComPtr<ID3D12InfoQueue1> infoQueue;
    if ( debugLayer && FAILED( m_Device.As( &infoQueue ) ) ) {
        // An older D3D12SDKLayers.dll (or one that doesn't match the Agility core) has no ID3D12InfoQueue1; say so,
        // or a validation failure further on shows up only as a bare failed call here.
        Logging::Wrn( "D3D12: the debug layer has no ID3D12InfoQueue1; its messages go to the debugger output only "
            "(check that GD3D11\\D3D12\\d3d12SDKLayers.dll matches D3D12Core.dll)." );
    }
    if ( infoQueue ) {
        auto onMessage = []( D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY severity, D3D12_MESSAGE_ID id, LPCSTR desc, void* ) {
            if ( severity <= D3D12_MESSAGE_SEVERITY_ERROR ) {
                Logging::Err( "D3D12 debug layer (#{}): {}", static_cast<int>( id ), desc ? desc : "" );
                Logging::Flush();   // a validation error is often followed by a fail-fast that would lose the queued line
            }
            };
        DWORD cookie = 0;
        if ( FAILED( infoQueue->RegisterMessageCallback( onMessage, D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &cookie ) ) )
            Logging::Wrn( "D3D12: could not route debug-layer messages to Log.txt." );
    }

    // Lean GBV, part two: unguarded patches validate the same accesses with smaller patched shaders (they report a
    // bad access instead of also skipping it, so the GPU may still fault right after the message), and fewer
    // retained messages per command list. Patching stays lazy unless -D3D12GBVFRONTLOAD.
    // -D3D12GBVPASSES: nothing is patched by default; command lists switch it on inside the selected GPU scopes.
    const bool passes = !GpuDebug::D3D12GbvPasses().empty();
    if ( gbv && ( passes || !GpuDebug::D3D12GbvFull() ) ) {
        ComPtr<ID3D12DebugDevice1> debugDevice;
        D3D12_DEBUG_DEVICE_GPU_BASED_VALIDATION_SETTINGS gbvSettings = {};
        gbvSettings.MaxMessagesPerCommandList = passes && GpuDebug::D3D12GbvFull() ? 256 : 64;
        gbvSettings.DefaultShaderPatchMode = passes ? D3D12_GPU_BASED_VALIDATION_SHADER_PATCH_MODE_NONE
            : D3D12_GPU_BASED_VALIDATION_SHADER_PATCH_MODE_UNGUARDED_VALIDATION;
        gbvSettings.PipelineStateCreateFlags = GpuDebug::D3D12GbvFrontLoad()
            ? D3D12_GPU_BASED_VALIDATION_PIPELINE_STATE_CREATE_FLAG_FRONT_LOAD_CREATE_UNGUARDED_VALIDATION_SHADERS
            : D3D12_GPU_BASED_VALIDATION_PIPELINE_STATE_CREATE_FLAG_NONE;
        if ( FAILED( m_Device.As( &debugDevice ) )
            || FAILED( debugDevice->SetDebugParameter( D3D12_DEBUG_DEVICE_PARAMETER_GPU_BASED_VALIDATION_SETTINGS,
                &gbvSettings, sizeof( gbvSettings ) ) ) )
            Logging::Wrn( "D3D12: -D3D12GBV: could not select unguarded shader patching; GBV keeps its default mode." );
        if ( passes ) {
            std::string list;
            for ( const std::string& part : GpuDebug::D3D12GbvPasses() ) list += ( list.empty() ? "" : ", " ) + part;
            Logging::Wrn( "D3D12: -D3D12GBVPASSES: validating only GPU scopes containing: {}.", list );
        }
    }

    m_LayeredRenderingSupported = DeviceSupportsLayeredRendering( m_Device.Get() );

    D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
    if ( SUCCEEDED( D3D12CheckFeature( m_Device.Get(), D3D12_FEATURE_D3D12_OPTIONS, options ) ) ) {
        m_TypedUAVLoadAdditionalFormats = options.TypedUAVLoadAdditionalFormats != FALSE;
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS4 options4 = {};
    if ( SUCCEEDED( D3D12CheckFeature( m_Device.Get(), D3D12_FEATURE_D3D12_OPTIONS4, options4 ) ) )
        m_Native16BitShaderOps = options4.Native16BitShaderOpsSupported != FALSE;
    else
        m_Native16BitShaderOps = false;
    if ( !m_Native16BitShaderOps ) Logging::Inf( "D3D12: no native 16-bit shader ops; compiling shaders with FP32 lighting." );

    std::string barrierReason;
    m_EnhancedBarriersSupported = DeviceSupportsEnhancedBarriers( m_Device.Get(), &barrierReason );
    if ( m_EnhancedBarriersSupported ) {
        Logging::Inf( "D3D12: enhanced barriers supported." );
    } else {
        Logging::Inf( "D3D12: enhanced barriers unavailable ({}); using legacy transitions.", barrierReason );
    }

    // Direct (graphics) queue
    D3D12_COMMAND_QUEUE_DESC directDesc = {};
    directDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    directDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    hr = m_Device->CreateCommandQueue( &directDesc, IID_PPV_ARGS( m_DirectQueue.ReleaseAndGetAddressOf() ) );
    if ( FAILED( hr ) ) {
        Logging::Wrn( "D3D12Device::Init: failed to create the direct command queue (0x{:08X}).", static_cast<uint32_t>( hr ) );
        return false;
    }
    m_DirectQueue->SetName( L"DirectQueue" );

    // Copy queue (async texture / buffer uploads)
    D3D12_COMMAND_QUEUE_DESC copyDesc = {};
    copyDesc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    copyDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    hr = m_Device->CreateCommandQueue( &copyDesc, IID_PPV_ARGS( m_CopyQueue.ReleaseAndGetAddressOf() ) );
    if ( FAILED( hr ) ) {
        Logging::Wrn( "D3D12Device::Init: failed to create the copy command queue (0x{:08X}).", static_cast<uint32_t>( hr ) );
        return false;
    }
    m_CopyQueue->SetName( L"CopyQueue" );

    s_tracyD3D12Ctx = TracyD3D12Context( m_Device.Get(), m_DirectQueue.Get() );
    return true;
}

D3D12Device::~D3D12Device() {
    // The Tracy context holds the device and queue.
    if ( s_tracyD3D12Ctx ) {
        TracyD3D12Destroy( s_tracyD3D12Ctx );
        s_tracyD3D12Ctx = nullptr;
    }
}

HRESULT D3D12CheckFeature( ID3D12Device* device, D3D12_FEATURE feature, void* data, UINT size ) {
    ComPtr<ID3D12Device16> device16;
    static bool s_logged = false;
    if ( SUCCEEDED( device->QueryInterface( IID_PPV_ARGS( device16.GetAddressOf() ) ) ) ) {
        const UINT sdkVersion = FeatureQuerySdkVersion( device );
        if ( !s_logged ) { s_logged = true; Logging::Inf( "D3D12: feature queries use CheckFeatureSupport1 at SDK version {}.", sdkVersion ); }
        const HRESULT hr = device16->CheckFeatureSupport1( feature, data, size, sdkVersion );
        if ( hr != E_INVALIDARG ) return hr;
    } else if ( !s_logged ) {
        s_logged = true;
        Logging::Inf( "D3D12: runtime has no ID3D12Device16; feature queries use CheckFeatureSupport." );
    }
    return device->CheckFeatureSupport( feature, data, size );
}
