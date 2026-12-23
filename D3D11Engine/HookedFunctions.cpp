#include "WaterSwim.h"
#include "SnowTracks.h"
#include "pch.h"
#include "HookedFunctions.h"

#include "zCBspTree.h"
#include "zCPolygon.h"
#include "zCLightmap.h"
#include "CompiledLightmaps.h"
#include "zFILE_VDFS.h"
#include "zCPathSearch.h"
#include "zCWorld.h"
#include "oCGame.h"
#include "zCMaterial.h"
#include "zFILE.h"
#include "zCOption.h"
#include "zCRndD3D.h"
#include "zCParticleFX.h"
#include "zCView.h"
#include "CGameManager.h"
#include "zCVisual.h"
#include "zCTimer.h"
#include "zCModel.h"
#include "oCSpawnManager.h"
#include "zCVob.h"
#include "zCTexture.h"
#include "zCThread.h"
#include "zCResourceManager.h"
#include "zCQuadMark.h"
#include "zCFlash.h"
#include "oCNPC.h"
#include "zCSkyController_Outdoor.h"
#include "zCInput_Win32.h"
#include "oCItem.h"

#include "zQuat.h"
#include "zMat4.h"

#if _MSC_VER >= 1300
#include <TlHelp32.h>
#endif

#include "StackWalker.h"
#include "zSndMss.h"

zTResourceCacheState ResourceManagerCacheIn( zCTexture* texture, float priority ) {
    return zCResourceManager::GetResourceManager()->CacheIn( texture, priority );
}

bool CreatingThumbnail = false;

/** zCMesh::LoadMSH at a lightmap chunk (its zCFileBIN in ebx): reads it our way, then skips it like ZenGin skips
    unknown chunks. */
static void __fastcall OnLightmapChunk( zFILE_VDFS** fileBin ) {
    CompiledLightmaps::OnMeshChunk( fileBin[3] );
}

static __declspec(naked) void LightmapChunk_Trampoline() {
    __asm {
        pushad
        mov ecx, ebx
        call OnLightmapChunk
        popad
#ifdef BUILD_GOTHIC_1_08k
        push 0x005583E1
#else
        push 0x005711AD
#endif
        ret
    }
}

