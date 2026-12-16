#include "D3D11VertexBuffer.h"

#include "pch.h"
#include "D3D11GraphicsEngineBase.h"
#include "Engine.h"
#include <meshoptimizer/src/meshoptimizer.h>
#include "MeshLodBuilder.h"
#include "MeshShadowIndexBuilder.h"
#include <limits>
#include <vector>
#include "D3D11_Helpers.h"

namespace {
    constexpr float kOverdrawThreshold = 1.05f;
    constexpr int kNormalQuantizationBits = 10;

    /** meshoptimizer indexes its per-vertex scratch arrays (buildTriangleAdjacency's counts[], the vertex
        cache timestamps, the remap table) by the raw index, and its bounds asserts are compiled out here
        because NDEBUG is defined in every config. An out-of-range index therefore corrupts the heap deep
        inside the library instead of failing. One linear pass at the entry point turns that into a log
        line and an unoptimized - but correct - buffer. */
    bool IndicesWithinRange( const VERTEX_INDEX* indices, size_t count, unsigned int numVertices ) {
        for ( size_t i = 0; i < count; ++i ) {
            if ( static_cast<unsigned int>(indices[i]) >= numVertices ) {
                return false;
            }
        }
        return true;
    }

    void ConvertIndicesToUInt32( const VERTEX_INDEX* src, size_t count, std::vector<unsigned int>& dst ) {
        dst.resize( count );
        for ( size_t i = 0; i < count; ++i ) {
            dst[i] = src[i];
        }
    }

    bool ConvertIndicesToVertexIndex( const std::vector<unsigned int>& src, VERTEX_INDEX* dst, size_t dstCount ) {
        const unsigned int maxVertexIndex = static_cast<unsigned int>(std::numeric_limits<VERTEX_INDEX>::max());
        if ( src.size() > dstCount ) {
            return false;
        }

        for ( size_t i = 0; i < src.size(); ++i ) {
            if ( src[i] > maxVertexIndex ) {
                return false;
            }

            dst[i] = static_cast<VERTEX_INDEX>(src[i]);
        }

        return true;
    }

    float DequantizeSnorm( int v, int bits ) {
        const int maxValue = (1 << (bits - 1)) - 1;
        if ( v > maxValue ) {
            v = maxValue;
        } else if ( v < -maxValue ) {
            v = -maxValue;
        }

        return static_cast<float>(v) / static_cast<float>(maxValue);
    }

    void BuildQuantizedVertexKeyBuffer( const byte* srcVertices, unsigned int numVertices, unsigned int stride, std::vector<byte>& outKeyBuffer ) {
        const size_t totalBytes = static_cast<size_t>(numVertices) * stride;
        outKeyBuffer.assign( srcVertices, srcVertices + totalBytes );

        // Quantize attributes in the key stream to collapse tiny floating-point drift during reindexing.
        if ( stride != sizeof( ExVertexStruct ) ) {
            return;
        }

        ExVertexStruct* keyVertices = reinterpret_cast<ExVertexStruct*>(outKeyBuffer.data());
        for ( unsigned int i = 0; i < numVertices; ++i ) {
            ExVertexStruct& v = keyVertices[i];

            v.Normal.x = DequantizeSnorm( meshopt_quantizeSnorm( v.Normal.x, kNormalQuantizationBits ), kNormalQuantizationBits );
            v.Normal.y = DequantizeSnorm( meshopt_quantizeSnorm( v.Normal.y, kNormalQuantizationBits ), kNormalQuantizationBits );
            v.Normal.z = DequantizeSnorm( meshopt_quantizeSnorm( v.Normal.z, kNormalQuantizationBits ), kNormalQuantizationBits );

            v.TexCoord.x = meshopt_dequantizeHalf( meshopt_quantizeHalf( v.TexCoord.x ) );
            v.TexCoord.y = meshopt_dequantizeHalf( meshopt_quantizeHalf( v.TexCoord.y ) );
            v.TexCoord2.x = meshopt_dequantizeHalf( meshopt_quantizeHalf( v.TexCoord2.x ) );
            v.TexCoord2.y = meshopt_dequantizeHalf( meshopt_quantizeHalf( v.TexCoord2.y ) );
        }
    }
}

