#include "Automation.h"
#include <algorithm>
#include <cfloat>
#include <utility>
#include <vector>

using namespace DirectX;
using namespace Automation;

namespace {
    constexpr const char* kOk = "OK";

    bool g_Busy = false;             // a load, save or console command that pumps messages is running
    int g_PendingLoad = -1;          // "loadsave N"
    int g_PendingSave = -1;          // "savegame N"
    bool g_PendingMenu = false;      // "openmenu"
    struct { std::string id, line, cmd, arg; } g_Pending;   // console, npcfocus, takeover, inventory; no id = none
    int g_InventoryLayoutFrames = 0; // > 0: "inventory open" answers once Gothic has drawn (and laid out) the slots

    std::vector<std::string> Split( const std::string& s ) {
        std::vector<std::string> out;
        for ( size_t i = 0; ( i = s.find_first_not_of( ' ', i ) ) != std::string::npos; ) {
            const size_t end = std::min( s.find( ' ', i ), s.size() );
            out.push_back( s.substr( i, end - i ) );
            i = end;
        }
        return out;
    }

    bool ToFloat( const std::string& s, float& out ) {
        char* end = nullptr;
        out = strtof( s.c_str(), &end );
        return end && *end == 0 && !s.empty();
    }

    // ---- frame times ----------------------------------------------------------------------------------------------
    std::vector<float> g_FrameMs;
    LARGE_INTEGER g_LastFrame = {};

    void RecordFrameTime() {
        LARGE_INTEGER now, freq;
        QueryPerformanceCounter( &now );
        QueryPerformanceFrequency( &freq );
        if ( g_LastFrame.QuadPart && g_FrameMs.size() < 1000000 )
            g_FrameMs.push_back( static_cast<float>( 1000.0 * ( now.QuadPart - g_LastFrame.QuadPart ) / freq.QuadPart ) );
        g_LastFrame = now;
    }

    /** Since the previous call: frame count, mean, percentiles and worst frame in ms; then starts over. */
    std::string FrameTimes() {
        std::vector<float> v;
        v.swap( g_FrameMs );
        if ( v.empty() ) return "ERR no frames";
        double sum = 0.0;
        for ( float f : v ) sum += f;
        std::sort( v.begin(), v.end() );
        auto pct = [&]( double p ) { return v[std::min( v.size() - 1, static_cast<size_t>( p * v.size() ) )]; };
        return std::format( "OK n={} avg={:.3f} p50={:.3f} p95={:.3f} p99={:.3f} max={:.3f}", v.size(), sum / v.size(),
            pct( 0.50 ), pct( 0.95 ), pct( 0.99 ), v.back() );
    }

    // ---- way-net --------------------------------------------------------------------------------------------------
    /** Calls fn( name, position ) for each waypoint of the loaded world; false without a way-net. */
    template <typename Fn>
    bool ForEachWaypoint( Fn&& fn ) {
        void* net = Game() && Game()->World() ? Game()->World()->WayNet() : nullptr;
        if ( !net ) return false;
        for ( auto* n = &At<ListSort<BYTE>>( net, 0x28 ); n; n = n->next )
            if ( n->data ) fn( At<zSTRING>( n->data, 0x5C ).c_str(), At<XMFLOAT3>( n->data, 0x44 ) );
        return true;
    }

    std::string DumpWaypoints() {
        std::string list;
        ForEachWaypoint( [&]( const char* name, const XMFLOAT3& p ) { list += std::format( "{} {:.1f} {:.1f} {:.1f}\n", name, p.x, p.y, p.z ); } );
        if ( list.empty() ) return "ERR no way-net";
        if ( FILE* f = fopen( ( g_Dir + "auto_waypoints.txt" ).c_str(), "wb" ) ) { fwrite( list.data(), 1, list.size(), f ); fclose( f ); }
        return std::format( "OK {}", std::count( list.begin(), list.end(), '\n' ) );
    }

    bool FindWaypoint( const std::string& name, XMFLOAT3& out ) {
        bool found = false;
        ForEachWaypoint( [&]( const char* n, const XMFLOAT3& p ) {
            if ( !found && _stricmp( n, name.c_str() ) == 0 ) { out = p; found = true; }
        } );
        return found;
    }

    // ---- the hero: immortal, and parked (asleep: no AI or physics, hits don't move him) after a beam ---------------
    oCNpc* g_ParkedPlayer = nullptr;   // a new world brings a new, awake hero

    void SetParked( oCNpc* player, bool parked ) {
        if ( parked == ( g_ParkedPlayer == player ) ) return;
        player->SetSleeping( parked );   // oCNpc::Disable does not stop the hero
        g_ParkedPlayer = parked ? player : nullptr;
    }

    // ---- free camera: the hero and the camera vob sleep, so nothing but these steps moves it (Gothic's F6 mode would) --
    bool g_FreeCam = false;
    float g_Yaw = 0, g_Pitch = 0;  // radians; forward = (cos p sin y, -sin p, cos p cos y)