/** Init all hooks here */
void HookedFunctionInfo::InitHooks() {
    Logging::Inf( "Initializing hooks" );

    oCGame::Hook();
    zCBspTree::Hook();
    zCWorld::Hook();
    zCMaterial::Hook();
    zCBspNode::Hook();
    WaterSwim::Hook();
    SnowTracks::HookStepSounds();
    zCPathSearch::Hook();
    zFILE::Hook();
    zCOption::Hook();
    zCRndD3D::Hook();
    zCParticleFX::Hook();
    zCView::Hook();
    CGameManager::Hook();
    zCVisual::Hook();
    zCTimer::Hook();
    zCModel::Hook();
    zCModelPrototype::Hook();
    oCSpawnManager::Hook();
    zCVob::Hook();
    zCTexture::Hook();
    //zCThread::Hook();
    zCResourceManager::Hook();
    zCQuadMark::Hook();
    zCFlash::Hook();
    oCNPC::Hook();
    zCSkyController_Outdoor::Hook();
    zCInput_Win32::Hook();
    zCCamera::Hook();
    oCItem::Hook();

//G1 patches
#ifdef BUILD_GOTHIC_1_08k
#ifdef BUILD_1_12F
    Logging::Inf( "Patching: Fix integer overflow crash" );
    PatchAddr( 0x00506B31, "\xEB" );

    Logging::Inf( "Patching: Marking texture as cached-in after cache-out - fix" );
    PatchAddr( 0x005E90BE, "\x90\x90" );

    Logging::Inf( "Patching: Disable dx7 window transitions" );
    PatchAddr( 0x0075CA7B, "\x90\x90" );
    PatchAddr( 0x0074DAD0, "\x90\x90" );

    Logging::Inf( "Patching: Fix dx7 zbuffer possible crash" );
    PatchAddr( 0x007A4B08, "\xB8\x00\x00\x00\x00\x90\x90\x90\x90\x90\x90\x90\x90\x90" );

    Logging::Inf( "Patching: Show correct savegame thumbnail" );
    PatchAddr( 0x0042B4A7, "\x8B\xF8\xC6\x05\x00\x00\x00\x00\x01\x90\x90\x90\x90\x90" );
    PatchAddr( 0x00438057, "\x89\x6C\x24\x10\xEB\x21" );
    PatchAddr( 0x004381D6, "\xEB\x07" );
    PatchAddr( 0x004381E1, "\x55" );
    PatchAddr( 0x00438218, "\xEB\x15" );

    char ThubmnailAddrChar[5] = {0};
    DWORD ThubmnailAddr = reinterpret_cast<DWORD>(&CreatingThumbnail);
    memcpy( ThubmnailAddrChar, &ThubmnailAddr, 4 );
    PatchAddr( 0x0042B4AB, ThubmnailAddrChar );

    Logging::Inf( "Patching: Fix screen hung due to DX7 api invalidating our swapchain" );
    PatchAddr( 0x0075B5A7, "\xE9\x59\x02\x00\x00\x90" );

    Logging::Inf( "Patching: Fix potential crash due to handlefocusloose weird behavior" );
    PatchAddr( 0x00507FA1, "\xE9\x63\x04\x00\x00\x90" );
#else
#ifndef BUILD_SPACER_NET
    Logging::Inf( "Patching: Improve loading times by disabling some unnecessary features" );
    PatchAddr( 0x005A4FE0, "\xC3\x90\x90" );
    PatchAddr( 0x0055848A, "\xE9\xE2\x01\x00\x00\x90" );
    PatchAddr( 0x0051E425, "\x90\x90" );
    PatchAddr( 0x0051E5B5, "\xEB\x22" );
    
    // Skip loading lightmaps and make general purpose lightmap to be able to detect indoor vobs
    {
        PatchJMP( 0x0055787E, reinterpret_cast<DWORD>(&LightmapChunk_Trampoline) );
        PatchJMP( 0x00557A11, reinterpret_cast<DWORD>(&LightmapChunk_Trampoline) );
        // movsx edx, ax (the lightmap index); mov ecx, ebx; call 0x557276; jmp 0x558300
        PatchAddr( 0x005582C9, "\x0F\xBF\xD0\x8B\xCB\xE8\xA3\xEF\xFF\xFF\xEB\x2B" );
        PatchAddr( 0x00557276, "\xE9\x00\x00\x00\x00" );
        PatchJMP( 0x00557276, reinterpret_cast<DWORD>(&HookedFunctionInfo::hooked_SetLightmap) );
    }
#endif

    Logging::Inf( "Patching: Disable dx7 window transitions" );
    PatchAddr( 0x0072018B, "\x90\x90" );
    PatchAddr( 0x00711F70, "\x90\x90" );

    Logging::Inf( "Patching: Fix dx7 zbuffer possible crash" );
    PatchAddr( 0x0075F907, "\xB8\x00\x00\x00\x00\x90\x90\x90\x90\x90\x90\x90\x90\x90" );

    Logging::Inf( "Patching: Show correct tris on toggle frame" );
    {
        char* trisHndl[5];
        DWORD trisHandle = reinterpret_cast<DWORD>(&Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles);
        memcpy( trisHndl, &trisHandle, 4 );
        PatchAddr( 0x0063DA2E, "\xA1\xD0\x5E\x8C\x00\x90\x90\x90\x90\x90\x90" );
        PatchAddr( 0x0063DA2F, trisHndl );
    }
    {
        char* GetProcAddressHndl[5];
        DWORD GetProcAddressHandle = reinterpret_cast<DWORD>(&hooked_GetProcAddress);
        memcpy( GetProcAddressHndl, &GetProcAddressHandle, 4 );
        PatchAddr( 0x007D0104, GetProcAddressHndl );
    }

    Logging::Inf( "Patching: Decouple barrier from sky" );
    PatchAddr( 0x00632146, "\x90\x90\x90\x90\x90" );

    // Show DirectX11 as currently used graphic device
    {
        PatchAddr( 0x0071F8DF, "\x55\x56\xBE\x00\x00\x00\x00\x90\x90\x90\x90" );
        PatchAddr( 0x0071F8EC, "\x83\xFE\x01" );
        PatchAddr( 0x0071F9EC, "\x81\xC6\x18\xE7\x8D\x00" );
        PatchAddr( 0x0071FA01, "\x90\x90" );

        PatchAddr( 0x0071F5D9, "\xB8\x01\x00\x00\x00\xC3\x90" );
        PatchAddr( 0x0071F5E9, "\xB8\x01\x00\x00\x00\xC3\x90" );

        PatchAddr( 0x0042BB0D, "\xE8\xC7\x3A\x2F\x00\x90" );
        PatchAddr( 0x0042BBE1, "\xE8\x03\x3A\x2F\x00\x90" );

        PatchJMP( 0x0071F5D9, reinterpret_cast<DWORD>(&HookedFunctionInfo::hooked_GetNumDevices) );
    }

    Logging::Inf( "Patching: Show correct savegame thumbnail" );
    PatchAddr( 0x004289F4, "\x8B\xF8\xC6\x05\x00\x00\x00\x00\x01\x90" );
    PatchAddr( 0x00434167, "\x8B\xEE\xEB\x21" );
    PatchAddr( 0x004342AA, "\xEB\x07" );
    PatchAddr( 0x004342B5, "\x55" );
    PatchAddr( 0x004342E0, "\xEB\x15" );

    char ThubmnailAddrChar[5] = {0};
    DWORD ThubmnailAddr = reinterpret_cast<DWORD>(&CreatingThumbnail);
    memcpy( ThubmnailAddrChar, &ThubmnailAddr, 4 );
    PatchAddr( 0x004289F8, ThubmnailAddrChar );

    Logging::Inf( "Patching: Fix screen hung due to DX7 api invalidating our swapchain" );
    PatchAddr( 0x0071EE02, "\xE9\x38\x02\x00\x00\x90" );

    Logging::Inf( "Patching: Fix potential crash due to handlefocusloose weird behavior" );
    PatchAddr( 0x004F556C, "\xE9\x83\x02\x00\x00\x90" );
#endif
#endif

//G2 patches
#ifdef BUILD_GOTHIC_2_6_fix
    zQuat::Hook();
    zMat4::Hook();

    Logging::Inf( "Patching: Interupt gamestart sound" );
    PatchAddr( 0x004DB89F, "\x00" );

    Logging::Inf( "Patching: Fix low framerate" );
    PatchAddr( 0x004DDC6F, "\x08" );

    Logging::Inf( "Patching: Texture size is lower than 32 - fix" );
    PatchAddr( 0x005F4E20, "\xC7\x05\xBC\xB3\x99\x00\x00\x40\x00\x00\xEB\x4D\x90\x90" );

    Logging::Inf( "Patching: Fix dynamic lights huge impact on FPS in some locations" );
    PatchAddr( 0x006092C4, "\xE9\x45\x02\x00\x00\x90" );
    PatchAddr( 0x00609544, "\xE9\x25\x02\x00\x00\x90" );

#ifndef BUILD_SPACER_NET
    Logging::Inf( "Patching: Improve loading times by disabling some unnecessary features" );
    PatchAddr( 0x005C6E30, "\xC3\x90\x90\x90\x90\x90" );
    PatchAddr( 0x00571256, "\xE9\xC6\x02\x00\x00\x90" );
    PatchAddr( 0x00530D75, "\x90\x90" );
    PatchAddr( 0x005396C9, "\xEB" );
    PatchAddr( 0x00530F05, "\xEB\x22" );

    // Skip loading lightmaps and make general purpose lightmap to be able to detect indoor vobs
    {
        PatchJMP( 0x00570746, reinterpret_cast<DWORD>(&LightmapChunk_Trampoline) );
        PatchJMP( 0x005708AC, reinterpret_cast<DWORD>(&LightmapChunk_Trampoline) );
        // movsx edx, ax (the lightmap index); mov ecx, ebx; call 0x5668B2; jmp 0x5710CF
        PatchAddr( 0x00571098, "\x0F\xBF\xD0\x8B\xCB\xE8\x10\x58\xFF\xFF\xEB\x2B" );
        PatchAddr( 0x005668B2, "\xE9\x00\x00\x00\x00" );
        PatchJMP( 0x005668B2, reinterpret_cast<DWORD>(&HookedFunctionInfo::hooked_SetLightmap) );
    }

#endif

    Logging::Inf( "Patching: Disable dx7 window transitions" );
    PatchAddr( 0x00658BCB, "\x90\x90" );
    PatchAddr( 0x006483A2, "\x90\x90" );

    Logging::Inf( "Patching: Fix dx7 zbuffer possible crash" );
    PatchAddr( 0x007B8FFB, "\xB8\x00\x00\x00\x00\x90\x90\x90\x90\x90\x90\x90\x90\x90" );

    Logging::Inf( "Patching: Show correct tris on toggle frame" );
    {
        char* trisHndl[5];
        DWORD trisHandle = reinterpret_cast<DWORD>(&Engine::GAPI->GetRendererState().RendererInfo.FrameDrawnTriangles);
        memcpy( trisHndl, &trisHandle, 4 );
        PatchAddr( 0x006C80F2, "\x36\x8B\x3D\x08\x2F\x98\x00" );
        PatchAddr( 0x006C80F5, trisHndl );
    }
    {
        char* GetProcAddressHndl[5];
        DWORD GetProcAddressHandle = reinterpret_cast<DWORD>(&hooked_GetProcAddress);
        memcpy( GetProcAddressHndl, &GetProcAddressHandle, 4 );
        PatchAddr( 0x0082E298, GetProcAddressHndl );
    }
    
    // Show DirectX11 as currently used graphic device
    {
        PatchAddr( 0x006581AD, "\x57\xBD\x00\x00\x00\x00\x90" );
        PatchAddr( 0x006581B8, "\x83\xFD\x01\x90\x90\x90\x90" );
        PatchAddr( 0x00658302, "\x81\xC5\x30\x4C\x9A\x00" );
        PatchAddr( 0x00658321, "\x8B\xFD" );
        PatchAddr( 0x00658329, "\x55" );

        PatchAddr( 0x00657EA9, "\xB8\x01\x00\x00\x00\xC3\x90" );
        PatchAddr( 0x00657EB9, "\xB8\x01\x00\x00\x00\xC3\x90" );

        PatchAddr( 0x0042DF1F, "\xE8\x85\x9F\x22\x00\x90" );
        PatchAddr( 0x0042E000, "\xE8\xB4\x9E\x22\x00\x90" );

        PatchJMP( 0x00657EA9, reinterpret_cast<DWORD>(&HookedFunctionInfo::hooked_GetNumDevices) );
    }

    Logging::Inf( "Patching: Show correct savegame thumbnail" );
    PatchAddr( 0x0042A5A9, "\x8B\xF8\xC6\x05\x00\x00\x00\x00\x01\x90" );
    PatchAddr( 0x00437157, "\x8B\xEE\xEB\x21" );
    PatchAddr( 0x00437283, "\xEB\x07" );
    PatchAddr( 0x0043728E, "\x55" );
    PatchAddr( 0x004372B9, "\xEB\x15" );

    char ThubmnailAddrChar[5] = {0};
    DWORD ThubmnailAddr = reinterpret_cast<DWORD>(&CreatingThumbnail);
    memcpy( ThubmnailAddrChar, &ThubmnailAddr, 4 );
    PatchAddr( 0x0042A5AD, ThubmnailAddrChar );

    Logging::Inf( "Patching: Fix screen hung due to DX7 api invalidating our swapchain" );
    PatchAddr( 0x006576D2, "\xE9\x38\x02\x00\x00\x90" );

    Logging::Inf( "Patching: Fix potential crash due to handlefocusloose weird behavior" );
    PatchAddr( 0x00503ACB, "\xE9\x11\x09\x00\x00\x90" );
    PatchAddr( 0x00503CA2, "\xE9\x3A\x07\x00\x00\x90" );
    PatchAddr( 0x00503E78, "\xE9\x64\x05\x00\x00\x90" );
    PatchAddr( 0x0050556D, "\xE9\xDE\x02\x00\x00\x90" );

    // HACK Workaround to fix debuglines in godmode
    Logging::Inf( "Patching: Godmode Debuglines" );
    // oCMagFrontier::GetDistanceNewWorld
    PatchAddr( 0x00473f37, "\xBD\x00\x00\x00\x00" ); // replace MOV EBP, 0x1 with MOV EBP, 0x0
    // oCMagFrontier::GetDistanceDragonIsland
    PatchAddr( 0x004744c1, "\xBF\x00\x00\x00\x00" ); // replace MOV EDI, 0x1 with MOV EDI, 0x0
    // oCMagFrontier::GetDistanceAddonWorld
    PatchAddr( 0x00474681, "\xBF\x00\x00\x00\x00" ); // replace MOV EDI, 0x1 with MOV EDI, 0x0
#endif
}