D3D11VertexBuffer::D3D11VertexBuffer()
    : SizeInBytes( 0 )
{
}

D3D11VertexBuffer::~D3D11VertexBuffer()
{
    if ( auto buf = GetVertexBuffer().Get() ) {
        TracyFreeN( buf, "VertexBuffer" );
    }
}

/** Creates the vertexbuffer with the given arguments */
XRESULT D3D11VertexBuffer::Init( void* initData, unsigned int sizeInBytes, EBindFlags EBindFlags, EUsageFlags usage, ECPUAccessFlags cpuAccess, const std::string& fileName, unsigned int structuredByteSize ) {
    HRESULT hr;
    D3D11GraphicsEngineBase* engine = reinterpret_cast<D3D11GraphicsEngineBase*>(Engine::GraphicsEngine);

    if ( sizeInBytes == 0 ) {
        Logging::Err( "VertexBuffer size can't be 0!" );
    }

    SizeInBytes = sizeInBytes;

    // Create our own vertexbuffer
    D3D11_BUFFER_DESC bufferDesc;
    bufferDesc.ByteWidth = sizeInBytes;
    // Translate the backend-neutral Gfx* flags into D3D11 enum/flag values.
    D3D11_USAGE d3dUsage = D3D11_USAGE_DEFAULT;
    switch ( usage ) {
        case U_DYNAMIC:   d3dUsage = D3D11_USAGE_DYNAMIC; break;
        case U_IMMUTABLE: d3dUsage = D3D11_USAGE_IMMUTABLE; break;
        case U_DEFAULT:
        default:          d3dUsage = D3D11_USAGE_DEFAULT; break;
    }

    UINT d3dBind = 0;
    if ( EBindFlags & B_VERTEXBUFFER )     d3dBind |= D3D11_BIND_VERTEX_BUFFER;
    if ( EBindFlags & B_INDEXBUFFER )      d3dBind |= D3D11_BIND_INDEX_BUFFER;
    if ( EBindFlags & B_STREAM_OUT )       d3dBind |= D3D11_BIND_STREAM_OUTPUT;
    if ( EBindFlags & B_SHADER_RESOURCE )  d3dBind |= D3D11_BIND_SHADER_RESOURCE;
    if ( EBindFlags & B_UNORDERED_ACCESS ) d3dBind |= D3D11_BIND_UNORDERED_ACCESS;

    UINT d3dCpu = 0;
    if ( cpuAccess & CA_WRITE ) d3dCpu |= D3D11_CPU_ACCESS_WRITE;
    if ( cpuAccess & CA_READ )  d3dCpu |= D3D11_CPU_ACCESS_READ;

    bufferDesc.Usage = d3dUsage;
    bufferDesc.BindFlags = d3dBind;
    bufferDesc.CPUAccessFlags = d3dCpu;
    bufferDesc.MiscFlags = 0;
    bufferDesc.StructureByteStride = structuredByteSize;

    // Check for structured buffer
    if ( (EBindFlags & EBindFlags::B_SHADER_RESOURCE) != 0 ) {
        bufferDesc.MiscFlags |= D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    }

    // Check for unordered access
    if ( (EBindFlags & EBindFlags::B_UNORDERED_ACCESS) != 0 ) {
        bufferDesc.MiscFlags |= D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    }

    // In case we dont have data, allocate some to satisfy D3D11
    char* data = nullptr;
    if ( !initData ) {
        data = new char[bufferDesc.ByteWidth];
        memset( data, 0, bufferDesc.ByteWidth );

        initData = data;
    }

    D3D11_SUBRESOURCE_DATA InitData;
    InitData.pSysMem = initData;
    InitData.SysMemPitch = 0;
    InitData.SysMemSlicePitch = 0;

    if ( VertexBuffer.Get() ) {
        TracyFree( VertexBuffer.Get() );
    }

    LE( engine->GetDevice()->CreateBuffer( &bufferDesc, &InitData, VertexBuffer.ReleaseAndGetAddressOf() ) );
    if ( !VertexBuffer.Get() ) {
        delete[] data;
        return XR_SUCCESS;
    }
    TracyAllocN( VertexBuffer.Get(), SizeInBytes, "VertexBuffer" );

    // Check for structured buffer again to create the SRV
    if ( (EBindFlags & EBindFlags::B_SHADER_RESOURCE) != 0 && structuredByteSize > 0 ) {
        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
        srvDesc.Format = DXGI_FORMAT_UNKNOWN;
        srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        srvDesc.Buffer.ElementWidth = sizeInBytes / structuredByteSize;

        engine->GetDevice()->CreateShaderResourceView( VertexBuffer.Get(), &srvDesc, ShaderResourceView.ReleaseAndGetAddressOf() );
        SetDebugName( ShaderResourceView.Get(), fileName+"_SRV");
    }

    // Check for unordered access again to create the UAV
    if ( (EBindFlags & EBindFlags::B_UNORDERED_ACCESS) != 0 && structuredByteSize > 0 ) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
        uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
        uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        uavDesc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        uavDesc.Buffer.FirstElement = 0;
        uavDesc.Buffer.NumElements = sizeInBytes / sizeof( uint32_t );   // RAW views count 32-bit elements, not structs

        engine->GetDevice()->CreateUnorderedAccessView( VertexBuffer.Get(), &uavDesc, UnorderedAccessView.ReleaseAndGetAddressOf() );
        SetDebugName( UnorderedAccessView.Get(), fileName + "_UAV" );
    }

    SetDebugName( VertexBuffer.Get(), fileName );

    delete[] data;

    return XR_SUCCESS;
}