    zCVob* CamVob() { return Game() ? Game()->CamVob() : nullptr; }
    void* Camera() { return Global<void*>( g_Engine->Camera ); }

    void ReadCameraAngles() {
        const XMFLOAT4X4& m = CamVob()->Matrix();   // row-major with column vectors: forward is the third column
        g_Yaw = atan2f( m._13, m._33 );
        g_Pitch = atan2f( -m._23, sqrtf( m._13 * m._13 + m._33 * m._33 ) );
    }

    void ApplyPose( const XMFLOAT3& pos, float yaw, float pitch ) {
        const float maxPitch = XM_PIDIV2 - 0.01f;
        g_Yaw = yaw;
        g_Pitch = std::clamp( pitch, -maxPitch, maxPitch );
        const XMMATRIX world = XMMatrixRotationRollPitchYaw( g_Pitch, g_Yaw, 0.0f ) * XMMatrixTranslation( pos.x, pos.y, pos.z );
        XMStoreFloat4x4( &CamVob()->Matrix(), XMMatrixTranspose( world ) );
        Call( g_Engine->CameraActivate, Camera() );
        SendEvent( GOTHIC_AUTOMATION_EVENT_CAMERA, 0 );
    }

    void SetGameInput( bool on ) {
        if ( SendEvent( GOTHIC_AUTOMATION_EVENT_INPUT, on ) ) return;
        if ( Player() ) Player()->SetSleeping( !on );
        CamVob()->SetSleeping( !on );
        void* input = Global<void*>( g_Engine->Input );
        for ( int device : { 2, 1 } ) Call( g_Engine->SetDeviceEnabled, input, device, on ? 1 : 0 );   // mouse, keyboard
        Call( g_Engine->ClearKeyBuffer, input );
    }

    std::string SetFreeCam( bool on ) {
        if ( !CamVob() || !Camera() ) return "ERR no world loaded";   // no active camera before the first world frame
        if ( on == g_FreeCam ) return kOk;
        SetGameInput( !on );
        if ( on ) ReadCameraAngles();
        g_FreeCam = on;
        return kOk;
    }

    std::string PoseText() {
        const XMFLOAT3 p = CamVob()->Position();
        return std::format( "OK {:.1f} {:.1f} {:.1f} {:.2f} {:.2f}", p.x, p.y, p.z, XMConvertToDegrees( g_Yaw ), XMConvertToDegrees( g_Pitch ) );
    }

    /** campos x y z [yawDeg pitchDeg]  |  lookat x y z|@name [dist]  |  camget  |  freecam on|off */
    std::string ExecuteCamera( const std::string& cmd, const std::string& arg ) {
        if ( cmd == "freecam" ) return SetFreeCam( arg == "on" || arg == "1" );
        if ( !CamVob() || !Camera() ) return "ERR no world loaded";
        if ( cmd == "camget" ) {
            if ( !g_FreeCam ) ReadCameraAngles();
            return PoseText();
        }
        const auto t = Split( arg );
        if ( cmd == "campos" ) {
            float v[5] = {};
            if ( t.size() != 3 && t.size() != 5 ) return "ERR usage: campos x y z [yaw pitch]";
            for ( size_t i = 0; i < t.size(); i++ ) if ( !ToFloat( t[i], v[i] ) ) return "ERR bad number " + t[i];
            if ( auto r = SetFreeCam( true ); r != kOk ) return r;
            const bool angles = t.size() == 5;
            ApplyPose( { v[0], v[1], v[2] }, angles ? XMConvertToRadians( v[3] ) : g_Yaw, angles ? XMConvertToRadians( v[4] ) : g_Pitch );
            return PoseText();
        }
        // lookat
        if ( t.empty() ) return "ERR usage: lookat x y z|@name [dist]";
        XMFLOAT3 target = {};
        size_t next = 1;
        if ( t[0][0] == '@' ) {
            const std::string name = t[0].substr( 1 );
            if ( _stricmp( name.c_str(), "hero" ) == 0 || _stricmp( name.c_str(), "player" ) == 0 ) {
                if ( !Player() ) return "ERR no player";
                target = Player()->Position();
            } else if ( !FindWaypoint( name, target ) ) return "ERR unknown waypoint " + name;
        } else {
            float v[3];
            if ( t.size() < 3 ) return "ERR usage: lookat x y z|@name [dist]";
            for ( int i = 0; i < 3; i++ ) if ( !ToFloat( t[i], v[i] ) ) return "ERR bad number " + t[i];
            target = { v[0], v[1], v[2] };
            next = 3;
        }
        float dist = 0;
        if ( t.size() > next && !ToFloat( t[next], dist ) ) return "ERR bad distance " + t[next];
        if ( auto r = SetFreeCam( true ); r != kOk ) return r;

        const XMFLOAT3 cam = CamVob()->Position();
        XMVECTOR dir = XMLoadFloat3( &target ) - XMLoadFloat3( &cam );
        if ( XMVectorGetX( XMVector3Length( dir ) ) < 1e-3f ) return "ERR camera is at the target";
        XMFLOAT3 d, pos = cam;
        XMStoreFloat3( &d, XMVector3Normalize( dir ) );
        // dist: fly toward the target along the current line of sight and stop that far away
        if ( dist > 0 ) pos = { target.x - d.x * dist, target.y - d.y * dist, target.z - d.z * dist };
        ApplyPose( pos, atan2f( d.x, d.z ), atan2f( -d.y, sqrtf( d.x * d.x + d.z * d.z ) ) );
        return PoseText();
    }

