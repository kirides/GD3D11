#include "../pch.h"
#include "VulkanDevice.h"
#include "../D3D12Engine/D3D12ShaderBackend.h"
#include "../RHI/GpuDebug.h"
#include "../Engine.h"
#include "../GothicAPI.h"

#include <dxgi1_6.h>
#include <algorithm>
#include <map>
#include <unordered_set>
#include <memory>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {
    constexpr uint32_t kRequiredApiVersion = VK_API_VERSION_1_3;
    // Requested as the instance apiVersion so 1.4 devices expose their 1.4 core features.
    constexpr uint32_t kRequestedApiVersion = VK_API_VERSION_1_4;
    // The widest D3D12 root signature lowers to 18 push descriptors (plan 5.3); the spec minimum is 32.
    constexpr uint32_t kRequiredPushDescriptors = 18;

    bool LoadLoader( std::string* reason ) {
        static const VkResult s_result = volkInitialize();
        if ( s_result != VK_SUCCESS ) {
            if ( reason ) *reason = "vulkan-1.dll could not be loaded (no Vulkan driver installed)";
            return false;
        }
        return true;
    }

    bool HasExtension( const std::vector<VkExtensionProperties>& list, const char* name ) {
        return std::any_of( list.begin(), list.end(),
            [name]( const VkExtensionProperties& e ) { return strcmp( e.extensionName, name ) == 0; } );
    }

    std::vector<VkExtensionProperties> InstanceExtensions( const char* layer ) {
        uint32_t count = 0;
        vkEnumerateInstanceExtensionProperties( layer, &count, nullptr );
        std::vector<VkExtensionProperties> list( count );
        vkEnumerateInstanceExtensionProperties( layer, &count, list.data() );
        list.resize( count );
        return list;
    }

    bool HasValidationLayer() {
        uint32_t count = 0;
        vkEnumerateInstanceLayerProperties( &count, nullptr );
        std::vector<VkLayerProperties> layers( count );
        vkEnumerateInstanceLayerProperties( &count, layers.data() );
        return std::any_of( layers.begin(), layers.begin() + count,
            []( const VkLayerProperties& l ) { return strcmp( l.layerName, "VK_LAYER_KHRONOS_validation" ) == 0; } );
    }

    /** Layers can be injected from outside (overlays, Vulkan Configurator, env vars); a forced validation layer is very slow. */
    void LogInstanceLayers() {
        static bool s_Logged = false;
        if ( s_Logged ) return;
        s_Logged = true;
        uint32_t count = 0;
        vkEnumerateInstanceLayerProperties( &count, nullptr );
        std::vector<VkLayerProperties> layers( count );
        vkEnumerateInstanceLayerProperties( &count, layers.data() );
        std::string names;
        bool configurator = false;
        for ( uint32_t i = 0; i < count; ++i ) {
            if ( !names.empty() ) names += ", ";
            names += layers[i].layerName;
            configurator |= strcmp( layers[i].layerName, "VK_LAYER_LUNARG_override" ) == 0;
        }
        Logging::Inf( "Vulkan: instance layers available: {}.", names.empty() ? "none" : names );
        if ( configurator )
            Logging::Wrn( "Vulkan: Vulkan Configurator is overriding layers (VK_LAYER_LUNARG_override); forced validation is very slow." );
        for ( const char* env : { "VK_INSTANCE_LAYERS", "VK_LOADER_LAYERS_ENABLE" } ) {
            char value[512] = {};
            if ( GetEnvironmentVariableA( env, value, sizeof( value ) ) )
                Logging::Wrn( "Vulkan: {}={} forces layers into the game.", env, value );
        }
    }

    bool CommandLineHas( const char* upper, const char* lower ) {
        const char* cmd = GetCommandLineA();
        return strstr( cmd, upper ) || strstr( cmd, lower );
    }

    /** -VKOFF=name[,name...]: pretend an optional feature is missing, to test the fallbacks on any GPU. Names:
        safe (only required extensions), mutable, fp16, heapubo, nulldesc, sparse, eds3, divisor, m5, swapm1,
        dgc, budget, fault, timestamps, push128 (128 push-constant bytes, the spec minimum). */
    bool FeatureOff( const char* name ) {
        static const std::string list = [] {
            std::string cmd = GetCommandLineA();
            for ( char& c : cmd ) c = static_cast<char>( tolower( static_cast<unsigned char>( c ) ) );
            const size_t at = cmd.find( "-vkoff=" );
            if ( at == std::string::npos ) return std::string();
            const size_t start = at + 7;
            const size_t end = cmd.find_first_of( " \t\"", start );
            return "," + cmd.substr( start, end == std::string::npos ? std::string::npos : end - start ) + ",";
        }();
        return !list.empty() && list.find( std::string( "," ) + name + "," ) != std::string::npos;
    }

    /** Dev builds validate by default; -VKVALIDATION / -VKNOVALIDATION or GD3D11_VULKAN_VALIDATION=1|0 override that. */
    bool ValidationRequested() {
        if ( CommandLineHas( "-VKNOVALIDATION", "-vknovalidation" ) ) return false;
        if ( CommandLineHas( "-VKVALIDATION", "-vkvalidation" ) ) return true;
        char env[8] = {};
        if ( GetEnvironmentVariableA( "GD3D11_VULKAN_VALIDATION", env, sizeof( env ) ) ) return env[0] != '0';
#ifdef DEBUG_D3D11
        return true;
#else
        return false;
#endif
    }

    /** RenderDoc injects renderdoc.dll at launch; its implicit Vulkan layer then sits above any validation layer. */
    bool RenderDocPresent() { return GetModuleHandleA( "renderdoc.dll" ) != nullptr; }

    VKAPI_ATTR VkBool32 VKAPI_CALL DebugMessengerCallback( VkDebugUtilsMessageSeverityFlagBitsEXT severity,
        VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* data, void* ) {
        const char* id = data && data->pMessageIdName ? data->pMessageIdName : "";
        const char* msg = data && data->pMessage ? data->pMessage : "";

        // Per-frame errors would flood Log.txt; keep the first few of each message ID.
        constexpr uint32_t kMaxRepeats = 10;
        static std::mutex s_Mutex;
        static std::unordered_map<uint32_t, uint32_t> s_Counts;
        const uint32_t key = data && data->messageIdNumber ? static_cast<uint32_t>( data->messageIdNumber )
            : static_cast<uint32_t>( std::hash<std::string_view>{}( id ) );
        uint32_t seen;
        {
            std::lock_guard<std::mutex> lock( s_Mutex );
            seen = ++s_Counts[key];
        }
        if ( seen > kMaxRepeats ) return VK_FALSE;
        const char* suffix = seen == kMaxRepeats ? " (further repeats suppressed)" : "";
        std::string objects;
        for ( uint32_t i = 0; data && i < data->objectCount; ++i ) {
            if ( !data->pObjects[i].pObjectName ) continue;
            objects += objects.empty() ? " [objects: " : ", ";
            objects += data->pObjects[i].pObjectName;
        }
        if ( !objects.empty() ) objects += "]";

        if ( severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT ) {
            Logging::Err( "Vulkan validation [{}]: {}{}{}", id, msg, objects, suffix );
        } else if ( severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT ) {
            Logging::Wrn( "Vulkan validation [{}]: {}{}{}", id, msg, objects, suffix );
        }
        return VK_FALSE;
    }

    // VK_EXT_device_address_binding_report: every GPU VA range by object, so a device-fault address can be named.
    struct AddressBinding { uint64_t Size; VkObjectType Type; uint64_t Handle; bool Bound; uint32_t Seq; };
    std::mutex s_BindingMutex;
    std::map<uint64_t, AddressBinding> s_Bindings;   // base address -> last bind/unbind there
    std::unordered_map<uint64_t, std::string> s_ObjectNames;   // handle -> last debug name
    uint32_t s_BindingSeq = 0;
    constexpr size_t kMaxBindings = 200000;
    size_t s_NamePruneAt = 16384;   // s_ObjectNames size that triggers the next prune

    /** Names are only read for handles a binding entry still points at; drop the rest once the table has doubled, or
        every destroyed buffer and image would keep its name forever (tens of thousands per world load). Caller holds
        s_BindingMutex. */
    void PruneObjectNamesLocked() {
        if ( s_ObjectNames.size() < s_NamePruneAt ) return;
        std::unordered_set<uint64_t> referenced;
        referenced.reserve( s_Bindings.size() );
        for ( const auto& [base, b] : s_Bindings ) referenced.insert( b.Handle );
        std::erase_if( s_ObjectNames, [&]( const auto& e ) { return !referenced.contains( e.first ); } );
        s_NamePruneAt = std::max<size_t>( 16384, s_ObjectNames.size() * 2 );
    }

    VKAPI_ATTR VkBool32 VKAPI_CALL AddressBindingCallback( VkDebugUtilsMessageSeverityFlagBitsEXT,
        VkDebugUtilsMessageTypeFlagsEXT type, const VkDebugUtilsMessengerCallbackDataEXT* data, void* ) {
        if ( !( type & VK_DEBUG_UTILS_MESSAGE_TYPE_DEVICE_ADDRESS_BINDING_BIT_EXT ) || !data ) return VK_FALSE;
        for ( auto* p = static_cast<const VkBaseInStructure*>( data->pNext ); p; p = p->pNext ) {
            if ( p->sType != VK_STRUCTURE_TYPE_DEVICE_ADDRESS_BINDING_CALLBACK_DATA_EXT ) continue;
            const auto* b = reinterpret_cast<const VkDeviceAddressBindingCallbackDataEXT*>( p );
            const VkDebugUtilsObjectNameInfoEXT* obj = data->objectCount ? &data->pObjects[0] : nullptr;
            std::lock_guard<std::mutex> lock( s_BindingMutex );
            if ( s_Bindings.size() >= kMaxBindings )
                std::erase_if( s_Bindings, []( const auto& e ) { return !e.second.Bound; } );
            s_Bindings[b->baseAddress] = { b->size, obj ? obj->objectType : VK_OBJECT_TYPE_UNKNOWN, obj ? obj->objectHandle : 0,
                b->bindingType == VK_DEVICE_ADDRESS_BINDING_TYPE_BIND_EXT, ++s_BindingSeq };
        }
        return VK_FALSE;
    }

    const char* ObjectTypeName( VkObjectType type ) {
        switch ( type ) {
        case VK_OBJECT_TYPE_BUFFER: return "buffer";
        case VK_OBJECT_TYPE_IMAGE: return "image";
        case VK_OBJECT_TYPE_DEVICE_MEMORY: return "memory";
        case VK_OBJECT_TYPE_QUERY_POOL: return "query pool";
        case VK_OBJECT_TYPE_COMMAND_BUFFER: return "command buffer";
        case VK_OBJECT_TYPE_DESCRIPTOR_POOL: return "descriptor pool";
        default: return "object";
        }
    }

    VkDebugUtilsMessengerCreateInfoEXT MessengerCreateInfo() {
        VkDebugUtilsMessengerCreateInfoEXT mci = { VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT };
        mci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        mci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT
            | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        mci.pfnUserCallback = &DebugMessengerCallback;
        return mci;
    }

    struct InstanceSetup {
        VkInstance Instance = VK_NULL_HANDLE;
        bool DebugUtils = false;
        bool SwapchainColorSpace = false;
        bool SurfaceCapabilities2 = false;
        bool SurfaceMaintenance1Khr = false;
        bool SurfaceMaintenance1Ext = false;
        bool Validation = false;
        bool RenderDoc = false;
    };

    bool CreateInstance( bool allowValidation, InstanceSetup& out, std::string* reason ) {
        uint32_t loaderVersion = VK_API_VERSION_1_0;
        if ( vkEnumerateInstanceVersion ) vkEnumerateInstanceVersion( &loaderVersion );
        if ( loaderVersion < kRequiredApiVersion ) {
            if ( reason ) *reason = "the Vulkan loader only supports " + VkUtil::VersionToString( loaderVersion ) + " (1.3 is required)";
            return false;
        }
        LogInstanceLayers();

        const auto available = InstanceExtensions( nullptr );
        std::vector<const char*> extensions;
        for ( const char* required : { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME } ) {
            if ( !HasExtension( available, required ) ) {
                if ( reason ) *reason = std::string( "the Vulkan loader lacks " ) + required;
                return false;
            }
            extensions.push_back( required );
        }
        out.DebugUtils = HasExtension( available, VK_EXT_DEBUG_UTILS_EXTENSION_NAME );
        if ( out.DebugUtils ) extensions.push_back( VK_EXT_DEBUG_UTILS_EXTENSION_NAME );
        out.SwapchainColorSpace = HasExtension( available, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME );
        if ( out.SwapchainColorSpace ) extensions.push_back( VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME );
        // Surface queries for VK_KHR_present_id2/present_wait2 support.
        out.SurfaceCapabilities2 = HasExtension( available, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME );
        if ( out.SurfaceCapabilities2 ) extensions.push_back( VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME );
        // Instance half of swapchain_maintenance1; the device picks the matching KHR or EXT flavour.
        out.SurfaceMaintenance1Khr = out.SurfaceCapabilities2 && HasExtension( available, VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME );
        if ( out.SurfaceMaintenance1Khr ) extensions.push_back( VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME );
        out.SurfaceMaintenance1Ext = out.SurfaceCapabilities2 && HasExtension( available, VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME );
        if ( out.SurfaceMaintenance1Ext ) extensions.push_back( VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME );

        // Validation needs the SDK's 32-bit layer, which usually isn't installed; skip quietly without it.
        std::vector<const char*> layers;
        bool validationFeatures = false;
        if ( allowValidation && ValidationRequested() ) {
            if ( HasValidationLayer() ) {
                layers.push_back( "VK_LAYER_KHRONOS_validation" );
                out.Validation = true;
                validationFeatures = HasExtension( InstanceExtensions( "VK_LAYER_KHRONOS_validation" ),
                    VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME );
                if ( validationFeatures ) extensions.push_back( VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME );
            } else {
                Logging::Inf( "Vulkan: validation requested but no 32-bit VK_LAYER_KHRONOS_validation is registered "
                    "(point VK_ADD_LAYER_PATH at the SDK's 32-bit layer folder)." );
            }
        }

        VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
        app.pApplicationName = "Gothic";
        app.pEngineName = "GD3D11";
        app.engineVersion = VK_MAKE_API_VERSION( 0, 17, 0, 0 );
        app.apiVersion = kRequestedApiVersion;   // 1.1+ loaders accept a newer apiVersion than they implement

        // Synchronization validation on, GPU-assisted validation off (plan 5.10).
        const VkValidationFeatureEnableEXT enables[] = { VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT };
        VkValidationFeaturesEXT validation = { VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT };
        validation.enabledValidationFeatureCount = 1;
        validation.pEnabledValidationFeatures = enables;
        // Chained messenger covers vkCreateInstance/vkDestroyInstance themselves.
        VkDebugUtilsMessengerCreateInfoEXT messenger = MessengerCreateInfo();
        messenger.pNext = validationFeatures ? &validation : nullptr;

        VkInstanceCreateInfo ci = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
        ci.pNext = out.Validation && out.DebugUtils ? static_cast<const void*>( &messenger )
            : validationFeatures ? &validation : nullptr;
        ci.pApplicationInfo = &app;
        ci.enabledExtensionCount = static_cast<uint32_t>( extensions.size() );
        ci.ppEnabledExtensionNames = extensions.data();
        ci.enabledLayerCount = static_cast<uint32_t>( layers.size() );
        ci.ppEnabledLayerNames = layers.data();

        // -VKNONVPRESENT: keep NVIDIA's "layered on DXGI" present layer out of the process. It presents through its
        // own D3D device, which in the 32-bit game also maps the driver's shader cache into our address space
        // (AMD's driver does the same inside vkCreateSwapchainKHR: 640 MiB of DxcCache files on KDESK). The loader
        // reads VK_LOADER_LAYERS_DISABLE at instance creation (loader 1.3.234+).
        const bool noNvPresent = CommandLineHas( "-VKNONVPRESENT", "-vknonvpresent" )
            || ( Engine::GAPI && Engine::GAPI->GetRendererState().RendererSettings.VulkanNoNvPresentLayer );
        if ( noNvPresent ) {
            char current[1024] = {};
            const DWORD n = GetEnvironmentVariableA( "VK_LOADER_LAYERS_DISABLE", current, sizeof( current ) );
            std::string value = n && n < sizeof( current ) ? std::string( current ) + ",VK_LAYER_NV_present" : "VK_LAYER_NV_present";
            SetEnvironmentVariableA( "VK_LOADER_LAYERS_DISABLE", value.c_str() );
            Logging::Inf( "Vulkan: native present (-VKNONVPRESENT or [Debug] VulkanNoNvPresentLayer): VK_LAYER_NV_present disabled "
                "(VK_LOADER_LAYERS_DISABLE={}).", value );
        }

        const VkResult r = vkCreateInstance( &ci, nullptr, &out.Instance );
        if ( r != VK_SUCCESS ) {
            if ( reason ) *reason = std::string( "vkCreateInstance failed (" ) + VkUtil::ResultToString( r ) + ")";
            return false;
        }
        volkLoadInstance( out.Instance );
        out.RenderDoc = RenderDocPresent();
        Logging::Inf( "Vulkan: instance created (loader {}{}{}{}{}).", VkUtil::VersionToString( loaderVersion ),
            out.DebugUtils ? ", debug utils" : "", out.SwapchainColorSpace ? ", swapchain colour spaces" : "",
            out.Validation ? ", VALIDATION LAYER" : "", out.RenderDoc ? ", RenderDoc" : "" );
        return true;
    }

    /** Everything we query about one physical device. Heap-allocated: the query chain points into itself. */
    struct DeviceInfo {
        VkPhysicalDevice Device = VK_NULL_HANDLE;
        VkPhysicalDeviceProperties2 Props = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
        VkPhysicalDeviceVulkan11Properties Props11 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES };
        VkPhysicalDeviceVulkan12Properties Props12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES };
        VkPhysicalDeviceVulkan13Properties Props13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES };
        VkPhysicalDeviceVulkan14Properties Props14 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_PROPERTIES };
        VkPhysicalDevicePushDescriptorPropertiesKHR PushProps = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR };
        VkPhysicalDeviceFeatures2 Features = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
        VkPhysicalDeviceVulkan11Features Features11 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES };
        VkPhysicalDeviceVulkan12Features Features12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
        VkPhysicalDeviceVulkan13Features Features13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
        VkPhysicalDeviceVulkan14Features Features14 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES };
        VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT Mutable = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT };
        VkPhysicalDeviceRobustness2FeaturesKHR Robustness2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_KHR };
        VkPhysicalDeviceFaultFeaturesEXT Fault = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT };
        VkPhysicalDeviceAddressBindingReportFeaturesEXT AddressBinding = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ADDRESS_BINDING_REPORT_FEATURES_EXT };
        VkPhysicalDeviceDeviceGeneratedCommandsFeaturesEXT Dgc = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_GENERATED_COMMANDS_FEATURES_EXT };
        VkPhysicalDeviceDeviceGeneratedCommandsPropertiesEXT DgcProps = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_GENERATED_COMMANDS_PROPERTIES_EXT };
        VkPhysicalDeviceMaintenance5FeaturesKHR Maintenance5 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR };
        VkPhysicalDeviceMemoryPriorityFeaturesEXT MemoryPriority = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PRIORITY_FEATURES_EXT };
        VkPhysicalDeviceExtendedDynamicState3FeaturesEXT Eds3 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT };
        VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR Divisor = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR };
        const char* DivisorExtension = nullptr;   // KHR, or the older EXT
        VkPhysicalDevicePageableDeviceLocalMemoryFeaturesEXT Pageable = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PAGEABLE_DEVICE_LOCAL_MEMORY_FEATURES_EXT };
        VkPhysicalDevicePresentIdFeaturesKHR PresentId = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR };
        VkPhysicalDevicePresentWaitFeaturesKHR PresentWait = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR };
        VkPhysicalDevicePresentId2FeaturesKHR PresentId2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR };
        VkPhysicalDevicePresentWait2FeaturesKHR PresentWait2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_2_FEATURES_KHR };
        VkPhysicalDeviceSwapchainMaintenance1FeaturesKHR SwapchainMaintenance1 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_KHR };
        VkPhysicalDeviceDiagnosticsConfigFeaturesNV DiagnosticsConfig = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DIAGNOSTICS_CONFIG_FEATURES_NV };
        VkPhysicalDeviceDescriptorHeapFeaturesEXT Heap = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT };
        VkPhysicalDeviceDescriptorHeapPropertiesEXT HeapProps = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_PROPERTIES_EXT };
        VkPhysicalDeviceShaderUntypedPointersFeaturesKHR UntypedPointers = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_UNTYPED_POINTERS_FEATURES_KHR };
        VkPhysicalDeviceMemoryProperties Memory = {};
        std::vector<VkExtensionProperties> Extensions;

        const char* MutableExtension = nullptr;       // EXT, or the older VALVE alias
        const char* Robustness2Extension = nullptr;   // KHR, or the older EXT
        uint32_t GraphicsFamily = UINT32_MAX;
        uint32_t TransferFamily = UINT32_MAX;
        bool     TimestampQueries = false;
        bool     GraphicsSparse = false;   // the graphics family takes vkQueueBindSparse
        uint64_t DeviceLocalBytes = 0;
        std::vector<std::string> Missing;

        bool Has( const char* ext ) const { return HasExtension( Extensions, ext ); }
        const char* Name() const { return Props.properties.deviceName; }
        uint32_t ApiVersion() const { return Props.properties.apiVersion; }
        bool Core14() const { return ApiVersion() >= VK_API_VERSION_1_4; }
        // Promoted to 1.4 core: usable without their extension names being listed.
        bool PushDescriptorCore() const { return Core14() && Features14.pushDescriptor; }
        bool Maintenance5Core() const { return Core14() && Features14.maintenance5; }
        bool DivisorCore() const { return Core14() && Features14.vertexAttributeInstanceRateDivisor; }
        bool PresentWaitSupported() const {
            return Has( VK_KHR_PRESENT_ID_EXTENSION_NAME ) && Has( VK_KHR_PRESENT_WAIT_EXTENSION_NAME )
                && PresentId.presentId && PresentWait.presentWait;
        }
        bool PresentWait2Supported() const {
            return Has( VK_KHR_PRESENT_ID_2_EXTENSION_NAME ) && Has( VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME )
                && PresentId2.presentId2 && PresentWait2.presentWait2;
        }
        bool PushDescriptors() const { return PushDescriptorCore() || Has( VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME ); }
        /** VK_EXT_descriptor_heap with what DXC's -fspv-use-descriptor-heap SPIR-V needs. */
        bool DescriptorHeapSupported() const {
            return Has( VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME ) && Heap.descriptorHeap
                && Has( VK_KHR_SHADER_UNTYPED_POINTERS_EXTENSION_NAME ) && UntypedPointers.shaderUntypedPointers
                && Features12.bufferDeviceAddress;
        }
        uint32_t MaxPushDescriptors() const { return PushDescriptorCore() ? Props14.maxPushDescriptors : PushProps.maxPushDescriptors; }
    };

    const char* DeviceTypeName( VkPhysicalDeviceType type ) {
        switch ( type ) {
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return "discrete";
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "integrated";
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return "virtual";
        case VK_PHYSICAL_DEVICE_TYPE_CPU: return "CPU";
        default: return "other";
        }
    }

    void QueryDevice( VkPhysicalDevice device, DeviceInfo& info ) {
        info.Device = device;
        vkGetPhysicalDeviceProperties( device, &info.Props.properties );
        vkGetPhysicalDeviceMemoryProperties( device, &info.Memory );
        for ( uint32_t i = 0; i < info.Memory.memoryHeapCount; ++i )
            if ( info.Memory.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT )
                info.DeviceLocalBytes += info.Memory.memoryHeaps[i].size;

        uint32_t count = 0;
        vkEnumerateDeviceExtensionProperties( device, nullptr, &count, nullptr );
        info.Extensions.resize( count );
        vkEnumerateDeviceExtensionProperties( device, nullptr, &count, info.Extensions.data() );
        info.Extensions.resize( count );

        // The 1.2/1.3 structs are only valid on a device that reports that version.
        if ( info.ApiVersion() < kRequiredApiVersion ) return;

        info.MutableExtension = info.Has( VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME ) ? VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME
            : info.Has( VK_VALVE_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME ) ? VK_VALVE_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME : nullptr;
        info.Robustness2Extension = info.Has( VK_KHR_ROBUSTNESS_2_EXTENSION_NAME ) ? VK_KHR_ROBUSTNESS_2_EXTENSION_NAME
            : info.Has( VK_EXT_ROBUSTNESS_2_EXTENSION_NAME ) ? VK_EXT_ROBUSTNESS_2_EXTENSION_NAME : nullptr;

        info.Props.pNext = &info.Props11;
        info.Props11.pNext = &info.Props12;
        info.Props12.pNext = &info.Props13;
        void** propsTail = &info.Props13.pNext;
        if ( info.Core14() ) { *propsTail = &info.Props14; propsTail = &info.Props14.pNext; }
        if ( info.Has( VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME ) ) { *propsTail = &info.PushProps; propsTail = &info.PushProps.pNext; }
        if ( info.Has( VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME ) ) { *propsTail = &info.DgcProps; propsTail = &info.DgcProps.pNext; }
        if ( info.Has( VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME ) ) { *propsTail = &info.HeapProps; propsTail = &info.HeapProps.pNext; }
        vkGetPhysicalDeviceProperties2( device, &info.Props );

        void** tail = &info.Features13.pNext;
        info.Features.pNext = &info.Features11;
        info.Features11.pNext = &info.Features12;
        info.Features12.pNext = &info.Features13;
        if ( info.Core14() ) { *tail = &info.Features14; tail = &info.Features14.pNext; }
        if ( info.MutableExtension ) { *tail = &info.Mutable; tail = &info.Mutable.pNext; }
        if ( info.Robustness2Extension ) { *tail = &info.Robustness2; tail = &info.Robustness2.pNext; }
        if ( info.Has( VK_EXT_DEVICE_FAULT_EXTENSION_NAME ) ) { *tail = &info.Fault; tail = &info.Fault.pNext; }
        if ( info.Has( VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME ) ) { *tail = &info.AddressBinding; tail = &info.AddressBinding.pNext; }
        if ( info.Has( VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME ) ) { *tail = &info.Dgc; tail = &info.Dgc.pNext; }
        if ( info.Has( VK_KHR_MAINTENANCE_5_EXTENSION_NAME ) ) { *tail = &info.Maintenance5; tail = &info.Maintenance5.pNext; }
        if ( info.Has( VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME ) ) { *tail = &info.MemoryPriority; tail = &info.MemoryPriority.pNext; }
        if ( info.Has( VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME ) ) { *tail = &info.Eds3; tail = &info.Eds3.pNext; }
        // The KHR and EXT feature structs share one layout (the EXT sType is the KHR one's alias).
        info.DivisorExtension = info.Has( VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME ) ? VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME
            : info.Has( VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME ) ? VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME : nullptr;
        if ( info.DivisorExtension ) { *tail = &info.Divisor; tail = &info.Divisor.pNext; }
        if ( info.Has( VK_EXT_PAGEABLE_DEVICE_LOCAL_MEMORY_EXTENSION_NAME ) ) { *tail = &info.Pageable; tail = &info.Pageable.pNext; }
        if ( info.Has( VK_KHR_PRESENT_ID_EXTENSION_NAME ) ) { *tail = &info.PresentId; tail = &info.PresentId.pNext; }
        if ( info.Has( VK_KHR_PRESENT_WAIT_EXTENSION_NAME ) ) { *tail = &info.PresentWait; tail = &info.PresentWait.pNext; }
        if ( info.Has( VK_KHR_PRESENT_ID_2_EXTENSION_NAME ) ) { *tail = &info.PresentId2; tail = &info.PresentId2.pNext; }
        if ( info.Has( VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME ) ) { *tail = &info.PresentWait2; tail = &info.PresentWait2.pNext; }
        if ( info.Has( VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME ) || info.Has( VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME ) ) {
            *tail = &info.SwapchainMaintenance1; tail = &info.SwapchainMaintenance1.pNext;
        }
        if ( info.Has( VK_NV_DEVICE_DIAGNOSTICS_CONFIG_EXTENSION_NAME ) ) { *tail = &info.DiagnosticsConfig; tail = &info.DiagnosticsConfig.pNext; }
        if ( info.Has( VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME ) ) { *tail = &info.Heap; tail = &info.Heap.pNext; }
        if ( info.Has( VK_KHR_SHADER_UNTYPED_POINTERS_EXTENSION_NAME ) ) { *tail = &info.UntypedPointers; tail = &info.UntypedPointers.pNext; }
        vkGetPhysicalDeviceFeatures2( device, &info.Features );

        vkGetPhysicalDeviceQueueFamilyProperties( device, &count, nullptr );
        std::vector<VkQueueFamilyProperties> families( count );
        vkGetPhysicalDeviceQueueFamilyProperties( device, &count, families.data() );
        for ( uint32_t i = 0; i < count; ++i ) {
            const VkQueueFlags flags = families[i].queueFlags;
            if ( info.GraphicsFamily == UINT32_MAX && ( flags & VK_QUEUE_GRAPHICS_BIT ) && ( flags & VK_QUEUE_COMPUTE_BIT )
                && vkGetPhysicalDeviceWin32PresentationSupportKHR( device, i ) ) {
                info.GraphicsFamily = i;
                info.TimestampQueries = families[i].timestampValidBits > 0;
                info.GraphicsSparse = ( flags & VK_QUEUE_SPARSE_BINDING_BIT ) != 0;
            }
            if ( info.TransferFamily == UINT32_MAX && ( flags & VK_QUEUE_TRANSFER_BIT )
                && !( flags & ( VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT ) ) ) {
                info.TransferFamily = i;
            }
        }
        if ( info.TransferFamily == UINT32_MAX ) info.TransferFamily = info.GraphicsFamily;
    }

    /** Records every missing requirement (plan 5.2, cross-checked against the SPIR-V capabilities the
        D3D12 shaders actually emit). An empty list means the device is usable. */
    bool HeapStorageBuffersSupported( const DeviceInfo& info );

    void CheckRequirements( DeviceInfo& info ) {
        auto require = [&info]( bool ok, const char* what ) { if ( !ok ) info.Missing.emplace_back( what ); };

        if ( info.ApiVersion() < kRequiredApiVersion ) {
            info.Missing.push_back( "Vulkan 1.3 (device reports " + VkUtil::VersionToString( info.ApiVersion() ) + ")" );
            return;
        }
        require( info.GraphicsFamily != UINT32_MAX, "a graphics+compute queue that can present to a window" );
        require( info.Has( VK_KHR_SWAPCHAIN_EXTENSION_NAME ), VK_KHR_SWAPCHAIN_EXTENSION_NAME );
        require( info.PushDescriptors(), "push descriptors (Vulkan 1.4 or " VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME ")" );
        // Mutable descriptors (VK_EXT_mutable_descriptor_type) and shaderFloat16 are optional: without them the bindless
        // heap is one array per descriptor type and shaders compile without 16-bit types (GTX 10xx and older).

        const VkPhysicalDeviceFeatures& f = info.Features.features;
        require( f.multiDrawIndirect, "multiDrawIndirect" );
        require( f.drawIndirectFirstInstance, "drawIndirectFirstInstance" );
        require( f.samplerAnisotropy, "samplerAnisotropy" );
        require( f.textureCompressionBC, "textureCompressionBC" );
        require( f.imageCubeArray, "imageCubeArray" );
        require( f.independentBlend, "independentBlend" );
        require( f.depthClamp, "depthClamp" );
        require( f.shaderClipDistance, "shaderClipDistance" );
        require( f.shaderStorageImageReadWithoutFormat, "shaderStorageImageReadWithoutFormat" );
        require( f.shaderStorageImageWriteWithoutFormat, "shaderStorageImageWriteWithoutFormat" );

        require( info.Features11.shaderDrawParameters, "shaderDrawParameters" );

        const VkPhysicalDeviceVulkan12Features& f12 = info.Features12;
        require( f12.timelineSemaphore, "timelineSemaphore" );
        require( f12.descriptorIndexing, "descriptorIndexing" );
        require( f12.runtimeDescriptorArray, "runtimeDescriptorArray" );
        require( f12.descriptorBindingPartiallyBound, "descriptorBindingPartiallyBound" );
        require( f12.descriptorBindingVariableDescriptorCount, "descriptorBindingVariableDescriptorCount" );
        require( f12.descriptorBindingUpdateUnusedWhilePending, "descriptorBindingUpdateUnusedWhilePending" );
        require( f12.descriptorBindingSampledImageUpdateAfterBind, "descriptorBindingSampledImageUpdateAfterBind" );
        require( f12.descriptorBindingStorageImageUpdateAfterBind, "descriptorBindingStorageImageUpdateAfterBind" );
        // The shaders read raw and structured buffers from the heap; there is no fallback for that.
        require( HeapStorageBuffersSupported( info ), "65536 update-after-bind storage buffers (descriptor heap)" );
        require( f12.shaderSampledImageArrayNonUniformIndexing, "shaderSampledImageArrayNonUniformIndexing" );
        require( f12.scalarBlockLayout, "scalarBlockLayout" );
        require( f12.drawIndirectCount, "drawIndirectCount" );
        require( f12.shaderOutputLayer, "shaderOutputLayer" );
        require( f12.separateDepthStencilLayouts, "separateDepthStencilLayouts" );

        const VkPhysicalDeviceVulkan13Features& f13 = info.Features13;
        require( f13.dynamicRendering, "dynamicRendering" );
        require( f13.synchronization2, "synchronization2" );
        require( f13.maintenance4, "maintenance4" );
        require( f13.shaderDemoteToHelperInvocation, "shaderDemoteToHelperInvocation" );

        // Wave intrinsics: the compute passes use WaveActiveBallot & co.
        require( ( info.Props11.subgroupSupportedStages & VK_SHADER_STAGE_COMPUTE_BIT )
            && ( info.Props11.subgroupSupportedOperations & VK_SUBGROUP_FEATURE_BALLOT_BIT ), "subgroup ballot in compute" );

        const VkPhysicalDeviceLimits& l = info.Props.properties.limits;
        const auto& l12 = info.Props12;
        const uint32_t heap = VulkanDevice::kBindlessHeapSize;
        require( l.maxBoundDescriptorSets >= 2, "maxBoundDescriptorSets >= 2" );
        require( info.MaxPushDescriptors() >= kRequiredPushDescriptors, "maxPushDescriptors >= 18" );
        require( l12.maxDescriptorSetUpdateAfterBindSampledImages >= heap
            && l12.maxPerStageDescriptorUpdateAfterBindSampledImages >= heap, "65536 update-after-bind sampled images" );
        require( l12.maxDescriptorSetUpdateAfterBindStorageImages >= heap
            && l12.maxPerStageDescriptorUpdateAfterBindStorageImages >= heap, "65536 update-after-bind storage images" );
        require( l12.maxPerStageUpdateAfterBindResources >= heap, "maxPerStageUpdateAfterBindResources >= 65536" );
    }

    bool MutableDescriptorsSupported( const DeviceInfo& info ) {
        return info.MutableExtension && info.Mutable.mutableDescriptorType;
    }

    /** The typed heap (no mutable descriptors) gives storage buffers their own update-after-bind array. */
    bool HeapStorageBuffersSupported( const DeviceInfo& info ) {
        const uint32_t heap = VulkanDevice::kBindlessHeapSize;
        return info.Features12.descriptorBindingStorageBufferUpdateAfterBind
            && info.Props12.maxDescriptorSetUpdateAfterBindStorageBuffers >= heap
            && info.Props12.maxPerStageDescriptorUpdateAfterBindStorageBuffers >= heap;
    }

    bool HeapUniformBuffersSupported( const DeviceInfo& info ) {
        const uint32_t heap = VulkanDevice::kBindlessHeapSize;
        return info.Features12.descriptorBindingUniformBufferUpdateAfterBind
            && info.Props12.maxDescriptorSetUpdateAfterBindUniformBuffers >= heap
            && info.Props12.maxPerStageDescriptorUpdateAfterBindUniformBuffers >= heap;
    }

    /** DXGI's high-performance adapter, so Vulkan runs on the GPU D3D11/D3D12 would pick. */
    bool GetPreferredAdapterLuid( LUID& out ) {
        typedef HRESULT( WINAPI* PFN_CREATE_DXGI_FACTORY1 )( REFIID riid, void** ppFactory );
        HMODULE dxgi = LoadLibraryA( "dxgi.dll" );
        auto create = dxgi ? reinterpret_cast<PFN_CREATE_DXGI_FACTORY1>( GetProcAddress( dxgi, "CreateDXGIFactory1" ) ) : nullptr;
        ComPtr<IDXGIFactory6> factory;
        if ( !create || FAILED( create( IID_PPV_ARGS( factory.GetAddressOf() ) ) ) ) return false;
        ComPtr<IDXGIAdapter1> adapter;
        for ( UINT i = 0; factory->EnumAdapterByGpuPreference( i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
            IID_PPV_ARGS( adapter.ReleaseAndGetAddressOf() ) ) != DXGI_ERROR_NOT_FOUND; ++i ) {
            DXGI_ADAPTER_DESC1 desc = {};
            if ( FAILED( adapter->GetDesc1( &desc ) ) || ( desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE ) ) continue;
            out = desc.AdapterLuid;
            return true;
        }
        return false;
    }

    bool LuidEquals( const DeviceInfo& info, const LUID& luid ) {
        return info.Props11.deviceLUIDValid && memcmp( info.Props11.deviceLUID, &luid, sizeof( LUID ) ) == 0;
    }

    void LogDevice( size_t index, const DeviceInfo& info ) {
        Logging::Inf( "Vulkan: GPU {}: \"{}\" ({}, API {}, driver {} {}, {} MiB device-local){}", index, info.Name(),
            DeviceTypeName( info.Props.properties.deviceType ), VkUtil::VersionToString( info.ApiVersion() ),
            info.Props12.driverName, info.Props12.driverInfo, info.DeviceLocalBytes / ( 1024ull * 1024ull ),
            info.Missing.empty() ? "" : " - rejected" );
        if ( !info.Missing.empty() ) {
            std::string list;
            for ( const auto& m : info.Missing ) list.append( list.empty() ? "" : ", " ).append( m );
            Logging::Inf( "Vulkan:   missing: {}", list );
        }
    }

    void LogCapabilities( const DeviceInfo& info ) {
        const VkPhysicalDeviceLimits& l = info.Props.properties.limits;
        auto yn = []( bool b ) { return b ? "yes" : "no"; };
        Logging::Inf( "Vulkan: queues: graphics family {}, transfer family {}{}; timestamps {}.", info.GraphicsFamily,
            info.TransferFamily, info.TransferFamily != info.GraphicsFamily ? " (dedicated)" : " (shared)", yn( info.TimestampQueries ) );
        Logging::Inf( "Vulkan: limits: maxPushDescriptors {}, maxPushConstantsSize {}, minUniformBufferOffsetAlignment {}, "
            "minStorageBufferOffsetAlignment {}, optimalBufferCopyRowPitchAlignment {}, nonCoherentAtomSize {}, maxImageArrayLayers {}.",
            info.MaxPushDescriptors(), l.maxPushConstantsSize, l.minUniformBufferOffsetAlignment,
            l.minStorageBufferOffsetAlignment, l.optimalBufferCopyRowPitchAlignment, l.nonCoherentAtomSize, l.maxImageArrayLayers );
        Logging::Inf( "Vulkan: update-after-bind limits: sampled {}, storage images {}, uniform buffers {}, storage buffers {}, "
            "per-stage resources {}.", info.Props12.maxDescriptorSetUpdateAfterBindSampledImages,
            info.Props12.maxDescriptorSetUpdateAfterBindStorageImages, info.Props12.maxDescriptorSetUpdateAfterBindUniformBuffers,
            info.Props12.maxDescriptorSetUpdateAfterBindStorageBuffers, info.Props12.maxPerStageUpdateAfterBindResources );
        Logging::Inf( "Vulkan: optional: mutable descriptors {}, shaderFloat16 {}, shaderInt16 {}.",
            yn( MutableDescriptorsSupported( info ) ), yn( info.Features12.shaderFloat16 ), yn( info.Features.features.shaderInt16 ) );
        Logging::Inf( "Vulkan: optional: heap UBOs {}, nullDescriptor {}, storageBuffer16BitAccess {}, fragmentStoresAndAtomics {}, "
            "depthBiasClamp {}, fillModeNonSolid {}.", yn( HeapUniformBuffersSupported( info ) ),
            yn( info.Robustness2Extension && info.Robustness2.nullDescriptor ), yn( info.Features11.storageBuffer16BitAccess ),
            yn( info.Features.features.fragmentStoresAndAtomics ), yn( info.Features.features.depthBiasClamp ),
            yn( info.Features.features.fillModeNonSolid ) );
        auto source = []( bool core, bool ext ) { return core ? "1.4 core" : ext ? "extension" : "no"; };
        Logging::Inf( "Vulkan: promoted: push descriptors {}, maintenance5 {}, vertex attribute divisor {}.",
            source( info.PushDescriptorCore(), info.Has( VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME ) ),
            source( info.Maintenance5Core(), info.Has( VK_KHR_MAINTENANCE_5_EXTENSION_NAME ) && info.Maintenance5.maintenance5 ),
            source( info.DivisorCore(), info.DivisorExtension && info.Divisor.vertexAttributeInstanceRateDivisor ) );

        static const char* const kOptionalExtensions[] = {
            VK_EXT_MEMORY_BUDGET_EXTENSION_NAME, VK_EXT_DEVICE_FAULT_EXTENSION_NAME, VK_AMD_BUFFER_MARKER_EXTENSION_NAME,
            VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME, VK_EXT_HDR_METADATA_EXTENSION_NAME,
            VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME,
            VK_KHR_PRESENT_ID_EXTENSION_NAME, VK_KHR_PRESENT_WAIT_EXTENSION_NAME, VK_KHR_PRESENT_ID_2_EXTENSION_NAME,
            VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME, VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME,
            VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME, VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME,
            VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME,
            VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME, VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME,
            VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME, VK_AMD_ANTI_LAG_EXTENSION_NAME, VK_NV_LOW_LATENCY_2_EXTENSION_NAME,
            VK_KHR_MAINTENANCE_6_EXTENSION_NAME, VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME,
            VK_KHR_SHADER_UNTYPED_POINTERS_EXTENSION_NAME,
        };
        std::string present, absent;
        for ( const char* ext : kOptionalExtensions ) {
            std::string& list = info.Has( ext ) ? present : absent;
            if ( !list.empty() ) list += ", ";
            list += ext;
        }
        Logging::Inf( "Vulkan: optional extensions present: {}", present.empty() ? "none" : present );
        Logging::Inf( "Vulkan: optional extensions absent: {}", absent.empty() ? "none" : absent );
    }

    /** Enumerates, evaluates and logs every GPU, then picks one. Returns nullptr (with reason) if none is usable. */
    std::unique_ptr<DeviceInfo> SelectDevice( VkInstance instance, std::string* reason ) {
        uint32_t count = 0;
        vkEnumeratePhysicalDevices( instance, &count, nullptr );
        std::vector<VkPhysicalDevice> devices( count );
        vkEnumeratePhysicalDevices( instance, &count, devices.data() );
        if ( count == 0 ) {
            if ( reason ) *reason = "no Vulkan physical device was found";
            return nullptr;
        }

        std::vector<std::unique_ptr<DeviceInfo>> infos;
        for ( uint32_t i = 0; i < count; ++i ) {
            auto info = std::make_unique<DeviceInfo>();
            QueryDevice( devices[i], *info );
            CheckRequirements( *info );
            LogDevice( i, *info );
            infos.push_back( std::move( info ) );
        }

        LUID preferred = {};
        const bool havePreferred = GetPreferredAdapterLuid( preferred );
        auto score = [&]( const DeviceInfo& info ) -> uint64_t {
            uint64_t s = info.DeviceLocalBytes / ( 1024ull * 1024ull );
            if ( info.Props.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ) s += 1ull << 40;
            else if ( info.Props.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ) s += 1ull << 39;
            if ( havePreferred && LuidEquals( info, preferred ) ) s += 1ull << 50;
            return s;
        };

        // Software rasterizers (SwiftShader, llvmpipe) are never picked: falling back to D3D11 is faster.
        auto pick = [&]( bool allowCpu ) {
            std::unique_ptr<DeviceInfo>* chosen = nullptr;
            for ( auto& info : infos ) {
                if ( !info->Missing.empty() ) continue;
                if ( !allowCpu && info->Props.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ) continue;
                if ( !chosen || score( *info ) > score( **chosen ) ) chosen = &info;
            }
            return chosen;
        };
        std::unique_ptr<DeviceInfo>* best = pick( false );
        if ( !best && ( best = pick( true ) ) != nullptr ) {
            Logging::Wrn( "Vulkan: only a software rasterizer (\"{}\") qualifies; not using it.", ( *best )->Name() );
            if ( reason ) *reason = "only a software Vulkan rasterizer is available";
            return nullptr;
        }
        if ( !best ) {
            if ( reason ) {
                const DeviceInfo& first = *infos.front();
                *reason = "no GPU meets the Vulkan requirements (\"" + std::string( first.Name() ) + "\" lacks "
                    + first.Missing.front() + ( first.Missing.size() > 1 ? " and more, see Log.txt" : "" ) + ")";
            }
            return nullptr;
        }
        Logging::Inf( "Vulkan: selected \"{}\"{}.", ( *best )->Name(),
            havePreferred && LuidEquals( **best, preferred ) ? " (DXGI's high-performance adapter)" : "" );
        LogCapabilities( **best );
        return std::move( *best );
    }
}

