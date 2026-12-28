#include "../pch.h"
#include "D3D12ShaderBackend.h"
#include <dxcapi.h>
#include <d3d12shader.h>
#include <d3dcompiler.h>   // D3DCreateBlob, for handing a cached DXIL blob back as an ID3DBlob
#include <wrl/client.h>
#include <fstream>
#include <iterator>
#include <vector>
#include <atomic>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include "../Logger.h"
#include "../Engine.h"
#include "../GothicAPI.h"
#include "../zFILE_VDFS.h"
#include "../ShaderCacheHash.h"
#include "../SqliteBlobStore.h"
#include "../ByteCursor.h"
#include "../RHI/GpuDebug.h"
#include "../RHI/ShaderNames.h"
#include <mutex>
#include <thread>
#include <condition_variable>
#include <memory>
#include <system_error>
#include <chrono>
#include <unordered_map>
#include <unordered_set>

using Microsoft::WRL::ComPtr;

namespace {
    const char* kShaderDirRel = "\\system\\GD3D11\\shaders\\D3D12\\";

    // Well-known DXC class IDs (same values as dxcapi.h's CLSID_DxcCompiler / CLSID_DxcUtils), kept as
    // our own locals so this TU never needs dxcompiler.lib linked just to provide the GUIDs' storage —
    // everything DXC-related is resolved dynamically via LoadLibrary/GetProcAddress below.
    const GUID kClsidDxcCompiler = { 0x73e22d93, 0xe6ce, 0x47f3, { 0xb5, 0xbf, 0xf0, 0x66, 0x4f, 0x39, 0xc1, 0xb0 } };
    const GUID kClsidDxcUtils    = { 0x6245d6af, 0x66e0, 0x48fd, { 0x80, 0xb4, 0x4d, 0x27, 0x17, 0x96, 0x74, 0x8c } };

    typedef HRESULT( __stdcall* PFN_DXC_CREATE_INSTANCE )( REFCLSID rclsid, REFIID riid, LPVOID* ppv );

    // dxcompiler.dll loads dxil.dll internally to sign/validate DXIL, and without it compiled shaders only
    // load in developer mode — better to fall back cleanly here than fail obscurely at first Compile().
    // SPIR-V needs no signing, so Vulkan never loads it.
    bool EnsureDxilLoaded() {
        static const bool s_loaded = [] {
            if ( LoadLibraryA( "dxil.dll" ) ) return true;
            Logging::Err( "D3D12: dxil.dll not found; DXIL shaders would fail validation outside "
                "developer mode. D3D12 shader compilation is unavailable." );
            return false;
        }();
        return s_loaded;
    }

    // Resolves DxcCreateInstance from dxcompiler.dll at runtime instead of linking dxcompiler.lib, so
    // the DLL is a soft dependency like d3d12.dll/dxgi.dll (see D3D12Device.cpp) rather than a hard one
    // shipped on systems that never touch D3D12 or Vulkan.
    PFN_DXC_CREATE_INSTANCE ResolveDxcCompiler() {
        static const PFN_DXC_CREATE_INSTANCE s_pfn = []() -> PFN_DXC_CREATE_INSTANCE {
            HMODULE hDxCompiler = LoadLibraryA( "dxcompiler.dll" );
            if ( !hDxCompiler ) {
                Logging::Err( "DXC: dxcompiler.dll not found. Runtime shader compilation is unavailable." );
                return nullptr;
            }
            auto pfn = reinterpret_cast<PFN_DXC_CREATE_INSTANCE>( GetProcAddress( hDxCompiler, "DxcCreateInstance" ) );
            if ( !pfn ) {
                Logging::Err( "DXC: dxcompiler.dll is missing the DxcCreateInstance export. Runtime shader compilation is unavailable." );
            }
            return pfn;
        }();
        return s_pfn;
    }

    // dxil.dll first, so dxcompiler.dll resolves it by name to the already-loaded module.
    PFN_DXC_CREATE_INSTANCE ResolveDxcCreateInstance( ShaderIL il = ShaderIL::DXIL ) {
        if ( il == ShaderIL::DXIL && !EnsureDxilLoaded() ) return nullptr;
        return ResolveDxcCompiler();
    }

    uint32_t g_NativeHeapStride = 0;   // SPIR-V only: Rhi::Caps::NativeDescriptorHeapStride
    wchar_t g_NativeHeapStrideArg[16] = {};

    // Vulkan lowering of the D3D12 binding model (VULKAN_IMPLEMENTATION_PLAN.md 5.3/5.7): space-0 registers
    // shift into disjoint set-0 ranges. ResourceDescriptorHeap becomes set 1 binding 0 (emulated heap), or the
    // VK_EXT_descriptor_heap resource heap with a fixed slot stride. Keep in sync with tools/validate_spirv.py.
    void AppendSpirvArguments( std::vector<LPCWSTR>& arguments ) {
        static const LPCWSTR kArgs[] = {
            L"-spirv", L"-fspv-target-env=vulkan1.3", L"-fvk-use-dx-layout",
            L"-fspv-use-unknown-image-format", L"-fvk-support-nonzero-base-instance",
            L"-fvk-support-nonzero-base-vertex",
            L"-fvk-b-shift", L"0", L"0", L"-fvk-t-shift", L"16", L"0",
            L"-fvk-u-shift", L"32", L"0", L"-fvk-s-shift", L"48", L"0",
        };
        arguments.insert( arguments.end(), std::begin( kArgs ), std::end( kArgs ) );
        if ( g_NativeHeapStride ) {
            arguments.insert( arguments.end(), { L"-fspv-use-descriptor-heap", L"-fvk-resource-heap-stride", g_NativeHeapStrideArg } );
        } else {
            arguments.insert( arguments.end(), { L"-fvk-bind-resource-heap", L"0", L"1" } );
        }
    }

    std::wstring ToWideString( LPCSTR str ) {
        if ( !str ) return L"";
        int size_needed = MultiByteToWideChar( CP_UTF8, 0, str, -1, NULL, 0 );
        std::wstring wstr( size_needed, 0 );
        MultiByteToWideChar( CP_UTF8, 0, str, -1, &wstr[0], size_needed );
        // Trim internal null-terminator sizing artifacts from MultiByteToWideChar
        if ( !wstr.empty() && wstr.back() == L'\0' ) {
            wstr.pop_back();
        }
        return wstr;
    }

    std::string FromWideString( LPCWSTR wstr ) {
        if ( !wstr ) return "";
        int size_needed = WideCharToMultiByte( CP_UTF8, 0, wstr, -1, NULL, 0, NULL, NULL );
        std::string str( size_needed, 0 );
        WideCharToMultiByte( CP_UTF8, 0, wstr, -1, &str[0], size_needed, NULL, NULL );
        if ( !str.empty() && str.back() == '\0' ) {
            str.pop_back();
        }
        return str;
    }

    // #includes can't be in the cache key directly (they aren't known until DXC asks for them); the
    // include handler records each resolved file + its hash instead, and a lookup re-hashes them,
    // staying correct transitively for free. Editing a shader orphans its old entries; deleting the
    // shadercache directory is always safe.
    using ShaderDeps = std::vector<std::pair<std::string, uint64_t>>;

    // Bump when the DXC argument list in CompileSource changes in a way that alters codegen.
    constexpr uint32_t kDxilCacheArgsRevision = 1;
    constexpr uint32_t kSpirvCacheArgsRevision = 2;
    constexpr uint32_t kDxilCacheFormatVersion = 1;

    std::atomic<int> g_CacheHits{ 0 };   // atomic: the precompile workers count too
    std::atomic<int> g_CacheMisses{ 0 };

    // GD_SHADER_ID -> "File.hlsl:Entry", for the heap-check reports.
    bool g_HeapCheck = false;
    bool g_MipFeedback = false;
    bool g_RayQuery = false;   // device traces inline rays (SetRayQuery)
    bool g_SceneColor11 = false;   // scene colour is R11G11B10_FLOAT: the gradient passes dither (SetSceneColorR11G11B10)
    bool g_Native16Bit = true;   // false on Polaris-class GPUs (DXIL) and without shaderFloat16 (SPIR-V: Pascal)
    bool g_PushLayouts = true;   // SPIR-V only: Rhi::Caps::PushLayouts
    bool g_HeapConstantBuffers = true;   // SPIR-V only: Rhi::Caps::HeapConstantBuffers
    std::mutex g_ShaderIdMutex;
    std::unordered_map<uint32_t, std::string> g_ShaderIds;

    uint32_t RegisterShaderId( const std::string& name ) {
        uint32_t h = 2166136261u;
        for ( char c : name ) h = ( h ^ static_cast<uint8_t>( c ) ) * 16777619u;
        std::lock_guard<std::mutex> lock( g_ShaderIdMutex );
        g_ShaderIds.emplace( h, name );
        return h;
    }

    // -VKAFTERMATH: SPIR-V as compiled, with debug info, for Nsight's crash-dump shader search path.
    void DumpSpirv( const std::string& name, ID3DBlob* code ) {
        const std::string dir = Engine::GAPI->GetStartDirectory() + R"(\system\GD3D11\shader_dump)";
        CreateDirectoryA( dir.c_str(), nullptr );
        std::string file = name;
        for ( char& c : file ) if ( c == ':' || c == '/' || c == '\\' ) c = '_';
        const uint64_t hash = ShaderCacheHash::HashBytes( code->GetBufferPointer(), code->GetBufferSize() );
        char suffix[24];
        snprintf( suffix, sizeof( suffix ), "_%016llX.spv", static_cast<unsigned long long>( hash ) );
        std::ofstream out( dir + "\\" + file + suffix, std::ios::binary );
        out.write( static_cast<const char*>( code->GetBufferPointer() ), static_cast<std::streamsize>( code->GetBufferSize() ) );
    }