    // ---- dialogs --------------------------------------------------------------------------------------------------
    // oCInformationManager (same in both games): DlgChoice +0x1C, Npc +0x20, IsDone +0x2C, IsWaitingForSelection +0x40,
    // Mode +0x54. zCViewDialogChoice: zCInputCallback base +0xEC, ListTextLines (zCArray) +0xAC, ChoiceSelected +0x100,
    // Choices +0x104.
    void* InformationManager() { return reinterpret_cast<void* ( __cdecl* )()>( static_cast<uintptr_t>( g_Engine->InformationManager ) )(); }

    /** "dlgkey DIK [DIK...]" / "dlgpick N": keys straight into the option list (what Gothic's input callback calls), since
        it doesn't take the synthetic keyboard. dlgpick N (1-based) moves the highlight to option N and confirms it. */
    std::string ExecuteDialogKeys( const std::string& cmd, const std::string& arg ) {
        void* im = Game() ? InformationManager() : nullptr;
        void* choice = im ? At<void*>( im, 0x1C ) : nullptr;
        if ( !choice || At<int>( im, 0x2C ) != 0 ) return "ERR no dialog open";
        if ( At<int>( im, 0x40 ) == 0 ) return "ERR the dialog isn't waiting for a choice";
        void* callback = &At<BYTE>( choice, 0xEC );
        auto send = [&]( int key ) { reinterpret_cast<int( __thiscall* )( void*, int )>( ( *static_cast<void***>( callback ) )[0] )( callback, key ); };
        constexpr int kDown = 0xD0, kUp = 0xC8, kReturn = 0x1C;
        if ( cmd == "dlgpick" ) {
            const int n = atoi( arg.c_str() ), count = At<int>( choice, 0x104 ), sel = At<int>( choice, 0x100 );
            if ( n < 1 || n > count ) return std::format( "ERR pick 1..{}", count );
            for ( int i = sel; i < n - 1; i++ ) send( kDown );
            for ( int i = sel; i > n - 1; i-- ) send( kUp );
            send( kReturn );
            return kOk;
        }
        for ( const auto& t : Split( arg ) ) send( static_cast<int>( strtol( t.c_str(), nullptr, 0 ) ) );
        return kOk;
    }

    /** A value of the "state" line: no spaces, so the driver can split on them. */
    std::string Token( std::string s ) {
        std::replace( s.begin(), s.end(), ' ', '_' );
        return s.empty() ? "-" : s;
    }

    std::string WorldName() {
        std::string name = Game() && Game()->World() ? Game()->World()->Filename() : "";
        name.erase( 0, name.find_last_of( "\\/" ) + 1 );
        return name.substr( 0, name.rfind( '.' ) );
    }

    // ---- marvin mode: the F2 console and the O key's takeover, called directly (no keys, no testmode) ---------------
    struct ConsoleEntry { char hint[20], name[20]; int type; void* adr; int ele; int var; ConsoleEntry* next; };   // zCConDat, zSTRINGs
    static_assert( sizeof( ConsoleEntry ) == 0x3C );
    const char* Text( const void* zstring ) { return static_cast<const zSTRING*>( zstring )->c_str(); }

    std::string OneLine( std::string s ) {
        for ( char& c : s ) if ( c == '\n' || c == '\r' ) c = ' ';
        while ( !s.empty() && s.back() == ' ' ) s.pop_back();
        return s;
    }

    std::string ConsoleValue( const ConsoleEntry& e ) {
        if ( e.ele > 1 ) return std::format( "({} values)", e.ele );
        switch ( e.type ) {   // zCON_TYPE_*
        case 0: return std::to_string( *static_cast<int*>( e.adr ) );
        case 1: return std::format( "{}", *static_cast<float*>( e.adr ) );
        case 2: return Text( e.adr );
        case 3: return *static_cast<void**>( e.adr ) ? Text( *static_cast<void**>( e.adr ) ) : "";
        default: return {};
        }
    }