bool VulkanDevice::IsAvailable( std::string* outDescription, std::string* outReason ) {
    if ( !LoadLoader( outReason ) ) return false;

    InstanceSetup setup;
    if ( !CreateInstance( false, setup, outReason ) ) return false;
    std::unique_ptr<DeviceInfo> info = SelectDevice( setup.Instance, outReason );
    if ( info && outDescription ) *outDescription = info->Name();
    vkDestroyInstance( setup.Instance, nullptr );
    if ( !info ) return false;

    // The backend compiles the D3D12 HLSL to SPIR-V at runtime; a DXC without SPIR-V codegen can't run it.
    return D3D12ShaderBackend::IsSpirvCodegenAvailable( outReason );
}

VulkanDevice::~VulkanDevice() {
    Shutdown();
}

void VulkanDevice::Shutdown() {
    if ( m_Device ) {
        vkDeviceWaitIdle( m_Device );
        vkDestroyDevice( m_Device, nullptr );
        m_Device = VK_NULL_HANDLE;
    }
    if ( m_BindingMessenger ) {
        vkDestroyDebugUtilsMessengerEXT( m_Instance, m_BindingMessenger, nullptr );
        m_BindingMessenger = VK_NULL_HANDLE;
    }
    if ( m_Messenger ) {
        vkDestroyDebugUtilsMessengerEXT( m_Instance, m_Messenger, nullptr );
        m_Messenger = VK_NULL_HANDLE;
    }
    if ( m_Instance ) {
        vkDestroyInstance( m_Instance, nullptr );
        m_Instance = VK_NULL_HANDLE;
    }
}