/** Updates the vertexbuffer with the given data */
XRESULT D3D11VertexBuffer::UpdateBuffer( void* data, UINT size ) {
    if ( SizeInBytes < size ) {
        size = SizeInBytes;
    }

    void* mappedData;
    UINT bsize;

    if ( XR_SUCCESS == Map( EMapFlags::M_WRITE_DISCARD, &mappedData, &bsize ) ) {
        if ( mappedData ) {
            if ( size ) {
                size = std::min(size, bsize);
            }
            if ( size < bsize ) {
                ZeroMemory( mappedData, SizeInBytes );
            }
            // Copy data
            if ( data ) {
                memcpy( mappedData, data, size );
            }
        }

        return Unmap();
    }

    return XR_FAILED;
}

/** Maps the buffer */
XRESULT D3D11VertexBuffer::Map( int flags, void** dataPtr, UINT* size ) {
    // Translate the backend-neutral EMapFlags value into a D3D11_MAP type.
    D3D11_MAP d3dMap;
    switch ( flags ) {
        case M_READ:               d3dMap = D3D11_MAP_READ; break;
        case M_WRITE:              d3dMap = D3D11_MAP_WRITE; break;
        case M_READ_WRITE:         d3dMap = D3D11_MAP_READ_WRITE; break;
        case M_WRITE_NO_OVERWRITE: d3dMap = D3D11_MAP_WRITE_NO_OVERWRITE; break;
        case M_WRITE_DISCARD:
        default:                   d3dMap = D3D11_MAP_WRITE_DISCARD; break;
    }

    D3D11_MAPPED_SUBRESOURCE res;
    if ( FAILED( reinterpret_cast<D3D11GraphicsEngineBase*>(Engine::GraphicsEngine)->GetContext()->Map( VertexBuffer.Get(), 0, d3dMap, 0, &res ) ) ) {
        return XR_FAILED;
    }

    *dataPtr = res.pData;
    *size = SizeInBytes;

    return XR_SUCCESS;
}

