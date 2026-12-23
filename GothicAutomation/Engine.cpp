#include "Engine.h"

const EngineAddresses* g_Engine = nullptr;

namespace {
    constexpr EngineAddresses kGothic2 = {   // Gothic2.exe, Night of the Raven 2.6 (fix)
        .Name = "Gothic 2 2.6", .Gothic2 = true,
        .Game = 0x00AB0884, .Player = 0x00AB2684, .GameMan = 0x008C2958, .Input = 0x008D1650, .Camera = 0x008D7F94,
        .Parser = 0x00AB40C0, .Window = 0x008D422C, .Keyboard = 0x008D1D64, .Mouse = 0x008D1D70,
        .Renderer = 0x00982F08, .BackBuffer = 0x950,
        .ReadSavegame = 0x0042A040, .WriteSavegame = 0x0042A2D0, .Menu = 0x004292D0, .MenuNoMenuParm = 0x00890898,
        .SysEvent = 0x005053E0, .LoopSysEventCall = 0x00425E35,
        .LoadGame = 0x006C65A0, .GameWriteSavegame = 0x006C5250, .SingleStep = 0x11C,
        .WayNet = 0x90, .SkyControllerOutdoor = 0xE4, .WorldFilename = 0x6258,
        .SetSleeping = 0x00602930, .VobType = 0xB0, .GetObjectName = 0x005A9CD0,
        .BeamTo = 0x00736EE0, .NpcGetName = 0x0072F820, .SetAsPlayer = 0x007426A0, .SetFocusVob = 0x00732B60,
        .FocusVob = 0x9AC, .NpcFlags = 0x1B4,
        .OpenInventory = 0x00762250, .CloseInventory = 0x00762410, .InventoryIsOpen = 0x00709200, .InventorySwitchToCategory = 0,
        .Inventory = 0x668, .InvContents = 0x04, .InvSelected = 0x24, .InvTop = 0x28, .InvColumns = 0x2C, .InvPageSize = 0x3C,
        .InvCategory = 0,
        .Console = 0x00AB3860, .CurrentConsole = 0x00AB3944, .ConsoleGameInitDone = 0x00AB0894, .ConsoleGameInit = 0x006D01F0,
        .ConsoleEvaluate = 0x00784860, .ConsoleUpdate = 0x007838E0, .ConsoleHide = 0x007836B0, .ConsoleIsVisible = 0x00783890,
        .ConsoleHasVars = 0x6C, .ConsoleFirstEntry = 0x80,
        .SetDeviceEnabled = 0x004D5100, .ClearKeyBuffer = 0x004D55D0,
        .CameraActivate = 0x0054A700, .InformationManager = 0x0065F790, .ParserGetIndex = 0x00793470, .ParserCallFunc = 0x007929F0,
        .SetRainFXWeight = 0x005EB230, .RainFXWeight = 0x69C, .MasterTime = 0x80,
        .OptionReadBool = 0x00462160, .OptionReadReal = 0x00462650, .OpenVideo = 0x0043E0F0,
        .Timer = 0x0099B3D4, .ResetTimer = 0x005F96B0, .TimerHasSeconds = true,
        .StringFromChars = 0x004010C0, .StringDestructor = 0x00401160,
    };

    constexpr EngineAddresses kGothic1 = {   // GothicMod.exe 1.08k
        .Name = "Gothic 1 1.08k", .Gothic2 = false,
        .Game = 0x008DA6BC, .Player = 0x008DBBB0, .GameMan = 0x0085E9E4, .Input = 0x0086CCA0, .Camera = 0x00873240,
        .Parser = 0x008DCE08, .Window = 0x0086F4B8, .Keyboard = 0x0086D2F0, .Mouse = 0x0086D2FC,
        .Renderer = 0x008C5ED0, .BackBuffer = 0x948,
        .ReadSavegame = 0x00428B50, .WriteSavegame = 0x00428790, .Menu = 0x004279F0, .MenuNoMenuParm = 0x0082C614,
        .SysEvent = 0x004F6AC0, .LoopSysEventCall = 0x00424F50,
        .LoadGame = 0x0063C070, .GameWriteSavegame = 0x0063AD80, .SingleStep = 0x118,
        .WayNet = 0x78, .SkyControllerOutdoor = 0xD0, .WorldFilename = 0x6240,
        .SetSleeping = 0x005D7250, .VobType = 0xA0, .GetObjectName = 0x0058A160,
        .BeamTo = 0x00693B10, .NpcGetName = 0x0068D0B0, .SetAsPlayer = 0x0069EAE0, .SetFocusVob = 0x0068FF70,
        .FocusVob = 0x9E4, .NpcFlags = 0x180,
        .OpenInventory = 0x006BB0A0, .CloseInventory = 0x006BB2F0, .InventoryIsOpen = 0x00668F30, .InventorySwitchToCategory = 0x0066DE60,
        .Inventory = 0x550, .InvContents = 0x04, .InvSelected = 0x0C, .InvTop = 0x10, .InvColumns = 0, .InvPageSize = 0x14,
        .InvCategory = 0x22C,
        .Console = 0x008DC5A0, .CurrentConsole = 0x008DC688, .ConsoleGameInitDone = 0x008DA6D0, .ConsoleGameInit = 0x00645280,
        .ConsoleEvaluate = 0x006DB5D0, .ConsoleUpdate = 0x006DA760, .ConsoleHide = 0x006DA530, .ConsoleIsVisible = 0x006DA710,
        .ConsoleHasVars = 0x70, .ConsoleFirstEntry = 0x84,
        .SetDeviceEnabled = 0x004C8710, .ClearKeyBuffer = 0x004C8AE0,
        .CameraActivate = 0x005364C0, .InformationManager = 0x0072ABD0, .ParserGetIndex = 0x006EA0C0, .ParserCallFunc = 0x006E9690,
        .SetRainFXWeight = 0x005C1090, .RainFXWeight = 0x66C, .MasterTime = 0x6C,
        .OptionReadBool = 0x0045CB80, .OptionReadReal = 0x0045CF90, .OpenVideo = 0x0043A660,
        .Timer = 0x008CF1E8, .ResetTimer = 0x005CE550, .TimerHasSeconds = false,
        .StringFromChars = 0x004013A0, .StringDestructor = 0x00401260,
    };

    /** Readable bytes only: on an unknown exe the address may not be mapped. */
    bool Holds( unsigned address, const char* text ) {
        MEMORY_BASIC_INFORMATION info = {};
        const void* p = reinterpret_cast<const void*>( static_cast<uintptr_t>( address ) );
        if ( !VirtualQuery( p, &info, sizeof( info ) ) || info.State != MEM_COMMIT || ( info.Protect & ( PAGE_NOACCESS | PAGE_GUARD ) ) ) return false;
        return memcmp( p, text, strlen( text ) + 1 ) == 0;
    }
}

const EngineAddresses* DetectEngine() {
    // A string only the menu code uses, at a different address in each exe. No other plugin has a reason to patch it.
    for ( const EngineAddresses* e : { &kGothic2, &kGothic1 } )
        if ( Holds( e->MenuNoMenuParm, "NOMENU" ) ) return e;
    return nullptr;
}
