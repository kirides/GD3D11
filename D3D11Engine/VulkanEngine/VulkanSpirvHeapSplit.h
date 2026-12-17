#pragma once
// The typed bindless heap for GPUs without VK_EXT_mutable_descriptor_type (GTX 10xx and older, or -VKNOMUTABLE).
//
// DXC's -fvk-bind-resource-heap 0 1 gives every ResourceDescriptorHeap[] variable set 1, binding 0: one aliased array
// that only a mutable descriptor binding can back. Without mutable descriptors the heap set has one array per
// descriptor type, every array indexed with the D3D12 heap index, and the RHI moves each heap variable to the binding of
// its type before vkCreateShaderModule. Only Binding decorations change (same word count), so the shader cache and
// the SPIR-V the reflection reads stay as DXC wrote them. Header-only, free of Vulkan and engine dependencies.
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace SpirvHeapSplit {
    /** Bindings of the typed heap set (set 1). Sampled images keep binding 0, so most variables need no patch. */
    enum Binding : uint32_t { SampledImages = 0, StorageImages = 1, StorageBuffers = 2, UniformBuffers = 3, Count = 4 };

    struct Result {
        bool Changed = false;
        uint32_t Unsupported = 0;   // heap variables of a type the typed heap has no array for (texel buffers, samplers)
    };

    /** Rewrites, in place, the Binding of every set-`heapSet`/binding-0 variable to its descriptor type's binding.
        `available` has bit N set for each binding N of the layout; a variable whose binding is missing counts as
        Unsupported (GD_HEAP_CB keeps ConstantBuffer<T> out of the heap where there is no uniform-buffer array). */
    inline Result Patch( uint32_t* code, size_t count, uint32_t available, uint32_t heapSet = 1 ) {
        enum : uint32_t {
            OpTypeImage = 25, OpTypeArray = 28, OpTypeRuntimeArray = 29, OpTypeStruct = 30, OpTypePointer = 32,
            OpVariable = 59, OpDecorate = 71,
        };
        enum : uint32_t { DecBlock = 2, DecBufferBlock = 3, DecBinding = 33, DecDescriptorSet = 34 };
        enum : uint32_t { StorageUniformConstant = 0, StorageUniform = 2, StorageStorageBuffer = 12 };
        enum : uint32_t { DimBuffer = 5 };

        Result r;
        if ( count < 5 || code[0] != 0x07230203u ) return r;

        std::unordered_map<uint32_t, uint32_t> setOf, typeOp, pointee, ptrClass, elemOf;
        std::unordered_map<uint32_t, size_t> bindingAt, imageAt, varType;
        std::unordered_map<uint32_t, bool> bufferBlock;
        for ( size_t i = 5; i < count; ) {
            const uint32_t wc = code[i] >> 16;
            const uint32_t op = code[i] & 0xFFFF;
            if ( wc == 0 || i + wc > count ) return r;
            const uint32_t* w = &code[i];
            switch ( op ) {
            case OpDecorate:
                if ( wc >= 4 && w[2] == DecDescriptorSet ) setOf[w[1]] = w[3];
                else if ( wc >= 4 && w[2] == DecBinding ) bindingAt[w[1]] = i + 3;
                else if ( wc >= 3 && w[2] == DecBufferBlock ) bufferBlock[w[1]] = true;
                break;
            case OpTypeImage:
                if ( wc >= 9 ) { typeOp[w[1]] = op; imageAt[w[1]] = i; }
                break;
            case OpTypeArray: case OpTypeRuntimeArray:
                if ( wc >= 3 ) { typeOp[w[1]] = op; elemOf[w[1]] = w[2]; }
                break;
            case OpTypeStruct:
                if ( wc >= 2 ) typeOp[w[1]] = op;
                break;
            case OpTypePointer:
                if ( wc >= 4 ) { typeOp[w[1]] = op; ptrClass[w[1]] = w[2]; pointee[w[1]] = w[3]; }
                break;
            case OpVariable:
                if ( wc >= 4 ) varType[w[2]] = w[1];
                break;
            default:
                break;
            }
            i += wc;
        }

        for ( const auto& [var, ptrType] : varType ) {
            auto set = setOf.find( var );
            auto bind = bindingAt.find( var );
            if ( set == setOf.end() || set->second != heapSet || bind == bindingAt.end() || code[bind->second] != 0 ) continue;
            auto cls = ptrClass.find( static_cast<uint32_t>( ptrType ) );
            auto target = pointee.find( static_cast<uint32_t>( ptrType ) );
            if ( cls == ptrClass.end() || target == pointee.end() ) { ++r.Unsupported; continue; }
            uint32_t type = target->second;
            if ( auto e = elemOf.find( type ); e != elemOf.end() ) type = e->second;   // the heap is an array
            uint32_t binding = UINT32_MAX;
            if ( cls->second == StorageStorageBuffer ) {
                binding = StorageBuffers;
            } else if ( cls->second == StorageUniform ) {
                binding = bufferBlock.count( type ) ? StorageBuffers : UniformBuffers;
            } else if ( cls->second == StorageUniformConstant ) {
                auto image = imageAt.find( type );
                if ( image != imageAt.end() ) {
                    const uint32_t* t = &code[image->second];
                    const uint32_t dim = t[3], sampled = t[7];
                    if ( dim != DimBuffer ) binding = sampled == 2 ? StorageImages : SampledImages;
                }
            }
            if ( binding == UINT32_MAX || !( available & ( 1u << binding ) ) ) { ++r.Unsupported; continue; }
            if ( binding != SampledImages ) {
                code[bind->second] = binding;
                r.Changed = true;
            }
        }
        return r;
    }

    inline Result Patch( std::vector<uint32_t>& code, uint32_t available, uint32_t heapSet = 1 ) {
        return Patch( code.data(), code.size(), available, heapSet );
    }
}