void VulkanDevice::WaitIdle() {
    if ( m_Device ) vkDeviceWaitIdle( m_Device );
}

bool VulkanDevice::Init() {
    VkUtil::LogAddressSpace( "before Vulkan init" );

    std::string reason;
    if ( !LoadLoader( &reason ) ) {
        Logging::Wrn( "Vulkan: {}.", reason );
        return false;
    }
    if ( !D3D12ShaderBackend::IsSpirvCodegenAvailable( &reason ) ) {
        Logging::Wrn( "Vulkan: {}.", reason );
        return false;
    }

    InstanceSetup setup;
    if ( !CreateInstance( true, setup, &reason ) ) {
        Logging::Wrn( "Vulkan: {}.", reason );
        return false;
    }
    m_Instance = setup.Instance;
    m_Caps.DebugUtils = setup.DebugUtils;
    m_Caps.SwapchainColorSpace = setup.SwapchainColorSpace;
    m_Caps.SurfaceCapabilities2 = setup.SurfaceCapabilities2;
    m_Caps.Validation = setup.Validation;
    m_Caps.RenderDoc = setup.RenderDoc;

    // Also without our own layer: RenderDoc's "Enable API Validation" or vkconfig may inject validation.
    if ( setup.DebugUtils ) {
        const VkDebugUtilsMessengerCreateInfoEXT mci = MessengerCreateInfo();
        VkUtil::Failed( vkCreateDebugUtilsMessengerEXT( m_Instance, &mci, nullptr, &m_Messenger ), "vkCreateDebugUtilsMessengerEXT" );
    }
    if ( setup.RenderDoc )
        Logging::Inf( "Vulkan: RenderDoc detected; extensions it can't capture (device-generated commands, present wait) are filtered." );

    std::unique_ptr<DeviceInfo> info = SelectDevice( m_Instance, &reason );
    if ( !info ) {
        Logging::Wrn( "Vulkan: {}.", reason );
        return false;
    }
    m_PhysicalDevice = info->Device;
    m_GraphicsQueueFamily = info->GraphicsFamily;
    m_TransferQueueFamily = info->TransferFamily;

    // Like dxvk: if the device refuses the optional extensions (driver or layer quirks), retry with only what
    // CheckRequirements demands before giving Vulkan up for D3D11.
    auto createDevice = [&]( bool safe ) -> bool {
        // Caps a first attempt may have set only conditionally; a messenger it created goes too.
        m_Caps.DynamicBlend = m_Caps.DynamicDepthClamp = m_Caps.DynamicPolygonMode = m_Caps.DynamicAlphaToCoverage = false;
        m_Caps.PresentWait = m_Caps.PresentWait2 = false;
        if ( m_BindingMessenger ) {
            vkDestroyDebugUtilsMessengerEXT( m_Instance, m_BindingMessenger, nullptr );
            m_BindingMessenger = VK_NULL_HANDLE;
        }
        // --- Extensions ---
        std::vector<const char*> extensions = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
        auto enableIf = [&]( bool condition, const char* ext ) {
            if ( condition ) extensions.push_back( ext );
            return condition;
        };
        // Mutable descriptors and fp16 are used when present; -VKNOMUTABLE / GD3D11_VULKAN_NO_MUTABLE=1 and
        // -VKNOFP16 / GD3D11_VULKAN_NO_FP16=1 force the paths for GPUs without them (GTX 10xx) on any GPU.
        // -VKPASCAL forces both.
        const bool forcePascal = CommandLineHas( "-VKPASCAL", "-vkpascal" );
        const bool noMutable = forcePascal || FeatureOff( "mutable" ) || CommandLineHas( "-VKNOMUTABLE", "-vknomutable" )
            || GetEnvironmentVariableA( "GD3D11_VULKAN_NO_MUTABLE", nullptr, 0 ) > 0;
        const bool noFp16 = forcePascal || FeatureOff( "fp16" ) || CommandLineHas( "-VKNOFP16", "-vknofp16" )
            || GetEnvironmentVariableA( "GD3D11_VULKAN_NO_FP16", nullptr, 0 ) > 0;
        m_Caps.MutableDescriptors = enableIf( !noMutable && MutableDescriptorsSupported( *info ), info->MutableExtension );
        m_Caps.ShaderFloat16 = !noFp16 && info->Features12.shaderFloat16;
        m_Caps.HeapStorageBuffers = !m_Caps.MutableDescriptors;   // required (CheckRequirements)
        if ( !m_Caps.MutableDescriptors )
            Logging::Inf( "Vulkan: bindless heap uses one array per descriptor type ({}).",
                noMutable ? "forced from the command line" : "no VK_EXT_mutable_descriptor_type" );
        if ( !m_Caps.ShaderFloat16 )
            Logging::Inf( "Vulkan: shaders compile without 16-bit types ({}).",
                noFp16 ? "forced from the command line" : "no shaderFloat16" );
        // 1.4 core features are enabled through VkPhysicalDeviceVulkan14Features instead of their extensions.
        const bool core14 = info->Core14();
        const bool pushDescriptorCore = info->PushDescriptorCore();
        const bool maintenance5Core = info->Maintenance5Core();
        const bool divisorCore = info->DivisorCore();
        enableIf( !pushDescriptorCore, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME );
        m_Caps.NullDescriptor = enableIf( !safe && !FeatureOff( "nulldesc" ) && info->Robustness2Extension && info->Robustness2.nullDescriptor, info->Robustness2Extension );
        m_Caps.MemoryBudget = enableIf( !safe && !FeatureOff( "budget" ) && info->Has( VK_EXT_MEMORY_BUDGET_EXTENSION_NAME ), VK_EXT_MEMORY_BUDGET_EXTENSION_NAME );
        m_Caps.MemoryPriority = enableIf( !safe && info->Has( VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME ) && info->MemoryPriority.memoryPriority,
            VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME );
        m_Caps.PageableMemory = enableIf( m_Caps.MemoryPriority && info->Has( VK_EXT_PAGEABLE_DEVICE_LOCAL_MEMORY_EXTENSION_NAME )
            && info->Pageable.pageableDeviceLocalMemory, VK_EXT_PAGEABLE_DEVICE_LOCAL_MEMORY_EXTENSION_NAME );
        if ( !safe && !FeatureOff( "eds3" ) && info->Has( VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME ) ) {
            const VkPhysicalDeviceExtendedDynamicState3FeaturesEXT& e = info->Eds3;
            m_Caps.DynamicBlend = e.extendedDynamicState3ColorBlendEnable && e.extendedDynamicState3ColorBlendEquation
                && e.extendedDynamicState3ColorWriteMask;
            m_Caps.DynamicDepthClamp = e.extendedDynamicState3DepthClampEnable;
            m_Caps.DynamicPolygonMode = e.extendedDynamicState3PolygonMode;
            m_Caps.DynamicAlphaToCoverage = e.extendedDynamicState3AlphaToCoverageEnable;
            enableIf( m_Caps.DynamicBlend || m_Caps.DynamicDepthClamp || m_Caps.DynamicPolygonMode || m_Caps.DynamicAlphaToCoverage,
                VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME );
        }
        m_Caps.DeviceFault = enableIf( !safe && !FeatureOff( "fault" ) && info->Has( VK_EXT_DEVICE_FAULT_EXTENSION_NAME ) && info->Fault.deviceFault, VK_EXT_DEVICE_FAULT_EXTENSION_NAME );
        m_Caps.AddressBindingReport = enableIf( !safe && m_Messenger && info->Has( VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME )
            && info->AddressBinding.reportAddressBinding, VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME );
        if ( m_Caps.AddressBindingReport ) {
            VkDebugUtilsMessengerCreateInfoEXT mci = { VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT };
            mci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
            mci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_DEVICE_ADDRESS_BINDING_BIT_EXT;
            mci.pfnUserCallback = &AddressBindingCallback;
            if ( VkUtil::Failed( vkCreateDebugUtilsMessengerEXT( m_Instance, &mci, nullptr, &m_BindingMessenger ), "vkCreateDebugUtilsMessengerEXT (address binding)" ) ) {
                m_BindingMessenger = VK_NULL_HANDLE;
                m_Caps.AddressBindingReport = false;
                extensions.pop_back();
            }
        }
        m_Caps.BufferMarkerAMD = enableIf( !safe && info->Has( VK_AMD_BUFFER_MARKER_EXTENSION_NAME ), VK_AMD_BUFFER_MARKER_EXTENSION_NAME );
        // Checkpoints and timestamps are GPU writes into driver memory; -VKNOCHECKPOINTS / -VKNOTIMESTAMPS rule them out.
        m_Caps.DiagnosticCheckpointsNV = enableIf( !safe && !CommandLineHas( "-VKNOCHECKPOINTS", "-vknocheckpoints" )
            && info->Has( VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME ), VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME );
        m_Caps.DiagnosticsConfigNV = enableIf( !safe && GpuDebug::VkAftermath() && info->Has( VK_NV_DEVICE_DIAGNOSTICS_CONFIG_EXTENSION_NAME )
            && info->DiagnosticsConfig.diagnosticsConfig, VK_NV_DEVICE_DIAGNOSTICS_CONFIG_EXTENSION_NAME );
        if ( GpuDebug::VkAftermath() ) {
            if ( m_Caps.DiagnosticsConfigNV ) Logging::Inf( "Vulkan: -VKAFTERMATH: device diagnostics config on; capture crashes with Nsight's GPU crash dump monitor." );
            else Logging::Wrn( "Vulkan: -VKAFTERMATH: VK_NV_device_diagnostics_config is unavailable (NVIDIA only)." );
        }
        m_Caps.HdrMetadata = enableIf( !safe && m_Caps.SwapchainColorSpace && info->Has( VK_EXT_HDR_METADATA_EXTENSION_NAME ),
            VK_EXT_HDR_METADATA_EXTENSION_NAME );
        // Frame pacing waits on GPU completion. Present wait is opt-in (-VKPRESENTWAIT / GD3D11_VULKAN_PRESENT_WAIT=1):
        // under FIFO on AMD it paced frames in back-to-back pairs, which puts ZENGIN into slow motion.
        const bool presentWaitEnabled = !safe && ( CommandLineHas( "-VKPRESENTWAIT", "-vkpresentwait" )
            || GetEnvironmentVariableA( "GD3D11_VULKAN_PRESENT_WAIT", nullptr, 0 ) > 0 );
        if ( presentWaitEnabled ) Logging::Inf( "Vulkan: present wait enabled from the command line." );
        // present_id2 is unreliable on NVIDIA drivers before 595 (dxvk disables it there); present_wait v1 still works.
        const bool brokenPresentId2 = info->Props12.driverID == VK_DRIVER_ID_NVIDIA_PROPRIETARY
            && ( ( info->Props.properties.driverVersion >> 22 ) & 0x3ff ) < 595;
        if ( presentWaitEnabled && brokenPresentId2 ) Logging::Inf( "Vulkan: present_id2 skipped on this NVIDIA driver (< 595)." );
        if ( presentWaitEnabled && !brokenPresentId2 && info->PresentWait2Supported() && m_Caps.SurfaceCapabilities2 ) {
            m_Caps.PresentWait2 = true;
            extensions.push_back( VK_KHR_PRESENT_ID_2_EXTENSION_NAME );
            extensions.push_back( VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME );
        }
        if ( presentWaitEnabled && info->PresentWaitSupported() ) {
            m_Caps.PresentWait = true;
            extensions.push_back( VK_KHR_PRESENT_ID_EXTENSION_NAME );
            extensions.push_back( VK_KHR_PRESENT_WAIT_EXTENSION_NAME );
        }
        // Present fences let a retired swapchain be destroyed once the presentation engine is done with it.
        // -VKNOSWAPCHAINM1 falls back to destroying it a few presents later.
        const char* swapchainM1 = setup.SurfaceMaintenance1Khr && info->Has( VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME )
            ? VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME
            : setup.SurfaceMaintenance1Ext && info->Has( VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME ) ? VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME : nullptr;
        m_Caps.SwapchainMaintenance1 = enableIf( !safe && swapchainM1 && info->SwapchainMaintenance1.swapchainMaintenance1
            && !FeatureOff( "swapm1" ) && !CommandLineHas( "-VKNOSWAPCHAINM1", "-vknoswapchainm1" ), swapchainM1 );
        if ( m_Caps.SwapchainMaintenance1 ) Logging::Inf( "Vulkan: {} enabled (present fences).", swapchainM1 );
        const bool noM5 = FeatureOff( "m5" );
        m_Caps.Maintenance5 = !noM5 && ( ( !safe && maintenance5Core ) || enableIf( !safe && info->Has( VK_KHR_MAINTENANCE_5_EXTENSION_NAME )
            && info->Maintenance5.maintenance5, VK_KHR_MAINTENANCE_5_EXTENSION_NAME ) );
        // Device-generated commands draw the D3D12 command signatures without CPU replay; optional.
        constexpr VkShaderStageFlags kDgcStages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
        // -VKNODGC / GD3D11_VULKAN_NO_DGC=1 fall back to CPU replay, for A/B tests and driver trouble.
        const bool dgcDisabled = safe || FeatureOff( "dgc" ) || CommandLineHas( "-VKNODGC", "-vknodgc" )
            || GetEnvironmentVariableA( "GD3D11_VULKAN_NO_DGC", nullptr, 0 ) > 0;
        m_Caps.DeviceGeneratedCommands = !dgcDisabled && info->Has( VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME ) && info->Dgc.deviceGeneratedCommands
            && m_Caps.Maintenance5 && info->Features12.bufferDeviceAddress
            && ( info->DgcProps.supportedIndirectCommandsShaderStages & kDgcStages ) == kDgcStages;
        if ( m_Caps.DeviceGeneratedCommands ) {
            extensions.push_back( VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME );
            m_Caps.DgcMaxIndirectStride = info->DgcProps.maxIndirectCommandsIndirectStride;
            m_Caps.DgcMaxSequenceCount = info->DgcProps.maxIndirectSequenceCount;
            m_Caps.DgcShaderStages = kDgcStages;
        }
        // Native descriptor heaps (VK_EXT_descriptor_heap) are opt-in: -VKDESCHEAP / GD3D11_VULKAN_DESCRIPTOR_HEAP=1.
        // On RDNA3 (driver 26.11.2) heap buffers (OpBufferPointerEXT) compile to per-lane descriptor loads plus
        // waterfall loops, which made the World passes up to 4x slower than the emulated heap (push descriptors + a
        // mutable descriptor array). -VKNODESCHEAP / GD3D11_VULKAN_NO_DESCRIPTOR_HEAP=1 still force it off.
        const bool heapWanted = CommandLineHas( "-VKDESCHEAP", "-vkdescheap" )
            || GetEnvironmentVariableA( "GD3D11_VULKAN_DESCRIPTOR_HEAP", nullptr, 0 ) > 0;
        const bool heapDisabled = safe || !heapWanted || CommandLineHas( "-VKNODESCHEAP", "-vknodescheap" )
            || GetEnvironmentVariableA( "GD3D11_VULKAN_NO_DESCRIPTOR_HEAP", nullptr, 0 ) > 0;
        m_Caps.DescriptorHeap = false;
        if ( !heapDisabled && info->DescriptorHeapSupported() && m_Caps.Maintenance5 ) {
            const VkPhysicalDeviceDescriptorHeapPropertiesEXT& hp = info->HeapProps;
            // One stride for every resource slot, like a D3D12 heap: a power of two that holds either descriptor
            // kind at its alignment (DXC's -fvk-resource-heap-stride range is [8, 256]).
            const VkDeviceSize need = std::max( { hp.imageDescriptorSize, hp.bufferDescriptorSize, hp.imageDescriptorAlignment,
                hp.bufferDescriptorAlignment, VkDeviceSize( 8 ) } );
            VkDeviceSize stride = 8;
            while ( stride < need ) stride <<= 1;
            const VkDeviceSize heapBytes = stride * kBindlessHeapSize + hp.minResourceHeapReservedRange;
            std::string dxcReason;
            if ( stride > 256 || heapBytes > hp.maxResourceHeapSize || hp.maxPushDataSize < 256 ) {
                Logging::Wrn( "Vulkan: VK_EXT_descriptor_heap not used: slot stride {} B, heap {} of {} B, push data {} B.", stride,
                    heapBytes, hp.maxResourceHeapSize, hp.maxPushDataSize );
            } else if ( !D3D12ShaderBackend::IsDescriptorHeapCodegenAvailable( static_cast<uint32_t>( stride ), &dxcReason ) ) {
                Logging::Inf( "Vulkan: VK_EXT_descriptor_heap not used: {} (needs DXC 1.10.2611 or newer).", dxcReason );
            } else {
                m_Caps.DescriptorHeap = true;
                extensions.push_back( VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME );
                extensions.push_back( VK_KHR_SHADER_UNTYPED_POINTERS_EXTENSION_NAME );
                m_Caps.HeapSlotStride = static_cast<uint32_t>( stride );
                m_Caps.HeapImageDescriptorSize = hp.imageDescriptorSize;
                m_Caps.HeapBufferDescriptorSize = hp.bufferDescriptorSize;
                m_Caps.HeapSamplerDescriptorSize = hp.samplerDescriptorSize;
                m_Caps.HeapResourceAlignment = hp.resourceHeapAlignment;
                m_Caps.HeapSamplerAlignment = hp.samplerHeapAlignment;
                m_Caps.HeapResourceReserved = hp.minResourceHeapReservedRange;
                m_Caps.HeapSamplerReserved = hp.minSamplerHeapReservedRangeWithEmbedded;
                m_Caps.HeapDescriptorAlignment = std::max( { hp.imageDescriptorAlignment, hp.bufferDescriptorAlignment,
                    hp.samplerDescriptorAlignment, VkDeviceSize( 1 ) } );
                m_Caps.MaxPushDataSize = static_cast<uint32_t>( std::min<VkDeviceSize>( hp.maxPushDataSize, 4096 ) );
                Logging::Inf( "Vulkan: VK_EXT_descriptor_heap on: slot stride {} B (image {} B, buffer {} B, sampler {} B), reserved "
                    "resource {} B / sampler {} B, heap alignment {} / {}, push data {} B, {} embedded samplers.", stride,
                    hp.imageDescriptorSize, hp.bufferDescriptorSize, hp.samplerDescriptorSize, hp.minResourceHeapReservedRange,
                    hp.minSamplerHeapReservedRangeWithEmbedded, hp.resourceHeapAlignment, hp.samplerHeapAlignment, hp.maxPushDataSize,
                    hp.maxDescriptorHeapEmbeddedSamplers );
            }
        } else if ( !heapDisabled && info->Has( VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME ) ) {
            Logging::Inf( "Vulkan: VK_EXT_descriptor_heap present but not usable (descriptorHeap {}, untyped pointers {}, buffer device "
                "address {}, maintenance5 {}).", info->Heap.descriptorHeap ? "yes" : "no",
                info->Has( VK_KHR_SHADER_UNTYPED_POINTERS_EXTENSION_NAME ) && info->UntypedPointers.shaderUntypedPointers ? "yes" : "no",
                info->Features12.bufferDeviceAddress ? "yes" : "no", m_Caps.Maintenance5 ? "yes" : "no" );
        }

        // --- Features: every requirement from CheckRequirements, plus the supported optional ones ---
        const VkPhysicalDeviceFeatures& sup = info->Features.features;
        VkPhysicalDeviceFeatures2 features = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
        VkPhysicalDeviceFeatures& f = features.features;
        f.multiDrawIndirect = VK_TRUE;
        f.drawIndirectFirstInstance = VK_TRUE;
        f.samplerAnisotropy = VK_TRUE;
        f.textureCompressionBC = VK_TRUE;
        f.imageCubeArray = VK_TRUE;
        f.independentBlend = VK_TRUE;
        f.depthClamp = VK_TRUE;
        f.shaderClipDistance = VK_TRUE;
        f.shaderStorageImageReadWithoutFormat = VK_TRUE;
        f.shaderStorageImageWriteWithoutFormat = VK_TRUE;
        f.fragmentStoresAndAtomics = sup.fragmentStoresAndAtomics;
        f.vertexPipelineStoresAndAtomics = sup.vertexPipelineStoresAndAtomics;
        f.depthBiasClamp = sup.depthBiasClamp;
        f.fillModeNonSolid = sup.fillModeNonSolid;
        f.tessellationShader = sup.tessellationShader;
        // SV_PrimitiveID in a pixel shader (the visibility buffer, picking) declares the Geometry capability.
        f.geometryShader = sup.geometryShader;
        f.shaderInt16 = sup.shaderInt16;
        m_Caps.FragmentStoresAndAtomics = sup.fragmentStoresAndAtomics;
        m_Caps.VertexStoresAndAtomics = sup.vertexPipelineStoresAndAtomics;
        m_Caps.DepthBiasClamp = sup.depthBiasClamp;
        m_Caps.FillModeNonSolid = sup.fillModeNonSolid;
        m_Caps.TessellationShader = sup.tessellationShader;
        m_Caps.SparseResidency = !safe && !FeatureOff( "sparse" ) && info->GraphicsSparse && sup.sparseBinding && sup.sparseResidencyImage2D;
        m_Caps.SparseNonResidentStrict = info->Props.properties.sparseProperties.residencyNonResidentStrict == VK_TRUE;
        f.sparseBinding = m_Caps.SparseResidency ? VK_TRUE : VK_FALSE;
        f.sparseResidencyImage2D = m_Caps.SparseResidency ? VK_TRUE : VK_FALSE;
        Logging::Inf( "Vulkan: sparse residency {} (standard 2D block shape {}, non-resident strict {}).",
            m_Caps.SparseResidency ? "on" : "off", info->Props.properties.sparseProperties.residencyStandard2DBlockShape ? "yes" : "no",
            m_Caps.SparseNonResidentStrict ? "yes" : "no" );

        VkPhysicalDeviceVulkan11Features f11 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES };
        f11.shaderDrawParameters = VK_TRUE;
        f11.storageBuffer16BitAccess = info->Features11.storageBuffer16BitAccess;
        f11.uniformAndStorageBuffer16BitAccess = info->Features11.uniformAndStorageBuffer16BitAccess;

        const VkPhysicalDeviceVulkan12Features& sup12 = info->Features12;
        VkPhysicalDeviceVulkan12Features f12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
        f12.timelineSemaphore = VK_TRUE;
        f12.descriptorIndexing = VK_TRUE;
        f12.runtimeDescriptorArray = VK_TRUE;
        f12.descriptorBindingPartiallyBound = VK_TRUE;
        f12.descriptorBindingVariableDescriptorCount = VK_TRUE;
        f12.descriptorBindingUpdateUnusedWhilePending = VK_TRUE;
        f12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
        f12.descriptorBindingStorageImageUpdateAfterBind = VK_TRUE;
        f12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
        f12.scalarBlockLayout = VK_TRUE;
        f12.shaderFloat16 = m_Caps.ShaderFloat16;
        f12.drawIndirectCount = VK_TRUE;
        f12.shaderOutputLayer = VK_TRUE;
        f12.separateDepthStencilLayouts = VK_TRUE;
        f12.descriptorBindingUniformBufferUpdateAfterBind = sup12.descriptorBindingUniformBufferUpdateAfterBind;
        f12.descriptorBindingStorageBufferUpdateAfterBind = sup12.descriptorBindingStorageBufferUpdateAfterBind;
        f12.shaderStorageImageArrayNonUniformIndexing = sup12.shaderStorageImageArrayNonUniformIndexing;
        f12.shaderUniformBufferArrayNonUniformIndexing = sup12.shaderUniformBufferArrayNonUniformIndexing;
        f12.shaderStorageBufferArrayNonUniformIndexing = sup12.shaderStorageBufferArrayNonUniformIndexing;
        f12.hostQueryReset = sup12.hostQueryReset;
        f12.samplerMirrorClampToEdge = sup12.samplerMirrorClampToEdge;
        f12.bufferDeviceAddress = m_Caps.DeviceGeneratedCommands || m_Caps.DescriptorHeap;
        // -VKNOHEAPUBO (part of -VKPASCAL): no uniform buffers in the bindless heap, as on GTX 10xx (90 update-after-bind UBOs).
        m_Caps.HeapUniformBuffers = HeapUniformBuffersSupported( *info ) && !FeatureOff( "heapubo" ) && !CommandLineHas( "-VKPASCAL", "-vkpascal" )
            && !CommandLineHas( "-VKNOHEAPUBO", "-vknoheapubo" );
        m_Caps.TimestampQueries = info->TimestampQueries && !FeatureOff( "timestamps" ) && !CommandLineHas( "-VKNOTIMESTAMPS", "-vknotimestamps" );

        VkPhysicalDeviceVulkan13Features f13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
        f13.dynamicRendering = VK_TRUE;
        f13.synchronization2 = VK_TRUE;
        f13.maintenance4 = VK_TRUE;
        f13.shaderDemoteToHelperInvocation = VK_TRUE;

        VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT mutableFeatures = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT };
        mutableFeatures.mutableDescriptorType = VK_TRUE;
        VkPhysicalDeviceRobustness2FeaturesKHR robustness2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_KHR };
        robustness2.nullDescriptor = VK_TRUE;
        // D3D12 bounds-checks every descriptor access (stray writes dropped, reads 0) and the shaders rely on it;
        // NVIDIA does neither without these. -VKNOROBUST turns them off for A/B tests.
        const bool robust = !CommandLineHas( "-VKNOROBUST", "-vknorobust" );
        f.robustBufferAccess = robust && sup.robustBufferAccess;
        f13.robustImageAccess = robust && info->Features13.robustImageAccess;
        robustness2.robustBufferAccess2 = f.robustBufferAccess && info->Robustness2.robustBufferAccess2;
        robustness2.robustImageAccess2 = f13.robustImageAccess && info->Robustness2.robustImageAccess2;
        Logging::Inf( "Vulkan: robust buffer access {}{}, robust image access {}{}.", f.robustBufferAccess ? "on" : "off",
            m_Caps.NullDescriptor && robustness2.robustBufferAccess2 ? " (2)" : "", f13.robustImageAccess ? "on" : "off",
            m_Caps.NullDescriptor && robustness2.robustImageAccess2 ? " (2)" : "" );
        VkPhysicalDeviceFaultFeaturesEXT fault = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT };
        fault.deviceFault = VK_TRUE;
        VkPhysicalDeviceAddressBindingReportFeaturesEXT addressBinding = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ADDRESS_BINDING_REPORT_FEATURES_EXT };
        addressBinding.reportAddressBinding = VK_TRUE;
        VkPhysicalDeviceMaintenance5FeaturesKHR maintenance5 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR };
        maintenance5.maintenance5 = VK_TRUE;
        VkPhysicalDeviceDeviceGeneratedCommandsFeaturesEXT dgc = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_GENERATED_COMMANDS_FEATURES_EXT };
        dgc.deviceGeneratedCommands = VK_TRUE;
        VkPhysicalDeviceMemoryPriorityFeaturesEXT memoryPriority = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PRIORITY_FEATURES_EXT };
        memoryPriority.memoryPriority = VK_TRUE;
        VkPhysicalDevicePageableDeviceLocalMemoryFeaturesEXT pageable = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PAGEABLE_DEVICE_LOCAL_MEMORY_FEATURES_EXT };
        pageable.pageableDeviceLocalMemory = VK_TRUE;
        VkPhysicalDevicePresentIdFeaturesKHR presentId = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR };
        presentId.presentId = VK_TRUE;
        VkPhysicalDevicePresentWaitFeaturesKHR presentWait = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR };
        presentWait.presentWait = VK_TRUE;
        VkPhysicalDevicePresentId2FeaturesKHR presentId2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR };
        presentId2.presentId2 = VK_TRUE;
        VkPhysicalDevicePresentWait2FeaturesKHR presentWait2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_2_FEATURES_KHR };
        presentWait2.presentWait2 = VK_TRUE;
        VkPhysicalDeviceSwapchainMaintenance1FeaturesKHR swapchainM1Features = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_KHR };
        swapchainM1Features.swapchainMaintenance1 = VK_TRUE;
        VkPhysicalDeviceDiagnosticsConfigFeaturesNV diagnosticsFeatures = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DIAGNOSTICS_CONFIG_FEATURES_NV };
        diagnosticsFeatures.diagnosticsConfig = VK_TRUE;
        VkPhysicalDeviceDescriptorHeapFeaturesEXT heapFeatures = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT };
        heapFeatures.descriptorHeap = VK_TRUE;
        VkPhysicalDeviceShaderUntypedPointersFeaturesKHR untypedPointers = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_UNTYPED_POINTERS_FEATURES_KHR };
        untypedPointers.shaderUntypedPointers = VK_TRUE;
        const bool noDivisor = FeatureOff( "divisor" );
        m_Caps.InstanceDivisor = !noDivisor && ( ( !safe && divisorCore )
            || enableIf( !safe && info->DivisorExtension && info->Divisor.vertexAttributeInstanceRateDivisor, info->DivisorExtension ) );
        m_Caps.InstanceDivisorZero = m_Caps.InstanceDivisor && ( ( !safe && divisorCore ) ? info->Features14.vertexAttributeInstanceRateZeroDivisor
            : info->Divisor.vertexAttributeInstanceRateZeroDivisor );
        VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR divisor = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR };
        divisor.vertexAttributeInstanceRateDivisor = m_Caps.InstanceDivisor;
        divisor.vertexAttributeInstanceRateZeroDivisor = m_Caps.InstanceDivisorZero;
        VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT };
        eds3.extendedDynamicState3ColorBlendEnable = m_Caps.DynamicBlend;
        eds3.extendedDynamicState3ColorBlendEquation = m_Caps.DynamicBlend;
        eds3.extendedDynamicState3ColorWriteMask = m_Caps.DynamicBlend;
        eds3.extendedDynamicState3DepthClampEnable = m_Caps.DynamicDepthClamp;
        eds3.extendedDynamicState3PolygonMode = m_Caps.DynamicPolygonMode;
        eds3.extendedDynamicState3AlphaToCoverageEnable = m_Caps.DynamicAlphaToCoverage;

        // With the 1.4 struct chained, its promoted features (maintenance5, divisor) must be enabled there, not standalone.
        VkPhysicalDeviceVulkan14Features f14 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES };
        f14.pushDescriptor = pushDescriptorCore;
        f14.maintenance5 = m_Caps.Maintenance5;
        f14.vertexAttributeInstanceRateDivisor = m_Caps.InstanceDivisor;
        f14.vertexAttributeInstanceRateZeroDivisor = m_Caps.InstanceDivisorZero;

        features.pNext = &f11;
        f11.pNext = &f12;
        f12.pNext = &f13;
        void** tail = &f13.pNext;
        if ( m_Caps.MutableDescriptors ) { *tail = &mutableFeatures; tail = &mutableFeatures.pNext; }
        if ( core14 ) { *tail = &f14; tail = &f14.pNext; }
        if ( m_Caps.NullDescriptor ) { *tail = &robustness2; tail = &robustness2.pNext; }
        if ( m_Caps.DeviceFault ) { *tail = &fault; tail = &fault.pNext; }
        if ( m_Caps.AddressBindingReport ) { *tail = &addressBinding; tail = &addressBinding.pNext; }
        if ( m_Caps.Maintenance5 && !core14 ) { *tail = &maintenance5; tail = &maintenance5.pNext; }
        if ( m_Caps.DeviceGeneratedCommands ) { *tail = &dgc; tail = &dgc.pNext; }
        if ( m_Caps.MemoryPriority ) { *tail = &memoryPriority; tail = &memoryPriority.pNext; }
        if ( m_Caps.PageableMemory ) { *tail = &pageable; tail = &pageable.pNext; }
        if ( m_Caps.DynamicBlend || m_Caps.DynamicDepthClamp || m_Caps.DynamicPolygonMode || m_Caps.DynamicAlphaToCoverage ) {
            *tail = &eds3; tail = &eds3.pNext;
        }
        if ( m_Caps.InstanceDivisor && !core14 ) { *tail = &divisor; tail = &divisor.pNext; }
        if ( m_Caps.PresentWait ) {
            *tail = &presentId; presentId.pNext = &presentWait; tail = &presentWait.pNext;
        }
        if ( m_Caps.PresentWait2 ) {
            *tail = &presentId2; presentId2.pNext = &presentWait2; tail = &presentWait2.pNext;
        }
        if ( m_Caps.SwapchainMaintenance1 ) { *tail = &swapchainM1Features; tail = &swapchainM1Features.pNext; }
        if ( m_Caps.DiagnosticsConfigNV ) { *tail = &diagnosticsFeatures; tail = &diagnosticsFeatures.pNext; }
        if ( m_Caps.DescriptorHeap ) {
            *tail = &heapFeatures; heapFeatures.pNext = &untypedPointers; tail = &untypedPointers.pNext;
        }

        // --- Queues ---
        const float priority = 1.0f;
        VkDeviceQueueCreateInfo queues[2] = {};
        uint32_t queueCount = 0;
        for ( uint32_t family : { m_GraphicsQueueFamily, m_TransferQueueFamily } ) {
            if ( queueCount == 1 && family == m_GraphicsQueueFamily ) break;
            queues[queueCount] = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
            queues[queueCount].queueFamilyIndex = family;
            queues[queueCount].queueCount = 1;
            queues[queueCount].pQueuePriorities = &priority;
            ++queueCount;
        }

        VkDeviceDiagnosticsConfigCreateInfoNV diagnostics = { VK_STRUCTURE_TYPE_DEVICE_DIAGNOSTICS_CONFIG_CREATE_INFO_NV, &features };
        diagnostics.flags = VK_DEVICE_DIAGNOSTICS_CONFIG_ENABLE_SHADER_DEBUG_INFO_BIT_NV | VK_DEVICE_DIAGNOSTICS_CONFIG_ENABLE_RESOURCE_TRACKING_BIT_NV
            | VK_DEVICE_DIAGNOSTICS_CONFIG_ENABLE_AUTOMATIC_CHECKPOINTS_BIT_NV | VK_DEVICE_DIAGNOSTICS_CONFIG_ENABLE_SHADER_ERROR_REPORTING_BIT_NV;
        VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
        dci.pNext = m_Caps.DiagnosticsConfigNV ? static_cast<const void*>( &diagnostics ) : &features;
        dci.queueCreateInfoCount = queueCount;
        dci.pQueueCreateInfos = queues;
        dci.enabledExtensionCount = static_cast<uint32_t>( extensions.size() );
        dci.ppEnabledExtensionNames = extensions.data();
        const VkResult created = vkCreateDevice( m_PhysicalDevice, &dci, nullptr, &m_Device );
        if ( created != VK_SUCCESS ) {
            Logging::Wrn( "Vulkan: vkCreateDevice failed ({}){}.", VkUtil::ResultToString( created ),
                safe ? " with only the required extensions" : "; retrying with only the required extensions" );
            m_Device = VK_NULL_HANDLE;
            return false;
        }
        if ( safe ) Logging::Wrn( "Vulkan: running in safe mode; optional extensions are off." );
        volkLoadDevice( m_Device );
        // KHR entry points only load with their extension enabled; the core ones have the same signatures.
        if ( pushDescriptorCore ) vkCmdPushDescriptorSetKHR = vkCmdPushDescriptorSet;
        if ( maintenance5Core ) vkCmdBindIndexBuffer2KHR = vkCmdBindIndexBuffer2;
        vkGetDeviceQueue( m_Device, m_GraphicsQueueFamily, 0, &m_GraphicsQueue );
        vkGetDeviceQueue( m_Device, m_TransferQueueFamily, 0, &m_TransferQueue );
        return true;
    };
    if ( FeatureOff( "safe" ) ) Logging::Inf( "Vulkan: -VKOFF=safe, only the required extensions." );
    if ( ( FeatureOff( "safe" ) || !createDevice( false ) ) && !createDevice( true ) ) return false;

    const VkPhysicalDeviceProperties& props = info->Props.properties;
    m_DeviceDescription = props.deviceName;
    m_Caps.ApiVersion = props.apiVersion;
    m_Caps.VendorId = props.vendorID;
    m_Caps.DeviceId = props.deviceID;
    m_Caps.DeviceType = props.deviceType;
    m_Caps.HasLuid = info->Props11.deviceLUIDValid;
    if ( m_Caps.HasLuid ) memcpy( &m_Caps.Luid, info->Props11.deviceLUID, sizeof( LUID ) );
    m_Caps.DeviceLocalBytes = info->DeviceLocalBytes;
    m_Caps.MaxPushDescriptors = info->MaxPushDescriptors();
    m_Caps.MaxPushConstantsSize = FeatureOff( "push128" ) ? 128u : props.limits.maxPushConstantsSize;
    m_Caps.MinUniformBufferOffsetAlignment = props.limits.minUniformBufferOffsetAlignment;
    m_Caps.MinStorageBufferOffsetAlignment = props.limits.minStorageBufferOffsetAlignment;
    m_Caps.OptimalBufferCopyOffsetAlignment = props.limits.optimalBufferCopyOffsetAlignment;
    m_Caps.OptimalBufferCopyRowPitchAlignment = props.limits.optimalBufferCopyRowPitchAlignment;
    m_Caps.NonCoherentAtomSize = props.limits.nonCoherentAtomSize;
    m_Caps.TimestampPeriod = props.limits.timestampPeriod;

    SetObjectName( VK_OBJECT_TYPE_QUEUE, VkUtil::HandleToU64( m_GraphicsQueue ), "GraphicsQueue" );
    if ( m_TransferQueue != m_GraphicsQueue )
        SetObjectName( VK_OBJECT_TYPE_QUEUE, VkUtil::HandleToU64( m_TransferQueue ), "TransferQueue" );

    Logging::Inf( "Vulkan device created on: {}{}{}", m_DeviceDescription,
        m_Caps.DeviceGeneratedCommands ? " (device-generated commands on)" : "", m_Caps.DescriptorHeap ? " (descriptor heaps on)" : "" );
    VkUtil::LogAddressSpace( "after Vulkan device creation" );
    return true;
}

