#include "pch.h"
#include "D3D11GraphicsShader.h"
#include <d3dcompiler.h>

#include "D3D11_Helpers.h"

struct D3D11GraphicsShader::Reflection {
    gtl::flat_hash_map<StringID, int32_t> InputSemanticToIndex;
    gtl::flat_hash_map<StringID, std::pair<ConstantBufferSize, int32_t>> ConstantBuffersByName;
};

D3D11GraphicsShader::D3D11GraphicsShader() : m_Reflection( std::make_unique<Reflection>() ) {
    ConstantBuffers.fill( 0 );
    ConstantBufferIndexBySlot.fill( 255 );   // same "no buffer" marker reflection uses
}

D3D11GraphicsShader::~D3D11GraphicsShader() = default;

int32_t D3D11GraphicsShader::GetInputIndex( StringID name )
{
    auto kvp = m_Reflection->InputSemanticToIndex.find( name );
    if (kvp != m_Reflection->InputSemanticToIndex.end()) {
        return kvp->second;
    }
#ifdef DEBUG_D3D11
    // Logging::Err( "Tried to find input index for semantic '{}' but it was not found in the shader!", name );
#endif
    return -1;
}

HRESULT D3D11GraphicsShader::ReflectShaderResources( ID3DBlob* shaderBlob ) {
    Microsoft::WRL::ComPtr<ID3D11ShaderReflection> pReflection;
    HRESULT hr = D3DReflect(
        shaderBlob->GetBufferPointer(),
        shaderBlob->GetBufferSize(),
        IID_PPV_ARGS( &pReflection )
    );

    if ( SUCCEEDED( hr ) ) {
        D3D11_SHADER_DESC shaderDesc;
        pReflection->GetDesc( &shaderDesc );

        OnReflectShader(shaderBlob, pReflection.Get(), shaderDesc);
    }
    return hr;
}

void D3D11GraphicsShader::OnReflectShader(ID3DBlob* blob, ID3D11ShaderReflection* pReflection, const D3D11_SHADER_DESC& shaderDesc)
{
    for (size_t i = 0; i< ConstantBuffers.size(); ++i) {
        ConstantBuffers[i] = 0;
    }
    ConstantBufferIndexBySlot.fill(255);
    m_Reflection->ConstantBuffersByName.clear();
    m_Reflection->ConstantBuffersByName.reserve(shaderDesc.ConstantBuffers);

    // Loop through every resource bound to this shader
    size_t cbIndex = 0;
    for ( UINT i = 0; i < shaderDesc.BoundResources; ++i ) {
        D3D11_SHADER_INPUT_BIND_DESC resourceDesc;
        if ( SUCCEEDED( pReflection->GetResourceBindingDesc( i, &resourceDesc ) ) ) {
            OnReflectShaderResource(pReflection, shaderDesc, resourceDesc);
        }
        
        if ( resourceDesc.Type == D3D_SHADER_INPUT_TYPE::D3D_SIT_CBUFFER ) {
            auto pCB = pReflection->GetConstantBufferByName( resourceDesc.Name );

            if ( cbIndex >= ConstantBuffers.size() || resourceDesc.BindPoint >= ConstantBufferIndexBySlot.size() ) {
                Logging::Err( "Shader constant buffer '{}' (b{}) exceeds the reflection table ({} CBs max)",
                    resourceDesc.Name, resourceDesc.BindPoint, MAX_SHADER_CB );
                continue;
            }

            D3D11_SHADER_BUFFER_DESC cbDesc;
            if ( SUCCEEDED( pCB->GetDesc( &cbDesc ) ) ) {
                // cbDesc.Size is the total byte size of the buffer, padded to always be a multiple of 16
                UINT paddedSize = ((cbDesc.Size * resourceDesc.BindCount) + 15) & ~15;

                // Ignore the bind-point here, due to global-per-frame CBs
                ConstantBuffers[cbIndex] = paddedSize;
                m_Reflection->ConstantBuffersByName[StringID::make(resourceDesc.Name)] = {ConstantBuffers[cbIndex], resourceDesc.BindPoint};
                ConstantBufferIndexBySlot[resourceDesc.BindPoint] = static_cast<byte>(cbIndex);
                ++cbIndex;
            }
        }
    }    
}

void D3D11GraphicsShader::OnReflectShaderResource(
    ID3D11ShaderReflection* pReflection,
    const D3D11_SHADER_DESC& shaderDesc, 
    const D3D11_SHADER_INPUT_BIND_DESC& resourceDesc)
{
    m_Reflection->InputSemanticToIndex[StringID::make(resourceDesc.Name)] = resourceDesc.BindPoint;
}