    /** "console TEXT": what typing TEXT + Enter does. Like the keys, it goes to an open edit console first ("edit focus"
        opens one, "VAR = VALUE" sets, "console close" closes it), else to the F2 console.
        Without TEXT: lists that console's commands or variables to auto_console.txt. */
    std::string ExecuteConsole( const std::string& arg ) {
        const EngineAddresses& e = *g_Engine;
        if ( !Global<int>( e.ConsoleGameInitDone ) ) reinterpret_cast<void( __cdecl* )()>( static_cast<uintptr_t>( e.ConsoleGameInit ) )();
        void* current = Global<void*>( e.CurrentConsole );
        void* con = current ? current : &Global<BYTE>( e.Console );
        const std::string id = OneLine( At<zSTRING>( con, 0x04 ).c_str() );
        const std::string where = current && !id.empty() ? "[" + id + "] " : "";

        if ( arg.empty() ) {
            std::string list;
            int count = 0;
            for ( auto* i = At<ConsoleEntry*>( con, e.ConsoleFirstEntry ); i; i = i->next, ++count ) {
                list += std::format( "{} : {}", Text( i->name ), Text( i->hint ) );
                if ( i->adr ) list += " = " + ConsoleValue( *i );
                list += '\n';
            }
            FILE* f = fopen( ( g_Dir + "auto_console.txt" ).c_str(), "wb" );
            if ( !f ) return "ERR cannot write auto_console.txt";
            fwrite( list.data(), 1, list.size(), f );
            fclose( f );
            return std::format( "OK {}{} entries", where, count );
        }
        if ( _stricmp( arg.c_str(), "close" ) == 0 ) {
            if ( !current ) return "ERR no console open";
            Call( e.ConsoleHide, con );
            return "OK " + where + "closed";
        }

        std::string line = arg;
        for ( char& c : line ) if ( c >= 'a' && c <= 'z' ) c -= 'a' - 'A';   // Enter upper-cases the line too
        {
            const zSTRING text( line.c_str() );
            Call<int>( e.ConsoleEvaluate, con, &text );
        }
        const std::string msg = OneLine( At<zSTRING>( con, 0x2C ).c_str() );
        if ( At<int>( con, e.ConsoleHasVars ) && Call<int>( e.ConsoleIsVisible, con ) ) Call( e.ConsoleUpdate, con );
        if ( _strnicmp( msg.c_str(), "unknown command", 15 ) == 0 ) {
            // Gothic runs these three and still reports them as unknown.
            const bool ran = line.starts_with( "TOGGLE MUSICCONTROL" ) || line.starts_with( "EDIT ABILITIES" ) || line.starts_with( "TORCH" );
            return ran ? "OK " + where : "ERR " + where + msg;
        }
        return "OK " + where + msg;
    }

    /** Nearest NPC with that instance name (PC_ITEMFELLER) or display name, never the current hero. */
    oCNpc* FindNpc( const std::string& name, oCNpc* player ) {
        oCNpc* best = nullptr;
        float bestDist = FLT_MAX;
        const XMFLOAT3 from = player->Position();
        for ( auto* n = Game()->World()->Npcs(); n; n = n->next ) {
            oCNpc* npc = n->data;
            if ( !npc || npc == player ) continue;
            if ( _stricmp( npc->DisplayName().c_str(), name.c_str() ) != 0 && _stricmp( npc->Name().c_str(), name.c_str() ) != 0 ) continue;
            const XMFLOAT3 p = npc->Position();
            const float dist = XMVectorGetX( XMVector3LengthSq( XMLoadFloat3( &p ) - XMLoadFloat3( &from ) ) );
            if ( dist < bestDist ) { best = npc; bestDist = dist; }
        }
        return best;
    }

    /** "npcfocus [NAME]": reports the focused NPC, or focuses NAME first (an awake hero picks his own focus again).
        "takeover [NAME]": marvin mode's O key, the focused NPC (or NAME) becomes the hero. */
    std::string ExecuteNpc( const std::string& cmd, const std::string& arg ) {
        oCNpc* player = Player();
        oCNpc* npc = nullptr;
        if ( !arg.empty() ) {
            npc = FindNpc( arg, player );
            if ( !npc ) return "ERR no such NPC in the world: " + arg;
        } else {
            zCVob* focus = At<zCVob*>( player, g_Engine->FocusVob );
            if ( !focus || !focus->IsNpc() ) return "ERR no NPC in focus";
            npc = static_cast<oCNpc*>( focus );
        }
        if ( cmd == "npcfocus" ) {
            if ( !arg.empty() ) Call( g_Engine->SetFocusVob, player, npc );
        } else {
            if ( g_FreeCam ) SetFreeCam( false );
            SetParked( player, false );   // or the old hero would stay asleep
            Call( g_Engine->SetAsPlayer, npc );
            if ( Player() != npc ) return "ERR Gothic refused the takeover";
        }
        const XMFLOAT3 p = npc->Position();
        return std::format( "OK {} \"{}\" at {:.0f} {:.0f} {:.0f}", npc->Name(), npc->DisplayName(), p.x, p.y, p.z );
    }