void VulkanDevice::SetObjectName( VkObjectType type, uint64_t handle, const char* name ) const {
    if ( !m_Caps.DebugUtils || !m_Device || !handle || !name ) return;
    VkDebugUtilsObjectNameInfoEXT info = { VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT };
    info.objectType = type;
    info.objectHandle = handle;
    info.pObjectName = name;
    vkSetDebugUtilsObjectNameEXT( m_Device, &info );
    if ( m_Caps.AddressBindingReport ) {
        std::lock_guard<std::mutex> lock( s_BindingMutex );
        s_ObjectNames[handle] = name;
        PruneObjectNamesLocked();
    }
}

void VulkanDevice::DebugTableSizes( size_t& bindings, size_t& names ) {
    std::lock_guard<std::mutex> lock( s_BindingMutex );
    bindings = s_Bindings.size();
    names = s_ObjectNames.size();
}

std::string VulkanDevice::GetObjectName( uint64_t handle ) const {
    if ( !m_Caps.AddressBindingReport || !handle ) return {};
    std::lock_guard<std::mutex> lock( s_BindingMutex );
    const auto it = s_ObjectNames.find( handle );
    return it != s_ObjectNames.end() ? it->second : std::string();
}

void VulkanDevice::LogAddressOwners( uint64_t address, uint64_t precision ) const {
    if ( !m_Caps.AddressBindingReport ) {
        Logging::Wrn( "Vulkan: VK_EXT_device_address_binding_report is unavailable; the fault address can't be named." );
        return;
    }
    std::lock_guard<std::mutex> lock( s_BindingMutex );
    const uint64_t lo = address > precision ? address - precision : 0;
    const uint64_t hi = address + precision;
    auto describe = [&]( uint64_t base, const AddressBinding& b, const char* relation ) {
        const auto name = s_ObjectNames.find( b.Handle );
        Logging::Err( "  {} {} {} 0x{:X} '{}' at [0x{:X}, 0x{:X}), {} KiB, binding #{} of {}", relation, b.Bound ? "bound" : "FREED",
            ObjectTypeName( b.Type ), b.Handle, name != s_ObjectNames.end() ? name->second : "", base, base + b.Size, b.Size / 1024,
            b.Seq, s_BindingSeq );
    };
    bool any = false;
    for ( const auto& [base, b] : s_Bindings ) {
        if ( base < hi && base + b.Size > lo ) { describe( base, b, "covered by" ); any = true; }
    }
    if ( any ) return;
    const auto above = s_Bindings.lower_bound( address );
    if ( above != s_Bindings.begin() ) { const auto below = std::prev( above ); describe( below->first, below->second, "nothing; below:" ); }
    if ( above != s_Bindings.end() ) describe( above->first, above->second, "nothing; above:" );
}