    using ShaderCacheHash::HashBytes;
    using ShaderCacheHash::HashString;

    uint64_t HashFileContents( const std::string& path ) {
        std::ifstream in( path, std::ios::binary );
        if ( !in ) return 0;
        std::string data;
        data.assign( std::istreambuf_iterator<char>( in ), std::istreambuf_iterator<char>() );
        if ( data.empty() ) return 0;
        const uint64_t h = HashBytes( data.data(), data.size() );
        return h ? h : 1;
    }

    uint64_t HashLoadedModule( const char* moduleName ) {
        HMODULE module = GetModuleHandleA( moduleName );
        char path[MAX_PATH] = {};
        if ( !module || !GetModuleFileNameA( module, path, MAX_PATH ) ) return 0;
        return HashFileContents( path );
    }

    // Deliberately not the GPU adapter/driver identity: DXIL/SPIR-V is portable IR produced by these
    // DLLs alone; the driver JITs it to native ISA later using its own separate, self-invalidating cache.
    uint64_t DxcVersionHash( ShaderIL il ) {
        static const uint64_t s_dxilHash = [] () -> uint64_t {
            if ( !ResolveDxcCreateInstance( ShaderIL::DXIL ) ) return 0;   // ensures dxcompiler.dll + dxil.dll are loaded
            const uint64_t hCompilerFile = HashLoadedModule( "dxcompiler.dll" );
            const uint64_t hDxilFile = HashLoadedModule( "dxil.dll" );
            if ( hCompilerFile == 0 || hDxilFile == 0 ) return 0;

            uint64_t h = HashBytes( &hCompilerFile, sizeof( hCompilerFile ) );
            h = HashBytes( &hDxilFile, sizeof( hDxilFile ), h );
            return h ? h : 1;   // never 0 on success — 0 is the "unavailable" sentinel
        }( );
        static const uint64_t s_spirvHash = [] () -> uint64_t {
            if ( !ResolveDxcCreateInstance( ShaderIL::SPIRV ) ) return 0;
            const uint64_t hCompilerFile = HashLoadedModule( "dxcompiler.dll" );
            if ( hCompilerFile == 0 ) return 0;
            const uint64_t h = HashBytes( &hCompilerFile, sizeof( hCompilerFile ) );
            return h ? h : 1;
        }( );
        return il == ShaderIL::SPIRV ? s_spirvHash : s_dxilHash;
    }

    uint64_t ComputeCacheKey( const std::string& fileName, const std::string& source, const char* entryPoint,
        const char* target, const D3D_SHADER_MACRO* defines, ShaderIL il ) {
        uint64_t h = HashString( fileName.c_str() );
        h = HashBytes( source.data(), source.size(), h );
        h = HashString( entryPoint, h );
        h = HashString( target, h );
        if ( defines ) {
            for ( const D3D_SHADER_MACRO* m = defines; m->Name != nullptr; ++m ) {
                h = HashString( m->Name, h );
                h = HashString( m->Definition ? m->Definition : "", h );
            }
        }
        // DXIL keys hash exactly what they did before SPIR-V existed, so existing caches stay valid.
        const uint32_t argsRev = il == ShaderIL::SPIRV ? kSpirvCacheArgsRevision : kDxilCacheArgsRevision;
        h = HashBytes( &argsRev, sizeof( argsRev ), h );
        if ( il == ShaderIL::SPIRV ) h = HashString( "spirv", h );
#ifdef DEBUG_D3D11
        h = HashString( "dbg", h );   // the debug build compiles -Od -Zi; never share those blobs with release
#else
        h = HashString( "rel", h );
#endif
        const uint64_t dxc = DxcVersionHash( il );
        return HashBytes( &dxc, sizeof( dxc ), h );
    }

    SqliteBlobStore& GetCacheStore( ShaderIL il ) {
        // Magic-statics: constructed once, on whichever thread compiles the first shader of that IL.
        if ( il == ShaderIL::SPIRV ) {
            static SqliteBlobStore s_spirvStore( Engine::GAPI->GetStartDirectory() + R"(\system\GD3D11\cache\vulkan_shaders.db)" );
            return s_spirvStore;
        }
        static SqliteBlobStore s_store( Engine::GAPI->GetStartDirectory() + R"(\system\GD3D11\cache\d3d12_shaders.db)" );
        return s_store;
    }

    /** Reads the entry, re-hashes every recorded #include and, if they all still match, hands back the
        stored DXIL/SPIR-V. Any inconsistency (including a truncated/corrupt record) is just a miss. */
    bool TryLoadCachedBlob( SqliteBlobStore& store, uint64_t key, ID3DBlob** ppCode ) {
        std::vector<uint8_t> blob;
        if ( !store.TryGet( key, blob ) || blob.size() < 4 ) return false;
        if ( memcmp( blob.data(), "GDXC", 4 ) != 0 ) return false;

        ByteCursor::Reader in( blob.data() + 4, blob.size() - 4 );
        uint32_t version = 0;
        uint64_t storedKey = 0;
        uint32_t depCount = 0;
        if ( !in.ReadPod( version ) || version != kDxilCacheFormatVersion ) return false;
        if ( !in.ReadPod( storedKey ) || storedKey != key ) return false;
        if ( !in.ReadPod( depCount ) || depCount > 256 ) return false;

        for ( uint32_t i = 0; i < depCount; ++i ) {
            uint32_t nameLen = 0;
            uint64_t storedHash = 0;
            if ( !in.ReadPod( nameLen ) || nameLen == 0 || nameLen > 512 ) return false;
            std::string name;
            if ( !in.ReadString( name, nameLen ) ) return false;
            if ( !in.ReadPod( storedHash ) ) return false;

            std::string depSource;
            if ( !D3D12ShaderBackend::LoadShaderSource( name, depSource ) ) return false;   // include vanished
            if ( HashBytes( depSource.data(), depSource.size() ) != storedHash ) return false;   // include edited
        }

        uint32_t blobSize = 0;
        if ( !in.ReadPod( blobSize ) || blobSize == 0 || blobSize > ( 64u << 20 ) || blobSize > in.Remaining() ) return false;

        ComPtr<ID3DBlob> code;
        if ( FAILED( D3DCreateBlob( blobSize, code.GetAddressOf() ) ) ) return false;
        if ( !in.ReadBytes( code->GetBufferPointer(), blobSize ) ) return false;
        *ppCode = code.Detach();
        return true;
    }

    /** Best-effort store (a missing cache only costs time). */
    void StoreCachedBlob( SqliteBlobStore& store, uint64_t key, const ShaderDeps& deps, ID3DBlob* code ) {
        if ( !code || code->GetBufferSize() == 0 || deps.size() > 256 ) return;

        std::vector<uint8_t> blob;
        blob.reserve( 32 + code->GetBufferSize() );
        ByteCursor::AppendBytes( blob, "GDXC", 4 );
        ByteCursor::AppendPod( blob, kDxilCacheFormatVersion );
        ByteCursor::AppendPod( blob, key );
        ByteCursor::AppendPod( blob, static_cast<uint32_t>( deps.size() ) );
        for ( const auto& [name, hash] : deps ) {
            ByteCursor::AppendPod( blob, static_cast<uint32_t>( name.size() ) );
            ByteCursor::AppendString( blob, name );
            ByteCursor::AppendPod( blob, hash );
        }
        ByteCursor::AppendPod( blob, static_cast<uint32_t>( code->GetBufferSize() ) );
        ByteCursor::AppendBytes( blob, code->GetBufferPointer(), code->GetBufferSize() );

        store.Put( key, blob.data(), blob.size() );
    }

    // Resolves #include directives inside D3D12 HLSL sources through the same VDFS+physical-fallback
    // lookup as the top-level shader file (D3D12ShaderBackend::LoadShaderSource), so shared includes like
    // Shaders/D3D12/include/PBRLighting.hlsl are found whether shaders are loose files or VDFS-packed.
    // Also records what it resolved (name + content hash) for the DXIL cache entry.
    class ShaderIncludeHandler : public IDxcIncludeHandler {
    public:
        explicit ShaderIncludeHandler( IDxcUtils* utils ) : m_Utils( utils ) {}

        const ShaderDeps& Dependencies() const { return m_Deps; }

        HRESULT STDMETHODCALLTYPE LoadSource( LPCWSTR pFilename, IDxcBlob** ppIncludeSource ) override {
            std::string filename = FromWideString( pFilename );
            while ( filename.rfind( "./", 0 ) == 0 || filename.rfind( ".\\", 0 ) == 0 ) {
                filename.erase( 0, 2 );
            }
            std::string source;
            if ( !D3D12ShaderBackend::LoadShaderSource( filename, source ) ) {
                return 0x80070002L; // HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) — signals "not found" to DXC
            }
            // DXC re-asks for the same header once per #include site; record it only once.
            const uint64_t hash = HashBytes( source.data(), source.size() );
            if ( std::none_of( m_Deps.begin(), m_Deps.end(),
                [&]( const auto& d ) { return d.first == filename; } ) ) {
                m_Deps.emplace_back( filename, hash );
            }
            ComPtr<IDxcBlobEncoding> blob;
            HRESULT hr = m_Utils->CreateBlob( source.data(), static_cast<UINT32>( source.size() ), DXC_CP_ACP, blob.GetAddressOf() );
            if ( FAILED( hr ) ) return hr;
            *ppIncludeSource = blob.Detach();
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE QueryInterface( REFIID riid, void** ppvObject ) override {
            if ( riid == __uuidof(IDxcIncludeHandler) || riid == __uuidof(IUnknown) ) {
                *ppvObject = static_cast<IDxcIncludeHandler*>( this );
                AddRef();
                return S_OK;
            }
            *ppvObject = nullptr;
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>( ++m_RefCount ); }
        ULONG STDMETHODCALLTYPE Release() override {
            ULONG r = static_cast<ULONG>( --m_RefCount );
            if ( r == 0 ) delete this;
            return r;
        }

    private:
        ComPtr<IDxcUtils> m_Utils;
        std::atomic<LONG> m_RefCount{ 1 };
        ShaderDeps m_Deps;   // every #include this compile resolved, for the DXIL cache entry
    };

