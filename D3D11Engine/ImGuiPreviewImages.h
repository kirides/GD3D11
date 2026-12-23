#pragma once
#include "pch.h"
#include <string>
#include <string_view>
#include <type_traits>
#include <imgui.h>

/** Optional "this is what the setting does" images for the settings windows.

    Nothing is reserved in the settings layout: a row that is being pointed at hints its image, and a
    single panel pinned beside the window shows it. All images are in one texture,
    System\GD3D11\Previews\previews.dds; tools/preview_sheet.py makes it and ImGuiPreviewSheet.h, which
    says where each image is. The lookup name of an enum-valued setting is derived from its enum member
    (see NameOf), and a name with no image simply keeps the panel hidden. */
namespace ImPreview {
    /** Previews are fit into this box, keeping their aspect ratio. */
    inline constexpr float MaxWidth = 256.0f;
    inline constexpr float MaxHeight = 512.0f;

    /** Lookup name of an enum value: "<EnumType>_<Member>", e.g. "E_WaterSSRQuality_WATER_SSR_HIGH". */
    template <typename E> requires std::is_enum_v<E>
    std::string NameOf( E value ) {
        std::string name{ magic_enum::enum_type_name<E>() };
        name += '_';
        name += magic_enum::enum_name( value );
        return name;
    }

    /** Lookup name of a checkbox state: "<name>_On" / "<name>_Off". */
    std::string NameOfToggle( std::string_view name, bool value );

    /** Records what the mouse is pointing at. The last hint of a frame is what the panel shows, so
        callers can hint freely - only one image is ever drawn. */
    void Hint( std::string_view name, std::string_view caption = {} );

    /** Draws the pinned panel for whatever was hinted, beside the window spanning anchorMin/anchorMax
        (it flips to the other side when there is no room). Call once per frame, after that window's
        End(). Draws nothing while nothing is hinted or there is no such image. */
    void DrawPinned( const ImVec2& anchorMin, const ImVec2& anchorMax );

    /** Frees the texture; the next image shown loads it again. Must run while the graphics engine is still alive. */
    void Reset();
}
