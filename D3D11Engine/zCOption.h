#pragma once
#include "pch.h"
#include "HookedFunctions.h"
#include "Engine.h"
#include "GothicAPI.h"
#include "BaseGraphicsEngine.h"
#include <algorithm>
#include "zSTRING.h"
#include "AutomationInput.h"
#include "RHI/GpuDebug.h"

class zCOption {
public:

    /** The game's texture cache lives in our 32-bit address space. D3D12 GPU-based validation needs well over a
        gigabyte of it, so the cache gives some back while GBV is on. */
    static unsigned long TexCacheSizeMaxBytes() { return GpuDebug::D3D12Gbv() ? 256000000ul : 1000000000ul; }

    /** Hooks the functions of this Class */
    static void Hook() {
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCOptionReadInt, hooked_zOptionReadInt  );
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCOptionReadBool, hooked_zOptionReadBool  );
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCOptionReadDWORD, hooked_zOptionReadDWORD  );
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCOptionReadReal, hooked_zOptionReadReal  );
    }

    /** Returns true if the given string is in the commandline of the game */
    bool IsParameter( const std::string& str ) {
        std::string cmdLine = GetCommandLineNormalized();
        if ( cmdLine == "" ) {
            return false;
        }

        std::string cmd = str;

        // Make them uppercase
        std::transform( cmd.begin(), cmd.end(), cmd.begin(), ::toupper );

        return cmdLine.find( "-" + cmd ) != std::string::npos;
    }

    /** Returns the commandline */
    std::string GetCommandline() {
        char* s = GetCommandLineA();
        if ( *s == '"' ) {
            ++s;
            while ( *s ) if ( *s++ == '"' ) break; // skip until end of "..."
        } else {
            while ( *s && *s != ' ' && *s != '\t' ) ++s; // skip until first space/tab
        }
        while ( *s == ' ' || *s == '\t' ) s++; // Skip whitespace

        std::string cmdLine = s;
        return cmdLine;
    }

    /** Returns the value of the given parameter. If the parameter is not in the commandline, it returns "" */
    std::string ParameterValue( const std::string& str ) {
        std::string cmdLine = GetCommandLineNormalized();
        if ( cmdLine == "" ) {
            return "";
        }

        std::string cmd = str;

        // Make them uppercase
        std::transform( cmd.begin(), cmd.end(), cmd.begin(), ::toupper );

        int pos = cmdLine.find( "-" + cmd );
        if ( pos == std::string::npos )
            return ""; // Not in commandline

        unsigned int paramPos = pos + 1 + cmd.length() + 1; // Skip everything until the -, then 
                                                   // the -, then the param-name and finally the :
        // Safety-check
        if ( paramPos >= cmdLine.length() )
            return "";

        // *Snip*
        std::string arg = cmdLine.substr( paramPos );

        // Snip the rest of the commandline, if there is any
        if ( arg.find_first_of( ' ' ) != std::string::npos )
            arg = arg.substr( 0, arg.find_first_of( ' ' ) );

        return arg;
    }

    /** -znosound on the command line (gothic_auto.py passes it unless --sound). */
    static bool HasNoSoundArg() {
        std::string cmd = GetCommandLineA();
        for ( char& c : cmd ) c = static_cast<char>( tolower( static_cast<unsigned char>( c ) ) );
        return cmd.find( "-znosound" ) != std::string::npos;
    }

    /** Reads config stuff */
    static int __fastcall hooked_zOptionReadBool( void* thisptr, void* unknwn, zSTRING const& section, char const* var, int def ) {

        int r = HookedFunctions::OriginalFunctions.original_zCOptionReadBool( thisptr, section, var, def );
        if ( !Engine::GAPI ) return r;   // Gothic still reads options after ShutDownEngine
        if ( _stricmp( var, "zWaterAniEnabled" ) == 0 ) {
            Engine::GAPI->SetIntParamFromConfig( "zWaterAniEnabled", 0 );
            return 0; // Disable water animations
        } else if ( _stricmp( var, "zStartupWindowed" ) == 0 ) {
            // An automation run never takes the display over in exclusive fullscreen.
            Engine::GAPI->SetIntParamFromConfig( "zStartupWindowed", AutomationInput::IsActive() ? 1 : r );
            return 1;
        } else if ( AutomationInput::IsActive() && ( _stricmp( var, "musicEnabled" ) == 0 || _stricmp( var, "soundEnabled" ) == 0 )
                    && HasNoSoundArg() ) {
            return 0; // Automation runs are silent (gothic_auto.py --sound drops -znosound: then the game's sound system runs)
        } else if ( _stricmp( var, "gameAbnormalExit" ) == 0 ) {
#ifndef PUBLIC_RELEASE
            // No VDFS bullshit when testing
            return 0;
#endif
        }

        Engine::GAPI->SetIntParamFromConfig( var, r );
        return r;
    }

    /** Reads config stuff */
    static long __fastcall Do_hooked_zOptionReadInt( void* thisptr, zSTRING const& section, char const* var, int def ) {
        if ( !Engine::GAPI ) return HookedFunctions::OriginalFunctions.original_zCOptionReadInt( thisptr, section, var, def );
        BaseGraphicsEngine* engine = Engine::GraphicsEngine;
        // TODO: Make Option checkable
        // Logging::Inf( "Reading Gothic-Config: {}", var );
        // Gothic reads a few options (PATCHVERSION, gameStarts) before the renderer exists, which is fine: only the
        // fullscreen resolution below needs it, and without it that falls back to Gothic's own value.
        if ( !engine && ( _stricmp( var, "zVidResFullscreenX" ) == 0 || _stricmp( var, "zVidResFullscreenY" ) == 0 ) ) {
            Logging::Wrn( "Gothic read {} before the renderer existed; it gets the value from Gothic.ini.", var );
        }

        static bool once = false;
        if ( !once ) {
            once = true;
            Logging::Inf( "Forcing zVidResFullscreenX" );
            Logging::Inf( "Forcing zVidResFullscreenY" );
            Logging::Inf( "Forcing zVidResFullscreenBPP = 32" );
            Logging::Inf( "Forcing zTexMaxSize = 16384" );
            Logging::Inf( "Forcing zTexCacheOutTimeMSec = 9120000" ); // G2A Engine default: 240000
            Logging::Inf( "Forcing zTexCacheSizeMaxBytes = {}", TexCacheSizeMaxBytes() ); // G2A Engine default: 32 MB (not MiB)
            Logging::Inf( "Forcing zSndCacheOutTimeMSec = 10000" ); // G2A Engine default: 10000
            Logging::Inf( "Forcing zSndCacheSizeMaxBytes = 40000000" ); // G2A Engine default: 20 MB (not MiB)
        }

        // Report the display (backbuffer) size, not the scaled render size: ZenGin, SystemPack and Union UI plugins
        // size and cache their menu/UI layout from this at startup, so a ResolutionScale < 100 must not leak into it.
        if ( _stricmp( var, "zVidResFullscreenX" ) == 0 ) {
            if ( engine ) {
                return std::max(engine->GetBackbufferResolution().x, def);
            }
        } else if ( _stricmp( var, "zVidResFullscreenY" ) == 0 )
        {
            if ( engine ) {
                return std::max(engine->GetBackbufferResolution().y, def);
            }
        } else if ( _stricmp( var, "zVidResFullscreenBPP" ) == 0 ) {
            return 32;
        } else if ( _stricmp( var, "zTexMaxSize" ) == 0 ) {
            return Engine::GAPI->GetRendererState().RendererSettings.textureMaxSize;
        } else if ( _stricmp( var, "zTexCacheOutTimeMSec" ) == 0 ) // Following values are from Marcellos L'Hiver config
        {
            return 9120000;
        } else if ( _stricmp( var, "zTexCacheSizeMaxBytes" ) == 0 ) {
            return TexCacheSizeMaxBytes();
        } else if ( _stricmp( var, "zSndCacheOutTimeMSec" ) == 0 ) {
            return 10000;
        } else if ( _stricmp( var, "zSndCacheSizeMaxBytes" ) == 0 ) {
            return 40000000;
        } else if ( _stricmp( var, "zVidDevice" ) == 0 ) {
            return 0;
        }

        return HookedFunctions::OriginalFunctions.original_zCOptionReadInt( thisptr, section, var, def );
    }

    /** Reads config stuff */
    static unsigned long __fastcall hooked_zOptionReadDWORD( void* thisptr, void* unknwn, zSTRING const& section, char const* var, unsigned long def ) {
        // TODO: Make Option checkable
        // Logging::Inf( "Reading Gothic-Config: {}", var );

        if ( _stricmp( var, "zTexCacheOutTimeMSec" ) == 0 ) // Following values are from Marcellos L'Hiver config
        {
            return 9120000;
        } else if ( _stricmp( var, "zTexCacheSizeMaxBytes" ) == 0 ) {
            return TexCacheSizeMaxBytes();
        } else if ( _stricmp( var, "zSndCacheOutTimeMSec" ) == 0 ) {
            return 10000;
        } else if ( _stricmp( var, "zSndCacheSizeMaxBytes" ) == 0 ) {
            return 40000000;
        } else if ( _stricmp( var, "zMaxFPS" ) == 0 ) {
            // Force zMaxFPS = 0, otherwise OUR frame limiter collides with Gothics frame limite.
            // Which causes massive stutter and gameplay slow-down/stuttering depending on the value.
            // low values like 50 cause slow downs, and high values like 250 cause massive stuttering.
            return 0;
        }

        return HookedFunctions::OriginalFunctions.original_zCOptionReadDWORD( thisptr, section, var, def );
    }

    static float __fastcall hooked_zOptionReadReal(void* thisptr, void* unknwn, zSTRING const& section, char const* var, float def)
    {
        if ( Engine::GAPI && _stricmp( var, "texDetailIndex" ) == 0 ) {
            // Adjust the detail values so that the engine doesnt constantly throw away texture caches when closing menus
            const int texSize = Engine::GAPI->GetRendererState().RendererSettings.textureMaxSize;
            if (texSize >= 16384) return 1.0f;
            // in theory there is also 1024 and 2048, but engine doesn't seem to honor them when closing the menu
            // so this "fix" here only works for certain texture quality settings
            if (texSize >= 512) return 0.75f;
            if (texSize >= 256) return 0.55f;
            if (texSize >= 128) return 0.55f;
            if (texSize >= 64) return 0.15f;
            return 0.10f;
        } else if ( _stricmp( var, "ZNEARVALUE" ) == 0 ) {
            return 1.0f; // We do most of the rendering anyways. tell gothic we have a float -32 depth buffer.
        } else if ( AutomationInput::IsActive() && ( _stricmp( var, "soundVolume" ) == 0 || _stricmp( var, "musicVolume" ) == 0 ) ) {
            return 0.0f; // Automation runs are silent
        }
        
        return HookedFunctions::OriginalFunctions.original_zCOptionReadReal(thisptr, section, var, def);
    }
    
    static long __fastcall hooked_zOptionReadInt( void* thisptr, void* unknwn, zSTRING const& section, char const* var, int def ) {
        int i = Do_hooked_zOptionReadInt( thisptr, section, var, def );

        // Save the variable
        if ( Engine::GAPI ) Engine::GAPI->SetIntParamFromConfig( var, i );

        return i;
    }

    void WriteString( zSTRING const& section, char const* var, zSTRING def ) {
        reinterpret_cast<void( __thiscall* )( zCOption*, zSTRING const&, const char*, zSTRING, int )>( GothicMemoryLocations::zCOption::WriteString )( this, section, var, def, 0 );
    }

    static zCOption* GetOptions() { return *reinterpret_cast<zCOption**>(GothicMemoryLocations::GlobalObjects::zCOption); }
private:
    std::string GetCommandLineNormalized() {
        std::string cmdLine = this->GetCommandline();

        // Make them uppercase
        std::transform( cmdLine.begin(), cmdLine.end(), cmdLine.begin(), ::toupper );

        return cmdLine;
    }
};