    // Runtime DXC compilation of an in-memory HLSL source block into a DXIL or SPIR-V ID3DBlob (SM6+).
    // On success `outDeps` (when given) receives every #include the compile resolved, for the shader cache.
    bool CompileSource(
        LPCVOID pSrcData,
        SIZE_T SrcDataSize,
        LPCSTR pSourceName,
        const D3D_SHADER_MACRO* pDefines,
        LPCSTR pEntrypoint,
        LPCSTR pTarget,
        ID3DBlob** ppCode,
        ShaderDeps* outDeps = nullptr,
        ShaderIL il = ShaderIL::DXIL )
    {
        // 1. Resolve dxcompiler.dll (+ dxil.dll for DXIL) dynamically and initialize the DXC compiler instances
        PFN_DXC_CREATE_INSTANCE dxcCreateInstance = ResolveDxcCreateInstance( il );
        if ( !dxcCreateInstance ) {
            return false; // already logged by ResolveDxcCreateInstance
        }

        ComPtr<IDxcCompiler3> compiler;
        ComPtr<IDxcUtils> dxcUtils;

        if ( FAILED( dxcCreateInstance( kClsidDxcCompiler, IID_PPV_ARGS( compiler.GetAddressOf() ) ) ) ||
            FAILED( dxcCreateInstance( kClsidDxcUtils, IID_PPV_ARGS( dxcUtils.GetAddressOf() ) ) ) ) {
            Logging::Err( "D3D12: failed to create the DXC compiler instances." );
            return false;
        }

        // 2. Wrap the source memory block into a DXC Buffer
        DxcBuffer sourceBuffer;
        sourceBuffer.Ptr = pSrcData;
        sourceBuffer.Size = SrcDataSize;
        sourceBuffer.Encoding = DXC_CP_ACP; // Standard ANSI/UTF-8 codepage

        // 3. Build up the DXC CLI argument array
        std::vector<LPCWSTR> arguments;

        // Source filename (for debug/error tracking symbols)
        std::wstring wSourceName = ToWideString( pSourceName ? pSourceName : "ShaderSource" );
        arguments.push_back( wSourceName.c_str() );

        // Entrypoint function name (e.g., -E main)
        std::wstring wEntrypoint = ToWideString( pEntrypoint ? pEntrypoint : "main" );
        arguments.push_back( L"-E" );
        arguments.push_back( wEntrypoint.c_str() );

        // Target Profile / Shader Model (e.g., -T vs_6_0, ps_6_6)
        std::wstring wTarget = ToWideString( pTarget );
        arguments.push_back( L"-T" );
        arguments.push_back( wTarget.c_str() );

        // Handle Debug Configuration Flags
#ifdef DEBUG_D3D11
        arguments.push_back( DXC_ARG_DEBUG );                 // -Zi (Enable debug information)
        // SPIR-V at -Od keeps heap ConstantBuffer<T> locals, which fail validation; -O1 still legalizes them.
        arguments.push_back( il == ShaderIL::SPIRV ? DXC_ARG_OPTIMIZATION_LEVEL1 : DXC_ARG_SKIP_OPTIMIZATIONS );
        if ( il == ShaderIL::DXIL ) {                          // DXIL-container-only options
            arguments.push_back( L"-Qembed_debug" );
            arguments.push_back( L"-Qsource_in_debug_module" );
        }
#else
        arguments.push_back( DXC_ARG_OPTIMIZATION_LEVEL3 );   // -O3 (Maximum optimization for release)
        if ( il == ShaderIL::SPIRV && GpuDebug::VkAftermath() ) arguments.push_back( DXC_ARG_DEBUG );   // source lines in crash dumps
#endif
        if ( g_Native16Bit )
            arguments.push_back( L"-enable-16bit-types" ); // Enable 16-bit types for SM6+ (half, min16float, etc.)
        if ( il == ShaderIL::SPIRV ) {
            AppendSpirvArguments( arguments );
        } else {
            arguments.push_back( L"-all-resources-bound" ); // Let the GPU know that we ensure all resources exist.
        }

        // Translate any legacy macro preprocessors into modern DXC -D parameters
        std::vector<std::wstring> wDefinesStore;
        if ( pDefines ) {
            for ( const D3D_SHADER_MACRO* macro = pDefines; macro->Name != nullptr; ++macro ) {
                std::wstring defineArg = ToWideString( macro->Name );
                if ( macro->Definition ) {
                    defineArg += L"=";
                    defineArg += ToWideString( macro->Definition );
                }
                wDefinesStore.push_back( defineArg );
            }
            for ( const auto& wDef : wDefinesStore ) {
                arguments.push_back( L"-D" );
                arguments.push_back( wDef.c_str() );
            }
        }

        // 4. Run the DXIL compilation pipeline

        ShaderIncludeHandler handler{ dxcUtils.Get() };
        ComPtr<IDxcResult> compileResult;
        HRESULT hr = compiler->Compile(
            &sourceBuffer,
            arguments.data(),
            static_cast<UINT32>(arguments.size()),
            &handler, // Default include handler. Pass a custom IDxcIncludeHandler here if needed.
            IID_PPV_ARGS( compileResult.GetAddressOf() )
        );

        const char* ilName = il == ShaderIL::SPIRV ? "SPIR-V" : "D3D12";
        if ( FAILED( hr ) ) {
            Logging::Wrn( "{}: HRESULT compilation failure.", ilName );
            return false;
        }

        // 5. Inspect and intercept potential compile errors
        ComPtr<IDxcBlobUtf8> errorBuffer;
        if ( SUCCEEDED( compileResult->GetOutput( DXC_OUT_ERRORS, IID_PPV_ARGS( errorBuffer.GetAddressOf() ), nullptr ) ) ) {
            if ( errorBuffer && errorBuffer->GetStringLength() > 0 ) {
                Logging::Wrn( "{}: DXC Shader Compilation warning/error ({} {} {}):\n{}", ilName, pSourceName ? pSourceName : "ShaderSource",
                    pEntrypoint ? pEntrypoint : "main", pTarget ? pTarget : "", errorBuffer->GetStringPointer() );
            }
        }

        // Check if the overall operation succeeded or failed
        HRESULT status;
        if ( FAILED( compileResult->GetStatus( &status ) ) || FAILED( status ) ) {
            return false;
        }

        // 6. Extract the compiled byte code blob and translate it to an ID3DBlob container
        ComPtr<IDxcBlob> shaderCodeBlob;
        if ( SUCCEEDED( compileResult->GetOutput( DXC_OUT_OBJECT, IID_PPV_ARGS( shaderCodeBlob.GetAddressOf() ), nullptr ) ) ) {
            // Since the graphics core architecture expects ID3DBlob interfaces down the stream,
            // query the DXC utilities layer to cast/wrap the compiled DXC blob back into standard ID3DBlob memory block!
            if ( SUCCEEDED( dxcUtils->CreateBlobFromBlob(
                shaderCodeBlob.Get(),
                0,
                static_cast<UINT32>(shaderCodeBlob->GetBufferSize()),
                reinterpret_cast<IDxcBlob**>(ppCode) ) ) ) {
                if ( outDeps ) *outDeps = handler.Dependencies();
                return true;
            }
        }

        return false;
    }
}

namespace {
    // While a precompile batch runs, the main thread has already read every source it needs (the manifest's shader
    // files and, textually, their #includes) into this overlay, so the workers never touch VDFS. A name the overlay
    // lacks falls through to a real load, serialized by g_SourceIoMutex. The overlay only lives for one batch, so a
    // shader edited between batches is always re-read.
    std::mutex g_OverlayMutex;
    std::unordered_map<std::string, std::string> g_Overlay;
    std::atomic<bool> g_OverlayActive{ false };
    std::mutex g_SourceIoMutex;

    bool LoadShaderSourceImpl( const std::string& fileName, std::string& outSource, bool warnIfMissing );
}

bool D3D12ShaderBackend::LoadShaderSource( const std::string& fileName, std::string& outSource ) {
    if ( g_OverlayActive.load( std::memory_order_acquire ) ) {
        std::lock_guard<std::mutex> lock( g_OverlayMutex );
        const auto it = g_Overlay.find( fileName );
        if ( it != g_Overlay.end() ) {
            outSource = it->second;
            return true;
        }
    }
    return LoadShaderSourceImpl( fileName, outSource, true );
}

namespace {
bool LoadShaderSourceImpl( const std::string& fileName, std::string& outSource, bool warnIfMissing ) {
    std::lock_guard<std::mutex> ioLock( g_SourceIoMutex );
    const std::string rel = std::string( kShaderDirRel ) + fileName;

    zFILE_VDFS::Ptr vdfsFile = zFILE_VDFS::Create( rel.c_str() );
    if ( vdfsFile && vdfsFile->Exists() && vdfsFile->Open( false ) == zERROR_NONE ) {
        long sz = vdfsFile->Size();
        if ( sz > 0 ) {
            outSource.resize( static_cast<size_t>( sz ) );
            vdfsFile->Read( outSource.data(), sz );
            vdfsFile->Close();
            return true;
        }
        vdfsFile->Close();
    }

    const std::string full = Engine::GAPI->GetStartDirectory() + rel;
    std::ifstream in( full, std::ios::binary );
    if ( in ) {
        outSource.assign( std::istreambuf_iterator<char>( in ), std::istreambuf_iterator<char>() );
        return !outSource.empty();
    }

    if ( warnIfMissing )
        Logging::Wrn( "D3D12ShaderBackend: shader source not found (VDFS + '{}'): {}", full, fileName );
    return false;
}
}   // namespace

namespace {
    // FreezeSettings: the settings key and, above it, the normal-map macros. One value, so a compile never sees half of it.
    std::atomic<uint32_t> g_FrozenSettings{ ~0u };
    constexpr uint32_t kFrozenKeyMask = 0xffffffu;
    constexpr uint32_t kFrozenNormalModeShift = 24, kFrozenNormalRestoreZ = 1u << 26;

