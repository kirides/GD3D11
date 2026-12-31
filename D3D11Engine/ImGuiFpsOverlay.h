#pragma once

struct GothicRendererSettings;

/** The player's fps display (GothicRendererSettings::FpsDisplay): numbers, optionally with a frame time graph. */
namespace ImGuiFpsOverlay {
    /** Once per presented frame, inside the ImGui frame. `editable`: one of our windows has the mouse, so an unlocked
        display may be dragged. */
    void Render( GothicRendererSettings& settings, bool editable );
}