    /** "inventory open|close|state|select N [CATEGORY]": the hero's inventory, without the key Gothic only reads in an
        active window. select marks item N (from 0) and scrolls its row to the top; CATEGORY is Gothic 1 only. */
    std::string ExecuteInventory( const std::string& arg ) {
        const EngineAddresses& e = *g_Engine;
        oCNpc* player = Player();
        void* inv = &At<BYTE>( player, e.Inventory );
        auto isOpen = [&] { return Call<int>( e.InventoryIsOpen, inv ) != 0; };
        auto field = [inv]( unsigned offset ) -> int& { return At<int>( inv, offset ); };
        auto count = [&] {
            int n = 0;
            const auto* head = At<ListSort<void>*>( inv, e.InvContents );   // the head holds no item
            for ( auto* i = head ? head->next : nullptr; i; i = i->next ) n++;
            return n;
        };
        auto describe = [&] {
            std::string s = std::format( "OK open item={} count={} top={} page={}", field( e.InvSelected ), count(), field( e.InvTop ), field( e.InvPageSize ) );
            if ( e.InvCategory ) s += std::format( " category={}", field( e.InvCategory ) );
            return s;
        };
        if ( arg == "open" ) {
            if ( g_FreeCam ) return "ERR the free camera is on (freecam off)";
            SetParked( player, false );
            if ( e.Gothic2 ) Call( e.OpenInventory, player, 0 );   // 0 = the player's own inventory
            else Call( e.OpenInventory, player );
            return isOpen() ? describe() : "ERR Gothic didn't open it (paused, busy animation, or the hero is a monster)";
        }
        if ( arg == "close" ) {
            if ( isOpen() ) Call( e.CloseInventory, player );
            return isOpen() ? "ERR still open" : kOk;
        }
        if ( arg == "state" ) return isOpen() ? describe() : "OK closed";
        int item = -1, category = -1;
        if ( sscanf_s( arg.c_str(), "select %d %d", &item, &category ) >= 1 ) {
            if ( !isOpen() ) return "ERR the inventory is closed";
            const int columns = e.InvColumns ? std::max( 1, field( e.InvColumns ) ) : 1;
            if ( category > 8 ) return "ERR categories are 0..8";
            if ( category >= 0 && e.InventorySwitchToCategory ) Call<int>( e.InventorySwitchToCategory, inv, category );
            if ( item < 0 || item >= count() ) return std::format( "ERR the list has {} items (0 = first)", count() );
            field( e.InvSelected ) = item;
            field( e.InvTop ) = item / columns * columns;
            return describe();
        }
        return "ERR usage: inventory open|close|state|select N [CATEGORY]";
    }

    /** Runs a parameterless Daedalus function with SELF, OTHER and HERO set to the player, e.g. to trigger a spell effect. */
    std::string ExecuteScript( const std::string& arg ) {
        void* parser = &Global<BYTE>( g_Engine->Parser );
        auto index = [&]( const char* name ) { const zSTRING s( name ); return Call<int>( g_Engine->ParserGetIndex, parser, &s ); };
        const int fn = index( arg.c_str() );
        if ( fn < 0 ) return "ERR no such script function: " + arg;
        // zCParser::symtab.table at +0x18; an instance symbol keeps its object in zCPar_Symbol::offset at +0x1C.
        char** symbols = At<char**>( parser, 0x18 );
        for ( const char* inst : { "SELF", "OTHER", "HERO" } )
            if ( const int id = index( inst ); id >= 0 && symbols[id] ) At<void*>( symbols[id], 0x1C ) = Player();
        reinterpret_cast<void( __cdecl* )( void*, int, ... )>( static_cast<uintptr_t>( g_Engine->ParserCallFunc ) )( parser, fn );
        return kOk;
    }

    /** "zstartsnow|startrain [STRENGTH]", what the marvin command zStartSnow does: the weather type (Gothic 1 only has
        rain), then the effect window [now - s * 0.1, now + (1 - s) * 0.1] days. The effect ramps up over the first 20 % of
        it and down over the last 20 %, so 0 fades in, 0.2..0.8 starts at full strength and 1 has already ended. */
    std::string ExecuteWeather( const std::string& cmd, const std::string& arg ) {
        void* sky = Game() && Game()->World() ? Game()->World()->Sky() : nullptr;
        if ( !sky ) return "ERR no outdoor sky controller";
        const int type = g_Engine->Gothic2 ? At<int>( sky, 0x30 ) : 1;
        if ( cmd == "weather" ) return std::format( "OK type={} fx={:.3f} master={:.4f}", type, At<float>( sky, g_Engine->RainFXWeight ), At<float>( sky, g_Engine->MasterTime ) );
        const bool snow = cmd == "zstartsnow";
        if ( snow && !g_Engine->Gothic2 ) return "ERR Gothic 1 has no snow weather";
        const float strength = arg.empty() ? 0.0f : static_cast<float>( atof( arg.c_str() ) );
        if ( g_Engine->Gothic2 ) {
            constexpr int kSnow = 0, kRain = 1;   // zTWeather; vtable +0x88 = SetWeatherType
            reinterpret_cast<void( __thiscall* )( void*, int )>( ( *static_cast<void***>( sky ) )[0x88 / 4] )( sky, snow ? kSnow : kRain );
        }
        Call( g_Engine->SetRainFXWeight, sky, strength, 0.1f );
        return std::format( "OK {} {:.2f}", snow ? "snow" : "rain", strength );
    }