    constexpr uint32_t kKeyTuning = 1u << 0, kKeyRtShadows = 1u << 1, kKeyOpaqueSsr = 1u << 2, kKeyWetness = 1u << 3;
    constexpr uint32_t kKeySnow = 1u << 4;
    constexpr uint32_t kKeyMetalRt = 1u << 5;   // ray-traced metal reflections; not tied to the tuning
    constexpr uint32_t kKeyPointShadowLite = 1u << 6;   // PointlightShadowQuality low; not tied to the tuning
    constexpr uint32_t kKeyDdgi = 1u << 7;
    // Bits 8..9: the SMAA preset (SmaaQuality 0..3), stored inverted so the default (ULTRA = 3) is 0 and the key of
    // the default settings stays what it was before the preset became a setting.
    constexpr uint32_t kKeySmaaShift = 8, kKeySmaaMask = 3u << kKeySmaaShift;

    std::atomic<bool> g_WetSeen{ false };   // see ObserveWeather
    std::atomic<bool> g_SnowSeen{ false };

    // Set on the precompile workers: they compile the permutation of `t_PrecompileKey` (the settings a pending
    // reload is going to use), whatever has been frozen since.
    thread_local bool t_Precompiling = false;
    thread_local uint32_t t_PrecompileKey = 0;

    // Only SMAA.hlsl takes SMAA_QUALITY, so changing the preset recompiles that one file.
    bool IsSmaaShaderFile( const std::string& fileName ) {
        const size_t slash = fileName.find_last_of( "/\\" );
        return _stricmp( fileName.c_str() + ( slash == std::string::npos ? 0 : slash + 1 ), "SMAA.hlsl" ) == 0;
    }

    // The passes that write smooth gradients into the scene colour (sky, fog, clouds, the TAA scene copy) and
    // dither them when it is R11G11B10 (Shaders/include/SceneColorDither.hlsl). Only these take the macro, so switching
    // CompressBackBuffer recompiles these few files instead of every shader.
    bool UsesSceneColorDither( const std::string& fileName ) {
        const size_t slash = fileName.find_last_of( "/\\" );
        const char* base = fileName.c_str() + ( slash == std::string::npos ? 0 : slash + 1 );
        for ( const char* f : { "Sky.hlsl", "HeightFog.hlsl", "LowClouds.hlsl", "TAAResolve.hlsl" } )
            if ( _stricmp( base, f ) == 0 ) return true;
        return false;
    }

    // The pixel shaders that include include/PBRLighting.hlsl; only they read the tuning macros.
    bool IsLitShaderFile( const std::string& fileName ) {
        const size_t slash = fileName.find_last_of( "/\\" );
        const char* base = fileName.c_str() + ( slash == std::string::npos ? 0 : slash + 1 );
        // The visibility-buffer resolves shade through World/Vob/Skeletal.hlsl's lit code by #include, so they take
        // the same permutation macros; matched by top-level file name, they were missing here and never got the
        // integrated-GPU tuning (IGPU_TUNING / FEAT_*) with VisBufferResolve on.
        for ( const char* lit : { "World.hlsl", "Vob.hlsl", "Skeletal.hlsl", "Vegetation.hlsl", "Decal.hlsl",
                                  "VisResolve.hlsl", "VisResolveVob.hlsl", "VisResolveSkel.hlsl" } )
            if ( _stricmp( base, lit ) == 0 ) return true;
        return false;
    }
}

static bool IsObjectShaderFile( const std::string& fileName ) {
    const size_t slash = fileName.find_last_of( "/\\" );
    const char* base = fileName.c_str() + ( slash == std::string::npos ? 0 : slash + 1 );
    for ( const char* f : { "Vob.hlsl", "Skeletal.hlsl", "VisResolveVob.hlsl", "VisResolveSkel.hlsl" } )
        if ( _stricmp( base, f ) == 0 ) return true;
    return false;
}

void D3D12ShaderBackend::ObserveWeather( const GothicRendererSettings& s ) {
    if ( !g_WetSeen && ( s.RainSceneWettness > 0.0f || Engine::GAPI->GetSceneWetness() > 0.0f ) ) g_WetSeen = true;
    if ( !g_SnowSeen && s.GroundSnow && s.GroundSnowStrength > 0.0f && Engine::GAPI->GetSnowCover() > 0.0f ) g_SnowSeen = true;
}

uint32_t D3D12ShaderBackend::SettingsKey( const GothicRendererSettings& s ) {
    const uint32_t smaa = 3u - static_cast<uint32_t>( std::clamp<int>( static_cast<int>( s.SmaaQuality ), 0, 3 ) );
    uint32_t key = smaa << kKeySmaaShift;
    if ( g_RayQuery && s.EnvMapping && s.MetalReflections == GothicRendererSettings::METAL_REFLECTIONS_RAY_TRACED ) key |= kKeyMetalRt;
    if ( s.PointlightShadowQuality == GothicRendererSettings::PLSQ_LOW ) key |= kKeyPointShadowLite;
    const bool tuning = s.DebugSettings.FeatureSet.IntegratedGpuTuning;
    if ( tuning ) key |= kKeyTuning;
    if ( s.RayTracedSunShadows != GothicRendererSettings::RT_SHADOWS_OFF || s.RayTracedPointShadows != GothicRendererSettings::RT_SHADOWS_OFF )
        key |= kKeyRtShadows;
    if ( s.OpaqueSSRQuality != GothicRendererSettings::WATER_SSR_DISABLED ) key |= kKeyOpaqueSsr;
    if ( g_RayQuery && s.DdgiSettings.Enabled ) key |= kKeyDdgi;
    // Only the tuning waits for the weather: elsewhere the first rain must not cost a shader reload mid-game.
    if ( !tuning || g_WetSeen ) key |= kKeyWetness;
    if ( s.GroundSnow && ( !tuning || g_SnowSeen ) ) key |= kKeySnow;
    return key;
}

uint32_t D3D12ShaderBackend::CompiledSettingsKey() {
    const uint32_t frozen = g_FrozenSettings.load();
    return frozen == ~0u ? ~0u : frozen & kFrozenKeyMask;
}

bool D3D12ShaderBackend::LitShadersHaveWeather() {
    return ( CompiledSettingsKey() & ( kKeyWetness | kKeySnow ) ) != 0;
}

static uint32_t PackSettings( const GothicRendererSettings& s ) {
    return D3D12ShaderBackend::SettingsKey( s )
        | static_cast<uint32_t>( std::clamp<int>( s.AllowNormalmaps, 1, 2 ) ) << kFrozenNormalModeShift
        | ( s.CompressedNormalsSupport ? kFrozenNormalRestoreZ : 0u );
}

void D3D12ShaderBackend::FreezeSettings( const GothicRendererSettings& s ) { g_FrozenSettings = PackSettings( s ); }

void D3D12ShaderBackend::AppendGlobalMacros( std::vector<D3D_SHADER_MACRO>& list, const std::string& fileName, const char* target ) {
    uint32_t frozen = g_FrozenSettings.load();
    if ( frozen == ~0u ) frozen = PackSettings( Engine::GAPI->GetRendererState().RendererSettings );
    // A precompile worker keeps the key of its batch.
    const uint32_t key = t_Precompiling ? t_PrecompileKey : frozen & kFrozenKeyMask;

    // Mirrors the D3D11 ShaderRegistry's normalmappingConfigurationBuilder so a normal map decodes the
    // same way on both backends. AllowNormalmaps: 0 = off (the D3D7 layer never loads a normalmap then,
    // so shaders just see "no normal map"), 1 = OpenGL (Y+), 2 = DirectX (Y-) — clamped into [1,2] here
    // because the shader macro only encodes the *convention*, never the on/off state.
    static const char* const sNums[] = { "0", "1", "2" };
    list.push_back( { "NORMAL_MAP_RESTORE_Z", ( frozen & kFrozenNormalRestoreZ ) ? "1" : "0" } );
    list.push_back( { "NORMAL_MAP_MODE", sNums[( frozen >> kFrozenNormalModeShift ) & 3u] } );
    if ( g_SceneColor11 && UsesSceneColorDither( fileName ) ) list.push_back( { "SCENE_COLOR_R11G11B10", "1" } );
    if ( IsSmaaShaderFile( fileName ) ) {
        static const char* const sQuality[] = { "0", "1", "2", "3" };
        list.push_back( { "SMAA_QUALITY", sQuality[3u - ( ( key & kKeySmaaMask ) >> kKeySmaaShift )] } );
        return;
    }
    if ( !IsLitShaderFile( fileName ) || !target || target[0] != 'p' ) return;   // ps_*
    // Integrated GPUs: the lit shaders pick the cheaper permutations (PBRLighting.hlsl).
    list.push_back( { "IGPU_TUNING", ( key & kKeyTuning ) ? "1" : "0" } );
    if ( key & kKeyPointShadowLite ) list.push_back( { "POINT_SHADOW_LITE", "1" } );
    // A ray query costs every pixel of the object shaders registers, so it is only compiled in while used
    if ( ( key & kKeyMetalRt ) && IsObjectShaderFile( fileName ) ) list.push_back( { "METAL_REFLECT_RT", "1" } );
    static const char* const sExp[] = { "0", "1", "2", "3", "4" };
    if ( const int e = GpuDebug::ExpPointShadow(); e > 0 && e < 5 ) list.push_back( { "GPU_EXP_POINT_SHADOW", sExp[e] } );
    // Features that are switched off compile out of the lit shaders on every GPU: behind a runtime branch they still
    // cost registers, so fewer waves fit.
    list.push_back( { "FEAT_RT_SHADOWS", ( key & kKeyRtShadows ) ? "1" : "0" } );
    list.push_back( { "FEAT_OPAQUE_SSR", ( key & kKeyOpaqueSsr ) ? "1" : "0" } );
    list.push_back( { "FEAT_DDGI", ( key & kKeyDdgi ) ? "1" : "0" } );
    list.push_back( { "FEAT_WETNESS", ( key & kKeyWetness ) ? "1" : "0" } );
    list.push_back( { "FEAT_SNOW", ( key & kKeySnow ) ? "1" : "0" } );
}

bool D3D12ShaderBackend::Reflect( ID3DBlob* code, ID3D12ShaderReflection** ppReflection ) {
    if ( !code || !ppReflection ) return false;
    *ppReflection = nullptr;

    PFN_DXC_CREATE_INSTANCE dxcCreateInstance = ResolveDxcCreateInstance();
    if ( !dxcCreateInstance ) return false;   // already logged by ResolveDxcCreateInstance

    ComPtr<IDxcUtils> dxcUtils;
    if ( FAILED( dxcCreateInstance( kClsidDxcUtils, IID_PPV_ARGS( dxcUtils.GetAddressOf() ) ) ) )
        return false;

    // CreateReflection reads the reflection part straight out of the DXIL container. CompileSource
    // never passes -Qstrip_reflect, so that part is present in every blob CompileFromFile hands back.
    DxcBuffer container;
    container.Ptr = code->GetBufferPointer();
    container.Size = code->GetBufferSize();
    container.Encoding = DXC_CP_ACP;
    return SUCCEEDED( dxcUtils->CreateReflection( &container, IID_PPV_ARGS( ppReflection ) ) );
}

bool D3D12ShaderBackend::IsDxil( ID3DBlob* code ) {
    constexpr uint32_t kDxbc = 'D' | ( 'X' << 8 ) | ( 'B' << 16 ) | ( 'C' << 24 );
    uint32_t fourCC = 0;
    if ( !code || code->GetBufferSize() < sizeof( fourCC ) ) return false;
    std::memcpy( &fourCC, code->GetBufferPointer(), sizeof( fourCC ) );
    return fourCC == kDxbc;
}

namespace {
    // The shaders one run compiled, as replayable jobs; see D3D12ShaderBackend::StartPrecompile.
    struct ShaderDefine {
        std::string Name, Value;
        bool HasValue = true;
    };
    struct ShaderJob {
        std::string File, Entry, Target;
        std::vector<ShaderDefine> Defines;   // the caller's own defines (the global macros are re-derived on replay)
    };

