#pragma once
#include <DirectXMath.h>
#include <memory>
#include <span>
#include <vector>

class GfxTexture;
class zCMaterial;
struct MeshInfo;
struct SkeletalMeshInfo;

/** Inventory item previews recorded into UIRenderer2D instead of ZenGin's per-slot pseudo-world render. */
namespace InventoryRenderer {
    /** This game build has the addresses the native path needs. */
    bool IsSupported();

    /** RenderItem mode is selected and the backend can draw it. */
    bool IsActive();

    /** oCItem::RenderItem( zCWorld*, zCViewBase*, float ) replacement. False = not handled, call the original. */
    bool RenderItem( void* item, void* viewItem, float addon );

    /** The diffuse texture of an item drawn into a slot of `slotPixels`, only as large as that needs (D3D12/Vulkan).
        meshes: what the material draws; bones: the item's current pose. Null while it loads. Main thread. */
    GfxTexture* ItemTexture( zCMaterial* material, const std::vector<std::unique_ptr<MeshInfo>>& meshes, float slotPixels );
    GfxTexture* ItemTexture( zCMaterial* material, const std::vector<std::unique_ptr<SkeletalMeshInfo>>& meshes,
        std::span<const DirectX::XMFLOAT4X4> bones, float slotPixels );
}
