#include "ImGuiPreviewImages.h"
#include "ImGuiPreviewSheet.h"
#include "Engine.h"
#include "BaseGraphicsEngine.h"
#include "GfxTexture.h"
#include "D3D11Texture.h"
#include "D3D12Engine/D3D12Texture.h"
#include "ImGuiShim.h"
#include "zFILE_VDFS.h"

namespace {
    // All images in one texture, loaded when the first one is shown and freed with the settings window.
    std::unique_ptr<GfxTexture> s_Sheet;
    bool s_SheetFailed = false;

    ImTextureID ToImTextureID( GfxTexture* tex ) {
        switch ( Engine::GraphicsEngine->GetBackendAPI() ) {
        case EGraphicsEngineBackend::D3D11:
            return (ImTextureID)(intptr_t)D3D11Texture::From( tex )->GetShaderResourceView().Get();
        case EGraphicsEngineBackend::D3D12:
            return (ImTextureID)D3D12Texture::From( tex )->GetSrvGpuHandle().ptr;
        case EGraphicsEngineBackend::Vulkan:
            return Engine::ImGuiHandle->GetVulkanTextureId( D3D12Texture::From( tex )->GetSrvGpuHandle() );
        default:
            return ImTextureID{};
        }
    }

    GfxTexture* GetSheet() {
        if ( s_Sheet || s_SheetFailed || !Engine::GraphicsEngine ) {
            return s_Sheet.get();
        }
        s_SheetFailed = true;   // until the window is opened again

        auto file = zFILE_VDFS::Create( R"(\System\GD3D11\Previews\previews.dds)" );
        if ( !file->Exists() || file->Open( false ) != zERRORS::zERROR_NONE ) {
            return nullptr;
        }
        std::vector<uint8_t> data( file->Size() );
        file->Read( data.data(), static_cast<long>( data.size() ) );
        file->Close();

        // DDS_HEADER: height at 12, width at 16
        uint32_t size[2] = {};
        if ( data.size() > 128 ) {
            memcpy( size, data.data() + 12, sizeof( size ) );
        }
        if ( size[0] != ImPreview::SheetHeight || size[1] != ImPreview::SheetWidth ) {
            Logging::Wrn( "Preview images: previews.dds does not belong to this ddraw.dll ({}x{}, expected {}x{}).",
                size[1], size[0], ImPreview::SheetWidth, ImPreview::SheetHeight );
            return nullptr;
        }

        std::unique_ptr<GfxTexture> tex;
        Engine::GraphicsEngine->CreateTexture( tex );
        if ( !tex || tex->Init( data.data(), data.size(), "previews.dds" ) != XRESULT::XR_SUCCESS ) {
            return nullptr;
        }
        s_SheetFailed = false;
        s_Sheet = std::move( tex );
        return s_Sheet.get();
    }

    // Fit into the MaxWidth x MaxHeight box, never upscaling.
    ImVec2 FitSize( const ImPreview::SheetTile& preview ) {
        const float scale = std::min( { ImPreview::MaxWidth / static_cast<float>( preview.Width ),
            ImPreview::MaxHeight / static_cast<float>( preview.Height ), 1.0f } );
        return ImVec2( std::max( 1.0f, std::floor( preview.Width * scale ) ),
            std::max( 1.0f, std::floor( preview.Height * scale ) ) );
    }
}

namespace {
    // What the mouse was last pointing at, and when. Hints are collected while the settings window
    // draws and consumed by DrawPinned afterwards, so only the winning image is drawn.
    std::string s_HintName;
    std::string s_HintCaption;
    double s_HintTime = -1.0;
}

std::string ImPreview::NameOfToggle( std::string_view name, bool value ) {
    std::string out{ name };
    out += value ? "_On" : "_Off";
    return out;
}

void ImPreview::Hint( std::string_view name, std::string_view caption ) {
    if ( name.empty() ) {
        return;
    }
    s_HintName.assign( name );
    s_HintCaption.assign( caption );
    s_HintTime = ImGui::GetTime();
}

void ImPreview::DrawPinned( const ImVec2& anchorMin, const ImVec2& anchorMax ) {
    // Keep the panel up briefly after the mouse leaves a row, so crossing the gap between two rows
    // doesn't make it blink.
    constexpr double lingerSeconds = 0.15;
    if ( s_HintTime < 0.0 || ImGui::GetTime() - s_HintTime > lingerSeconds ) {
        return;
    }

    const auto tile = std::ranges::find( SheetTiles, std::string_view{ s_HintName }, &SheetTile::Name );
    if ( tile == std::end( SheetTiles ) ) {
        return;
    }
    GfxTexture* sheet = GetSheet();
    if ( !sheet ) {
        return;
    }
    const ImTextureID textureId = ToImTextureID( sheet );
    if ( !textureId ) {
        return;   // backend without ImGui texture support
    }

    const ImVec2 imageSize = FitSize( *tile );
    const ImGuiStyle& style = ImGui::GetStyle();
    const float width = imageSize.x + style.WindowPadding.x * 2.0f;
    const ImVec2 workPos = ImGui::GetMainViewport()->WorkPos;
    const ImVec2 workSize = ImGui::GetMainViewport()->WorkSize;

    // Pinned beside the settings window, flipping to its other side when there is no room.
    float x = anchorMax.x + style.ItemSpacing.x;
    if ( x + width > workPos.x + workSize.x ) {
        x = anchorMin.x - style.ItemSpacing.x - width;
    }
    x = std::clamp( x, workPos.x, std::max( workPos.x, workPos.x + workSize.x - width ) );

    ImGui::SetNextWindowPos( ImVec2( x, anchorMin.y ) );
    ImGui::SetNextWindowBgAlpha( 0.95f );
    constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize
        | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoCollapse
        | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings
        | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs;
    if ( ImGui::Begin( "##SettingPreview", nullptr, flags ) ) {
        ImGui::Image( textureId, imageSize,
            ImVec2( tile->X / static_cast<float>( SheetWidth ), tile->Y / static_cast<float>( SheetHeight ) ),
            ImVec2( ( tile->X + tile->Width ) / static_cast<float>( SheetWidth ),
                ( tile->Y + tile->Height ) / static_cast<float>( SheetHeight ) ) );
        if ( !s_HintCaption.empty() ) {
            ImGui::TextUnformatted( s_HintCaption.c_str() );
        }
    }
    ImGui::End();
}

void ImPreview::Reset() {
    s_Sheet.reset();
    s_SheetFailed = false;
    s_HintTime = -1.0;
}