    constexpr size_t kMaxManifestEntries = 8192;
    constexpr char kDefineSep = '\x1f';

    std::mutex g_ManifestMutex;
    std::vector<ShaderJob> g_Manifest;
    std::unordered_set<std::string> g_ManifestIds;
    bool g_ManifestLoaded = false;
    bool g_ManifestDirty = false;
    ShaderIL g_ManifestIL = ShaderIL::DXIL;

    bool HasSeparator( const std::string& v ) {
        return v.find_first_of( "\t\r\n\x1f" ) != std::string::npos;
    }

    std::string JobLine( const ShaderJob& j ) {
        std::string line = j.File + '\t' + j.Entry + '\t' + j.Target + '\t';
        bool first = true;
        for ( const ShaderDefine& d : j.Defines ) {
            if ( !first ) line += kDefineSep;
            first = false;
            line += d.Name;
            if ( d.HasValue ) { line += '='; line += d.Value; }
        }
        return line;
    }

    bool ParseJobLine( const std::string& line, ShaderJob& out ) {
        std::vector<std::string> f;
        size_t pos = 0;
        for ( int i = 0; i < 3; ++i ) {
            const size_t tab = line.find( '\t', pos );
            if ( tab == std::string::npos ) return false;
            f.push_back( line.substr( pos, tab - pos ) );
            pos = tab + 1;
        }
        f.push_back( line.substr( pos ) );
        if ( f[0].empty() || f[1].empty() || f[2].empty() ) return false;
        out = ShaderJob{};
        out.File = f[0]; out.Entry = f[1]; out.Target = f[2];
        size_t p = 0;
        while ( p < f[3].size() ) {
            size_t e = f[3].find( kDefineSep, p );
            if ( e == std::string::npos ) e = f[3].size();
            const std::string item = f[3].substr( p, e - p );
            p = e + 1;
            if ( item.empty() ) continue;
            ShaderDefine d;
            const size_t eq = item.find( '=' );
            if ( eq == std::string::npos ) { d.Name = item; d.HasValue = false; }
            else { d.Name = item.substr( 0, eq ); d.Value = item.substr( eq + 1 ); }
            out.Defines.push_back( std::move( d ) );
        }
        return true;
    }

    std::string ManifestPath( ShaderIL il ) {
        return Engine::GAPI->GetStartDirectory()
            + ( il == ShaderIL::SPIRV ? R"(\system\GD3D11\cache\vulkan_shader_manifest.txt)" : R"(\system\GD3D11\cache\d3d12_shader_manifest.txt)" );
    }

    // g_ManifestMutex held. `dirty`: a freshly compiled shader (as opposed to one read from disk) marks the file stale.
    void AddJobLocked( ShaderJob&& job, bool dirty ) {
        if ( g_Manifest.size() >= kMaxManifestEntries ) return;
        if ( !g_ManifestIds.insert( JobLine( job ) ).second ) return;
        g_Manifest.push_back( std::move( job ) );
        if ( dirty ) g_ManifestDirty = true;
    }

    // Reads the manifest of this run's IL once: the one this machine wrote, and the optional one shipped next to
    // the shaders (Shaders\D3D12\ShaderManifest.txt, same format), which covers a first run.
    void EnsureManifestLoaded( ShaderIL il ) {
        std::lock_guard<std::mutex> lock( g_ManifestMutex );
        if ( g_ManifestLoaded ) return;
        g_ManifestLoaded = true;
        g_ManifestIL = il;
        auto ingest = [&]( const std::string& text ) {
            size_t p = 0;
            while ( p < text.size() ) {
                size_t e = text.find( '\n', p );
                if ( e == std::string::npos ) e = text.size();
                std::string line = text.substr( p, e - p );
                p = e + 1;
                if ( !line.empty() && line.back() == '\r' ) line.pop_back();
                ShaderJob job;
                if ( ParseJobLine( line, job ) ) AddJobLocked( std::move( job ), false );
            }
        };
        {
            std::ifstream in( ManifestPath( il ), std::ios::binary );
            if ( in ) ingest( std::string( std::istreambuf_iterator<char>( in ), std::istreambuf_iterator<char>() ) );
        }
        std::string shipped;
        if ( LoadShaderSourceImpl( "ShaderManifest.txt", shipped, false ) ) ingest( shipped );
    }

    void RecordCompile( ShaderIL il, const std::string& file, const char* entry, const char* target, const D3D_SHADER_MACRO* defines ) {
        ShaderJob job;
        job.File = file; job.Entry = entry ? entry : "main"; job.Target = target ? target : "";
        if ( job.Target.empty() || HasSeparator( job.File ) || HasSeparator( job.Entry ) || HasSeparator( job.Target ) ) return;
        if ( defines ) {
            for ( const D3D_SHADER_MACRO* m = defines; m->Name != nullptr; ++m ) {
                ShaderDefine d;
                d.Name = m->Name;
                d.HasValue = m->Definition != nullptr;
                if ( d.HasValue ) d.Value = m->Definition;
                if ( HasSeparator( d.Name ) || HasSeparator( d.Value ) || d.Name.find( '=' ) != std::string::npos ) return;
                job.Defines.push_back( std::move( d ) );
            }
        }
        EnsureManifestLoaded( il );   // before the first insert, so the file we later write is a superset of it
        std::lock_guard<std::mutex> lock( g_ManifestMutex );
        AddJobLocked( std::move( job ), true );
    }
}

namespace {
    // One compile per cache key at a time: when the precompile workers and the engine's own pipeline passes both
    // want a shader, the second one waits for the first one's result (it then reads it from the cache) instead of
    // running the same DXC compile again.
    struct InFlight {
        std::mutex Mutex;
        std::condition_variable Done;
        bool Finished = false;
    };
    std::mutex g_FlightMutex;
    std::unordered_map<uint64_t, std::shared_ptr<InFlight>> g_Flights;

    // Registers the calling thread as the compiler of `key`, or hands back the flight to wait for.
    std::shared_ptr<InFlight> JoinFlight( uint64_t key, bool& leader ) {
        std::lock_guard<std::mutex> lock( g_FlightMutex );
        const auto it = g_Flights.find( key );
        if ( it != g_Flights.end() ) { leader = false; return it->second; }
        leader = true;
        return g_Flights.emplace( key, std::make_shared<InFlight>() ).first->second;
    }

