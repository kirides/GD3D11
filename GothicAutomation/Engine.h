#pragma once
// The parts of ZenGin the automation uses, for both games: addresses and offsets picked at run time.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <DirectXMath.h>
#include <string>

struct EngineAddresses {
    const char* Name;
    bool Gothic2;
    // globals
    unsigned Game, Player, GameMan, Input, Camera, Parser, Window, Keyboard, Mouse;
    unsigned Renderer, BackBuffer;   // zrenderer (zCRnd_D3D*) and its xd3d_pbackBuffer
    // CGameManager
    unsigned ReadSavegame, WriteSavegame, Menu, MenuNoMenuParm;
    // main loop
    unsigned SysEvent, LoopSysEventCall;
    // oCGame
    unsigned LoadGame, GameWriteSavegame, SingleStep;
    // oCWorld
    unsigned WayNet, SkyControllerOutdoor, WorldFilename;
    // zCVob / zCObject
    unsigned SetSleeping, VobType, GetObjectName;
    // oCNpc
    unsigned BeamTo, NpcGetName, SetAsPlayer, SetFocusVob, FocusVob, NpcFlags;
    unsigned OpenInventory, CloseInventory, InventoryIsOpen, InventorySwitchToCategory;
    unsigned Inventory, InvContents, InvSelected, InvTop, InvColumns, InvPageSize, InvCategory;
    // zCConsole
    unsigned Console, CurrentConsole, ConsoleGameInitDone, ConsoleGameInit, ConsoleEvaluate, ConsoleUpdate, ConsoleHide,
        ConsoleIsVisible, ConsoleHasVars, ConsoleFirstEntry;
    // zCInput
    unsigned SetDeviceEnabled, ClearKeyBuffer;
    // other
    unsigned CameraActivate, InformationManager, ParserGetIndex, ParserCallFunc, SetRainFXWeight, RainFXWeight, MasterTime;
    unsigned OptionReadBool, OptionReadReal, OpenVideo;
    // zCTimer: the global one, its ResetTimer (once per frame) and the seconds fields Gothic 1 lacks
    unsigned Timer, ResetTimer; bool TimerHasSeconds;
    unsigned StringFromChars, StringDestructor;
};

/** The running game's table, null on any other exe. */
extern const EngineAddresses* g_Engine;
const EngineAddresses* DetectEngine();

template <typename T> T& At( const void* base, unsigned offset ) { return *reinterpret_cast<T*>( reinterpret_cast<uintptr_t>( base ) + offset ); }
template <typename T> T& Global( unsigned address ) { return *reinterpret_cast<T*>( static_cast<uintptr_t>( address ) ); }

/** Calls a __thiscall engine function. */
template <typename R = void, typename... Args>
R Call( unsigned address, void* self, Args... args ) {
    return reinterpret_cast<R( __thiscall* )( void*, Args... )>( static_cast<uintptr_t>( address ) )( self, args... );
}

struct zSTRING {
    void* vtable;
    void* allocator;
    const char* data;
    size_t length, reserved;

    explicit zSTRING( const char* text ) { Call( g_Engine->StringFromChars, this, text ); }
    ~zSTRING() { Call( g_Engine->StringDestructor, this ); }
    zSTRING( const zSTRING& ) = delete;
    zSTRING& operator=( const zSTRING& ) = delete;
    const char* c_str() const { return data ? data : ""; }
};
static_assert( sizeof( zSTRING ) == 20 );

struct zCVob {
    DirectX::XMFLOAT3 Position() const { return { At<float>( this, 0x48 ), At<float>( this, 0x58 ), At<float>( this, 0x68 ) }; }
    DirectX::XMFLOAT4X4& Matrix() { return At<DirectX::XMFLOAT4X4>( this, 0x3C ); }
    std::string Name() const { return Call<const zSTRING&>( g_Engine->GetObjectName, const_cast<zCVob*>( this ) ).c_str(); }
    void SetSleeping( bool on ) { Call( g_Engine->SetSleeping, this, on ? 1 : 0 ); }
    bool IsNpc() const { return At<int>( this, g_Engine->VobType ) == 130; }   // zVOB_TYPE_NSC
};

struct oCNpc : zCVob {
    std::string DisplayName() {
        alignas( zSTRING ) char raw[sizeof( zSTRING )];
        auto* s = reinterpret_cast<zSTRING*>( raw );
        Call<zSTRING*>( g_Engine->NpcGetName, this, s, 0 );
        std::string out = s->c_str();
        s->~zSTRING();
        return out;
    }
};

template <typename T> struct ListSort { void* compare; T* data; ListSort* next; };

struct oCWorld {
    void* WayNet() { return At<void*>( this, g_Engine->WayNet ); }
    void* Sky() { return At<void*>( this, g_Engine->SkyControllerOutdoor ); }
    const char* Filename() { return At<zSTRING>( this, g_Engine->WorldFilename ).c_str(); }
    ListSort<oCNpc>* Npcs() { return At<ListSort<oCNpc>*>( this, g_Engine->WorldFilename + 0x2C ); }
};

struct oCGame {
    oCWorld* World() { return At<oCWorld*>( this, 0x08 ); }
    zCVob* CamVob() { return At<zCVob*>( this, 0x14 ); }
    bool SavingOrLoading() { return At<void*>( this, 0x80 ) || At<void*>( this, 0x84 ); }   // load_screen, save_screen
    bool Paused() { return At<int>( this, g_Engine->SingleStep ) != 0; }
};

inline oCGame* Game() { return Global<oCGame*>( g_Engine->Game ); }
inline oCNpc* Player() { return Global<oCNpc*>( g_Engine->Player ); }
inline void* GameMan() { return Global<void*>( g_Engine->GameMan ); }
inline bool SavingOrLoading() { return Game() && Game()->SavingOrLoading(); }
