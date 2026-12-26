#include "ImGuiFpsOverlay.h"

#include "BaseGraphicsEngine.h"
#include "Engine.h"
#include "GothicGraphicsState.h"

#include <imgui_internal.h>

namespace {
    using Settings = GothicRendererSettings;

    constexpr int kSamples = 240;
    constexpr double kAverageMs = 500.0;   // the numbers change this often
    constexpr double kGapMs = 1000.0;      // loading, a minimized window: not a frame time

    /** Milliseconds. Straight from ntdll: Union replaces QueryPerformanceCounter with a coarser one. */
    double NowMs() {
        using Query = BOOLEAN( NTAPI* )( LARGE_INTEGER* );
        static const HMODULE ntdll = GetModuleHandleW( L"ntdll.dll" );
        static const Query counter = reinterpret_cast<Query>( GetProcAddress( ntdll, "RtlQueryPerformanceCounter" ) );
        static const double msPerTick = [] {
            LARGE_INTEGER f = {};
            const Query frequency = reinterpret_cast<Query>( GetProcAddress( ntdll, "RtlQueryPerformanceFrequency" ) );
            if ( !frequency || !frequency( &f ) || !f.QuadPart ) QueryPerformanceFrequency( &f );
            return 1000.0 / static_cast<double>( f.QuadPart );
        }();
        LARGE_INTEGER t = {};
        if ( !counter || !counter( &t ) ) QueryPerformanceCounter( &t );
        return static_cast<double>( t.QuadPart ) * msPerTick;
    }

    struct FrameTimes {
        float Ring[kSamples] = {};
        int Next = 0, Count = 0;
        double Last = 0.0, SumMs = 0.0;
        int SumFrames = 0;
        bool CountsShown = false;
        float AverageMs = 0.0f;      // 0 = not known yet
        uint32_t ShownBefore = 0;
        float ShownFps = -1.0f;      // with frame generation; -1 = none

        void Reset() { *this = {}; }
        void StartAverage() { SumMs = 0.0; SumFrames = 0; }
        void Add( double now ) {
            const double ms = now - Last;
            const bool first = Last == 0.0;
            Last = now;
            if ( first ) return;
            if ( ms > kGapMs ) { StartAverage(); return; }
            if ( SumFrames == 0 ) CountsShown = Engine::GraphicsEngine->GetShownPictures( ShownBefore );
            Ring[Next] = static_cast<float>( ms );
            Next = ( Next + 1 ) % kSamples;
            Count = std::min( Count + 1, kSamples );
            SumMs += ms;
            if ( ++SumFrames && SumMs >= kAverageMs ) {
                AverageMs = static_cast<float>( SumMs / SumFrames );
                uint32_t shown = 0;
                const bool counts = Engine::GraphicsEngine->GetShownPictures( shown ) && CountsShown;
                ShownFps = counts ? static_cast<float>( ( shown - ShownBefore ) * 1000.0 / SumMs ) : -1.0f;
                StartAverage();
            }
        }
    } g_Times;

    ImVec2 g_Size;               // of the last frame's window
    ImVec2 g_DragPos;            // unrounded, while it is being dragged

    /** The last kSamples frames, the newest on the right. The scale only takes these steps, so it stays readable. */
    void Graph( ImVec2 size, float fontSize ) {
        static constexpr float kScales[] = { 20.0f, 40.0f, 80.0f, 160.0f };
        static constexpr struct { float Ms; const char* Label; } kLines[] = { { 1000.0f / 120.0f, "120" }, { 1000.0f / 60.0f, "60" }, { 1000.0f / 30.0f, "30" }, { 100.0f, "10" } };
        const float highest = *std::max_element( std::begin( g_Times.Ring ), std::end( g_Times.Ring ) );
        float scale = kScales[0];
        for ( float s : kScales ) if ( highest > scale ) scale = s;

        const ImVec2 a = ImGui::GetCursorScreenPos(), b( a.x + size.x, a.y + size.y );
        ImGui::Dummy( size );
        ImDrawList* list = ImGui::GetWindowDrawList();
        auto y = [&]( float ms ) { return b.y - std::min( ms / scale, 1.0f ) * size.y; };
        float labelBelow = b.y + fontSize;   // from the bottom up; a label that would run into the one below is left out
        for ( const auto& line : kLines ) {
            if ( line.Ms > scale || line.Ms < scale * 0.15f ) continue;   // off the scale, or too close to the bottom to read
            list->AddLine( ImVec2( a.x, y( line.Ms ) ), ImVec2( b.x, y( line.Ms ) ), IM_COL32( 255, 255, 255, 70 ) );
            if ( labelBelow - y( line.Ms ) < fontSize ) continue;
            labelBelow = y( line.Ms );
            list->AddText( nullptr, fontSize, ImVec2( a.x, y( line.Ms ) - fontSize ), IM_COL32( 255, 255, 255, 150 ), line.Label );
        }
        ImVec2 points[kSamples];
        for ( int i = 0; i < g_Times.Count; ++i ) {
            const int sample = ( g_Times.Next - g_Times.Count + i + kSamples ) % kSamples;
            points[i] = ImVec2( b.x - size.x * static_cast<float>( g_Times.Count - 1 - i ) / ( kSamples - 1 ), y( g_Times.Ring[sample] ) );
        }
        list->AddPolyline( points, g_Times.Count, IM_COL32( 120, 220, 120, 255 ), ImDrawFlags_None, std::max( 1.0f, size.y / 50.0f ) );
    }