    void WaitFlight( InFlight& f ) {
        std::unique_lock<std::mutex> lock( f.Mutex );
        f.Done.wait( lock, [&] { return f.Finished; } );
    }

    // Leader side: wakes the waiters however the compile ends.
    struct FlightLeader {
        uint64_t Key;
        std::shared_ptr<InFlight> Flight;
        ~FlightLeader() {
            { std::lock_guard<std::mutex> lock( g_FlightMutex ); g_Flights.erase( Key ); }
            { std::lock_guard<std::mutex> lock( Flight->Mutex ); Flight->Finished = true; }
            Flight->Done.notify_all();
        }
    };
}

bool D3D12ShaderBackend::CompileFromFile( const std::string& fileName, const char* entryPoint,
    const char* target, ID3DBlob** ppCode, const D3D_SHADER_MACRO* defines ) {
    if ( m_MsaaSamples.empty() ) return CompileImpl( fileName, entryPoint, target, ppCode, defines, nullptr );
    std::vector<D3D_SHADER_MACRO> all;
    for ( const D3D_SHADER_MACRO* m = defines; m && m->Name; ++m ) all.push_back( *m );
    all.push_back( { "GD_MSAA", m_MsaaSamples.c_str() } );
    all.push_back( { nullptr, nullptr } );
    return CompileImpl( fileName, entryPoint, target, ppCode, all.data(), nullptr );
}

void D3D12ShaderBackend::SetMsaaSamples( uint32_t samples ) {
    m_MsaaSamples = samples > 1 ? std::to_string( samples ) : std::string();
}

static uint32_t g_MsaaReplay = 1;
void D3D12ShaderBackend::SetMsaaReplay( uint32_t samples ) { g_MsaaReplay = samples; }

void D3D12ShaderBackend::AddMsaaVariants( uint32_t samples, bool vis ) const {
    static const std::unordered_set<std::string> kFiles = { "World.hlsl", "DepthPrepass.hlsl", "Vob.hlsl", "Skeletal.hlsl", "Vegetation.hlsl", "Sky.hlsl",
        "HeightFog.hlsl", "FogZones.hlsl", "Water.hlsl" };
    EnsureManifestLoaded( m_IL );
    std::lock_guard<std::mutex> lock( g_ManifestMutex );
    std::vector<ShaderJob> twins;
    for ( const ShaderJob& j : g_Manifest ) {
        const bool visFile = j.File.starts_with( "VisResolve" ) || j.File == "VisClassify.hlsl";
        if ( visFile ? !vis : !kFiles.count( j.File ) || j.Target[0] == 'c' ) continue;
        bool wanted = true;   // the passes D3D12PipelineState::CreateMsaaSet leaves out
        for ( const char* skip : { "GBuf", "Rim", "Transparent", "Snow", "Ghost", "Blend", "PSVisible" } )
            wanted = wanted && j.Entry.find( skip ) == std::string::npos;
        // With the visibility buffer resolve: its passes, and the prepass that writes the IDs
        const bool visDefine = std::ranges::any_of( j.Defines, []( const ShaderDefine& d ) { return d.Name == "VISBUFFER"; } );
        wanted = visFile || ( visDefine ? vis : wanted );
        for ( const ShaderDefine& d : j.Defines ) wanted = wanted && d.Name != "GD_MSAA";
        if ( !wanted ) continue;
        twins.push_back( j );
        twins.back().Defines.push_back( { "GD_MSAA", std::to_string( samples ), true } );
    }
    for ( const auto& [entry, target] : { std::pair( "VSFullscreen", "vs_6_6" ), std::pair( "PSResolve", "ps_6_6" ), std::pair( "PSResolveWater", "ps_6_6" ) } )
        twins.push_back( { "MsaaResolve.hlsl", entry, target, { { "GD_MSAA", std::to_string( samples ), true } } } );
    for ( ShaderJob& j : twins ) AddJobLocked( std::move( j ), true );
}

bool D3D12ShaderBackend::CompileImpl( const std::string& fileName, const char* entryPoint,
    const char* target, ID3DBlob** ppCode, const D3D_SHADER_MACRO* defines, bool* outCompiled ) {
    const ShaderIL il = m_IL;
    std::string source;
    if ( !LoadShaderSource( fileName, source ) )
        return false;
    // GD_HEAP() wraps every bindless heap access (include/HeapCheck.hlsl); #line keeps the file's own numbering.
    source.insert( 0, "#include \"include/HeapCheck.hlsl\"\n#line 1\n" );
    const std::string shaderName = fileName + ":" + ( entryPoint ? entryPoint : "main" );

    const D3D_SHADER_MACRO* const callerDefines = defines;
    // Every D3D12 shader is compiled with the backend-wide configuration macros appended after the
    // caller's own defines, so per-pass call sites don't each have to remember to pass them.
    std::vector<D3D_SHADER_MACRO> macros;
    if ( defines ) {
        for ( const D3D_SHADER_MACRO* m = defines; m->Name != nullptr; ++m )
            macros.push_back( *m );
    }
    AppendGlobalMacros( macros, fileName, target );
    if ( !g_Native16Bit ) macros.push_back( { "USE_FP16_LIGHTING", "0" } );   // also keys the cache
    // The root signatures ignore their fixed push offsets then: every block a uniform buffer, so the cbuffers stay (PushLayout.hlsli).
    if ( il == ShaderIL::SPIRV && !g_PushLayouts ) macros.push_back( { "GD_PUSH_LAYOUT_OFF", "1" } );
    // No uniform-buffer array in the heap: GD_HEAP_CB reads heap CBVs as StructuredBuffer<T> (include/HeapCheck.hlsl).
    if ( il == ShaderIL::SPIRV && !g_HeapConstantBuffers ) macros.push_back( { "GD_HEAP_CB_STRUCTURED", "1" } );
    // Native descriptor heaps (also keys the cache, stride included: it is baked into the SPIR-V).
    char heapStride[16] = {};
    if ( il == ShaderIL::SPIRV && g_NativeHeapStride ) {
        snprintf( heapStride, sizeof( heapStride ), "%u", g_NativeHeapStride );
        macros.push_back( { "GD_NATIVE_HEAP", "1" } );
        macros.push_back( { "GD_NATIVE_HEAP_STRIDE", heapStride } );
    }
    char shaderId[16] = {};
    if ( g_HeapCheck ) {
        snprintf( shaderId, sizeof( shaderId ), "0x%08Xu", RegisterShaderId( shaderName ) );
        macros.push_back( { "GD_HEAP_CHECK", "1" } );
        macros.push_back( { "GD_SHADER_ID", shaderId } );
    }
    if ( g_MipFeedback ) macros.push_back( { "GD_MIP_FEEDBACK", "1" } );
    const bool dumpSpirv = il == ShaderIL::SPIRV && GpuDebug::VkAftermath();
    if ( dumpSpirv ) macros.push_back( { "GD_SHADER_DEBUG_INFO", "1" } );   // separate cache entries
    macros.push_back( { nullptr, nullptr } );

    // On-disk shader cache — see the notes above ShaderDeps.
    SqliteBlobStore& store = GetCacheStore( il );
    const uint64_t cacheKey = ComputeCacheKey( fileName, source, entryPoint, target, macros.data(), il );
    // The precompile workers don't count: the engine's own pass over the same shaders does (no double counting).
    bool loaded = TryLoadCachedBlob( store, cacheKey, ppCode );
    if ( loaded ) {
        if ( !t_Precompiling ) ++g_CacheHits;
    } else {
        bool leader = false;
        std::shared_ptr<InFlight> flight = JoinFlight( cacheKey, leader );
        std::unique_ptr<FlightLeader> registered;
        if ( leader ) {
            registered.reset( new FlightLeader{ cacheKey, flight } );   // waiters wake when this goes out of scope
        } else {
            // Someone else is compiling exactly this: wait, then take their result from the cache.
            WaitFlight( *flight );
            loaded = TryLoadCachedBlob( store, cacheKey, ppCode );
            if ( loaded && !t_Precompiling ) ++g_CacheHits;
            // Their compile failed (or the cache is unavailable): do our own, unregistered.
        }
        if ( !loaded ) {
            if ( !t_Precompiling ) ++g_CacheMisses;
            ShaderDeps deps;
            if ( !CompileSource( source.data(), source.size(), fileName.c_str(), macros.data(), entryPoint, target, ppCode, &deps, il ) )
                return false;
            StoreCachedBlob( store, cacheKey, deps, *ppCode );
            if ( outCompiled ) *outCompiled = true;
        }
    }
    if ( !t_Precompiling ) RecordCompile( il, fileName, entryPoint, target, callerDefines );
    ShaderNames::Register( ( *ppCode )->GetBufferPointer(), ( *ppCode )->GetBufferSize(), shaderName );
    if ( dumpSpirv ) DumpSpirv( shaderName, *ppCode );
    return true;
}

void D3D12ShaderBackend::SetNative16Bit( bool enabled ) {
    g_Native16Bit = enabled;
}

void D3D12ShaderBackend::SetPushLayouts( bool enabled ) {
    g_PushLayouts = enabled;
}

void D3D12ShaderBackend::SetHeapConstantBuffers( bool enabled ) {
    g_HeapConstantBuffers = enabled;
}

void D3D12ShaderBackend::SetNativeDescriptorHeap( uint32_t stride ) {
    g_NativeHeapStride = stride;
    swprintf_s( g_NativeHeapStrideArg, L"%u", stride );
}

void D3D12ShaderBackend::SetHeapCheck( bool enabled ) {
    g_HeapCheck = enabled;
}

void D3D12ShaderBackend::SetMipFeedback( bool enabled ) {
    g_MipFeedback = enabled;
}

void D3D12ShaderBackend::SetRayQuery( bool available ) { g_RayQuery = available; }

void D3D12ShaderBackend::SetSceneColorR11G11B10( bool enabled ) {
    g_SceneColor11 = enabled;
}

bool D3D12ShaderBackend::IsHeapCheckEnabled() {
    return g_HeapCheck;
}

std::string D3D12ShaderBackend::ShaderNameForId( uint32_t id ) {
    std::lock_guard<std::mutex> lock( g_ShaderIdMutex );
    const auto it = g_ShaderIds.find( id );
    return it != g_ShaderIds.end() ? it->second : std::string( "unknown shader" );
}

bool D3D12ShaderBackend::IsSpirvCodegenAvailable( std::string* outReason ) {
    static std::string s_reason;
    static const bool s_available = [] {
        if ( !ResolveDxcCreateInstance( ShaderIL::SPIRV ) ) {
            s_reason = "dxcompiler.dll could not be loaded";
            return false;
        }
        // Same argument set as a real compile, so a DLL that rejects any of our flags fails here too.
        static const char kProbe[] =
            "float4 main( float4 p : SV_Position ) : SV_Target {"
            " Texture2D t = ResourceDescriptorHeap[0]; return t.Load( int3( p.xy, 0 ) ); }";
        ComPtr<ID3DBlob> code;
        if ( !CompileSource( kProbe, sizeof( kProbe ) - 1, "SpirvProbe.hlsl", nullptr, "main", "ps_6_6",
            code.GetAddressOf(), nullptr, ShaderIL::SPIRV ) ) {
            s_reason = "dxcompiler.dll was built without SPIR-V code generation (or rejects the Vulkan flags)";
            return false;
        }
        constexpr uint32_t kSpirvMagic = 0x07230203u;
        uint32_t magic = 0;
        if ( code->GetBufferSize() >= sizeof( magic ) ) memcpy( &magic, code->GetBufferPointer(), sizeof( magic ) );
        if ( magic != kSpirvMagic ) {
            s_reason = "dxcompiler.dll returned something that is not SPIR-V";
            return false;
        }
        return true;
    }();
    if ( !s_available && outReason ) *outReason = s_reason;
    return s_available;
}

bool D3D12ShaderBackend::IsDescriptorHeapCodegenAvailable( uint32_t stride, std::string* outReason ) {
    static std::string s_reason;
    static const bool s_available = [stride] {
        if ( !IsSpirvCodegenAvailable( &s_reason ) ) return false;
        // Runs at device creation, before any shader compiles: the heap flags are switched on for this probe only.
        const uint32_t savedStride = g_NativeHeapStride;
        SetNativeDescriptorHeap( stride );
        static const char kProbe[] =
            "float4 main( float4 p : SV_Position ) : SV_Target {"
            " Texture2D t = ResourceDescriptorHeap[0]; ByteAddressBuffer b = ResourceDescriptorHeap[1];"
            " return t.Load( int3( p.xy, 0 ) ) + asfloat( b.Load( 0 ) ); }";
        ComPtr<ID3DBlob> code;
        const bool ok = CompileSource( kProbe, sizeof( kProbe ) - 1, "SpirvHeapProbe.hlsl", nullptr, "main", "ps_6_6",
            code.GetAddressOf(), nullptr, ShaderIL::SPIRV );
        SetNativeDescriptorHeap( savedStride );
        if ( !ok ) s_reason = "dxcompiler.dll rejects -fspv-use-descriptor-heap or heap buffers";
        return ok;
    }();
    if ( !s_available && outReason ) *outReason = s_reason;
    return s_available;
}

void D3D12ShaderBackend::LogAndResetCacheStats( const char* context ) {
    if ( g_CacheHits.load() == 0 && g_CacheMisses.load() == 0 ) return;
    const int hits = g_CacheHits.exchange( 0 ), misses = g_CacheMisses.exchange( 0 );
    Logging::Inf( "D3D12 shader cache ({}): {} reused from disk, {} compiled.{}", context ? context : "",
        hits, misses,
        hits == 0 ? " (first run for these shaders, or dxcompiler.dll changed)" : "" );
}

// ---- Background precompilation ---------------------------------------------------------------------------

namespace {
    struct PrecompileBatch {
        std::vector<ShaderJob> Jobs;                  // immutable while Active
        std::atomic<uint32_t> Next{ 0 };
        std::atomic<uint32_t> Total{ 0 }, Done{ 0 }, Compiled{ 0 };
        std::atomic<uint32_t> WorkersLeft{ 0 };
        std::atomic<bool> Active{ false };
        std::atomic<bool> Cancel{ false };
        std::atomic<const char*> Reason{ "" };
        std::atomic<int64_t> StartMs{ 0 };
        uint32_t SettingsKey = 0;
        ShaderIL IL = ShaderIL::DXIL;
        std::vector<std::thread> Threads;             // touched by the main thread only
        std::mutex FailedMutex;
        std::vector<std::string> Failed;              // JobLine of each job that no longer compiles (a removed entry point)
    };
    PrecompileBatch g_Batch;