/** Unmaps the buffer */
XRESULT D3D11VertexBuffer::Unmap() {
    reinterpret_cast<D3D11GraphicsEngineBase*>(Engine::GraphicsEngine)->GetContext()->Unmap( VertexBuffer.Get(), 0 );
    return XR_SUCCESS;
}

/** Returns the D3D11-Buffer object */
Microsoft::WRL::ComPtr <ID3D11Buffer>& D3D11VertexBuffer::GetVertexBuffer() {
    return VertexBuffer;
}

/** Optimizes the given set of vertices */
XRESULT D3D11VertexBuffer::OptimizeVertices( VERTEX_INDEX* indices, byte* vertices, unsigned int numIndices, unsigned int numVertices, unsigned int stride, std::vector<VERTEX_INDEX>* outShadowIndices, std::vector<VERTEX_INDEX>* inOutLodIndices ) {
    if ( !indices || !vertices || numIndices == 0 || numVertices == 0 || stride == 0 ) {
        if ( outShadowIndices ) {
            outShadowIndices->clear();
        }
        if ( inOutLodIndices ) {
            inOutLodIndices->clear();
        }
        return XR_SUCCESS;
    }

    // meshoptimizer supports per-vertex element sizes up to 256 bytes.
    if ( stride > 256 ) {
        if ( outShadowIndices ) {
            outShadowIndices->clear();
        }
        if ( inOutLodIndices ) {
            inOutLodIndices->clear();
        }
        return XR_SUCCESS;
    }

    const unsigned int maxVertexIndex = static_cast<unsigned int>(std::numeric_limits<VERTEX_INDEX>::max());
    if ( numVertices > maxVertexIndex + 1 ) {
        Logging::Err( "OptimizeVertices: numVertices exceeds VERTEX_INDEX range" );
        return XR_FAILED;
    }

    if ( !IndicesWithinRange( indices, numIndices, numVertices ) ) {
        Logging::Err( "OptimizeVertices: index out of range (numVertices={}) - skipping", numVertices );
        if ( outShadowIndices ) {
            outShadowIndices->clear();
        }
        if ( inOutLodIndices ) {
            inOutLodIndices->clear();
        }
        return XR_FAILED;
    }

    ZoneScoped;

    std::vector<unsigned int> indexData;
    ConvertIndicesToUInt32( indices, numIndices, indexData );

    std::vector<unsigned int> remap( numVertices );
    const size_t fetchedVertexCount = meshopt_optimizeVertexFetchRemap( remap.data(), indexData.data(), numIndices, numVertices );

    std::vector<unsigned int> remappedIndices( numIndices );
    meshopt_remapIndexBuffer( remappedIndices.data(), indexData.data(), numIndices, remap.data() );

    std::vector<byte> remappedVertices( static_cast<size_t>(numVertices) * stride );
    memcpy( remappedVertices.data(), vertices, remappedVertices.size() );
    meshopt_remapVertexBuffer( remappedVertices.data(), vertices, numVertices, stride, remap.data() );

    // Left empty when welding changed nothing - see MeshShadowIndexBuilder.h. Shared with D3D12 rather
    // than duplicated here, so the drop rule cannot apply to only one backend.
    if ( outShadowIndices ) {
        if ( !MeshShadow::BuildShadowIndices( *outShadowIndices, remappedIndices, remappedVertices,
            fetchedVertexCount, stride, ConvertIndicesToVertexIndex ) ) {
            return XR_FAILED;
        }
    }

    // Pure OUTPUT now: the simplifier builds the level itself, so a visual no longer needs .MRM LOD data.
    if ( inOutLodIndices ) {
        MeshLod::BuildSimplifiedIndices( *inOutLodIndices, remappedIndices, remappedVertices,
            fetchedVertexCount, stride, ConvertIndicesToVertexIndex );
    }

    if ( !ConvertIndicesToVertexIndex( remappedIndices, indices, numIndices ) ) {
        Logging::Err( "OptimizeVertices: remapped index exceeds VERTEX_INDEX range" );
        if ( outShadowIndices ) {
            outShadowIndices->clear();
        }
        if ( inOutLodIndices ) {
            inOutLodIndices->clear();
        }
        return XR_FAILED;
    }

    memcpy( vertices, remappedVertices.data(), remappedVertices.size() );

    return XR_SUCCESS;
}

