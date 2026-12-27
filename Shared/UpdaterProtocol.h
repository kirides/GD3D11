#pragma once
// Shared by ddraw (UpdateNotifier.cpp) and GDX_Updater.exe. The rest goes through update.ini, see GDX_Updater/README.md.
#include "StringHash.h"

#include <Windows.h>
#include <string>

namespace UpdaterProtocol {
    /** What GDX_Updater.exe ends with. */
    enum EExitCode : uint32_t {
        Done = 0,
        Failed = 1,             // the reason is in update.ini
        WrongArguments = 2,
        AlreadyRunning = 3,
        FolderNotWritable = 4,  // so there is no reason in update.ini
    };

    /** Name of a mutex that GDX_Updater.exe holds: "Run" always, "Install" while installing. Each game folder has its own. */
    inline std::wstring MutexName( const wchar_t* purpose, std::wstring gameFolder ) {
        CharLowerBuffW( gameFolder.data(), static_cast<DWORD>( gameFolder.size() ) );
        const std::string_view bytes( reinterpret_cast<const char*>( gameFolder.data() ), gameFolder.size() * sizeof( wchar_t ) );
        return std::wstring( L"Local\\GDX_Updater_" ) + purpose + L"_" + std::to_wstring( StringHash::Fnv1a( bytes ) );
    }
}