    int64_t NowMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>( std::chrono::steady_clock::now().time_since_epoch() ).count();
    }

    void JoinBatchThreads() {
        for ( std::thread& t : g_Batch.Threads ) if ( t.joinable() ) t.join();
        g_Batch.Threads.clear();
    }

    // Reads `name` (and, textually, what it #includes) into `out`. A candidate that does not exist is skipped
    // silently: an #include inside a comment must not produce a warning.
    void PrimeSource( const std::string& name, std::unordered_map<std::string, std::string>& out, int depth ) {
        if ( depth > 8 || out.count( name ) ) return;
        std::string src;
        if ( !LoadShaderSourceImpl( name, src, false ) ) return;
        const std::string dir = [&] {
            const size_t slash = name.find_last_of( "/\\" );
            return slash == std::string::npos ? std::string() : name.substr( 0, slash + 1 );
        }();
        auto it = out.emplace( name, std::move( src ) ).first;
        const std::string& text = it->second;
        size_t p = 0;
        while ( ( p = text.find( "#include", p ) ) != std::string::npos ) {
            p += 8;
            while ( p < text.size() && ( text[p] == ' ' || text[p] == '\t' ) ) ++p;
            if ( p >= text.size() || ( text[p] != '"' && text[p] != '<' ) ) continue;
            const char close = text[p] == '"' ? '"' : '>';
            const size_t e = text.find( close, p + 1 );
            if ( e == std::string::npos ) break;
            std::string inc = text.substr( p + 1, e - p - 1 );
            p = e + 1;
            while ( inc.rfind( "./", 0 ) == 0 || inc.rfind( ".\\", 0 ) == 0 ) inc.erase( 0, 2 );
            if ( inc.empty() ) continue;
            // `beside` is built before recursing, while `inc` is still untouched.
            const std::string beside = dir + inc;
            PrimeSource( inc, out, depth + 1 );
            if ( !dir.empty() ) PrimeSource( beside, out, depth + 1 );
        }
    }

    std::atomic<bool> g_HoldSources{ false };

    void DropOverlay() {
        std::lock_guard<std::mutex> lock( g_OverlayMutex );
        g_OverlayActive.store( false, std::memory_order_release );
        g_Overlay.clear();
    }

    std::atomic<bool> g_PipeActive{ false };
    std::atomic<uint32_t> g_PipeDone{ 0 }, g_PipeTotal{ 0 };
    std::atomic<int64_t> g_PipeStartMs{ 0 };
    std::atomic<uint32_t> g_PipeLastTotal{ 48 };   // what the previous build counted: the bar's guess for this one

    void FinishBatch() {
        if ( !g_HoldSources.load() ) DropOverlay();
        // A shader that fails here leaves the manifest; the engine's own compile adds it back once it builds again
        std::vector<std::string> failed;
        { std::lock_guard<std::mutex> lock( g_Batch.FailedMutex ); failed.swap( g_Batch.Failed ); }
        if ( !failed.empty() ) {
            const std::unordered_set<std::string> gone( failed.begin(), failed.end() );
            std::lock_guard<std::mutex> lock( g_ManifestMutex );
            g_Manifest.erase( std::remove_if( g_Manifest.begin(), g_Manifest.end(), [&]( const ShaderJob& j ) {
                return gone.count( JobLine( j ) ) != 0;
            } ), g_Manifest.end() );
            g_ManifestIds.clear();
            for ( const ShaderJob& j : g_Manifest ) g_ManifestIds.insert( JobLine( j ) );
            g_ManifestDirty = true;
            Logging::Inf( "D3D12 shader precompile: dropped {} manifest entries that no longer compile.", failed.size() );
        }
        const uint32_t done = g_Batch.Done.load(), total = g_Batch.Total.load();
        Logging::Inf( "D3D12 shader precompile ({}): {}/{} shaders ready, {} compiled, {} ms.{}", g_Batch.Reason.load(),
            done, total, g_Batch.Compiled.load(), static_cast<long long>( NowMs() - g_Batch.StartMs.load() ),
            g_Batch.Cancel.load() ? " (cancelled)" : "" );
        g_Batch.Active.store( false, std::memory_order_release );
    }
}