    // ---- game clock -----------------------------------------------------------------------------------------------
    // Everything that moves (animations, particles, AI, day time, sky, water, wind) reads zCTimer, which ResetTimer
    // advances once per frame. Held there, frames still render, so temporal effects settle on a still picture.
    using ResetTimerFn = void( __fastcall* )( void* );
    ResetTimerFn g_OrigResetTimer = nullptr;   // hooked by the first "clock" step
    bool g_ClockHeld = false;
    float g_ClockMs = 0;       // the held total time
    float g_ClockLeft = 0;     // "clock step": game time still to run...
    float g_ClockFrame = 0;    // ...in frames of this length

    struct TimerFields {
        float &frameMs, &totalMs;
        DWORD &frame, &total;
        float *frameSec, *totalSec;
    };
    TimerFields Timer() {
        void* t = &Global<BYTE>( g_Engine->Timer );
        const unsigned s = g_Engine->TimerHasSeconds ? 8 : 0;
        return { At<float>( t, 0x04 ), At<float>( t, 0x08 ), At<DWORD>( t, 0x10 + s ), At<DWORD>( t, 0x14 + s ),
            s ? &At<float>( t, 0x0C ) : nullptr, s ? &At<float>( t, 0x10 ) : nullptr };
    }

    void __fastcall HookedResetTimer( void* timer ) {
        g_OrigResetTimer( timer );
        if ( !g_ClockHeld || timer != &Global<BYTE>( g_Engine->Timer ) ) return;
        const float dt = std::min( g_ClockLeft, g_ClockFrame );
        g_ClockLeft -= dt;
        g_ClockMs += dt;
        const TimerFields t = Timer();
        t.frameMs = dt;
        t.totalMs = g_ClockMs;
        t.frame = static_cast<DWORD>( dt );
        t.total = static_cast<DWORD>( g_ClockMs );
        if ( t.frameSec ) { *t.frameSec = dt / 1000.0f; *t.totalSec = g_ClockMs / 1000.0f; }
    }

    const char* ClockState() { return !g_ClockHeld ? "run" : g_ClockLeft > 0 ? "step" : "held"; }

    /** "clock hold [TOTAL_MS]": game time stands still, at that total time if given (the same water, wind and cloud phase
        in every run). "clock step MS [FRAME_MS]": runs MS of game time in frames of FRAME_MS (default 33, at most 100,
        Gothic's own limit), as fast as frames render, then holds again. "clock run": back to normal. */
    std::string ExecuteClock( const std::string& arg ) {
        const auto t = Split( arg );
        float v[2] = { 0, 33 };
        for ( size_t i = 1; i < t.size() && i < 3; i++ ) if ( !ToFloat( t[i], v[i - 1] ) || v[i - 1] < 0 ) return "ERR bad number " + t[i];
        if ( !t.empty() && t[0] != "run" && !g_OrigResetTimer ) {
            g_OrigResetTimer = reinterpret_cast<ResetTimerFn>( static_cast<uintptr_t>( g_Engine->ResetTimer ) );
            BeginHooks();
            Attach( g_OrigResetTimer, &HookedResetTimer );
            if ( !CommitHooks() ) { g_OrigResetTimer = nullptr; return "ERR zCTimer hook failed"; }
        }
        if ( t.size() == 1 && t[0] == "run" ) g_ClockHeld = false;
        else if ( !t.empty() && t.size() <= 2 && t[0] == "hold" ) {
            if ( t.size() == 2 ) g_ClockMs = v[0];
            else if ( !g_ClockHeld ) g_ClockMs = Timer().totalMs;
            g_ClockLeft = 0;
            g_ClockHeld = true;
        } else if ( ( t.size() == 2 || t.size() == 3 ) && t[0] == "step" ) {
            if ( !g_ClockHeld ) g_ClockMs = Timer().totalMs;
            g_ClockLeft = v[0];
            g_ClockFrame = std::clamp( v[1], 1.0f, 100.0f );
            g_ClockHeld = true;
        } else if ( !t.empty() ) return "ERR usage: clock hold [TOTAL_MS]|step MS [FRAME_MS]|run";
        return std::format( "OK {} total={:.0f}", ClockState(), g_ClockHeld ? g_ClockMs : Timer().totalMs );
    }

    // ---- savegames ------------------------------------------------------------------------------------------------
    using LoadGameFn = void( __fastcall* )( void*, void*, int, const zSTRING& );
    LoadGameFn g_OrigLoadGame = nullptr;
    int g_LoadSaveSlot = -1;

    /** The menu's load path: Union patches the call sites inside it, so its load events (and plugin cache resets) fire. */
    void ReadSavegame( int slot ) {
        if ( GameMan() ) Call( g_Engine->ReadSavegame, GameMan(), slot );
        else Err( "no CGameManager, savegame slot {} not loaded", slot );
    }

