#pragma once
#include "pch.h"
#include "HookedFunctions.h"
#include "ImGuiShim.h"
#include "Engine.h"
#include "GothicAPI.h"
#include "BaseGraphicsEngine.h"

class zCInput_Win32 {
public:
    /** Hooks the functions of this Class */
    static void Hook() {
#if (defined( BUILD_GOTHIC_2_6_fix) || defined(BUILD_GOTHIC_1_CLASSIC))
        // TODO: Also implement for other gothics
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCInput_Win32__GetKey, hooked_GetKey  );
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCInput_Win32__ProcessInputEvents, hooked_ProcessInputEvents );
#endif
    }

    /** Gothic polls mouse and keyboard in here. */
    static void __fastcall hooked_ProcessInputEvents( zCInput_Win32* thisptr, void* ) {
        if ( Engine::GraphicsEngine ) Engine::GraphicsEngine->OnBeforeInput();
        HookedFunctions::OriginalFunctions.original_zCInput_Win32__ProcessInputEvents( thisptr );
    }

    static uint16_t __fastcall hooked_GetKey( zCInput_Win32* thisptr, void* pUnkn, int repeat, int delayed ) {
        if ( Engine::ImGuiHandle && Engine::ImGuiHandle->GetBlockGameInput() ) {
            // no input to gothic while settings is open
            return 0;
        }
        
        auto ret = HookedFunctions::OriginalFunctions.original_zCInput_Win32__GetKey( thisptr, repeat, delayed );
        return ret;
    }
};
