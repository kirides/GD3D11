#pragma once
// What the Vulkan RHI reads from DXC's SPIR-V at pipeline creation: the push-constant block a shader declares
// (include/RootLayout_*.hlsli) and the uniform buffers it reads, to check them against the root signature. Read
// only: the RHI hands the module to Vulkan unchanged. Header-only and free of Vulkan and engine dependencies.
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace SpirvReflect {
    namespace detail {
        enum : uint32_t {
            OpName = 5, OpMemberName = 6, OpExtInst = 12, OpEntryPoint = 15, OpTypeInt = 21, OpTypeFloat = 22,
            OpTypeVector = 23, OpTypeMatrix = 24, OpTypeArray = 28, OpTypeStruct = 30, OpTypePointer = 32,
            OpConstant = 43, OpVariable = 59, OpLoad = 61, OpAccessChain = 65, OpInBoundsAccessChain = 66,
            OpPtrAccessChain = 67, OpInBoundsPtrAccessChain = 70, OpDecorate = 71, OpMemberDecorate = 72,
            OpCopyObject = 83,
        };
        enum : uint32_t { DecRowMajor = 4, DecArrayStride = 6, DecMatrixStride = 7, DecBinding = 33, DecDescriptorSet = 34, DecOffset = 35 };
        enum : uint32_t { StorageUniform = 2, StoragePushConstant = 9 };
        constexpr uint32_t kUnknownSize = 0xFFFFFFFFu;

        struct Module {
            struct Inst { size_t At; uint32_t Op; uint32_t Words; };
            std::vector<Inst> Insts;
            std::unordered_map<uint32_t, size_t> DefinedAt;                    // result id -> instruction index
            std::unordered_map<uint32_t, std::vector<uint32_t>> Types;         // type id -> operands after the id
            std::unordered_map<uint32_t, uint32_t> TypeOp;
            std::unordered_map<uint32_t, uint32_t> Constants;
            std::unordered_map<uint32_t, uint32_t> ArrayStride, SetOf, BindingOf;
            std::unordered_map<uint64_t, uint32_t> MemberOffset, MemberMatrixStride;
            std::unordered_set<uint64_t> MemberRowMajor;

            static uint64_t Key( uint32_t id, uint32_t member ) { return ( static_cast<uint64_t>( id ) << 32 ) | member; }

            /** Byte size of a value of `type` under its layout decorations; kUnknownSize if not derivable. */
            uint32_t SizeOf( uint32_t type, uint32_t matrixStride = 0, bool rowMajor = false, int depth = 0 ) const {
                if ( depth > 16 ) return kUnknownSize;
                auto op = TypeOp.find( type );
                auto ops = Types.find( type );
                if ( op == TypeOp.end() || ops == Types.end() ) return kUnknownSize;
                const std::vector<uint32_t>& o = ops->second;
                switch ( op->second ) {
                case OpTypeInt:
                case OpTypeFloat:
                    return o.empty() ? kUnknownSize : o[0] / 8;
                case OpTypeVector: {
                    const uint32_t c = o.size() >= 2 ? SizeOf( o[0], 0, false, depth + 1 ) : kUnknownSize;
                    return c == kUnknownSize ? c : c * o[1];
                }
                case OpTypeMatrix: {
                    if ( o.size() < 2 || !matrixStride ) return kUnknownSize;
                    auto col = Types.find( o[0] );
                    if ( col == Types.end() || col->second.size() < 2 ) return kUnknownSize;
                    const uint32_t scalar = SizeOf( col->second[0], 0, false, depth + 1 );
                    if ( scalar == kUnknownSize ) return kUnknownSize;
                    const uint32_t rows = col->second[1], cols = o[1];
                    return rowMajor ? ( rows - 1 ) * matrixStride + cols * scalar : ( cols - 1 ) * matrixStride + rows * scalar;
                }
                case OpTypeArray: {
                    auto len = o.size() >= 2 ? Constants.find( o[1] ) : Constants.end();
                    auto stride = ArrayStride.find( type );
                    if ( len == Constants.end() || stride == ArrayStride.end() || !len->second ) return kUnknownSize;
                    const uint32_t elem = SizeOf( o[0], matrixStride, rowMajor, depth + 1 );
                    return elem == kUnknownSize ? elem : ( len->second - 1 ) * stride->second + elem;
                }
                case OpTypeStruct: {
                    uint32_t size = 0;
                    for ( uint32_t m = 0; m < o.size(); ++m ) {
                        auto off = MemberOffset.find( Key( type, m ) );
                        if ( off == MemberOffset.end() ) return kUnknownSize;
                        auto ms = MemberMatrixStride.find( Key( type, m ) );
                        const uint32_t s = SizeOf( o[m], ms != MemberMatrixStride.end() ? ms->second : 0,
                            MemberRowMajor.count( Key( type, m ) ) != 0, depth + 1 );
                        if ( s == kUnknownSize ) return kUnknownSize;
                        size = std::max( size, off->second + s );
                    }
                    return size;
                }
                default:
                    return kUnknownSize;
                }
            }
        };

        inline bool Parse( const std::vector<uint32_t>& code, Module& m ) {
            if ( code.size() < 5 || code[0] != 0x07230203u ) return false;
            for ( size_t i = 5; i < code.size(); ) {
                const uint32_t wc = code[i] >> 16;
                if ( wc == 0 || i + wc > code.size() ) return false;
                const uint32_t op = code[i] & 0xFFFF;
                const uint32_t* w = &code[i];
                const size_t k = m.Insts.size();
                m.Insts.push_back( { i, op, wc } );
                switch ( op ) {
                case OpDecorate:
                    if ( wc >= 4 ) {
                        if ( w[2] == DecDescriptorSet ) m.SetOf[w[1]] = w[3];
                        else if ( w[2] == DecBinding ) m.BindingOf[w[1]] = w[3];
                        else if ( w[2] == DecArrayStride ) m.ArrayStride[w[1]] = w[3];
                    }
                    break;
                case OpMemberDecorate:
                    if ( wc >= 4 ) {
                        const uint64_t key = Module::Key( w[1], w[2] );
                        if ( w[3] == DecOffset && wc >= 5 ) m.MemberOffset[key] = w[4];
                        else if ( w[3] == DecMatrixStride && wc >= 5 ) m.MemberMatrixStride[key] = w[4];
                        else if ( w[3] == DecRowMajor ) m.MemberRowMajor.insert( key );
                    }
                    break;
                case OpTypeInt: case OpTypeFloat: case OpTypeVector: case OpTypeMatrix: case OpTypeArray: case OpTypeStruct:
                case OpTypePointer:
                    if ( wc >= 2 ) {
                        m.TypeOp[w[1]] = op;
                        m.Types[w[1]].assign( w + 2, w + wc );
                        m.DefinedAt[w[1]] = k;
                    }
                    break;
                case OpConstant:
                    if ( wc >= 4 ) m.Constants[w[2]] = w[3];
                    break;
                default:
                    break;
                }
                i += wc;
            }
            return true;
        }
    }

    /** A push-constant block the shader declares itself ([[vk::push_constant]], e.g. include/RootLayout_*.hlsli). */
    struct NativePushBlock {
        bool Present = false;
        uint32_t Begin = 0, End = 0;   // bytes its members span; End 0 if a member size is not derivable
        std::string TypeName;          // the block struct's OpName, e.g. "type.PushConstant.GdPush_World"
    };
    inline NativePushBlock FindNativePushBlock( const std::vector<uint32_t>& code ) {
        using namespace detail;
        NativePushBlock r;
        Module m;
        if ( !Parse( code, m ) ) return r;
        uint32_t block = 0;
        for ( const Module::Inst& in : m.Insts ) {
            const uint32_t* w = &code[in.At];
            if ( in.Op != OpVariable || in.Words < 4 || w[3] != StoragePushConstant ) continue;
            auto ptr = m.Types.find( w[1] );
            if ( ptr != m.Types.end() && ptr->second.size() >= 2 ) block = ptr->second[1];
            break;
        }
        auto members = m.Types.find( block );
        if ( !block || members == m.Types.end() || m.TypeOp[block] != OpTypeStruct ) return r;
        r.Present = true;
        r.Begin = UINT32_MAX;
        for ( uint32_t i = 0; i < members->second.size(); ++i ) {
            auto off = m.MemberOffset.find( Module::Key( block, i ) );
            auto ms = m.MemberMatrixStride.find( Module::Key( block, i ) );
            const uint32_t size = m.SizeOf( members->second[i], ms != m.MemberMatrixStride.end() ? ms->second : 0,
                m.MemberRowMajor.count( Module::Key( block, i ) ) != 0 );
            if ( off == m.MemberOffset.end() || size == kUnknownSize ) { r.End = 0; r.Begin = 0; break; }
            r.Begin = std::min( r.Begin, off->second );
            r.End = std::max( r.End, off->second + size );
        }
        if ( r.Begin == UINT32_MAX ) r.Begin = 0;
        for ( const Module::Inst& in : m.Insts ) {
            const uint32_t* w = &code[in.At];
            if ( in.Op != OpName || in.Words < 3 || w[1] != block ) continue;
            const char* s = reinterpret_cast<const char*>( w + 2 );
            r.TypeName.assign( s, strnlen( s, ( in.Words - 2 ) * 4 ) );
            break;
        }
        return r;
    }

    /** The bindings of the uniform buffers (set 0) the module reads: DXC drops the ones no entry point reads. */
    inline std::vector<uint32_t> UniformBindings( const std::vector<uint32_t>& code ) {
        using namespace detail;
        std::vector<uint32_t> out;
        Module m;
        if ( !Parse( code, m ) ) return out;
        for ( const Module::Inst& in : m.Insts ) {
            const uint32_t* w = &code[in.At];
            if ( in.Op != OpVariable || in.Words < 4 || w[3] != StorageUniform ) continue;
            auto set = m.SetOf.find( w[2] );
            auto bind = m.BindingOf.find( w[2] );
            if ( set != m.SetOf.end() && set->second == 0 && bind != m.BindingOf.end() ) out.push_back( bind->second );
        }
        return out;
    }
}