    void __fastcall HookedLoadGame( void* game, void* edx, int slot, const zSTRING& world ) {
        const int load = std::exchange( g_LoadSaveSlot, -1 );   // once: later loads are the game's own
        if ( load < 0 ) return g_OrigLoadGame( game, edx, slot, world );
        Inf( "loading savegame slot {} instead of the new game (slot {}, world '{}')", load, slot, world.c_str() );
        ReadSavegame( load );
    }

    void WriteSavegame( int slot ) {
        SendEvent( GOTHIC_AUTOMATION_EVENT_SAVING, slot );
        LARGE_INTEGER freq, t0, t1;
        QueryPerformanceFrequency( &freq );
        QueryPerformanceCounter( &t0 );
        Call( g_Engine->GameWriteSavegame, Game(), slot, 1 );
        QueryPerformanceCounter( &t1 );
        SendEvent( GOTHIC_AUTOMATION_EVENT_SAVED, slot );
        Inf( "savegame slot {} written in {:.1f} ms", slot, 1000.0 * ( t1.QuadPart - t0.QuadPart ) / freq.QuadPart );
    }

    /** The menu Esc opens; "menukey" drives it. With -nomenu it would quit the game, so the parameter name it looks up
        (nothing else uses that string) is changed first. Blocks until the menu is closed. */
    void OpenMenu() {
        char& last = Global<char>( g_Engine->MenuNoMenuParm + 5 );
        DWORD old;
        VirtualProtect( &last, 1, PAGE_READWRITE, &old );
        last = '!';
        VirtualProtect( &last, 1, old, &old );
        Inf( "opening the in-game menu" );
        Call( g_Engine->Menu, GameMan(), 1 );
        Inf( "the in-game menu closed" );
    }

    void RunPending() {
        if ( g_InventoryLayoutFrames > 0 && --g_InventoryLayoutFrames > 0 ) return;
        if ( g_Pending.id.empty() ) return;
        auto p = std::exchange( g_Pending, {} );
        std::string result = "ERR no player (world not loaded)";
        if ( Game() && Player() ) {
            g_Busy = true;   // "load game" and "save game" pump messages
            result = p.cmd == "console" ? ExecuteConsole( p.arg ) : p.cmd == "inventory" ? ExecuteInventory( p.arg ) : ExecuteNpc( p.cmd, p.arg );
            g_Busy = false;
            if ( p.cmd == "inventory" && p.arg == "open" && result.starts_with( kOk ) ) {
                g_InventoryLayoutFrames = 3;
                p.arg = "state";
                g_Pending = std::move( p );
                return;
            }
        }
        Inf( "'{}' -> {}", p.line, result );
        WriteResult( p.id, result );
    }

    std::string QueueSlot( int& pending, const std::string& cmd, const std::string& arg ) {
        const int slot = arg.empty() ? -1 : atoi( arg.c_str() );
        if ( slot < 0 ) return "ERR usage: " + cmd + " SLOT";
        if ( !Game() ) return "ERR no game";
        pending = slot;
        return std::format( "OK queued slot {}", slot );
    }
}

void Steps::InstallLoadSave() {
    std::string cmd = GetCommandLineA();
    for ( auto& c : cmd ) c = static_cast<char>( toupper( static_cast<unsigned char>( c ) ) );
    const size_t at = cmd.find( "-GLOADSAVE:" );
    if ( at == std::string::npos ) return;
    g_LoadSaveSlot = atoi( cmd.c_str() + at + strlen( "-GLOADSAVE:" ) );
    g_OrigLoadGame = reinterpret_cast<LoadGameFn>( static_cast<uintptr_t>( g_Engine->LoadGame ) );
    Attach( g_OrigLoadGame, &HookedLoadGame );
}

/** key=value pairs the driver waits on (gothic_auto.py waitfor:): clock (run, held, step), game (session), world (zen name or -), player, loading
    (load/save screen), paused (in-game menu) and the dialog: open, mode (0 important, 1 info, 2 choice, 3 trade), select
    (waiting for the player to pick), choices, sel (highlighted one), npc, list (changes with the set of options). */
std::string Steps::StateFields() {
    oCGame* game = Game();
    std::string out = std::format( "clock={} game={} world={} player={} loading={} paused={}", ClockState(), game ? 1 : 0, Token( WorldName() ), Player() ? 1 : 0,
        SavingOrLoading() ? 1 : 0, game && game->Paused() ? 1 : 0 );
    void* im = game ? InformationManager() : nullptr;   // the first call creates it, which needs the renderer
    const bool open = game && At<int>( im, 0x2C ) == 0;
    void* choice = open ? At<void*>( im, 0x1C ) : nullptr;
    // The manager keeps its last Npc, which a savegame load frees: only name one that is in the live world.
    oCNpc* npc = nullptr;
    if ( open && game->World() )
        for ( auto* n = game->World()->Npcs(); n && !npc; n = n->next ) if ( n->data && n->data == At<oCNpc*>( im, 0x20 ) ) npc = n->data;
    uint32_t list = 0;  // 0: no option lines
    if ( choice ) {
        // The text lines are created anew for every set of options: hash their addresses.
        void* const* lines = At<void* const*>( choice, 0xAC );
        const int count = std::clamp( At<int>( choice, 0xAC + 8 ), 0, 256 );
        for ( int i = 0; lines && i < count; i++ ) list = ( ( list ? list : 2166136261u ) ^ static_cast<uint32_t>( reinterpret_cast<uintptr_t>( lines[i] ) ) ) * 16777619u;
    }
    return out + std::format( " dialog={} mode={} select={} choices={} sel={} npc={} list={:08X}", open ? 1 : 0, open ? At<int>( im, 0x54 ) : -1,
        open ? At<int>( im, 0x40 ) : 0, choice ? At<int>( choice, 0x104 ) : 0, choice ? At<int>( choice, 0x100 ) : -1,
        Token( npc ? npc->Name() : "" ), list );
}

