#include "../pch.h"
#include "VulkanRhiInternal.h"
#include "VulkanSpirvReflect.h"
#include "VulkanSpirvHeapSplit.h"
#include "../Logger.h"
#include "../RHI/ShaderNames.h"
#include "../RHI/GpuDebug.h"

#include <algorithm>
#include <bit>
#include <cctype>
#include <string>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace VulkanRhi {

    namespace {
        // Must match the -fvk-{b,t,u,s}-shift arguments in D3D12ShaderBackend.cpp.
        constexpr uint32_t kShiftB = 0, kShiftT = 16, kShiftU = 32, kShiftS = 48, kRegistersPerClass = 16;

        VkShaderStageFlags StagesOf( D3D12_SHADER_VISIBILITY v ) {
            switch ( v ) {
            case D3D12_SHADER_VISIBILITY_VERTEX:   return VK_SHADER_STAGE_VERTEX_BIT;
            case D3D12_SHADER_VISIBILITY_PIXEL:    return VK_SHADER_STAGE_FRAGMENT_BIT;
            case D3D12_SHADER_VISIBILITY_GEOMETRY: return VK_SHADER_STAGE_GEOMETRY_BIT;
            case D3D12_SHADER_VISIBILITY_HULL:     return VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT;
            case D3D12_SHADER_VISIBILITY_DOMAIN:   return VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
            default:                               return VK_SHADER_STAGE_ALL;
            }
        }

        VkCompareOp CompareOf( D3D12_COMPARISON_FUNC f ) {
            return f >= D3D12_COMPARISON_FUNC_NEVER && f <= D3D12_COMPARISON_FUNC_ALWAYS
                ? static_cast<VkCompareOp>( f - 1 ) : VK_COMPARE_OP_ALWAYS;
        }

        VkSamplerAddressMode AddressOf( D3D12_TEXTURE_ADDRESS_MODE m ) {
            return m >= D3D12_TEXTURE_ADDRESS_MODE_WRAP && m <= D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE
                ? static_cast<VkSamplerAddressMode>( m - 1 ) : VK_SAMPLER_ADDRESS_MODE_REPEAT;
        }

        std::string Upper( std::string s ) {
            for ( char& c : s ) c = static_cast<char>( std::toupper( static_cast<unsigned char>( c ) ) );
            return s;
        }

        /** What pipeline creation needs from a DXC SPIR-V module: the entry point name, and the vertex inputs
            by semantic (DXC names them "in.var.<SEMANTIC>" and assigns locations in declaration order). */
        struct SpirvInfo {
            std::string Entry;
            std::unordered_map<std::string, uint32_t> InputLocations;   // upper-case semantic -> location
        };

        bool ParseSpirv( const void* code, size_t size, SpirvInfo& out ) {
            const uint32_t* words = static_cast<const uint32_t*>( code );
            const size_t count = size / 4;
            if ( count < 5 || words[0] != 0x07230203u ) return false;
            std::unordered_map<uint32_t, std::string> names;
            std::unordered_map<uint32_t, uint32_t> locations;
            auto literal = []( const uint32_t* w, size_t maxWords ) {
                const char* s = reinterpret_cast<const char*>( w );
                return std::string( s, strnlen( s, maxWords * 4 ) );
            };
            for ( size_t i = 5; i < count; ) {
                const uint32_t op = words[i] & 0xFFFF;
                const uint32_t wc = words[i] >> 16;
                if ( wc == 0 || i + wc > count ) break;
                if ( op == 15 && out.Entry.empty() && wc > 3 ) {             // OpEntryPoint model id name...
                    out.Entry = literal( &words[i + 3], wc - 3 );
                } else if ( op == 5 && wc > 2 ) {                            // OpName id name
                    names[words[i + 1]] = literal( &words[i + 2], wc - 2 );
                } else if ( op == 71 && wc >= 4 && words[i + 2] == 30 ) {    // OpDecorate id Location n
                    locations[words[i + 1]] = words[i + 3];
                }
                i += wc;
            }
            for ( const auto& n : names ) {
                if ( n.second.rfind( "in.var.", 0 ) != 0 ) continue;
                auto loc = locations.find( n.first );
                if ( loc != locations.end() ) out.InputLocations[Upper( n.second.substr( 7 ) )] = loc->second;
            }
            return !out.Entry.empty();
        }

        /** Location of a D3D12 input element, or -1 when the shader doesn't consume it. */
        int LocationOf( const SpirvInfo& vs, const char* semantic, UINT index ) {
            const std::string name = Upper( semantic ? semantic : "" );
            auto find = [&]( const std::string& n ) {
                auto it = vs.InputLocations.find( n );
                return it != vs.InputLocations.end() ? static_cast<int>( it->second ) : -1;
            };
            int loc = find( name + std::to_string( index ) );
            if ( loc < 0 && index == 0 ) loc = find( name );
            if ( loc < 0 && index > 0 ) {
                const int base = find( name );   // a matrix input spans consecutive locations
                if ( base >= 0 ) loc = base + static_cast<int>( index );
            }
            return loc;
        }

        VkShaderModule CreateModule( DeviceImpl* device, const D3D12_SHADER_BYTECODE& code ) {
            if ( !code.pShaderBytecode || code.BytecodeLength < 20 ) return VK_NULL_HANDLE;
            VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
            ci.codeSize = code.BytecodeLength;
            ci.pCode = static_cast<const uint32_t*>( code.pShaderBytecode );
            std::vector<uint32_t> typed;
            if ( device->TypedHeap() ) {
                // Heap variables move from the one aliased binding to their type's array.
                typed.assign( ci.pCode, ci.pCode + code.BytecodeLength / sizeof( uint32_t ) );
                const SpirvHeapSplit::Result split = SpirvHeapSplit::Patch( typed, device->TypedHeapBindings() );
                if ( split.Unsupported ) {
                    Logging::Err( "Vulkan: {} has {} descriptor-heap variable(s) of a type the typed heap has no array for.",
                        ShaderNames::Lookup( code.pShaderBytecode, code.BytecodeLength ), split.Unsupported );
                }
                if ( split.Changed ) ci.pCode = typed.data();
            }
            VkShaderModule module = VK_NULL_HANDLE;
            if ( device->CheckResult( vkCreateShaderModule( device->Vk(), &ci, nullptr, &module ), "vkCreateShaderModule" ) )
                return VK_NULL_HANDLE;
            return module;
        }

        uint64_t HashWords( const std::vector<uint32_t>& words );

        std::string StageNames( VkShaderStageFlags s ) {
            if ( ( s & VK_SHADER_STAGE_ALL ) == VK_SHADER_STAGE_ALL ) return "ALL";
            std::string out;
            auto add = [&]( VkShaderStageFlags bit, const char* n ) { if ( s & bit ) { if ( !out.empty() ) out += '|'; out += n; } };
            add( VK_SHADER_STAGE_VERTEX_BIT, "VS" );
            add( VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, "HS" );
            add( VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, "DS" );
            add( VK_SHADER_STAGE_GEOMETRY_BIT, "GS" );
            add( VK_SHADER_STAGE_FRAGMENT_BIT, "PS" );
            add( VK_SHADER_STAGE_COMPUTE_BIT, "CS" );
            return out.empty() ? "-" : out;
        }

        /** -VKLOWERLOG, once per distinct (root signature, stage, module): the stage's push block and, per root constant
            it reads, whether it gets it pushed or as a uniform buffer. */
        void LogStage( const std::vector<uint32_t>& words, const RootSignatureImpl& rs, VkShaderStageFlags stage,
            const std::vector<uint32_t>& uniforms, const std::string& psoName, const std::string& own ) {
            static std::mutex mutex;
            static std::unordered_set<uint64_t> seen;
            const uint64_t hash = HashWords( words );
            const uint64_t key = hash ^ ( std::hash<std::string>()( rs.m_Name ) * 31 ) ^ ( static_cast<uint64_t>( stage ) << 56 );
            {
                std::lock_guard<std::mutex> lock( mutex );
                if ( !seen.insert( key ).second ) return;
            }
            std::string line = own;
            for ( uint32_t i = 0; i < rs.m_Params.size(); ++i ) {
                const RootSignatureImpl::Param& p = rs.m_Params[i];
                if ( p.Kind != D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS ) continue;
                const bool ubo = std::find( uniforms.begin(), uniforms.end(), p.Binding ) != uniforms.end();
                const bool pushed = ( rs.m_PushConstantParams & ( 1u << i ) ) && ( p.PushStages & stage );
                if ( !ubo && !pushed ) continue;
                line += std::format( " p{}(b{}, {} B): {};", i, p.Binding, p.ConstDwords * 4,
                    ubo ? ( pushed ? "PUSHED BUT READ AS UBO" : "UBO" ) : std::format( "push @{}", p.PushOffset ) );
            }
            if ( line.empty() ) line = " no root constants";
            // GD3D11_VKLOWER_DUMP=<dir>: the module as the pipeline gets it, for offline analysis.
            char dir[MAX_PATH] = {};
            std::string dumped;
            if ( GetEnvironmentVariableA( "GD3D11_VKLOWER_DUMP", dir, MAX_PATH ) > 0 ) {
                if ( FILE* f = fopen( std::format( "{}/{:016x}_{}.spv", dir, hash, StageNames( stage ) ).c_str(), "wb" ) ) {
                    fwrite( words.data(), 4, words.size(), f );
                    fclose( f );
                }
                dumped = std::format( " [dump {:016x}]", hash );
            }
            Logging::Inf( "VkLower pso '{}' rs '{}' {}:{}{}", psoName, rs.m_Name, StageNames( stage ), line, dumped );
        }

        /** The stage's SPIR-V, checked against the root signature (the RHI never rewrites it): a push block the shader
            declares (include/RootLayout_*.hlsli) must be the root signature's and lie inside the stage's push range,
            and a pushed root constant the stage reads as a uniform buffer instead is an error; it is added to
            `uboFallback`, so command lists bind its uniform copy too and it still reads the right values. */
        std::vector<uint32_t> CheckStage( const D3D12_SHADER_BYTECODE& code, const RootSignatureImpl& rs, VkShaderStageFlags stage,
            uint32_t& uboFallback, const std::string& psoName ) {
            const uint32_t* first = static_cast<const uint32_t*>( code.pShaderBytecode );
            std::vector<uint32_t> words( first, first + code.BytecodeLength / 4 );
            uint32_t rangeBegin = UINT32_MAX, rangeEnd = 0;   // the stage's push-constant range in the pipeline layout
            for ( uint32_t i = 0; i < rs.m_Params.size(); ++i ) {
                const RootSignatureImpl::Param& p = rs.m_Params[i];
                if ( !( rs.m_PushConstantParams & ( 1u << i ) ) || !( p.PushStages & stage ) ) continue;
                rangeBegin = std::min( rangeBegin, p.PushOffset );
                rangeEnd = std::max( rangeEnd, p.PushOffset + p.ConstDwords * 4 );
            }
            std::string own;
            const SpirvReflect::NativePushBlock block = SpirvReflect::FindNativePushBlock( words );
            if ( block.Present ) {
                const std::string expected = "type.PushConstant.GdPush_" + rs.m_Name;
                const bool inside = block.End && rangeBegin <= block.Begin && block.End <= rangeEnd;
                if ( block.TypeName != expected || !inside ) {
                    Logging::Err( "Vulkan: '{}' {} declares push block '{}' ({}..{} B) but root signature '{}' gives the stage {}..{} B.",
                        psoName, StageNames( stage ), block.TypeName, block.Begin, block.End, rs.m_Name,
                        rangeBegin == UINT32_MAX ? 0 : rangeBegin, rangeEnd );
                }
                own = std::format( " own push block {} {}..{} B{};", block.TypeName.substr( block.TypeName.rfind( '.' ) + 1 ),
                    block.Begin, block.End, block.TypeName == expected && inside ? "" : " MISMATCH" );
            }
            const std::vector<uint32_t> uniforms = SpirvReflect::UniformBindings( words );
            for ( uint32_t i = 0; i < rs.m_Params.size(); ++i ) {
                const RootSignatureImpl::Param& p = rs.m_Params[i];
                if ( !rs.m_Mappings.empty() ) break;   // descriptor heaps map such a uniform buffer onto the push data
                if ( !( rs.m_PushConstantParams & ( 1u << i ) ) || !( p.PushStages & stage ) ) continue;
                if ( std::find( uniforms.begin(), uniforms.end(), p.Binding ) == uniforms.end() ) continue;
                Logging::Err( "Vulkan: '{}' {} reads b{} as a uniform buffer, but root signature '{}' pushes it (its layout header and "
                    "the shader disagree).", psoName, StageNames( stage ), p.Binding, rs.m_Name );
                uboFallback |= 1u << i;
            }
            if ( GpuDebug::VkLowerLog() ) LogStage( words, rs, stage, uniforms, psoName, own );
            return words;
        }

        uint64_t HashWords( const std::vector<uint32_t>& words ) {
            uint64_t h = 1469598103934665603ull;   // FNV-1a
            const uint8_t* p = reinterpret_cast<const uint8_t*>( words.data() );
            for ( size_t i = 0; i < words.size() * sizeof( uint32_t ); ++i ) h = ( h ^ p[i] ) * 1099511628211ull;
            return h;
        }

        VkBlendFactor BlendOf( D3D12_BLEND b ) {
            switch ( b ) {
            case D3D12_BLEND_ZERO:             return VK_BLEND_FACTOR_ZERO;
            case D3D12_BLEND_ONE:              return VK_BLEND_FACTOR_ONE;
            case D3D12_BLEND_SRC_COLOR:        return VK_BLEND_FACTOR_SRC_COLOR;
            case D3D12_BLEND_INV_SRC_COLOR:    return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
            case D3D12_BLEND_SRC_ALPHA:        return VK_BLEND_FACTOR_SRC_ALPHA;
            case D3D12_BLEND_INV_SRC_ALPHA:    return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            case D3D12_BLEND_DEST_ALPHA:       return VK_BLEND_FACTOR_DST_ALPHA;
            case D3D12_BLEND_INV_DEST_ALPHA:   return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
            case D3D12_BLEND_DEST_COLOR:       return VK_BLEND_FACTOR_DST_COLOR;
            case D3D12_BLEND_INV_DEST_COLOR:   return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
            case D3D12_BLEND_SRC_ALPHA_SAT:    return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
            case D3D12_BLEND_BLEND_FACTOR:     return VK_BLEND_FACTOR_CONSTANT_COLOR;
            case D3D12_BLEND_INV_BLEND_FACTOR: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
            case D3D12_BLEND_SRC1_COLOR:       return VK_BLEND_FACTOR_SRC1_COLOR;
            case D3D12_BLEND_INV_SRC1_COLOR:   return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
            case D3D12_BLEND_SRC1_ALPHA:       return VK_BLEND_FACTOR_SRC1_ALPHA;
            case D3D12_BLEND_INV_SRC1_ALPHA:   return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
            case D3D12_BLEND_ALPHA_FACTOR:     return VK_BLEND_FACTOR_CONSTANT_ALPHA;
            case D3D12_BLEND_INV_ALPHA_FACTOR: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
            default:                           return VK_BLEND_FACTOR_ONE;
            }
        }

        VkBlendOp BlendOpOf( D3D12_BLEND_OP op ) {
            return op >= D3D12_BLEND_OP_ADD && op <= D3D12_BLEND_OP_MAX ? static_cast<VkBlendOp>( op - 1 ) : VK_BLEND_OP_ADD;
        }

        VkStencilOpState StencilOf( const D3D12_DEPTH_STENCILOP_DESC& d, UINT8 readMask, UINT8 writeMask ) {
            auto op = []( D3D12_STENCIL_OP o ) {
                return o >= D3D12_STENCIL_OP_KEEP && o <= D3D12_STENCIL_OP_DECR ? static_cast<VkStencilOp>( o - 1 ) : VK_STENCIL_OP_KEEP;
            };
            VkStencilOpState s = {};
            s.failOp = op( d.StencilFailOp );
            s.passOp = op( d.StencilPassOp );
            s.depthFailOp = op( d.StencilDepthFailOp );
            s.compareOp = CompareOf( d.StencilFunc );
            s.compareMask = readMask;
            s.writeMask = writeMask;
            return s;
        }
    }

    // ---- Root signature -------------------------------------------------------------------------

    namespace {
        /** Descriptor heaps: a pipeline has no layout; it gets DESCRIPTOR_HEAP_BIT and each stage the signature's mappings. */
        struct HeapPipelineInfo {
            VkPipelineCreateFlags2CreateInfoKHR Flags = { VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR };
            VkShaderDescriptorSetAndBindingMappingInfoEXT Maps[5] = {};

            template <typename CreateInfo>
            void Attach( const RootSignatureImpl& rs, VkPipelineShaderStageCreateInfo* stages, uint32_t count, CreateInfo& chainHead ) {
                Flags.flags = VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT;
                Flags.pNext = chainHead.pNext;
                chainHead.pNext = &Flags;
                for ( uint32_t i = 0; i < count && i < 5; ++i ) {
                    Maps[i] = { VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT };
                    Maps[i].pNext = stages[i].pNext;
                    Maps[i].mappingCount = static_cast<uint32_t>( rs.m_Mappings.size() );
                    Maps[i].pMappings = rs.m_Mappings.data();
                    stages[i].pNext = &Maps[i];
                }
            }
        };
    }

    RootSignatureImpl::~RootSignatureImpl() {
        DeviceImpl* device = m_Device;
        VkDescriptorSetLayout setLayout = m_PushLayout;
        VkPipelineLayout layout = m_Layout;
        std::vector<VkSampler> samplers = std::move( m_StaticSamplers );
        device->DeferDestroy( [device, setLayout, layout, samplers = std::move( samplers )]() {
            if ( layout ) vkDestroyPipelineLayout( device->Vk(), layout, nullptr );
            if ( setLayout ) vkDestroyDescriptorSetLayout( device->Vk(), setLayout, nullptr );
            for ( VkSampler s : samplers ) vkDestroySampler( device->Vk(), s, nullptr );
        } );
    }

    void RootSignatureImpl::SetName( LPCWSTR ) {}

    bool DeviceImpl::BuildHeapMappings( RootSignatureImpl& rs, const D3D12_ROOT_SIGNATURE_DESC1& desc, uint32_t pushBytes ) {
        // VK_EXT_descriptor_heap: no layouts. Every set-0 binding a shader may declare gets a mapping:
        //   pushed root constants      -> PUSH_DATA at their push offset (a shader reading the cbuffer sees the pushed bytes)
        //   other root constants, CBVs -> PUSH_ADDRESS of a uniform buffer (root constants: the list's uploaded copy)
        //   root SRVs / UAVs           -> PUSH_ADDRESS of a storage buffer
        //   descriptor table slots     -> HEAP_WITH_PUSH_INDEX: the table's first heap slot is pushed, the slot adds its offset
        //   static samplers            -> embedded samplers
        // Push data = the push-constant bytes, then one table index (4 B) or address (8 B) per parameter that needs one.
        const uint32_t stride = VkCaps().HeapSlotStride;
        uint32_t cursor = ( pushBytes + 7u ) & ~7u;
        std::vector<VkDescriptorSetAndBindingMappingEXT>& maps = rs.m_Mappings;
        std::vector<uint32_t> mapped;   // bindings with a mapping; the first parameter to claim one keeps it
        auto claim = [&]( uint32_t binding ) {
            if ( std::find( mapped.begin(), mapped.end(), binding ) != mapped.end() ) return false;
            mapped.push_back( binding );
            return true;
        };
        auto mapping = [&]( uint32_t binding, VkSpirvResourceTypeFlagsEXT mask, VkDescriptorMappingSourceEXT source ) -> VkDescriptorSetAndBindingMappingEXT& {
            VkDescriptorSetAndBindingMappingEXT m = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_AND_BINDING_MAPPING_EXT };
            m.descriptorSet = 0;
            m.firstBinding = binding;
            m.bindingCount = 1;
            m.resourceMask = mask;
            m.source = source;
            maps.push_back( m );
            return maps.back();
        };
        constexpr VkSpirvResourceTypeFlagsEXT kStorage = VK_SPIRV_RESOURCE_TYPE_READ_ONLY_STORAGE_BUFFER_BIT_EXT
            | VK_SPIRV_RESOURCE_TYPE_READ_WRITE_STORAGE_BUFFER_BIT_EXT;
        constexpr VkSpirvResourceTypeFlagsEXT kHeapTypes = VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT
            | VK_SPIRV_RESOURCE_TYPE_READ_ONLY_IMAGE_BIT_EXT | VK_SPIRV_RESOURCE_TYPE_READ_WRITE_IMAGE_BIT_EXT
            | VK_SPIRV_RESOURCE_TYPE_UNIFORM_BUFFER_BIT_EXT | kStorage;
        bool ok = true;
        for ( uint32_t i = 0; i < rs.m_Params.size(); ++i ) {
            RootSignatureImpl::Param& p = rs.m_Params[i];
            switch ( p.Kind ) {
            case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
                if ( !claim( p.Binding ) ) break;
                if ( p.PushOffset != RootSignatureImpl::kNoPush ) {
                    mapping( p.Binding, VK_SPIRV_RESOURCE_TYPE_UNIFORM_BUFFER_BIT_EXT, VK_DESCRIPTOR_MAPPING_SOURCE_PUSH_DATA_EXT )
                        .sourceData.pushDataOffset = p.PushOffset;
                    break;
                }
                [[fallthrough]];
            case D3D12_ROOT_PARAMETER_TYPE_CBV:
            case D3D12_ROOT_PARAMETER_TYPE_SRV:
            case D3D12_ROOT_PARAMETER_TYPE_UAV: {
                if ( p.Kind != D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS && !claim( p.Binding ) ) break;
                cursor = ( cursor + 7u ) & ~7u;
                p.DataOffset = cursor;
                cursor += 8;
                const bool uniform = p.Type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                mapping( p.Binding, uniform ? VK_SPIRV_RESOURCE_TYPE_UNIFORM_BUFFER_BIT_EXT : kStorage,
                    VK_DESCRIPTOR_MAPPING_SOURCE_PUSH_ADDRESS_EXT ).sourceData.pushAddressOffset = p.DataOffset;
                break;
            }
            case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
                p.DataOffset = cursor;
                cursor += 4;
                for ( const RootSignatureImpl::TableSlot& slot : p.Table ) {
                    if ( slot.Type == VK_DESCRIPTOR_TYPE_SAMPLER ) {
                        Logging::Err( "Vulkan: root signature '{}' has a sampler table; descriptor heaps only lower static samplers.", rs.m_Name );
                        ok = false;
                        continue;
                    }
                    if ( !claim( slot.Binding ) ) continue;
                    VkDescriptorMappingSourcePushIndexEXT& pi = mapping( slot.Binding, kHeapTypes,
                        VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT ).sourceData.pushIndex;
                    pi = {};
                    pi.heapOffset = slot.Offset * stride;
                    pi.pushOffset = p.DataOffset;
                    pi.heapIndexStride = stride;
                    pi.heapArrayStride = stride;
                }
                break;
            default:
                break;
            }
        }
        for ( UINT i = 0; i < desc.NumStaticSamplers && i < rs.m_EmbeddedSamplers.size(); ++i ) {
            const uint32_t binding = kShiftS + desc.pStaticSamplers[i].ShaderRegister;
            if ( !claim( binding ) ) continue;
            VkDescriptorMappingSourceConstantOffsetEXT& co = mapping( binding, VK_SPIRV_RESOURCE_TYPE_SAMPLER_BIT_EXT,
                VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_CONSTANT_OFFSET_EXT ).sourceData.constantOffset;
            co = {};
            co.pEmbeddedSampler = &rs.m_EmbeddedSamplers[i];
        }
        rs.m_PushDataBytes = cursor;
        if ( cursor > VkCaps().MaxPushDataSize || cursor > kMaxHeapPushData ) {
            Logging::Err( "Vulkan: root signature '{}' needs {} push-data bytes; the device allows {} (RHI limit {}).", rs.m_Name, cursor,
                VkCaps().MaxPushDataSize, kMaxHeapPushData );
            ok = false;
        }
        // The mapping content keys shared pipelines: two signatures that map alike may share them.
        uint64_t h = 1469598103934665603ull;
        auto mix = [&h]( const void* data, size_t size ) {
            const uint8_t* b = static_cast<const uint8_t*>( data );
            for ( size_t k = 0; k < size; ++k ) h = ( h ^ b[k] ) * 1099511628211ull;
        };
        for ( const VkDescriptorSetAndBindingMappingEXT& m : maps ) {
            mix( &m.firstBinding, sizeof( m.firstBinding ) );
            mix( &m.resourceMask, sizeof( m.resourceMask ) );
            mix( &m.source, sizeof( m.source ) );
            if ( m.source == VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_CONSTANT_OFFSET_EXT && m.sourceData.constantOffset.pEmbeddedSampler ) {
                const VkSamplerCreateInfo& s = *m.sourceData.constantOffset.pEmbeddedSampler;
                mix( &s.magFilter, offsetof( VkSamplerCreateInfo, unnormalizedCoordinates ) - offsetof( VkSamplerCreateInfo, magFilter ) );
            } else {
                const VkDescriptorMappingSourcePushIndexEXT& pi = m.sourceData.pushIndex;   // PUSH_DATA/ADDRESS: first dword only
                mix( &pi.heapOffset, sizeof( uint32_t ) * 4 );
            }
        }
        rs.m_MappingHash = h;
        if ( GpuDebug::VkLowerLog() )
            Logging::Inf( "VkLower rs '{}': descriptor heap, {} mappings, {} push-data bytes ({} push constants).", rs.m_Name, maps.size(),
                cursor, pushBytes );
        return ok;
    }

    HRESULT DeviceImpl::CreateRootSignature( const D3D12_ROOT_SIGNATURE_DESC1& desc, const char* debugName, Rhi::RootSignature** outRootSig,
        uint32_t perDrawConstants, const uint32_t* pushOffsets ) {
        const char* name = debugName ? debugName : "?";
        ComPtr<RootSignatureImpl> rs;
        rs.Attach( new RootSignatureImpl( this ) );
        rs->m_Name = name;
        std::vector<VkDescriptorSetLayoutBinding> bindings;
        std::vector<int> bindingOwner;   // root parameter per binding (-1: static sampler)
        int currentParam = -1;
        bool ok = true;

        auto addBinding = [&]( uint32_t binding, VkDescriptorType type, VkShaderStageFlags stages, const VkSampler* immutable ) {
            for ( size_t i = 0; i < bindings.size(); ++i ) {
                VkDescriptorSetLayoutBinding& b = bindings[i];
                if ( b.binding != binding ) continue;
                if ( b.descriptorType != type ) {
                    Logging::Err( "Vulkan: root signature '{}' maps two parameter kinds onto binding {}.", name, binding );
                    ok = false;
                } else if ( bindingOwner[i] != currentParam ) {
                    // D3D12 can feed one register per stage from separate parameters; Vulkan has one binding.
                    Logging::Wrn( "Vulkan: root signature '{}' feeds binding {} from two parameters; the last one set wins.", name, binding );
                }
                b.stageFlags |= stages;
                return;
            }
            VkDescriptorSetLayoutBinding b = {};
            b.binding = binding;
            b.descriptorType = type;
            b.descriptorCount = 1;
            b.stageFlags = stages;
            b.pImmutableSamplers = immutable;
            bindings.push_back( b );
            bindingOwner.push_back( currentParam );
        };
        auto shiftOf = [&]( uint32_t shift, UINT reg, UINT space ) -> uint32_t {
            if ( space != 0 || reg >= kRegistersPerClass ) {
                Logging::Err( "Vulkan: root signature '{}' uses register {} space {}; only space 0, registers < {} lower.",
                    name, reg, space, kRegistersPerClass );
                ok = false;
            }
            return shift + reg;
        };

        for ( UINT i = 0; i < desc.NumParameters; ++i ) {
            const D3D12_ROOT_PARAMETER1& src = desc.pParameters[i];
            const VkShaderStageFlags stages = StagesOf( src.ShaderVisibility );
            currentParam = static_cast<int>( i );
            RootSignatureImpl::Param p;
            p.Kind = src.ParameterType;
            switch ( src.ParameterType ) {
            case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
                p.PerDraw = i < 32 && ( perDrawConstants & ( 1u << i ) ) != 0;
                p.Binding = shiftOf( kShiftB, src.Constants.ShaderRegister, src.Constants.RegisterSpace );
                p.Type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                p.ConstDwords = src.Constants.Num32BitValues;
                p.ConstOffset = rs->m_ConstDwords;
                rs->m_ConstDwords += p.ConstDwords;
                addBinding( p.Binding, p.Type, stages, nullptr );
                break;
            case D3D12_ROOT_PARAMETER_TYPE_CBV:
                p.Binding = shiftOf( kShiftB, src.Descriptor.ShaderRegister, src.Descriptor.RegisterSpace );
                p.Type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                addBinding( p.Binding, p.Type, stages, nullptr );
                break;
            case D3D12_ROOT_PARAMETER_TYPE_SRV:
                p.Binding = shiftOf( kShiftT, src.Descriptor.ShaderRegister, src.Descriptor.RegisterSpace );
                p.Type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                addBinding( p.Binding, p.Type, stages, nullptr );
                break;
            case D3D12_ROOT_PARAMETER_TYPE_UAV:
                p.Binding = shiftOf( kShiftU, src.Descriptor.ShaderRegister, src.Descriptor.RegisterSpace );
                p.Type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                addBinding( p.Binding, p.Type, stages, nullptr );
                break;
            case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
                // Every table in this renderer is a short run of textures (t) or storage images (u).
                uint32_t running = 0;
                for ( UINT r = 0; r < src.DescriptorTable.NumDescriptorRanges; ++r ) {
                    const D3D12_DESCRIPTOR_RANGE1& range = src.DescriptorTable.pDescriptorRanges[r];
                    if ( range.NumDescriptors == UINT_MAX ) {
                        Logging::Err( "Vulkan: root signature '{}' has an unbounded table range; not lowered.", name );
                        ok = false;
                        continue;
                    }
                    const uint32_t start = range.OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND
                        ? running : range.OffsetInDescriptorsFromTableStart;
                    uint32_t shift = kShiftT;
                    VkDescriptorType type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                    switch ( range.RangeType ) {
                    case D3D12_DESCRIPTOR_RANGE_TYPE_UAV:     shift = kShiftU; type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; break;
                    case D3D12_DESCRIPTOR_RANGE_TYPE_CBV:     shift = kShiftB; type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; break;
                    case D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER: shift = kShiftS; type = VK_DESCRIPTOR_TYPE_SAMPLER; break;
                    default: break;
                    }
                    for ( UINT j = 0; j < range.NumDescriptors; ++j ) {
                        RootSignatureImpl::TableSlot slot;
                        slot.Binding = shiftOf( shift, range.BaseShaderRegister + j, range.RegisterSpace );
                        slot.Type = type;
                        slot.Offset = start + j;
                        p.Table.push_back( slot );
                        addBinding( slot.Binding, type, stages, nullptr );
                    }
                    running = start + range.NumDescriptors;
                }
                break;
            }
            default:
                ok = false;
                break;
            }
            rs->m_Params.push_back( std::move( p ) );
        }

        rs->m_StaticSamplers.reserve( desc.NumStaticSamplers );
        rs->m_EmbeddedSamplers.reserve( desc.NumStaticSamplers );   // the heap mappings point into it
        const float maxAniso = 16.0f;
        for ( UINT i = 0; i < desc.NumStaticSamplers; ++i ) {
            const D3D12_STATIC_SAMPLER_DESC& s = desc.pStaticSamplers[i];
            VkSamplerCreateInfo ci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
            const UINT f = s.Filter;
            ci.minFilter = ( f & 0x10 ) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
            ci.magFilter = ( f & 0x04 ) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
            ci.mipmapMode = ( f & 0x01 ) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
            ci.anisotropyEnable = ( f & 0x40 ) ? VK_TRUE : VK_FALSE;
            ci.maxAnisotropy = ci.anisotropyEnable ? std::clamp( static_cast<float>( s.MaxAnisotropy ), 1.0f, maxAniso ) : 1.0f;
            ci.compareEnable = ( ( f >> 7 ) & 3 ) == 1 ? VK_TRUE : VK_FALSE;
            ci.compareOp = CompareOf( s.ComparisonFunc );
            ci.addressModeU = AddressOf( s.AddressU );
            ci.addressModeV = AddressOf( s.AddressV );
            ci.addressModeW = AddressOf( s.AddressW );
            ci.mipLodBias = std::clamp( s.MipLODBias, -15.99f, 15.99f );
            ci.minLod = s.MinLOD;
            ci.maxLod = s.MaxLOD >= D3D12_FLOAT32_MAX ? VK_LOD_CLAMP_NONE : s.MaxLOD;
            ci.borderColor = s.BorderColor == D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
                : s.BorderColor == D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK
                : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
            if ( m_HeapMode ) {   // embedded in the pipelines' descriptor mappings instead
                rs->m_EmbeddedSamplers.push_back( ci );
                continue;
            }
            VkSampler sampler = VK_NULL_HANDLE;
            if ( CheckResult( vkCreateSampler( Vk(), &ci, nullptr, &sampler ), "vkCreateSampler" ) ) return E_FAIL;
#ifdef DEBUG_D3D11
            Logging::Inf( "Vulkan: '{}' static sampler s{} -> binding {}: filter 0x{:X} (min {} mag {} mip {} aniso {}), compare {} op {}, address {}/{}/{}, handle 0x{:X}",
                name, s.ShaderRegister, kShiftS + s.ShaderRegister, f, static_cast<int>( ci.minFilter ), static_cast<int>( ci.magFilter ),
                static_cast<int>( ci.mipmapMode ), ci.anisotropyEnable, ci.compareEnable, static_cast<int>( ci.compareOp ),
                static_cast<int>( ci.addressModeU ), static_cast<int>( ci.addressModeV ), static_cast<int>( ci.addressModeW ),
                VkUtil::HandleToU64( sampler ) );
#endif
            rs->m_StaticSamplers.push_back( sampler );
        }
        // Immutable samplers point into m_StaticSamplers, which no longer reallocates.
        currentParam = -1;
        for ( UINT i = 0; i < desc.NumStaticSamplers; ++i ) {
            const D3D12_STATIC_SAMPLER_DESC& s = desc.pStaticSamplers[i];
            addBinding( shiftOf( kShiftS, s.ShaderRegister, s.RegisterSpace ), VK_DESCRIPTOR_TYPE_SAMPLER,
                StagesOf( s.ShaderVisibility ), m_HeapMode ? nullptr : &rs->m_StaticSamplers[i] );
        }

        uint32_t pushed = 0;
        for ( const VkDescriptorSetLayoutBinding& b : bindings )
            if ( b.descriptorType != VK_DESCRIPTOR_TYPE_SAMPLER ) ++pushed;
        rs->m_PushDescriptorCount = pushed;
        if ( !m_HeapMode && bindings.size() > VkCaps().MaxPushDescriptors ) {
            Logging::Err( "Vulkan: root signature '{}' needs {} push descriptors; the device allows {}.", name, bindings.size(),
                VkCaps().MaxPushDescriptors );
            ok = false;
        }
        if ( !ok ) return E_INVALIDARG;

        // Any order is legal, but RenderDoc pairs immutable samplers with unsorted bindings wrongly (Skeletal's
        // s0, s2, s1 showed s2's sampler on binding 49 and none on 50). Each binding keeps its own sampler pointer.
        std::sort( bindings.begin(), bindings.end(),
            []( const VkDescriptorSetLayoutBinding& a, const VkDescriptorSetLayoutBinding& b ) { return a.binding < b.binding; } );

        VkDescriptorSetLayoutCreateInfo lci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        lci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        lci.bindingCount = static_cast<uint32_t>( bindings.size() );
        lci.pBindings = bindings.data();
        if ( !m_HeapMode
            && CheckResult( vkCreateDescriptorSetLayout( Vk(), &lci, nullptr, &rs->m_PushLayout ), "vkCreateDescriptorSetLayout (push)" ) )
            return E_FAIL;

        // Which root constants are push constants: with Caps::PushLayouts, the blocks a layout header places
        // (include/RootLayout_*.hlsli: blocks set per draw or dispatch; the shaders declare the push block themselves),
        // at the header's offsets. Every other root constant is a uniform buffer: set once per frame or pass, it is
        // uploaded once per distinct value and bound when it changes (CommandListImpl::FlushBindings), and its shaders
        // keep their cbuffer. Without push layouts (< 256 B) nothing is pushed. A header puts per-draw blocks
        // first, reaching VS/PS only: ExecuteIndirect's push-constant tokens address them, and no range of a stage DGC
        // can't name (HS/DS/GS) may reach their bytes.
        const bool inputAssembler = ( desc.Flags & D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT ) != 0;
        auto pushStagesOf = [&]( uint32_t i, bool perDraw ) {
            VkShaderStageFlags s = StagesOf( desc.pParameters[i].ShaderVisibility );
            // An ALL per-draw block of a vertex-input (graphics) signature only reaches VS and PS, which keeps it
            // DGC-able; other ALL blocks reach every graphics stage (the tessellation DS reads ViewProj) and compute.
            if ( s == VK_SHADER_STAGE_ALL )
                s = perDraw && inputAssembler ? VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT
                    : VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT;
            return s;
        };
        auto isConstants = [&]( uint32_t i ) { return rs->m_Params[i].Kind == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; };
        // A layout header's blocks: a fixed push offset, or kept a uniform buffer (frame-static data).
        auto keepsUbo = [&]( uint32_t i ) {
            return m_Caps.PushLayouts && pushOffsets && pushOffsets[i] == Rhi::kUboPushOffset && isConstants( i );
        };
        auto hasFixedOffset = [&]( uint32_t i ) {
            return m_Caps.PushLayouts && pushOffsets && pushOffsets[i] != Rhi::kAutoPushOffset && !keepsUbo( i ) && isConstants( i );
        };
        std::vector<VkPushConstantRange> blocks;
        uint32_t pushBytes = 0;
        for ( uint32_t i = 0; i < rs->m_Params.size() && i < 32; ++i ) {
            if ( !hasFixedOffset( i ) ) continue;
            RootSignatureImpl::Param& p = rs->m_Params[i];
            const uint32_t offset = pushOffsets[i] * 4, bytes = p.ConstDwords * 4;
            bool fits = offset + bytes <= VkCaps().MaxPushConstantsSize;
            for ( const VkPushConstantRange& b : blocks )
                if ( offset < b.offset + b.size && b.offset < offset + bytes ) fits = false;
            if ( !fits ) {
                // The layout header and the root signature disagree (overlap, or past the device limit): the shaders'
                // push blocks would read the wrong bytes, and they have no uniform buffer to fall back to.
                Logging::Err( "Vulkan: root signature '{}' parameter {} has push offset {} B ({} B) that overlaps another or exceeds {} B.",
                    name, i, offset, bytes, VkCaps().MaxPushConstantsSize );
                return E_INVALIDARG;
            }
            p.PushOffset = offset;
            p.PushStages = pushStagesOf( i, ( perDrawConstants & ( 1u << i ) ) != 0 );
            blocks.push_back( { p.PushStages, offset, bytes } );
            pushBytes = std::max( pushBytes, offset + bytes );
            rs->m_PushConstantParams |= 1u << i;
        }
        if ( m_Caps.PushLayouts ) {
            for ( uint32_t i = 0; i < rs->m_Params.size() && i < 32; ++i ) {
                // A per-draw block without a header slot works as a uniform buffer, but ExecuteIndirect then replays
                // its draws one by one (CommandListImpl::ExecuteIndirect): give it a slot.
                if ( ( perDrawConstants & ( 1u << i ) ) && isConstants( i ) && !hasFixedOffset( i ) )
                    Logging::Wrn( "Vulkan: root signature '{}' parameter {} is set per draw but has no push slot in a layout header; "
                        "it is a uniform buffer.", name, i );
            }
        }
        // Vulkan allows each stage in one range only: give every stage one range from its first block to the end
        // of its last, and merge stages whose ranges match. A push then names every stage whose range covers it.
        std::vector<VkPushConstantRange> pushRanges;
        for ( uint32_t bit = 1; bit & VK_SHADER_STAGE_ALL; bit <<= 1 ) {
            uint32_t begin = UINT32_MAX, end = 0;
            for ( const VkPushConstantRange& b : blocks ) {
                if ( !( b.stageFlags & bit ) ) continue;
                begin = std::min( begin, b.offset );
                end = std::max( end, b.offset + b.size );
            }
            if ( begin >= end ) continue;
            auto same = std::find_if( pushRanges.begin(), pushRanges.end(),
                [&]( const VkPushConstantRange& r ) { return r.offset == begin && r.size == end - begin; } );
            if ( same != pushRanges.end() ) same->stageFlags |= bit;
            else pushRanges.push_back( { bit, begin, end - begin } );
        }
        for ( RootSignatureImpl::Param& p : rs->m_Params ) {
            if ( p.PushOffset == RootSignatureImpl::kNoPush ) continue;
            for ( const VkPushConstantRange& r : pushRanges )
                if ( r.offset < p.PushOffset + p.ConstDwords * 4 && p.PushOffset < r.offset + r.size ) p.PushCmdStages |= r.stageFlags;
        }

        if ( GpuDebug::VkLowerLog() ) {
            uint32_t constBytes = 0;
            for ( const RootSignatureImpl::Param& p : rs->m_Params ) constBytes += p.ConstDwords * 4;
            Logging::Inf( "VkLower rs '{}': {} params, {} root-constant bytes, {} pushed of {} push-constant bytes; flags 0x{:x}",
                name, rs->m_Params.size(), constBytes, pushBytes, VkCaps().MaxPushConstantsSize, static_cast<uint32_t>( desc.Flags ) );
            static const char* const kKinds[] = { "table", "constants", "CBV", "SRV", "UAV" };
            for ( uint32_t i = 0; i < rs->m_Params.size(); ++i ) {
                const RootSignatureImpl::Param& p = rs->m_Params[i];
                const D3D12_ROOT_PARAMETER1& src = desc.pParameters[i];
                const char* kind = static_cast<uint32_t>( p.Kind ) < 5 ? kKinds[p.Kind] : "?";
                std::string what;
                if ( p.Kind == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS ) {
                    what = std::format( "b{} {} dwords{} -> {}", src.Constants.ShaderRegister, p.ConstDwords,
                        ( perDrawConstants & ( 1u << i ) ) ? " per-draw" : "",
                        p.PushOffset != RootSignatureImpl::kNoPush
                            ? std::format( "push @{} stages {} cmd {}", p.PushOffset, StageNames( p.PushStages ), StageNames( p.PushCmdStages ) )
                            : std::string( keepsUbo( i ) ? "UBO (layout header)" : "UBO" ) );
                } else if ( p.Kind == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ) {
                    what = std::format( "{} slots", p.Table.size() );
                } else {
                    what = std::format( "reg {}", src.Descriptor.ShaderRegister );
                }
                Logging::Inf( "VkLower rs '{}'   p{} {} vis {}: {}", name, i, kind, StageNames( StagesOf( src.ShaderVisibility ) ), what );
            }
        }

        if ( m_HeapMode ) {
            if ( !BuildHeapMappings( *rs.Get(), desc, pushBytes ) ) return E_INVALIDARG;
            *outRootSig = rs.Detach();
            return S_OK;
        }
        const VkDescriptorSetLayout sets[] = { rs->m_PushLayout, m_BindlessLayout };
        VkPipelineLayoutCreateInfo pci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
        pci.setLayoutCount = 2;
        pci.pSetLayouts = sets;
        pci.pushConstantRangeCount = static_cast<uint32_t>( pushRanges.size() );
        pci.pPushConstantRanges = pushRanges.empty() ? nullptr : pushRanges.data();
        if ( CheckResult( vkCreatePipelineLayout( Vk(), &pci, nullptr, &rs->m_Layout ), "vkCreatePipelineLayout" ) ) return E_FAIL;
        SetObjectName( VK_OBJECT_TYPE_PIPELINE_LAYOUT, VkUtil::HandleToU64( rs->m_Layout ), name );
        *outRootSig = rs.Detach();
        return S_OK;
    }

    // ---- Pipelines ------------------------------------------------------------------------------

    PipelineStateImpl::~PipelineStateImpl() {
        if ( m_Shared ) {
            m_Device->ReleaseSharedPipeline( m_Shared );
            return;
        }
        DeviceImpl* device = m_Device;
        VkPipeline pipeline = m_Pipeline;
        device->DeferDestroy( [device, pipeline]() { if ( pipeline ) vkDestroyPipeline( device->Vk(), pipeline, nullptr ); } );
    }

    namespace {
        /** Names a pipeline after its shaders (D3D12ShaderBackend registers them), for breadcrumbs and validation. */
        void NameFromShaders( DeviceImpl* device, PipelineStateImpl* pso, const std::string& name ) {
            if ( name.empty() ) return;
            pso->m_CrumbName = device->InternName( std::wstring( name.begin(), name.end() ).c_str() );
            device->SetObjectName( VK_OBJECT_TYPE_PIPELINE, VkUtil::HandleToU64( pso->m_Pipeline ), name.c_str() );
        }
    }

    void PipelineStateImpl::SetName( LPCWSTR name ) {
        if ( !name ) return;
        char narrow[128] = {};
        WideCharToMultiByte( CP_UTF8, 0, name, -1, narrow, sizeof( narrow ) - 1, nullptr, nullptr );
        m_Device->SetObjectName( VK_OBJECT_TYPE_PIPELINE, VkUtil::HandleToU64( m_Pipeline ), narrow );
    }

    HRESULT DeviceImpl::CreateGraphicsPipelineState( const Rhi::GraphicsPipelineStateDesc* desc, Rhi::PipelineState** outPso ) {
        RootSignatureImpl* rs = static_cast<RootSignatureImpl*>( desc ? desc->pRootSignature : nullptr );
        if ( !rs || !outPso ) return E_INVALIDARG;

        struct Stage { const D3D12_SHADER_BYTECODE* Code; VkShaderStageFlagBits Bit; };
        const Stage stageList[] = {
            { &desc->VS, VK_SHADER_STAGE_VERTEX_BIT }, { &desc->HS, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT },
            { &desc->DS, VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT }, { &desc->GS, VK_SHADER_STAGE_GEOMETRY_BIT },
            { &desc->PS, VK_SHADER_STAGE_FRAGMENT_BIT },
        };
        const std::string psoName = GpuDebug::VkLowerLog() ? ShaderNames::Describe( desc->VS.pShaderBytecode, desc->VS.BytecodeLength,
            desc->PS.pShaderBytecode, desc->PS.BytecodeLength ) : std::string();
        SpirvInfo infos[5];
        std::vector<uint32_t> words[5];
        VkShaderStageFlagBits bits[5] = {};
        uint32_t uboFallback = 0;
        uint32_t stageCount = 0;
        SpirvInfo vsInfo;
        for ( const Stage& s : stageList ) {
            if ( !s.Code->pShaderBytecode || !s.Code->BytecodeLength ) continue;
            if ( !ParseSpirv( s.Code->pShaderBytecode, s.Code->BytecodeLength, infos[stageCount] ) ) {
                Logging::Wrn( "Vulkan: a pipeline was handed a shader that is not SPIR-V." );
                return E_INVALIDARG;
            }
            words[stageCount] = CheckStage( *s.Code, *rs, s.Bit, uboFallback, psoName );
            bits[stageCount] = s.Bit;
            if ( s.Bit == VK_SHADER_STAGE_VERTEX_BIT ) vsInfo = infos[stageCount];
            ++stageCount;
        }

        // Vertex input: strides are dynamic (they come with each vertex buffer view, as in D3D12).
        std::vector<VkVertexInputAttributeDescription> attributes;
        std::vector<VkVertexInputBindingDescription> vbBindings;
        std::vector<VkVertexInputBindingDivisorDescriptionKHR> divisors;   // D3D12 InstanceDataStepRate != 1
        UINT slotOffsets[D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
        for ( UINT i = 0; i < desc->InputLayout.NumElements; ++i ) {
            const D3D12_INPUT_ELEMENT_DESC& e = desc->InputLayout.pInputElementDescs[i];
            const FormatInfo fi = GetFormatInfo( e.Format );
            const UINT offset = e.AlignedByteOffset == D3D12_APPEND_ALIGNED_ELEMENT ? slotOffsets[e.InputSlot] : e.AlignedByteOffset;
            slotOffsets[e.InputSlot] = offset + fi.BlockBytes;
            auto binding = std::find_if( vbBindings.begin(), vbBindings.end(),
                [&]( const VkVertexInputBindingDescription& b ) { return b.binding == e.InputSlot; } );
            if ( binding == vbBindings.end() ) {
                const bool instanced = e.InputSlotClass == D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA;
                vbBindings.push_back( { e.InputSlot, 0, instanced ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX } );
                // UINT_MAX = "one element for the whole draw" (the element at StartInstanceLocation): divisor 0 here.
                // Without zero-divisor support such a stream would advance per instance, so the pipeline fails instead.
                if ( instanced && e.InstanceDataStepRate == UINT_MAX ) {
                    if ( !VkCaps().InstanceDivisor || !VkCaps().InstanceDivisorZero ) {
                        Logging::Wrn( "Vulkan: a per-draw instance stream (slot {}) needs a zero vertex-attribute divisor; pipeline refused.", e.InputSlot );
                        return E_NOTIMPL;
                    }
                    divisors.push_back( { e.InputSlot, 0u } );
                } else if ( instanced && e.InstanceDataStepRate != 1 ) {
                    const bool ok = VkCaps().InstanceDivisor && ( e.InstanceDataStepRate || VkCaps().InstanceDivisorZero );
                    if ( ok ) {
                        divisors.push_back( { e.InputSlot, e.InstanceDataStepRate } );
                    } else {
                        Logging::Wrn( "Vulkan: instance step rate {} on slot {} is unsupported here; the stream advances every instance.",
                            e.InstanceDataStepRate, e.InputSlot );
                    }
                }
            }
            const int location = LocationOf( vsInfo, e.SemanticName, e.SemanticIndex );
            if ( location < 0 ) continue;   // not consumed by the shader
            attributes.push_back( { static_cast<uint32_t>( location ), e.InputSlot, fi.Format, offset } );
        }
        VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
        vi.vertexBindingDescriptionCount = static_cast<uint32_t>( vbBindings.size() );
        vi.pVertexBindingDescriptions = vbBindings.data();
        vi.vertexAttributeDescriptionCount = static_cast<uint32_t>( attributes.size() );
        vi.pVertexAttributeDescriptions = attributes.data();
        VkPipelineVertexInputDivisorStateCreateInfoKHR divisorInfo = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_KHR };
        divisorInfo.vertexBindingDivisorCount = static_cast<uint32_t>( divisors.size() );
        divisorInfo.pVertexBindingDivisors = divisors.data();
        if ( !divisors.empty() ) vi.pNext = &divisorInfo;

        VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
        switch ( desc->PrimitiveTopologyType ) {
        case D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT: ia.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; break;
        case D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE:  ia.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
        case D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH: ia.topology = VK_PRIMITIVE_TOPOLOGY_PATCH_LIST; break;
        default:                                  ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; break;
        }

        VkPipelineTessellationStateCreateInfo tess = { VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO };
        tess.patchControlPoints = 3;   // the only patch size the renderer draws

        VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
        vp.viewportCount = 1;
        vp.scissorCount = 1;

        const D3D12_RASTERIZER_DESC& r = desc->RasterizerState;
        VkPipelineRasterizationStateCreateInfo rs2 = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
        rs2.depthClampEnable = r.DepthClipEnable ? VK_FALSE : VK_TRUE;
        rs2.polygonMode = r.FillMode == D3D12_FILL_MODE_WIREFRAME && VkCaps().FillModeNonSolid ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
        rs2.cullMode = r.CullMode == D3D12_CULL_MODE_FRONT ? VK_CULL_MODE_FRONT_BIT
            : r.CullMode == D3D12_CULL_MODE_BACK ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
        // With the negative-height viewport the D3D winding maps straight across (as in DXVK).
        rs2.frontFace = r.FrontCounterClockwise ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
        rs2.depthBiasEnable = ( r.DepthBias != 0 || r.SlopeScaledDepthBias != 0.0f ) ? VK_TRUE : VK_FALSE;
        rs2.depthBiasConstantFactor = static_cast<float>( r.DepthBias );
        rs2.depthBiasClamp = VkCaps().DepthBiasClamp ? r.DepthBiasClamp : 0.0f;
        rs2.depthBiasSlopeFactor = r.SlopeScaledDepthBias;
        rs2.lineWidth = 1.0f;

        VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        ms.alphaToCoverageEnable = desc->BlendState.AlphaToCoverageEnable ? VK_TRUE : VK_FALSE;

        const D3D12_DEPTH_STENCIL_DESC& d = desc->DepthStencilState;
        VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
        ds.depthTestEnable = d.DepthEnable ? VK_TRUE : VK_FALSE;
        ds.depthWriteEnable = d.DepthEnable && d.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL ? VK_TRUE : VK_FALSE;
        ds.depthCompareOp = CompareOf( d.DepthFunc );
        ds.stencilTestEnable = d.StencilEnable ? VK_TRUE : VK_FALSE;
        ds.front = StencilOf( d.FrontFace, d.StencilReadMask, d.StencilWriteMask );
        ds.back = StencilOf( d.BackFace, d.StencilReadMask, d.StencilWriteMask );

        VkPipelineColorBlendAttachmentState blends[8] = {};
        const UINT rtCount = std::min<UINT>( desc->NumRenderTargets, 8 );
        for ( UINT i = 0; i < rtCount; ++i ) {
            const D3D12_RENDER_TARGET_BLEND_DESC& b = desc->BlendState.RenderTarget[desc->BlendState.IndependentBlendEnable ? i : 0];
            VkPipelineColorBlendAttachmentState& o = blends[i];
            o.blendEnable = b.BlendEnable ? VK_TRUE : VK_FALSE;
            o.srcColorBlendFactor = BlendOf( b.SrcBlend );
            o.dstColorBlendFactor = BlendOf( b.DestBlend );
            o.colorBlendOp = BlendOpOf( b.BlendOp );
            o.srcAlphaBlendFactor = BlendOf( b.SrcBlendAlpha );
            o.dstAlphaBlendFactor = BlendOf( b.DestBlendAlpha );
            o.alphaBlendOp = BlendOpOf( b.BlendOpAlpha );
            o.colorWriteMask = b.RenderTargetWriteMask & 0xF;
        }
        VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
        cb.attachmentCount = rtCount;
        cb.pAttachments = blends;

        // Everything D3D12 PSOs commonly vary in is dynamic; see PipelineStateImpl::Dynamic.
        std::vector<VkDynamicState> dynamics = {
            VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
            VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE, VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
            VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,
            VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
            VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
            VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_DEPTH_BIAS,
        };
        // Without vertex bindings there is no stride to set; keeping it dynamic trips VUID-vkCmdDraw-pStrides-04913.
        if ( vbBindings.empty() ) std::erase( dynamics, VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE );
        const VulkanDeviceCaps& caps = VkCaps();
        if ( caps.DynamicBlend ) {
            dynamics.insert( dynamics.end(), { VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT, VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT,
                VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT } );
        }
        if ( caps.DynamicDepthClamp ) dynamics.push_back( VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT );
        if ( caps.DynamicPolygonMode ) dynamics.push_back( VK_DYNAMIC_STATE_POLYGON_MODE_EXT );
        if ( caps.DynamicAlphaToCoverage ) dynamics.push_back( VK_DYNAMIC_STATE_ALPHA_TO_COVERAGE_ENABLE_EXT );
        VkPipelineDynamicStateCreateInfo dyn = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
        dyn.dynamicStateCount = static_cast<uint32_t>( dynamics.size() );
        dyn.pDynamicStates = dynamics.data();

        VkFormat colorFormats[8] = {};
        for ( UINT i = 0; i < rtCount; ++i ) colorFormats[i] = ToVkFormat( desc->RTVFormats[i] );
        VkPipelineRenderingCreateInfo rendering = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
        rendering.colorAttachmentCount = rtCount;
        rendering.pColorAttachmentFormats = colorFormats;
        if ( desc->DSVFormat != DXGI_FORMAT_UNKNOWN ) {
            const VkFormat depth = ToVkImageFormat( desc->DSVFormat, true );
            rendering.depthAttachmentFormat = depth;
            if ( HasStencil( depth ) ) rendering.stencilAttachmentFormat = depth;
        }

        ComPtr<PipelineStateImpl> pso;
        pso.Attach( new PipelineStateImpl( this ) );
        pso->m_BindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        pso->m_RootSig = rs;
        pso->m_ColorCount = rtCount;
        pso->m_DynamicStride = !vbBindings.empty();
        pso->m_HasDepth = desc->DSVFormat != DXGI_FORMAT_UNKNOWN;
        pso->m_UboFallback = uboFallback;
        PipelineStateImpl::Dynamic& dy = pso->m_Dynamic;
        dy.CullMode = rs2.cullMode;
        dy.FrontFace = rs2.frontFace;
        dy.DepthTest = ds.depthTestEnable;
        dy.DepthWrite = ds.depthWriteEnable;
        dy.DepthCompare = ds.depthCompareOp;
        dy.StencilTest = ds.stencilTestEnable;
        dy.Front = ds.front;
        dy.Back = ds.back;
        dy.DepthBias = rs2.depthBiasEnable;
        dy.BiasConstant = rs2.depthBiasConstantFactor;
        dy.BiasClamp = rs2.depthBiasClamp;
        dy.BiasSlope = rs2.depthBiasSlopeFactor;
        dy.DepthClamp = rs2.depthClampEnable;
        dy.PolygonMode = rs2.polygonMode;
        dy.AlphaToCoverage = ms.alphaToCoverageEnable;
        dy.ColorCount = rtCount;
        for ( UINT i = 0; i < rtCount; ++i ) {
            const VkPipelineColorBlendAttachmentState& b = blends[i];
            dy.BlendEnable[i] = b.blendEnable;
            dy.Blend[i] = { b.srcColorBlendFactor, b.dstColorBlendFactor, b.colorBlendOp,
                b.srcAlphaBlendFactor, b.dstAlphaBlendFactor, b.alphaBlendOp };
            dy.WriteMask[i] = b.colorWriteMask;
        }

        // Key: everything baked into the pipeline. Static-only state joins it where the device can't make it dynamic.
        std::string key;
        auto add = [&key]( const auto& v ) { key.append( reinterpret_cast<const char*>( &v ), sizeof( v ) ); };
        add( m_HeapMode ? rs->m_MappingHash : VkUtil::HandleToU64( rs->m_Layout ) );
        for ( uint32_t i = 0; i < stageCount; ++i ) {
            add( bits[i] );
            add( words[i].size() );
            add( HashWords( words[i] ) );
            key += infos[i].Entry;
            key.push_back( '\0' );
        }
        add( vbBindings.size() );
        for ( const auto& b : vbBindings ) add( b );
        add( attributes.size() );
        for ( const auto& a : attributes ) add( a );
        add( divisors.size() );
        for ( const auto& dv : divisors ) add( dv );
        add( ia.topology );
        add( rtCount );
        for ( UINT i = 0; i < rtCount; ++i ) add( colorFormats[i] );
        add( rendering.depthAttachmentFormat );
        add( rendering.stencilAttachmentFormat );
        if ( !caps.DynamicBlend ) for ( UINT i = 0; i < rtCount; ++i ) add( blends[i] );
        if ( !caps.DynamicDepthClamp ) add( rs2.depthClampEnable );
        if ( !caps.DynamicPolygonMode ) add( rs2.polygonMode );
        if ( !caps.DynamicAlphaToCoverage ) add( ms.alphaToCoverageEnable );

        pso->m_Shared = AcquireSharedPipeline( key );
        if ( !pso->m_Shared ) {
            VkPipelineShaderStageCreateInfo stages[5] = {};
            VkShaderModule modules[5] = {};
            auto cleanup = [&]() { for ( uint32_t i = 0; i < stageCount; ++i ) if ( modules[i] ) vkDestroyShaderModule( Vk(), modules[i], nullptr ); };
            for ( uint32_t i = 0; i < stageCount; ++i ) {
                modules[i] = CreateModule( this, { words[i].data(), words[i].size() * sizeof( uint32_t ) } );
                if ( !modules[i] ) { cleanup(); return E_FAIL; }
                stages[i] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
                stages[i].stage = bits[i];
                stages[i].module = modules[i];
                stages[i].pName = infos[i].Entry.c_str();
            }
            HeapPipelineInfo heap;
            if ( m_HeapMode ) heap.Attach( *rs, stages, stageCount, rendering );
            VkGraphicsPipelineCreateInfo ci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
            ci.pNext = &rendering;
            ci.stageCount = stageCount;
            ci.pStages = stages;
            ci.pVertexInputState = &vi;
            ci.pInputAssemblyState = &ia;
            if ( ia.topology == VK_PRIMITIVE_TOPOLOGY_PATCH_LIST ) ci.pTessellationState = &tess;
            ci.pViewportState = &vp;
            ci.pRasterizationState = &rs2;
            ci.pMultisampleState = &ms;
            ci.pDepthStencilState = &ds;
            ci.pColorBlendState = &cb;
            ci.pDynamicState = &dyn;
            ci.layout = rs->m_Layout;
            VkPipeline pipeline = VK_NULL_HANDLE;
            const VkResult result = vkCreateGraphicsPipelines( Vk(), m_PipelineCache, 1, &ci, nullptr, &pipeline );
            cleanup();
            OnPipelineCreated();
            if ( CheckResult( result, "vkCreateGraphicsPipelines" ) ) return E_FAIL;
            pso->m_Shared = PublishSharedPipeline( key, pipeline );
        }
        pso->m_Pipeline = pso->m_Shared->Pipeline;
        NameFromShaders( this, pso.Get(), ShaderNames::Describe( desc->VS.pShaderBytecode, desc->VS.BytecodeLength,
            desc->PS.pShaderBytecode, desc->PS.BytecodeLength ) );
        *outPso = pso.Detach();
        return S_OK;
    }

    HRESULT DeviceImpl::CreateComputePipelineState( const Rhi::ComputePipelineStateDesc* desc, Rhi::PipelineState** outPso ) {
        RootSignatureImpl* rs = static_cast<RootSignatureImpl*>( desc ? desc->pRootSignature : nullptr );
        if ( !rs || !outPso ) return E_INVALIDARG;
        SpirvInfo info;
        if ( !ParseSpirv( desc->CS.pShaderBytecode, desc->CS.BytecodeLength, info ) ) {
            Logging::Wrn( "Vulkan: a compute pipeline was handed a shader that is not SPIR-V." );
            return E_INVALIDARG;
        }
        uint32_t uboFallback = 0;
        const std::vector<uint32_t> words = CheckStage( desc->CS, *rs, VK_SHADER_STAGE_COMPUTE_BIT, uboFallback,
            GpuDebug::VkLowerLog() ? ShaderNames::Lookup( desc->CS.pShaderBytecode, desc->CS.BytecodeLength ) : std::string() );
        VkShaderModule module = CreateModule( this, { words.data(), words.size() * sizeof( uint32_t ) } );
        if ( !module ) return E_FAIL;
        VkComputePipelineCreateInfo ci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
        ci.stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = module;
        ci.stage.pName = info.Entry.c_str();
        ci.layout = rs->m_Layout;
        HeapPipelineInfo heap;
        if ( m_HeapMode ) {
            heap.Attach( *rs, &ci.stage, 1, ci );
            ci.layout = VK_NULL_HANDLE;
        }

        ComPtr<PipelineStateImpl> pso;
        pso.Attach( new PipelineStateImpl( this ) );
        pso->m_BindPoint = VK_PIPELINE_BIND_POINT_COMPUTE;
        pso->m_RootSig = rs;
        pso->m_UboFallback = uboFallback;
        const VkResult result = vkCreateComputePipelines( Vk(), m_PipelineCache, 1, &ci, nullptr, &pso->m_Pipeline );
        vkDestroyShaderModule( Vk(), module, nullptr );
        OnPipelineCreated();
        if ( CheckResult( result, "vkCreateComputePipelines" ) ) {
            pso->m_Pipeline = VK_NULL_HANDLE;
            return E_FAIL;
        }
        NameFromShaders( this, pso.Get(), ShaderNames::Lookup( desc->CS.pShaderBytecode, desc->CS.BytecodeLength ) );
        *outPso = pso.Detach();
        return S_OK;
    }

    CommandSignatureImpl::~CommandSignatureImpl() {
        DeviceImpl* device = m_Device;
        VkIndirectCommandsLayoutEXT layout = m_Generated;
        if ( layout ) device->DeferDestroy( [device, layout]() { vkDestroyIndirectCommandsLayoutEXT( device->Vk(), layout, nullptr ); } );
        if ( m_NeedsReplay ) device->m_ReplaySignatures.fetch_sub( 1, std::memory_order_relaxed );
    }

    VkMemoryRequirements PipelineStateImpl::PreprocessRequirements( VkIndirectCommandsLayoutEXT layout, uint32_t sequences ) {
        // Size classes of 1/8 octave: at most 12.5% over, a handful of queries per layout for the whole run.
        uint32_t cls = std::max( sequences, 16u );
        const uint32_t shift = static_cast<uint32_t>( std::bit_width( cls ) ) - 4;
        cls = ( ( cls + ( 1u << shift ) - 1 ) >> shift ) << shift;
        cls = std::max( sequences, std::min( cls, m_Device->VkCaps().DgcMaxSequenceCount ) );
        {
            std::lock_guard<std::mutex> lock( m_PreprocessMutex );
            for ( const PreprocessSize& p : m_PreprocessSizes )
                if ( p.Layout == layout && p.Sequences == cls ) return p.Req;
        }
        VkGeneratedCommandsPipelineInfoEXT info = { VK_STRUCTURE_TYPE_GENERATED_COMMANDS_PIPELINE_INFO_EXT };
        info.pipeline = m_Pipeline;
        VkGeneratedCommandsMemoryRequirementsInfoEXT req = { VK_STRUCTURE_TYPE_GENERATED_COMMANDS_MEMORY_REQUIREMENTS_INFO_EXT };
        req.pNext = &info;
        req.indirectCommandsLayout = layout;
        req.maxSequenceCount = cls;
        VkMemoryRequirements2 mem = { VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2 };
        vkGetGeneratedCommandsMemoryRequirementsEXT( m_Device->Vk(), &req, &mem );
        std::lock_guard<std::mutex> lock( m_PreprocessMutex );
        m_PreprocessSizes.push_back( { layout, cls, mem.memoryRequirements } );
        return mem.memoryRequirements;
    }

    namespace {
        /** Tokens for a signature of push-constant root constants followed by one draw; null if it has anything else. */
        VkIndirectCommandsLayoutEXT CreateGeneratedLayout( DeviceImpl* device, const CommandSignatureImpl& sig ) {
            const RootSignatureImpl* rs = sig.m_RootSig.Get();
            if ( !device->VkCaps().DeviceGeneratedCommands || !rs || sig.m_Args.empty() || sig.m_Stride > device->VkCaps().DgcMaxIndirectStride )
                return VK_NULL_HANDLE;
            const bool heap = device->HeapMode();   // push data tokens, no pipeline layout
            std::vector<VkIndirectCommandsLayoutTokenEXT> tokens;
            std::vector<VkIndirectCommandsPushConstantTokenEXT> pushes( sig.m_Args.size() );
            uint32_t offset = 0;
            for ( size_t i = 0; i < sig.m_Args.size(); ++i ) {
                const D3D12_INDIRECT_ARGUMENT_DESC& a = sig.m_Args[i];
                const bool last = i + 1 == sig.m_Args.size();
                VkIndirectCommandsLayoutTokenEXT t = { VK_STRUCTURE_TYPE_INDIRECT_COMMANDS_LAYOUT_TOKEN_EXT };
                t.offset = offset;
                if ( a.Type == D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT && !last ) {
                    const UINT param = a.Constant.RootParameterIndex;
                    if ( param >= rs->m_Params.size() || rs->m_Params[param].PushOffset == RootSignatureImpl::kNoPush ) return VK_NULL_HANDLE;
                    const RootSignatureImpl::Param& p = rs->m_Params[param];
                    if ( !heap && ( p.PushCmdStages & ~device->VkCaps().DgcShaderStages ) ) return VK_NULL_HANDLE;   // e.g. an ALL-visible block
                    pushes[i].updateRange = { heap ? VkShaderStageFlags( VK_SHADER_STAGE_ALL ) : p.PushCmdStages,   // push data: ALL (VUID-11333)
                        p.PushOffset + a.Constant.DestOffsetIn32BitValues * 4, a.Constant.Num32BitValuesToSet * 4 };
                    t.type = heap ? VK_INDIRECT_COMMANDS_TOKEN_TYPE_PUSH_DATA_EXT : VK_INDIRECT_COMMANDS_TOKEN_TYPE_PUSH_CONSTANT_EXT;
                    t.data.pPushConstant = &pushes[i];
                    offset += a.Constant.Num32BitValuesToSet * 4;
                } else if ( a.Type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED && last ) {
                    t.type = VK_INDIRECT_COMMANDS_TOKEN_TYPE_DRAW_INDEXED_EXT;
                } else if ( a.Type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW && last ) {
                    t.type = VK_INDIRECT_COMMANDS_TOKEN_TYPE_DRAW_EXT;
                } else {
                    return VK_NULL_HANDLE;   // vertex/index/root-descriptor arguments stay on the CPU replay
                }
                tokens.push_back( t );
            }
            VkIndirectCommandsLayoutCreateInfoEXT ci = { VK_STRUCTURE_TYPE_INDIRECT_COMMANDS_LAYOUT_CREATE_INFO_EXT };
            ci.shaderStages = device->VkCaps().DgcShaderStages;
            ci.indirectStride = sig.m_Stride;
            ci.pipelineLayout = heap ? VK_NULL_HANDLE : rs->m_Layout;
            ci.tokenCount = static_cast<uint32_t>( tokens.size() );
            ci.pTokens = tokens.data();
            VkIndirectCommandsLayoutEXT layout = VK_NULL_HANDLE;
            if ( device->CheckResult( vkCreateIndirectCommandsLayoutEXT( device->Vk(), &ci, nullptr, &layout ), "vkCreateIndirectCommandsLayoutEXT" ) )
                return VK_NULL_HANDLE;
            return layout;
        }
    }

    HRESULT DeviceImpl::CreateCommandSignature( const D3D12_COMMAND_SIGNATURE_DESC* desc, Rhi::RootSignature* rootSig,
        Rhi::CommandSignature** outSig ) {
        if ( !desc || !outSig ) return E_INVALIDARG;
        ComPtr<CommandSignatureImpl> sig;
        sig.Attach( new CommandSignatureImpl( this ) );
        sig->m_Stride = desc->ByteStride;
        sig->m_Args.assign( desc->pArgumentDescs, desc->pArgumentDescs + desc->NumArgumentDescs );
        sig->m_RootSig = static_cast<RootSignatureImpl*>( rootSig );
        for ( const D3D12_INDIRECT_ARGUMENT_DESC& a : sig->m_Args )
            if ( a.Type == D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT && a.Constant.RootParameterIndex < 32 )
                sig->m_ConstantParams |= 1u << a.Constant.RootParameterIndex;
        sig->m_Generated = CreateGeneratedLayout( this, *sig.Get() );
        sig->m_NeedsReplay = sig->m_Args.size() > 1 && !sig->m_Generated;
        if ( sig->m_NeedsReplay ) m_ReplaySignatures.fetch_add( 1, std::memory_order_relaxed );
        *outSig = sig.Detach();
        return S_OK;
    }
}