/** Function hooks */
void __fastcall HookedFunctionInfo::hooked_zCActiveSndAutoCalcObstruction( void* thisptr, void* unknwn, int i ) {
    ((zCActiveSnd*)thisptr)->AutoCalcObstruction( i );
}

int __cdecl HookedFunctionInfo::hooked_GetNumDevices() {
    Engine::GraphicsEngine->OnUIEvent( BaseGraphicsEngine::EUIEvent::UI_OpenSettings );
    return 1;
}

void __fastcall HookedFunctionInfo::hooked_SetLightmap( void* polygonPtr, int lightmapIndex ) {
    static zCLightmap* lightmap = nullptr;
    if ( !lightmap ) {
        #ifdef BUILD_GOTHIC_1_08k
        DWORD alloc_lightmap = reinterpret_cast<DWORD( __cdecl* )( DWORD )>( 0x54EBE0 )( 0x4C ); // malloc memory
        reinterpret_cast<void( __cdecl* )( DWORD, DWORD )>( 0x75A250 )( alloc_lightmap, 0x8CF070 ); // inform zengine object created
        reinterpret_cast<void( __fastcall* )( DWORD )>( 0x5CDD70 )( alloc_lightmap ); // call the constructor
        #else
        DWORD alloc_lightmap = reinterpret_cast<DWORD( __cdecl* )( DWORD )>( 0x565F50 )( 0x4C ); // malloc memory
        reinterpret_cast<void( __cdecl* )( DWORD, DWORD )>( 0x5AAEB0 )( alloc_lightmap, 0x99B250 ); // inform zengine object created
        reinterpret_cast<void( __fastcall* )( DWORD )>( 0x5F8EA0 )( alloc_lightmap ); // call the constructor
        #endif

        lightmap = reinterpret_cast<zCLightmap*>(alloc_lightmap);
        // The constructor leaves the projection unset, and ConvertWorldMesh writes GetLightmapUV into the world
        // vertices' uv2: zero it, so those are the same on every launch (WorldMeshCache keys on them).
        lightmap->LightmapOrigin = lightmap->LightmapUVUp = lightmap->LightmapUVRight = XMFLOAT3( 0.0f, 0.0f, 0.0f );
    }

    zCPolygon* polygon = reinterpret_cast<zCPolygon*>(polygonPtr);
    polygon->SetLightmap( lightmap );
    zCObject_AddRef( lightmap ); // Make sure it won't get deleted
    CompiledLightmaps::OnPolygon( polygon, lightmapIndex );
}