bool Steps::Queue( const std::string& id, const std::string& line, const std::string& cmd, const std::string& arg ) {
    if ( cmd != "console" && cmd != "npcfocus" && cmd != "takeover" && cmd != "inventory" ) return false;
    g_Pending = { id, line, cmd, arg };
    return true;
}

std::string Steps::Execute( const std::string& cmd, const std::string& arg ) {
    if ( cmd == "frametimes" ) return FrameTimes();
    if ( cmd == "clock" ) return ExecuteClock( arg );
    if ( cmd == "freecam" || cmd == "campos" || cmd == "lookat" || cmd == "camget" ) return ExecuteCamera( cmd, arg );
    if ( cmd == "dlgkey" || cmd == "dlgpick" ) return ExecuteDialogKeys( cmd, arg );
    if ( cmd == "loadsave" ) return QueueSlot( g_PendingLoad, cmd, arg );
    if ( cmd == "savegame" ) return QueueSlot( g_PendingSave, cmd, arg );   // overwrites the slot: test copies only
    if ( cmd == "openmenu" ) {
        if ( !Game() ) return "ERR no game";
        g_PendingMenu = true;
        return "OK queued";
    }
    if ( cmd == "menukey" ) {
        // READS: 1 (default) for the menu, 2 for its text field, which reads second.
        int key = 0, reads = 1;
        if ( sscanf_s( arg.c_str(), "%i %d", &key, &reads ) < 1 || key <= 0 || key > 255 || reads < 1 ) return "ERR usage: menukey DIK [READS]";
        Input::QueueMenuKey( static_cast<WORD>( key ), reads );
        return kOk;
    }
    if ( cmd == "exit" ) {
        // CGameManager::exitGame, what the ExitGame script external sets: a normal exit, unlike "quit" (the driver kills the game).
        if ( !GameMan() ) return "ERR no CGameManager";
        At<int>( GameMan(), 0x14 ) = 1;
        return kOk;
    }
    if ( cmd == "zstartsnow" || cmd == "startrain" || cmd == "weather" ) return ExecuteWeather( cmd, arg );
    if ( cmd == "waypoints" ) return DumpWaypoints();

    oCNpc* player = Player();
    if ( cmd != "beam" && cmd != "park" && cmd != "script" && cmd != "pos" ) return "ERR unknown command " + cmd;
    if ( !player ) return "ERR no player (world not loaded)";
    if ( cmd == "beam" ) {
        const zSTRING name( arg.c_str() );
        SetParked( player, false );   // BeamTo moves an awake NPC
        const int ok = Call<int>( g_Engine->BeamTo, player, &name );
        SetParked( player, true );
        return ok ? kOk : "ERR waypoint/freepoint/vob not found: " + arg;
    }
    if ( cmd == "park" ) {
        SetParked( player, arg != "off" && arg != "0" );
        return kOk;
    }
    if ( cmd == "script" ) return ExecuteScript( arg );
    const XMFLOAT3 p = player->Position();
    return std::format( "OK {:.1f} {:.1f} {:.1f}", p.x, p.y, p.z );
}

void Steps::OnFrame() {
    RecordFrameTime();
    constexpr int kImmortal = 1 << 1;   // NPC_FLAG_IMMORTAL: a dead hero leaves the camera on the ground
    if ( Player() ) At<int>( Player(), g_Engine->NpcFlags ) |= kImmortal;
}

void Steps::BetweenFrames() {
    if ( g_Busy || SavingOrLoading() ) return;
    RunPending();
    if ( !Game() ) return;
    if ( const int slot = std::exchange( g_PendingLoad, -1 ); slot >= 0 ) {
        g_Busy = true;
        Inf( "loading savegame slot {} (loadsave)", slot );
        ReadSavegame( slot );
        Inf( "savegame slot {} loaded (loadsave)", slot );
        g_Busy = false;
    }
    if ( const int slot = std::exchange( g_PendingSave, -1 ); slot >= 0 ) {
        g_Busy = true;
        WriteSavegame( slot );
        g_Busy = false;
    }
    if ( g_PendingMenu && Player() ) {
        g_PendingMenu = false;
        OpenMenu();
    }
}
