// Runs SpirvPatch::LowerUniformsToPushConstant (D3D11Engine/VulkanEngine/VulkanSpirvPatch.h) on one module, so
// tools/check_push_constants.py can spirv-val the result.
// Build (x86 or x64 Developer prompt):  cl /nologo /EHsc /O2 /std:c++17 spirv_push_test.cpp
// Usage: spirv_push_test in.spv out.spv binding offset rangeSize [binding offset rangeSize ...]
//   -> exit 0 lowered, 1 none present, 2 one unsupported, 3 error
#include "../../D3D11Engine/VulkanEngine/VulkanSpirvPatch.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>

int main( int argc, char** argv ) {
    if ( argc < 6 || ( argc - 3 ) % 3 ) {
        std::fprintf( stderr, "usage: %s in.spv out.spv binding offset rangeSize [binding offset rangeSize ...]\n", argv[0] );
        return 3;
    }
    std::ifstream in( argv[1], std::ios::binary );
    std::vector<char> bytes( ( std::istreambuf_iterator<char>( in ) ), std::istreambuf_iterator<char>() );
    if ( bytes.empty() || bytes.size() % 4 ) return 3;
    std::vector<uint32_t> code( bytes.size() / 4 );
    std::memcpy( code.data(), bytes.data(), bytes.size() );

    std::vector<SpirvPatch::PushBlock> blocks;
    for ( int i = 3; i + 2 < argc; i += 3 )
        blocks.push_back( { static_cast<uint32_t>( std::atoi( argv[i] ) ), static_cast<uint32_t>( std::atoi( argv[i + 1] ) ),
            static_cast<uint32_t>( std::atoi( argv[i + 2] ) ) } );
    const char* why = "";
    const auto results = SpirvPatch::LowerUniformsToPushConstant( code, blocks, &why );
    bool lowered = false;
    for ( size_t i = 0; i < results.size(); ++i ) {
        if ( results[i] == SpirvPatch::LowerResult::Unsupported ) {
            std::printf( "b%u: %s\n", blocks[i].Binding, why );
            return 2;
        }
        lowered |= results[i] == SpirvPatch::LowerResult::Lowered;
    }
    if ( !lowered ) return 1;
    std::ofstream out( argv[2], std::ios::binary );
    out.write( reinterpret_cast<const char*>( code.data() ), code.size() * 4 );
    return out ? 0 : 3;
}
