#include "WaterSwim.h"
#include "pch.h"
#include "HookedFunctions.h"

#include "zCBspTree.h"
#include "zCPolygon.h"
#include "zCLightmap.h"
#include "RHI/GpuDebug.h"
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

bool IsRunningUnderUnion = false;
bool CreatingThumbnail = false;

/** Init all hooks here */
void HookedFunctionInfo::InitHooks() {
    Logging::Inf( "Initializing hooks" );

    HMODULE shw32dll = GetModuleHandleA("shw32.dll");
    if ( shw32dll ) {
        if ( GetProcAddress( shw32dll, "InitPatch" ) ) {
            IsRunningUnderUnion = true;
        }
    }

    oCGame::Hook();
    zCBspTree::Hook();
    zCWorld::Hook();
    zCMaterial::Hook();
    zCBspNode::Hook();
    zCPolygon::Hook();
    WaterSwim::Hook();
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
    Logging::Inf( "Patching: BroadCast fix" );
    {
        char* zSPYwnd[5];
        DWORD zSPY = reinterpret_cast<DWORD>(FindWindowA( nullptr, "[zSpy]" ));
        memcpy( zSPYwnd, &zSPY, 4 );
        PatchAddr( 0x00447F5A, zSPYwnd );
        PatchAddr( 0x00449280, zSPYwnd );
        PatchAddr( 0x004480AF, zSPYwnd );
    }

    Logging::Inf( "Patching: LOW_FPS_NaN_check" );
    PatchAddr( 0x007CF732, "\x81\x3B\x00\x00\xC0\xFF\x0F\x84\x3B\xFF\xD4\xFF\x81\x3B\x00\x00\xC0\x7F\x0F\x84\x2F\xFF\xD4\xFF\xD9\x03\x8D\x44\x8C\x1C\xE9\x33\xFF\xD4\xFF" );
    PatchAddr( 0x0051F682, "\xE9\xAB\x00\x2B\x00\x90" );
    PatchAddr( 0x007CF755, "\x81\x7C\xE4\x20\x00\x00\xC0\xFF\x0F\x84\x43\xF0\xD4\xFF\x81\x7C\xE4\x20\x00\x00\xC0\x7F\x0F\x84\x35\xF0\xD4\xFF\xE9\xDA\xEF\xD4\xFF" );
    PatchAddr( 0x005F0EAA, "\xE8\xA6\xE8\x1D\x00" );

    Logging::Inf( "Patching: Fix integer overflow crash" );
    PatchAddr( 0x004F4024, "\xEB" );
    PatchAddr( 0x004F43FC, "\xEB" );

    Logging::Inf( "Patching: Marking texture as cached-in after cache-out - fix" );
    PatchAddr( 0x005CA683, "\x90\x90" );

#ifndef BUILD_SPACER_NET
    Logging::Inf( "Patching: Improve loading times by disabling some unnecessary features" );
    PatchAddr( 0x005A4FE0, "\xC3\x90\x90" );
    PatchAddr( 0x0055848A, "\xE9\xE2\x01\x00\x00\x90" );
    PatchAddr( 0x005F7F7C, "\x1F" );
    PatchAddr( 0x005F8D40, "\x1F" );
    PatchAddr( 0x00525BC4, "\xEB" );
    PatchAddr( 0x0051E425, "\x90\x90" );
    PatchAddr( 0x0051E5B5, "\xEB\x22" );
    PatchAddr( 0x0051E62A, "\x8D\x24\x24\x8B\x4A\x30\x8B\x04\xA9\x8B\x48\x40\x83\xC0\x38\x85\xC9\x74\x28\x33\xF6\x85\xC9\x7E\x22\x8B\x18\x8B\xFB\x8D\x1B\x39\x17\x74\x0A\x46\x83\xC7\x04\x3B\xF1\x7C\xF4\xEB\x0E\x49\x3B\xF1\x89\x48\x08\x74\x06\x8B\x04\x8B\x89\x04\xB3\x8B\x42\x38\x45\x3B\xE8\x7C\xC0\xEB\x65\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90" );
    
    // Skip loading lightmaps and make general purpose lightmap to be able to detect indoor vobs
    {
        PatchAddr( 0x0055787E, "\xE9\x5E\x0B\x00\x00" );
        PatchAddr( 0x00557A11, "\xE9\xCB\x09\x00\x00" );
        PatchAddr( 0x005582C9, "\x8B\xCB\xE8\xA6\xEF\xFF\xFF\xEB\x2E\x90\x90" );
        PatchAddr( 0x00557276, "\xE9\x00\x00\x00\x00" );
        PatchJMP( 0x00557276, reinterpret_cast<DWORD>(&HookedFunctionInfo::hooked_SetLightmap) );
    }
#endif

    Logging::Inf( "Patching: Fix using settings in freelook mode" );
    PatchAddr( 0x00478FE2, "\x0F\x84\x9A\x00\x00\x00" );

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

    if ( !IsRunningUnderUnion ) {
        Logging::Inf( "Patching: Fix zFILE_VDFS class \"B: VFILE:\" error message due to LAAHack(4GB patch)" );
        PatchAddr( 0x004451CF, "\xE9\xCF\x7E\x0A\x00\x90\x0F\x85\xFF\x00\x00\x00" );
        PatchAddr( 0x004ED0A3, "\x83\xBE\xFC\x29\x00\x00\xFF\xE9\x26\x81\xF5\xFF" );
        PatchAddr( 0x0044572C, "\x83\xBE\xFC\x29\x00\x00\xFF\x74\x3F\x90" );
        PatchAddr( 0x0044542B, "\x83\xBE\xFC\x29\x00\x00\xFF\x0F\x84\xBF\x02\x00\x00\x90" );
        PatchAddr( 0x004453E9, "\x83\xB9\xFC\x29\x00\x00\xFF\x74\x08\x90" );
        PatchAddr( 0x0044538C, "\x83\xBE\xFC\x29\x00\x00\xFF\x74\x3F\x90" );
        PatchAddr( 0x00445321, "\x83\xBE\xFC\x29\x00\x00\xFF\x74\x41\x90" );
        PatchAddr( 0x00444F70, "\x33\xC0\x83\xB9\xFC\x29\x00\x00\xFF\x0F\x95\xC0\x90" );
        PatchAddr( 0x004450CE, "\x83\xBE\xFC\x29\x00\x00\xFF\xEB\xAC\x90\x90\x90" );
        PatchAddr( 0x00445083, "\x0F\x84\xD6\x00\x00\x00\xEB\x4F" );
        PatchAddr( 0x00444E76, "\x74\x11\x38\x5E\x04\x75\x0C\x83\xBE\xFC\x29\x00\x00\xFF\x0F\x95\xC0\xEB\x09\x39\x9E\x8C\x00\x00\x00\x0F\x95\xC0\x83\xCF\xFF\x3A\xC3\x74\x51\x8B\xCE\xE8\x60\xB2\xFF\xFF\x38\x1D\xCC\xF2\x85\x00\x74\x42\x83\xBE\xFC\x29\x00\x00\xFF\x74\x39\x8B\x0D\xD0\xF2\x85\x00\x90\x90" );
    }

    Logging::Inf( "Patching: Fix potential crash due to handlefocusloose weird behavior" );
    PatchAddr( 0x004F556C, "\xE9\x83\x02\x00\x00\x90" );
#endif
#endif

//G2 patches
#ifdef BUILD_GOTHIC_2_6_fix
    zQuat::Hook();
    zMat4::Hook();

    Logging::Inf( "Patching: BroadCast fix" );
    {
        char* zSPYwnd[5];
        DWORD zSPY = reinterpret_cast<DWORD>(FindWindowA( nullptr, "[zSpy]" ));
        memcpy( zSPYwnd, &zSPY, 4 );
        PatchAddr( 0x0044C5DA, zSPYwnd );
        PatchAddr( 0x0044D9A0, zSPYwnd );
        PatchAddr( 0x0044C72F, zSPYwnd );
    }

    Logging::Inf( "Patching: Interupt gamestart sound" );
    PatchAddr( 0x004DB89F, "\x00" );

    Logging::Inf( "Patching: Fix low framerate" );
    PatchAddr( 0x004DDC6F, "\x08" );

    Logging::Inf( "Patching: LOW_FPS_NaN_check" );
    PatchAddr( 0x0066E59A, "\x81\x3A\x00\x00\xC0\xFF\x0F\x84\xF3\x3C\xEC\xFF\x81\x3A\x00\x00\xC0\x7F\x0F\x84\xE7\x3C\xEC\xFF\xD9\x45\x00\x8D\x44\x8C\x20\xE9\xEB\x3C\xEC\xFF" );
    PatchAddr( 0x005322A2, "\xE9\xF3\xC2\x13\x00\x90\x90" );
    PatchAddr( 0x0066E5BE, "\x81\x7C\xE4\x20\x00\x00\xC0\xFF\x0F\x84\x2A\x2B\xEC\xFF\x81\x7C\xE4\x20\x00\x00\xC0\x7F\x0F\x84\x1C\x2B\xEC\xFF\xE9\xC1\x2A\xEC\xFF" );
    PatchAddr( 0x0061E412, "\xE8\xA7\x01\x05\x00" );

    Logging::Inf( "Patching: Fix integer overflow crash" );
    PatchAddr( 0x00502F94, "\xEB" );
    PatchAddr( 0x00503343, "\xEB" );

    Logging::Inf( "Patching: Texture size is lower than 32 - fix" );
    PatchAddr( 0x005F4E20, "\xC7\x05\xBC\xB3\x99\x00\x00\x40\x00\x00\xEB\x4D\x90\x90" );

    Logging::Inf( "Patching: Marking texture as cached-in after cache-out - fix" );
    PatchAddr( 0x005F5573, "\x90\x90" );

    Logging::Inf( "Patching: Fix dynamic lights huge impact on FPS in some locations" );
    PatchAddr( 0x006092C4, "\xE9\x45\x02\x00\x00\x90" );
    PatchAddr( 0x00609544, "\xE9\x25\x02\x00\x00\x90" );

#ifndef BUILD_SPACER_NET
    Logging::Inf( "Patching: Improve loading times by disabling some unnecessary features" );
    PatchAddr( 0x005C6E30, "\xC3\x90\x90\x90\x90\x90" );
    PatchAddr( 0x00571256, "\xE9\xC6\x02\x00\x00\x90" );
    PatchAddr( 0x006C8748, "\x90\x90\x90\x90\x90\x90" );
    PatchAddr( 0x00530D75, "\x90\x90" );
    PatchAddr( 0x006265AE, "\x1F" );
    PatchAddr( 0x006274E6, "\x1F" );
    PatchAddr( 0x005396C9, "\xEB" );
    PatchAddr( 0x00530F05, "\xEB\x22" );
    PatchAddr( 0x00530F7A, "\x8D\xA4\x24\x00\x00\x00\x00\x8B\x4A\x30\x8B\x04\xA9\x8B\x48\x40\x83\xC0\x38\x85\xC0\x74\x28\x33\xF6\x85\xC9\x7E\x22\x8B\x18\x8B\xFB\x8D\x1B\x39\x17\x74\x0A\x46\x83\xC7\x04\x3B\xF1\x7C\xF4\xEB\x0E\x49\x3B\xF1\x89\x48\x08\x74\x06\x8B\x04\x8B\x89\x04\xB3\x8B\x42\x38\x45\x3B\xE8\x7C\xC0\xEB\x61\x90\x90\x90\x90\x90\x90\x90\x90\x90\x90" );

    // Skip loading lightmaps and make general purpose lightmap to be able to detect indoor vobs
    {
        PatchAddr( 0x00570746, "\xE9\x62\x0A\x00\x00" );
        PatchAddr( 0x005708AC, "\xE9\xFC\x08\x00\x00" );
        PatchAddr( 0x00571098, "\x8B\xCB\xE8\x13\x58\xFF\xFF\xEB\x2E\x90\x90" );
        PatchAddr( 0x005668B2, "\xE9\x00\x00\x00\x00" );
        PatchJMP( 0x005668B2, reinterpret_cast<DWORD>(&HookedFunctionInfo::hooked_SetLightmap) );
    }

#ifndef BUILD_SPACER
    // oCNpc::CleanUp -> SetInteractMob(NULL): GetModel() without unshrinking the NPC, see hooked_CleanUpGetModel.
    // Only while the site still calls oCNpc::GetModel (0x00738720): another plugin may have patched it.
    if ( *reinterpret_cast<const BYTE*>( 0x0072E4D2 ) == 0xE8 && 0x0072E4D2 + 5 + *reinterpret_cast<const int32_t*>( 0x0072E4D3 ) == 0x00738720 ) {
        Logging::Inf( "Patching: Don't rebuild shrunk NPCs' models just to dispose them" );
        PatchCall( 0x0072E4D2, reinterpret_cast<DWORD>(&HookedFunctionInfo::hooked_CleanUpGetModel) );
    }

    // zCRayTurbo's octree build, see hooked_MeshOctreeBuild. Both callers (the zCRayTurbo ctor, also inlined
    // into zCRayTurboAdmin::CreateRayTurboItem) only while they still call zCMeshOctreeNode::Build (0x0053B550).
    {
        const auto callsBuild = []( DWORD site ) {
            return *reinterpret_cast<const BYTE*>( site ) == 0xE8 && site + 5 + *reinterpret_cast<const int32_t*>( site + 1 ) == 0x0053B550;
        };
        if ( callsBuild( 0x0053AAD9 ) && callsBuild( 0x0053AF1D ) ) {
            Logging::Inf( "Patching: Build ray-cast octrees with each polygon's center computed once" );
            PatchCall( 0x0053AAD9, reinterpret_cast<DWORD>(&HookedFunctionInfo::hooked_MeshOctreeBuild) );
            PatchCall( 0x0053AF1D, reinterpret_cast<DWORD>(&HookedFunctionInfo::hooked_MeshOctreeBuild) );
        }
    }
#endif

    Logging::Inf( "Patching: Fix using settings in freelook mode" );
    PatchAddr( 0x004806C2, "\x0F\x84\x9A\x00\x00\x00" );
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

    if ( !IsRunningUnderUnion ) {
        Logging::Inf( "Patching: Fix zFILE_VDFS class \"B: VFILE:\" error message due to LAAHack(4GB patch)" );
        PatchAddr( 0x0044925F, "\xE9\x70\x8D\xFB\xFF\x90\x0F\x85\xFF\x00\x00\x00" );
        PatchAddr( 0x00401FD4, "\x83\xBE\xFC\x29\x00\x00\xFF\xE9\x85\x72\x04\x00" );
        PatchAddr( 0x00449A5C, "\x83\xBE\xFC\x29\x00\x00\xFF\x74\x3F\x90" );
        PatchAddr( 0x004494BB, "\x83\xBE\xFC\x29\x00\x00\xFF\x0F\x84\x7B\x03\x00\x00\x90" );
        PatchAddr( 0x00449479, "\x83\xB9\xFC\x29\x00\x00\xFF\x74\x08\x90" );
        PatchAddr( 0x0044941C, "\x83\xBE\xFC\x29\x00\x00\xFF\x74\x3F\x90" );
        PatchAddr( 0x004493B1, "\x83\xBE\xFC\x29\x00\x00\xFF\x74\x41\x90" );
        PatchAddr( 0x00449000, "\x33\xC0\x83\xB9\xFC\x29\x00\x00\xFF\x0F\x95\xC0\x90" );
        PatchAddr( 0x0044989F, "\x83\xBE\xFC\x29\x00\x00\xFF\xE9\xC9\x87\xFB\xFF" );
        PatchAddr( 0x00402074, "\x0F\x84\xAC\x79\x04\x00\xE9\x2C\x78\x04\x00" );
        PatchAddr( 0x0044915E, "\x83\xBE\xFC\x29\x00\x00\xFF\xEB\xAF\x90\x90\x90" );
        PatchAddr( 0x00449116, "\x0F\x84\xD3\x00\x00\x00\xEB\x4C" );
        PatchAddr( 0x00448F06, "\x74\x11\x38\x5E\x04\x75\x0C\x83\xBE\xFC\x29\x00\x00\xFF\x0F\x95\xC0\xEB\x09\x39\x9E\x8C\x00\x00\x00\x0F\x95\xC0\x83\xCF\xFF\x3A\xC3\x74\x51\x8B\xCE\xE8\xE0\xB0\xFF\xFF\x38\x1D\xC4\x34\x8C\x00\x74\x42\x83\xBE\xFC\x29\x00\x00\xFF\x74\x39\x8B\x0D\xC8\x34\x8C\x00\x90\x90" );
    }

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

/** oCNpc::CleanUp (on every NPC disposal, savegame loads and despawns) clears the model's mob-interaction flag
    through GetModel(), which first rebuilds a shrunk NPC's whole model (oCNpc::UnShrink: visual, head, AI,
    overlays) only for the NPC to be deleted or removed right after. A shrunk NPC has no model to clear, and the
    model it gets when it comes back starts with the flag off (zCModel::Init), so the write goes to scratch. */
void* __fastcall HookedFunctionInfo::hooked_CleanUpGetModel( void* npc ) {
    static uint8_t s_scratch[0x200];   // CleanUp writes model+0x124
    if ( void* visual = *reinterpret_cast<void**>( reinterpret_cast<char*>( npc ) + 0xC8 ) ) {   // zCVob::visual
        // GetModel's own zDYNAMIC_CAST<zCModel>: walk the class defs up to zCModel's (0x008D8920)
        using GetClassDef = char* ( __thiscall* )( void* );
        for ( char* cd = ( *reinterpret_cast<GetClassDef**>( visual ) )[0]( visual ); cd; cd = *reinterpret_cast<char**>( cd + 0x3C ) )
            if ( cd == reinterpret_cast<char*>( 0x008D8920 ) ) return visual;
    }
    return s_scratch;
}

#if defined(BUILD_GOTHIC_2_6_fix) && !defined(BUILD_SPACER)
#include <bit>
#include <immintrin.h>
namespace {
    // zCMeshOctreeNode (0x48 bytes): children[8], zTBBox3D box (mins +0x20, maxs +0x2C), flags +0x38 (bit 0 root,
    // 1 node, 2 leaf), zCArray<zCPolygon*> polys +0x3C (array, numAlloc, numInArray).
    struct OctreeNode {
        OctreeNode* Children[8];
        float Mins[3], Maxs[3];
        uint8_t Flags, Pad[3];
        zCPolygon** Polys;
        int PolysAlloc, PolysNum;
    };
    static_assert( sizeof( OctreeNode ) == 0x48 );
    struct PolyArray { zCPolygon** Array; int NumAlloc, NumInArray; };

    using GameNew = void* ( __cdecl* )( size_t );
    using GameBuild = void( __thiscall* )( void*, const void*, int );
    using EnlargeBox = void( __thiscall* )( void*, const void* );
    using GetCenter = float* ( __thiscall* )( zCPolygon*, float* );
    using AllocDelta = void( __thiscall* )( void*, int );
    using NodeCtor = void* ( __thiscall* )( void*, int );
    using NodeDelete = void* ( __thiscall* )( void*, int );

    /** Polygon centers as structure of arrays (index = position in the root's list), and the index lists of all
        nodes on the current path: a node writes its children's lists at `top`, above everything its ancestors
        still need, and its children write theirs above those. Nothing is allocated per node. */
    struct OctreeScratch {
        std::vector<float> X, Y, Z;
        std::vector<uint32_t> Lists;
    };

    /** Bit k (= x * 4 + y * 2 + z, the game's child order) set if the center is inside child k's box. The children's
        boxes are made of three values per axis (mins, mins + half, mins + 2 * half - the same floats the game puts
        in them), so 6 compares per axis replace 8 box tests. Inclusive, NaN is out (zTBBox3D::IsTrivIn). */
    uint32_t ChildMask( uint32_t lo, uint32_t hi ) {   // lo/hi: 3 bits each, bit a = inside the lower/upper half on axis a
        uint32_t mask = 0;
        for ( uint32_t k = 0; k < 8; ++k ) {
            const uint32_t x = ( k >> 2 ) & 1, y = ( k >> 1 ) & 1, z = k & 1;
            const uint32_t in = ( ( x ? hi : lo ) & 1 ) & ( ( ( y ? hi : lo ) >> 1 ) & 1 ) & ( ( ( z ? hi : lo ) >> 2 ) & 1 );
            mask |= in << k;
        }
        return mask;
    }

    /** Masks for list[0..count) into masks[]: SSE2 four centers at a time (AVX2 eight, when built for it). */
    void ClassifyChildren( const float split[3][3], const uint32_t* list, size_t count, const OctreeScratch& sc, uint8_t* masks ) {
        static const auto table = [] {   // (lo bits | hi bits << 3) -> child mask
            std::array<uint8_t, 64> t{};
            for ( uint32_t v = 0; v < 64; ++v ) t[v] = static_cast<uint8_t>( ChildMask( v & 7, v >> 3 ) );
            return t;
        }();
        const float* axis[3] = { sc.X.data(), sc.Y.data(), sc.Z.data() };
        size_t i = 0;
#if defined(__AVX2__)
        for ( ; i + 8 <= count; i += 8 ) {
            const __m256i idx = _mm256_loadu_si256( reinterpret_cast<const __m256i*>( list + i ) );
            __m256i code = _mm256_setzero_si256();
            for ( int a = 0; a < 3; ++a ) {
                const __m256 c = _mm256_i32gather_ps( axis[a], idx, 4 );
                const __m256 s0 = _mm256_set1_ps( split[a][0] ), s1 = _mm256_set1_ps( split[a][1] ), s2 = _mm256_set1_ps( split[a][2] );
                const __m256 lo = _mm256_and_ps( _mm256_cmp_ps( s0, c, _CMP_LE_OQ ), _mm256_cmp_ps( c, s1, _CMP_LE_OQ ) );
                const __m256 hi = _mm256_and_ps( _mm256_cmp_ps( s1, c, _CMP_LE_OQ ), _mm256_cmp_ps( c, s2, _CMP_LE_OQ ) );
                code = _mm256_or_si256( code, _mm256_and_si256( _mm256_castps_si256( lo ), _mm256_set1_epi32( 1 << a ) ) );
                code = _mm256_or_si256( code, _mm256_and_si256( _mm256_castps_si256( hi ), _mm256_set1_epi32( 8 << a ) ) );
            }
            alignas( 32 ) uint32_t codes[8];
            _mm256_store_si256( reinterpret_cast<__m256i*>( codes ), code );
            for ( int k = 0; k < 8; ++k ) masks[i + k] = table[codes[k]];
        }
#endif
        for ( ; i + 4 <= count; i += 4 ) {
            __m128i code = _mm_setzero_si128();
            for ( int a = 0; a < 3; ++a ) {
                const float* v = axis[a];
                const __m128 c = _mm_setr_ps( v[list[i]], v[list[i + 1]], v[list[i + 2]], v[list[i + 3]] );
                const __m128 s0 = _mm_set1_ps( split[a][0] ), s1 = _mm_set1_ps( split[a][1] ), s2 = _mm_set1_ps( split[a][2] );
                const __m128 lo = _mm_and_ps( _mm_cmple_ps( s0, c ), _mm_cmple_ps( c, s1 ) );
                const __m128 hi = _mm_and_ps( _mm_cmple_ps( s1, c ), _mm_cmple_ps( c, s2 ) );
                code = _mm_or_si128( code, _mm_and_si128( _mm_castps_si128( lo ), _mm_set1_epi32( 1 << a ) ) );
                code = _mm_or_si128( code, _mm_and_si128( _mm_castps_si128( hi ), _mm_set1_epi32( 8 << a ) ) );
            }
            alignas( 16 ) uint32_t codes[4];
            _mm_store_si128( reinterpret_cast<__m128i*>( codes ), code );
            for ( int k = 0; k < 4; ++k ) masks[i + k] = table[codes[k]];
        }
        for ( ; i < count; ++i ) {
            uint32_t lo = 0, hi = 0;
            for ( int a = 0; a < 3; ++a ) {
                const float c = axis[a][list[i]];
                lo |= static_cast<uint32_t>( split[a][0] <= c && c <= split[a][1] ) << a;
                hi |= static_cast<uint32_t>( split[a][1] <= c && c <= split[a][2] ) << a;
            }
            masks[i] = table[lo | hi << 3];
        }
    }

    /** zCMeshOctreeNode::Build (zBsp.cpp) step for step. Lists[begin, begin + count) are the polygons whose center is
        inside this node's box: the parent sorted them out for all 8 children in one pass. */
    void BuildNode( OctreeNode* node, size_t begin, size_t count, size_t top, zCPolygon* const* polys, OctreeScratch& sc, int vertexLimit ) {
        if ( count == 0 ) { node->Flags |= 4; return; }
        if ( static_cast<int>( count ) * 3 > vertexLimit ) {
            node->Flags |= 2;
            float d[3];
            for ( int a = 0; a < 3; ++a ) d[a] = node->Maxs[a] - node->Mins[a];
            const float half = 0.5f * std::max( std::max( d[0], d[1] ), d[2] );   // zTBBox3D::GetMaxExtent
            float split[3][3];
            for ( int a = 0; a < 3; ++a ) {
                split[a][0] = node->Mins[a] + 0 * half;
                split[a][1] = node->Mins[a] + 1 * half;
                split[a][2] = node->Mins[a] + 2 * half;
            }
            for ( int i = 7; i >= 0; --i ) {
                auto* child = static_cast<OctreeNode*>( reinterpret_cast<GameNew>( 0x00565F50 )( sizeof( OctreeNode ) ) );
                memset( child, 0, offsetof( OctreeNode, Flags ) );
                child->Polys = nullptr; child->PolysAlloc = child->PolysNum = 0;
                child->Flags &= 0xF8;
                node->Children[i] = child;
            }
            int c = 0;
            for ( int x = 0; x < 2; ++x ) for ( int y = 0; y < 2; ++y ) for ( int z = 0; z < 2; ++z ) {
                const int k[3] = { x, y, z };
                OctreeNode* child = node->Children[c++];
                for ( int a = 0; a < 3; ++a ) {
                    child->Mins[a] = split[a][k[a]];
                    child->Maxs[a] = split[a][k[a] + 1];
                }
            }

            // One pass for all 8 children: masks, then each child's list in the original order above ours
            std::vector<uint8_t> masks( count );
            ClassifyChildren( split, sc.Lists.data() + begin, count, sc, masks.data() );
            size_t childCount[8] = {}, total = 0;
            for ( size_t i = 0; i < count; ++i )
                for ( uint32_t m = masks[i]; m; m &= m - 1 ) ++childCount[std::countr_zero( m )];
            size_t childBegin[8];
            for ( int k = 0; k < 8; ++k ) { childBegin[k] = top + total; total += childCount[k]; }
            if ( sc.Lists.size() < top + total ) sc.Lists.resize( top + total );
            size_t fill[8];
            for ( int k = 0; k < 8; ++k ) fill[k] = childBegin[k];
            for ( size_t i = 0; i < count; ++i ) {
                const uint32_t index = sc.Lists[begin + i];
                for ( uint32_t m = masks[i]; m; m &= m - 1 ) sc.Lists[fill[std::countr_zero( m )]++] = index;
            }
            masks = {};
            for ( int k = 0; k < 8; ++k ) BuildNode( node->Children[k], childBegin[k], childCount[k], top + total, polys, sc, vertexLimit );
            for ( OctreeNode* child : node->Children ) {   // zTBBox3D::CalcGreaterBBox3D
                for ( int a = 0; a < 3; ++a ) {
                    if ( child->Mins[a] < node->Mins[a] ) node->Mins[a] = child->Mins[a];
                    if ( child->Maxs[a] > node->Maxs[a] ) node->Maxs[a] = child->Maxs[a];
                }
            }
            return;
        }

        node->Flags |= 4;
        const int n = static_cast<int>( count );
        reinterpret_cast<AllocDelta>( 0x0053C260 )( &node->Polys, n - node->PolysAlloc );
        for ( int i = 0; i < n; ++i ) node->Polys[i] = polys[sc.Lists[begin + i]];
        node->PolysNum = n;
        for ( int i = 0; i < n; ++i ) {
            zCPolygon* poly = node->Polys[i];
            const auto* p = reinterpret_cast<const uint8_t*>( poly );
            const int numVert = p[0x30];
            float** verts = *reinterpret_cast<float** const*>( p );   // zCVertex**, position at +0
            for ( int j = numVert - 1; j >= 0; --j ) {   // zTBBox3D::AddPoint
                const float* v = verts[j];
                for ( int a = 0; a < 3; ++a ) {
                    if ( v[a] > node->Maxs[a] ) node->Maxs[a] = v[a];
                    if ( v[a] < node->Mins[a] ) node->Mins[a] = v[a];
                }
            }
            for ( int a = 0; a < 3; ++a ) { node->Mins[a] -= 0.01f; node->Maxs[a] += 0.01f; }   // per polygon, as the game does
        }
    }

    /** zCMeshOctreeNode::EnlargeBox: each of the first three vertices adds the cube corners (max + 0.01, min - 0.01)
        of its largest and smallest coordinate. */
    void EnlargeRootBox( OctreeNode* root, const PolyArray& list ) {
        auto add = [root]( float v ) {
            for ( int a = 0; a < 3; ++a ) {
                if ( v > root->Maxs[a] ) root->Maxs[a] = v;
                if ( v < root->Mins[a] ) root->Mins[a] = v;
            }
        };
        for ( int i = list.NumInArray - 1; i >= 0; --i ) {
            float** verts = *reinterpret_cast<float** const*>( list.Array[i] );
            for ( int j = 2; j >= 0; --j ) {
                const float* v = verts[j];
                float hi = v[0] > v[1] ? v[0] : v[1];   // zMax
                hi = v[2] > hi ? v[2] : hi;
                add( hi + 0.01f );
                float lo = v[0] < v[1] ? v[0] : v[1];   // zMin
                lo = v[2] < lo ? v[2] : lo;
                add( lo - 0.01f );
            }
        }
    }

    void BuildRoot( OctreeNode* root, const PolyArray& list, int vertexLimit ) {
        static OctreeScratch sc;   // main thread: zCRayTurbo builds on the first ray through a BSP leaf
        if ( root->Flags & 1 ) EnlargeRootBox( root, list );
        const size_t n = static_cast<size_t>( std::max( list.NumInArray, 0 ) );
        sc.X.resize( n ); sc.Y.resize( n ); sc.Z.resize( n );
        sc.Lists.resize( std::max<size_t>( sc.Lists.size(), n * 4 ) );
        size_t inside = 0;
        for ( size_t i = 0; i < n; ++i ) {
            float c[3];
            reinterpret_cast<GetCenter>( 0x005BA2F0 )( list.Array[i], c );
            sc.X[i] = c[0]; sc.Y[i] = c[1]; sc.Z[i] = c[2];
            bool in = true;   // the root's own box test (zTBBox3D::IsTrivIn)
            for ( int a = 0; a < 3; ++a ) if ( !( root->Mins[a] <= c[a] && c[a] <= root->Maxs[a] ) ) in = false;
            if ( in ) sc.Lists[inside++] = static_cast<uint32_t>( i );
        }
        BuildNode( root, 0, inside, inside, list.Array, sc, vertexLimit );
        if ( sc.Lists.size() > ( 1u << 20 ) ) { sc.Lists = {}; sc.X = {}; sc.Y = {}; sc.Z = {}; }   // keep the scratch small between builds
    }

    /** -GOCTREEVERIFY: compares a tree built here with the game's own, field by field. */
    bool SameTree( const OctreeNode* a, const OctreeNode* b, int depth = 0 ) {
        for ( int i = 0; i < 8; ++i ) {   // children first: report the deepest difference
            if ( !a->Children[i] != !b->Children[i] ) return false;
            if ( a->Children[i] && !SameTree( a->Children[i], b->Children[i], depth + 1 ) ) return false;
        }
        if ( ( a->Flags & 7 ) != ( b->Flags & 7 ) || memcmp( a->Mins, b->Mins, sizeof( float ) * 6 ) != 0
            || a->PolysNum != b->PolysNum || a->PolysAlloc != b->PolysAlloc
            || ( a->PolysNum > 0 && memcmp( a->Polys, b->Polys, sizeof( zCPolygon* ) * a->PolysNum ) != 0 ) ) {
            static int s_logged = 0;
            if ( ++s_logged <= 10 )
                Logging::Wrn( "OctreeVerify: depth {} flags {}/{} polys {}/{} alloc {}/{} min {} {} {}/{} {} {} max {} {} {}/{} {} {}",
                    depth, a->Flags & 7, b->Flags & 7, a->PolysNum, b->PolysNum, a->PolysAlloc, b->PolysAlloc,
                    a->Mins[0], a->Mins[1], a->Mins[2], b->Mins[0], b->Mins[1], b->Mins[2],
                    a->Maxs[0], a->Maxs[1], a->Maxs[2], b->Maxs[0], b->Maxs[1], b->Maxs[2] );
            return false;
        }
        return true;
    }
}
#endif

/** zCRayTurbo builds an octree over every BSP leaf with more than zRayTurboPolyTreshold (500) polygons, on the
    first ray through it, and again after every world load (~550 ms per Gothic2NB world change). Same tree as
    zCMeshOctreeNode::Build, but each polygon's center is computed once instead of at every level. */
void __fastcall HookedFunctionInfo::hooked_MeshOctreeBuild( void* node, void* edx, const void* polyList, int vertexLimit ) {
#if defined(BUILD_GOTHIC_2_6_fix) && !defined(BUILD_SPACER)
    auto* root = static_cast<OctreeNode*>( node );
    const auto& list = *static_cast<const PolyArray*>( polyList );
    static const bool verify = GpuDebug::CommandLineHas( "-GOCTREEVERIFY" );
    if ( !verify ) {
        BuildRoot( root, list, vertexLimit );
        return;
    }
    static int s_trees = 0, s_mismatches = 0;
    void* game = reinterpret_cast<NodeCtor>( 0x0053B190 )( reinterpret_cast<GameNew>( 0x00565F50 )( sizeof( OctreeNode ) ), TRUE );
    reinterpret_cast<GameBuild>( 0x0053B550 )( game, polyList, vertexLimit );
    BuildRoot( root, list, vertexLimit );
    ++s_trees;
    if ( !SameTree( root, static_cast<const OctreeNode*>( game ) ) && ++s_mismatches <= 5 )
        Logging::Wrn( "OctreeVerify: tree {} ({} polygons) differs from the game's", s_trees, list.NumInArray );
    reinterpret_cast<NodeDelete>( 0x0053B260 )( game, 1 );
    if ( s_trees % 50 == 0 ) Logging::Inf( "OctreeVerify: {} trees compared, {} differ", s_trees, s_mismatches );
#endif
}

void __fastcall HookedFunctionInfo::hooked_SetLightmap( void* polygonPtr ) {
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