FARPROC WINAPI HookedFunctionInfo::hooked_GetProcAddress( HMODULE mod, const char* procName ) {
    if ( Engine::GAPI && _stricmp( procName, "GDX_SetFogColor" ) == 0 ) {
        std::string gameName = Engine::GAPI->GetGameName();
        std::transform( gameName.begin(), gameName.end(), gameName.begin(), toupper );
        if ( gameName.find( "VINV" ) != std::string::npos ) {
            // Remove "incompatible with DX11" message in "Shadows of the past" modification
            return reinterpret_cast<FARPROC>(0);
        }
    }
    return GetProcAddress( mod, procName );
}

#if defined(BUILD_GOTHIC_1_CLASSIC)
void HookedFunctionInfo::InitAnimatedInventoryHooks() {
    if ( *reinterpret_cast<BYTE*>(0x67303D) != 0xD8 ) {
        // Remove Animated_Inventory SystemPack memory jump and insert our function instead that doesn't fuckup items world matrix
        PatchAddr( 0x67303D, "\xD8\x1D\xA4\x08\x7D\x00" );
        DWORD FixAnimation = reinterpret_cast<DWORD>(VirtualAlloc( nullptr, 32, (MEM_RESERVE | MEM_COMMIT), PAGE_EXECUTE_READWRITE ));
        if ( FixAnimation ) {
            PatchAddr( FixAnimation, "\x8B\xCF\xE8\x00\x00\x00\x00\xE9\x00\x00\x00\x00\x6A\x01\x8B\xCF\xE8\x00\x00\x00\x00\xE9\x00\x00\x00\x00" );
            PatchCall( FixAnimation + 2, reinterpret_cast<DWORD>(&HookedFunctionInfo::hooked_RotateInInventory) );
            PatchCall( FixAnimation + 16, 0x672560 );
            PatchJMP( FixAnimation + 7, 0x673053 );
            PatchJMP( FixAnimation + 21, 0x673053 );
            PatchJMP( 0x673049, FixAnimation );
            PatchJMP( 0x67304E, FixAnimation + 12 );
            PatchAddr( 0x673048, "\x0F\x8A" );
            AnimatedInventoryPatched = true;
        }
    }
}

void __fastcall HookedFunctionInfo::hooked_RotateInInventory( DWORD oCItem ) {
    // Call RotateForInventory to reset world matrix
    reinterpret_cast<void( __thiscall* )( DWORD, int )>( 0x672560 )( oCItem, 1 );

    float rotAxis[3] = { 0.f, 0.f, 0.f };
    float* bbox3d = reinterpret_cast<float*>(oCItem + 0x7C);

    float val = -1.f;
    int index = 0;
    for ( int i = 0; i < 3; ++i ) {
        float v = (bbox3d[i + 3] - bbox3d[i]);
        if ( v > val ) {
            val = v;
            index = i;
        }
    }
    rotAxis[index] = 1.f;

    // Call RotateLocal to rotate item world matrix
    reinterpret_cast<void( __thiscall* )( DWORD, float*, float )>( 0x5EE100 )( oCItem, rotAxis, 20.f * (*reinterpret_cast<float*>(0x8CF1F0) / 1000.f) );
}
#endif