/** Optimizes the given set of vertices */
XRESULT D3D11VertexBuffer::OptimizeFaces( VERTEX_INDEX* indices, byte* vertices, unsigned int numIndices, unsigned int numVertices, unsigned int stride ) {
    if ( !indices || !vertices || numIndices < 3 || numVertices == 0 || (numIndices % 3) != 0 || stride == 0 ) {
        return XR_SUCCESS;
    }

    if ( stride > 256 ) {
        return XR_SUCCESS;
    }

    const unsigned int maxVertexIndex = static_cast<unsigned int>(std::numeric_limits<VERTEX_INDEX>::max());
    if ( numVertices > maxVertexIndex + 1 ) {
        Logging::Err( "OptimizeFaces: numVertices exceeds VERTEX_INDEX range" );
        return XR_FAILED;
    }

    if ( !IndicesWithinRange( indices, numIndices, numVertices ) ) {
        Logging::Err( "OptimizeFaces: index out of range (numVertices={}) - skipping", numVertices );
        return XR_FAILED;
    }

    ZoneScoped;

    std::vector<unsigned int> indexData;
    ConvertIndicesToUInt32( indices, numIndices, indexData );

    // Step 1: Indexing/reindexing with a quantized key stream to reduce float drift duplicates.
    std::vector<byte> remapKeyVertices;
    BuildQuantizedVertexKeyBuffer( vertices, numVertices, stride, remapKeyVertices );

    std::vector<unsigned int> remap( numVertices );
    const size_t indexedVertexCount = meshopt_generateVertexRemap( remap.data(),
        indexData.data(),
        numIndices,
        remapKeyVertices.data(),
        numVertices,
        stride );
    if ( indexedVertexCount == 0 ) {
        return XR_FAILED;
    }

    std::vector<unsigned int> reindexedIndices( numIndices );
    meshopt_remapIndexBuffer( reindexedIndices.data(), indexData.data(), numIndices, remap.data() );

    std::vector<byte> reindexedVertices( static_cast<size_t>(numVertices) * stride );
    memcpy( reindexedVertices.data(), vertices, reindexedVertices.size() );
    meshopt_remapVertexBuffer( reindexedVertices.data(), vertices, numVertices, stride, remap.data() );

    memcpy( vertices, reindexedVertices.data(), reindexedVertices.size() );
    indexData.swap( reindexedIndices );

    // Step 2: Vertex cache optimization.
    meshopt_optimizeVertexCache( indexData.data(), indexData.data(), numIndices, indexedVertexCount );

    // Step 3 (optional): Overdraw optimization.
    if ( stride >= sizeof( float ) * 3 ) {
        meshopt_optimizeOverdraw( indexData.data(),
            indexData.data(),
            numIndices,
            reinterpret_cast<const float*>(vertices),
            indexedVertexCount,
            stride,
            kOverdrawThreshold );
    }

    if ( !ConvertIndicesToVertexIndex( indexData, indices, numIndices ) ) {
        Logging::Err( "OptimizeFaces: remapped index exceeds VERTEX_INDEX range" );
        return XR_FAILED;
    }

    return XR_SUCCESS;
}

/** Returns the size in bytes of this buffer */
unsigned int D3D11VertexBuffer::GetSizeInBytes() const {
    return SizeInBytes;
}

/** Returns the SRV of this buffer, if it represents a structured buffer */
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& D3D11VertexBuffer::GetShaderResourceView() {
    return ShaderResourceView;
}
