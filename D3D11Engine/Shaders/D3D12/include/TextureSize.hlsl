#ifndef D3D12_TEXTURESIZE_HLSL
#define D3D12_TEXTURESIZE_HLSL
// Mip 0 size of a texture by SRV slot: StructuredBuffer<uint> (PackSize) behind kTextureSizeSlot, written with the
// texture's SRV (D3D12GraphicsEngine::SetTextureSize). Use it instead of GetDimensions for slots that vary per lane:
// AMD's Vulkan driver can return the first lane's size for the whole wave there.
// https://github.com/GPUOpen-Drivers/AMD-Gfx-Drivers/issues/118
#include "../../include/PackedSize.h"

static const uint kTextureSizeSlot = 65528;   // D3D12GraphicsEngine::kTextureSizeSlot

/** At least 1x1; a texture created during this frame reads 1x1 until the next one. */
uint2 TextureSize( uint slot )
{
    StructuredBuffer<uint> sizes = GD_HEAP( kTextureSizeSlot );
    return max( UnpackSize( sizes[slot] ), 1u );
}

#endif
