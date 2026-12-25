#pragma once

namespace Rhi { class Device; }

/** DirectStorage 1.4 for .ZTX textures on the D3D12 backend: zstd frames (GACL-shuffled or not) go from the file
    straight into the texture, decoded on the GPU. dstorage.dll is loaded at runtime from System\GD3D11\DirectStorage;
    without it (or on any failure) TextureZstdLoader decodes on the CPU. */
namespace D3D12DirectStorage {
    /** Creates the queue and registers the loader with TextureZstdLoader. Logs the outcome once. */
    void Init( Rhi::Device* device );
    /** Unregisters (waits for loads in flight) and releases the queue. Before the device goes. */
    void Shutdown();
}