    /** Lets the mouse move the window that is being built; X/Y follow. */
    void Drag( Settings& s, ImVec2 screen ) {
        // Not an InvisibleButton: that one counts as content, and the window would grow around it every frame.
        const ImRect area = ImGui::GetCurrentWindow()->Rect();
        const ImGuiID id = ImGui::GetID( "##Move" );
        if ( !ImGui::ItemAdd( area, id ) ) return;
        bool hovered = false, held = false;
        ImGui::ButtonBehavior( area, id, &hovered, &held );
        if ( hovered || held ) ImGui::SetMouseCursor( ImGuiMouseCursor_ResizeAll );
        if ( ImGui::IsItemActivated() ) g_DragPos = ImGui::GetWindowPos();
        if ( !held ) return;
        const ImVec2 delta = ImGui::GetIO().MouseDelta;
        g_DragPos = ImVec2( g_DragPos.x + delta.x, g_DragPos.y + delta.y );
        // Touching the right or bottom edge means the edge itself, whatever the size of the text.
        auto toVirtual = []( float pos, float size, float all ) {
            return pos + size >= all - 1.0f ? Settings::FpsDisplayPosMax
                : std::clamp( static_cast<int>( std::lround( pos / all * Settings::FpsDisplayPosMax ) ), 0, Settings::FpsDisplayPosMax );
        };
        s.FpsDisplayX = toVirtual( g_DragPos.x, g_Size.x, screen.x );
        s.FpsDisplayY = toVirtual( g_DragPos.y, g_Size.y, screen.y );
    }
}

void ImGuiFpsOverlay::Render( GothicRendererSettings& s, bool editable ) {
    if ( s.FpsDisplay == Settings::FPS_DISPLAY_OFF ) {
        if ( g_Times.Count ) g_Times.Reset();
        return;
    }
    g_Times.Add( NowMs() );

    const INT2 resolution = Engine::GraphicsEngine->GetBackbufferResolution();
    const ImVec2 screen( static_cast<float>( resolution.x ), static_cast<float>( resolution.y ) );
    if ( screen.x < 1.0f || screen.y < 1.0f ) return;
    const bool movable = editable && !s.FpsDisplayLocked;
    auto toPixels = []( int pos, float size, float all ) {
        return std::max( 0.0f, std::min( std::floor( static_cast<float>( pos ) / Settings::FpsDisplayPosMax * all ), all - size ) );
    };
    ImGui::SetNextWindowPos( ImVec2( toPixels( s.FpsDisplayX, g_Size.x, screen.x ), toPixels( s.FpsDisplayY, g_Size.y, screen.y ) ) );
    ImGui::SetNextWindowBgAlpha( 0.6f );

    // FontGlobalScale already shrinks the text below 1080 lines.
    const float font = 20.0f * std::max( 1.0f, screen.y / 1080.0f ), pixel = std::floor( std::max( 1.0f, screen.y / 540.0f ) );
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings
        | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove;
    if ( !movable ) flags |= ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoBringToFrontOnFocus;
    ImGui::PushFont( nullptr, font );
    ImGui::PushStyleVar( ImGuiStyleVar_WindowPadding, ImVec2( pixel * 4.0f, pixel * 2.0f ) );
    ImGui::PushStyleVar( ImGuiStyleVar_WindowMinSize, ImVec2( 1.0f, 1.0f ) );
    ImGui::PushStyleVar( ImGuiStyleVar_WindowRounding, 0.0f );
    ImGui::PushStyleVar( ImGuiStyleVar_WindowBorderSize, movable ? pixel : 0.0f );
    ImGui::PushStyleVar( ImGuiStyleVar_ItemSpacing, ImVec2( 0.0f, pixel ) );
    ImGui::PushStyleColor( ImGuiCol_WindowBg, IM_COL32( 0, 0, 0, 255 ) );
    ImGui::PushStyleColor( ImGuiCol_Border, IM_COL32( 255, 210, 90, 255 ) );
    ImGui::PushStyleColor( ImGuiCol_Text, IM_COL32( 255, 255, 255, 255 ) );
    if ( ImGui::Begin( "##FpsDisplay", nullptr, flags ) ) {
        // The second column starts at a fixed place, so changing digits don't move or resize anything.
        const float column = ImGui::GetCursorPosX() + ImGui::CalcTextSize( "0000 fps  " ).x, msWidth = ImGui::CalcTextSize( "000.0 ms" ).x;
        const float ms = g_Times.AverageMs;
        if ( ms > 0.0f ) ImGui::Text( "%4.0f fps", 1000.0f / ms );
        else ImGui::TextUnformatted( "   - fps" );
        ImGui::SameLine( column );
        const float numbers = column - ImGui::GetStyle().WindowPadding.x + msWidth;
        if ( ms > 0.0f ) ImGui::Text( "%5.1f ms", ms );
        else ImGui::TextUnformatted( "" );
        if ( g_Times.ShownFps >= 0.0f ) ImGui::Text( "%4.0f fps shown", g_Times.ShownFps );
        if ( s.FpsDisplay == Settings::FPS_DISPLAY_GRAPH ) Graph( ImVec2( std::floor( numbers * 1.5f ), std::floor( numbers * 0.45f ) ), ImGui::GetFontSize() * 0.6f );
        else ImGui::Dummy( ImVec2( numbers, 0.0f ) );
        if ( movable ) {
            Drag( s, screen );
            if ( !ImGui::IsPopupOpen( nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel ) )
                ImGui::BringWindowToDisplayFront( ImGui::GetCurrentWindow() );   // else it can get lost behind the settings
        }
        g_Size = ImGui::GetWindowSize();
    }
    ImGui::End();
    ImGui::PopStyleColor( 3 );
    ImGui::PopStyleVar( 5 );
    ImGui::PopFont();
}