void D3D12ShaderBackend::PrecompileWorker( ShaderIL il, bool background ) {
    if ( background ) SetThreadPriority( GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL );
    t_Precompiling = true;
    t_PrecompileKey = g_Batch.SettingsKey;
    D3D12ShaderBackend backend;
    backend.SetTarget( il );

    for ( ;; ) {
        if ( g_Batch.Cancel.load( std::memory_order_relaxed ) ) break;
        const uint32_t i = g_Batch.Next.fetch_add( 1 );
        if ( i >= g_Batch.Jobs.size() ) break;
        const ShaderJob& job = g_Batch.Jobs[i];

        std::vector<D3D_SHADER_MACRO> macros;
        macros.reserve( job.Defines.size() + 1 );
        for ( const ShaderDefine& d : job.Defines )
            macros.push_back( { d.Name.c_str(), d.HasValue ? d.Value.c_str() : nullptr } );
        macros.push_back( { nullptr, nullptr } );

        ComPtr<ID3DBlob> code;
        bool compiled = false;
        // Failures are logged by the compile itself (and the engine's own compile reports the same error later).
        const bool ok = backend.CompileImpl( job.File, job.Entry.c_str(), job.Target.c_str(), code.GetAddressOf(), macros.data(), &compiled );
        if ( compiled ) g_Batch.Compiled.fetch_add( 1 );
        if ( !ok && !g_Batch.Cancel.load( std::memory_order_relaxed ) ) {
            std::lock_guard<std::mutex> lock( g_Batch.FailedMutex );
            g_Batch.Failed.push_back( JobLine( job ) );
        }
        g_Batch.Done.fetch_add( 1 );
    }
    if ( g_Batch.WorkersLeft.fetch_sub( 1 ) == 1 ) FinishBatch();
}

bool D3D12ShaderBackend::StartPrecompile( const char* reason, bool background, uint32_t settingsKey ) {
    if ( g_Batch.Active.load() ) return false;
    JoinBatchThreads();   // a finished batch's threads

    EnsureManifestLoaded( m_IL );
    std::vector<ShaderJob> jobs;
    {
        std::lock_guard<std::mutex> lock( g_ManifestMutex );
        jobs = g_Manifest;
    }
    std::erase_if( jobs, []( const ShaderJob& j ) {
        return std::ranges::any_of( j.Defines, []( const ShaderDefine& d ) { return d.Name == "GD_MSAA" && d.Value != std::to_string( g_MsaaReplay ); } );
    } );
    // The dry twins are only built beside lit shaders that carry the weather code (D3D12PipelineState)
    if ( !( settingsKey & ( kKeyWetness | kKeySnow ) ) )
        std::erase_if( jobs, []( const ShaderJob& j ) { return std::ranges::any_of( j.Defines, []( const ShaderDefine& d ) { return d.Name == "SCENE_DRY"; } ); } );
    if ( jobs.empty() ) return false;

    // Read every source on this thread (see g_Overlay), dropping the jobs whose shader file no longer exists.
    std::unordered_map<std::string, std::string> sources;
    PrimeSource( "include/HeapCheck.hlsl", sources, 0 );
    size_t dropped = 0;
    jobs.erase( std::remove_if( jobs.begin(), jobs.end(), [&]( const ShaderJob& j ) {
        PrimeSource( j.File, sources, 0 );
        const bool gone = sources.count( j.File ) == 0;
        dropped += gone ? 1 : 0;
        return gone;
    } ), jobs.end() );
    if ( dropped ) {
        std::lock_guard<std::mutex> lock( g_ManifestMutex );
        g_Manifest.erase( std::remove_if( g_Manifest.begin(), g_Manifest.end(), [&]( const ShaderJob& j ) {
            return sources.count( j.File ) == 0;
        } ), g_Manifest.end() );
        g_ManifestIds.clear();
        for ( const ShaderJob& j : g_Manifest ) g_ManifestIds.insert( JobLine( j ) );
        g_ManifestDirty = true;
        Logging::Inf( "D3D12 shader precompile: dropped {} manifest entries whose shader file is gone.", dropped );
    }
    if ( jobs.empty() ) return false;

    {
        std::lock_guard<std::mutex> lock( g_OverlayMutex );
        g_Overlay = std::move( sources );
        g_OverlayActive.store( true, std::memory_order_release );
    }

    const unsigned hw = std::max( 1u, std::thread::hardware_concurrency() );
    const unsigned wanted = background ? std::clamp( hw / 2u, 1u, 4u ) : std::clamp( hw > 1u ? hw - 1u : 1u, 1u, 12u );
    const unsigned count = std::min<unsigned>( wanted, static_cast<unsigned>( jobs.size() ) );

    g_Batch.Jobs = std::move( jobs );
    g_Batch.Next = 0;
    g_Batch.Total = static_cast<uint32_t>( g_Batch.Jobs.size() );
    g_Batch.Done = 0;
    g_Batch.Compiled = 0;
    g_Batch.Cancel = false;
    g_Batch.Reason = reason ? reason : "";
    g_Batch.StartMs = NowMs();
    g_Batch.SettingsKey = settingsKey;
    g_Batch.IL = m_IL;
    g_Batch.WorkersLeft = count;
    g_Batch.Active.store( true, std::memory_order_release );

    const ShaderIL il = m_IL;
    try {
        for ( unsigned i = 0; i < count; ++i )
            g_Batch.Threads.emplace_back( [il, background] { PrecompileWorker( il, background ); } );
    } catch ( const std::system_error& ) {
        // Out of threads: whatever started finishes the batch; with none, give up and let the engine compile inline.
        if ( g_Batch.Threads.empty() ) {
            g_Batch.Active.store( false, std::memory_order_release );
            std::lock_guard<std::mutex> lock( g_OverlayMutex );
            g_OverlayActive.store( false, std::memory_order_release );
            g_Overlay.clear();
            return false;
        }
        g_Batch.WorkersLeft.fetch_sub( count - static_cast<unsigned>( g_Batch.Threads.size() ) );
    }
    Logging::Inf( "D3D12 shader precompile ({}): {} shaders on {} threads.", g_Batch.Reason.load(), g_Batch.Total.load(), g_Batch.Threads.size() );
    return true;
}

void D3D12ShaderBackend::WaitForPrecompile() {
    while ( g_Batch.Active.load( std::memory_order_acquire ) ) std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
    JoinBatchThreads();
}

void D3D12ShaderBackend::CancelPrecompile() {
    g_Batch.Cancel.store( true );
    WaitForPrecompile();
}

D3D12ShaderBackend::PrecompileStatus D3D12ShaderBackend::GetPrecompileStatus() {
    PrecompileStatus st;
    st.Active = g_Batch.Active.load( std::memory_order_acquire );
    if ( !st.Active ) return st;
    st.Total = g_Batch.Total.load();
    st.Done = g_Batch.Done.load();
    st.Compiled = g_Batch.Compiled.load();
    st.Reason = g_Batch.Reason.load();
    st.ElapsedMs = static_cast<uint32_t>( std::max<int64_t>( 0, NowMs() - g_Batch.StartMs.load() ) );
    return st;
}

void D3D12ShaderBackend::SaveManifest() {
    std::string text;
    ShaderIL il;
    {
        std::lock_guard<std::mutex> lock( g_ManifestMutex );
        if ( !g_ManifestLoaded || !g_ManifestDirty ) return;
        il = g_ManifestIL;
        for ( const ShaderJob& j : g_Manifest ) { text += JobLine( j ); text += '\n'; }
        g_ManifestDirty = false;
    }
    const std::string path = ManifestPath( il ), tmp = path + ".tmp";
    {
        std::ofstream out( tmp, std::ios::binary | std::ios::trunc );
        if ( !out ) { std::lock_guard<std::mutex> lock( g_ManifestMutex ); g_ManifestDirty = true; return; }
        out.write( text.data(), static_cast<std::streamsize>( text.size() ) );
        if ( !out ) { std::lock_guard<std::mutex> lock( g_ManifestMutex ); g_ManifestDirty = true; return; }
    }
    if ( !MoveFileExA( tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING ) ) {
        DeleteFileA( tmp.c_str() );
        std::lock_guard<std::mutex> lock( g_ManifestMutex );
        g_ManifestDirty = true;
    }
}

void D3D12ShaderBackend::HoldSources( bool hold ) {
    g_HoldSources.store( hold );
    if ( !hold && !g_Batch.Active.load() ) DropOverlay();
}

void D3D12ShaderBackend::BeginPipelineBuild() {
    g_PipeDone = 0;
    g_PipeTotal = g_PipeLastTotal.load();
    g_PipeStartMs = NowMs();
    g_PipeActive.store( true, std::memory_order_release );
}

void D3D12ShaderBackend::PipelineBuildStep() {
    const uint32_t done = g_PipeDone.fetch_add( 1 ) + 1;
    uint32_t total = g_PipeTotal.load();
    while ( done > total && !g_PipeTotal.compare_exchange_weak( total, done ) ) {}   // the estimate was low
}

void D3D12ShaderBackend::EndPipelineBuild() {
    if ( g_PipeDone.load() > 0 ) g_PipeLastTotal = g_PipeDone.load();
    g_PipeActive.store( false, std::memory_order_release );
}

D3D12ShaderBackend::PipelineBuildStatus D3D12ShaderBackend::GetPipelineBuildStatus() {
    PipelineBuildStatus st;
    st.Active = g_PipeActive.load( std::memory_order_acquire );
    if ( !st.Active ) return st;
    st.Done = g_PipeDone.load();
    st.Total = std::max( g_PipeTotal.load(), 1u );
    st.ElapsedMs = static_cast<uint32_t>( std::max<int64_t>( 0, NowMs() - g_PipeStartMs.load() ) );
    return st;
}

void D3D12ShaderBackend::StopPrecompile() {
    g_Batch.Cancel.store( true );
}
