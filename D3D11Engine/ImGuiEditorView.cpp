#include "pch.h"
#include "ImGuiEditorView.h"
#include "zCMaterial.h"
#include "Engine.h"
#include "GothicAPI.h"
#include "ImGuiShim.h"
#include "BaseGraphicsEngine.h"
#include "BaseLineRenderer.h"
#include "GVegetationBox.h"
#include "oCGame.h"
#include "zCVob.h"
#include "zCCamera.h"
#include "D3D7\MyDirectDrawSurface7.h"
#include "D3D11Texture.h"
#include "zCModel.h"
#include "WidgetContainer.h"
#include "WorldConverter.h"
#include "D3D12Engine/D3D12Texture.h"
#include "WorldMeshSection.h"
#include "WorldTessOverrides.h"
#include "TextureStreamer.h"

static XMFLOAT3 GetCameraPosition() {
    if (oCGame::GetGame() && oCGame::GetGame()->_zCSession_camVob) {
        return oCGame::GetGame()->_zCSession_camVob->GetPositionWorld();
    }
    return XMFLOAT3(0, 0, 0);
}

static XMVECTOR GetCameraPositionXM() {
    auto position = GetCameraPosition();
    return XMLoadFloat3(&position);
}

static ImTextureID GetImTextureIdFromGfx( GfxTexture* tex) {
    switch (Engine::GraphicsEngine->GetBackendAPI())
    {
    case EGraphicsEngineBackend::D3D11:
        return (ImTextureID)(intptr_t)D3D11Texture::From(tex)->GetShaderResourceView().Get();
    case EGraphicsEngineBackend::D3D12:
        if (auto d3d12 = D3D12Texture::From(tex)) {
            if (d3d12->GetSrvSlot() != 0xFFFFFFFFu) {
                return (ImTextureID)d3d12->GetSrvGpuHandle().ptr;
            }
        }
        return ImTextureID{};
    case EGraphicsEngineBackend::Vulkan:
        if (auto texture = D3D12Texture::From(tex)) {
            if (texture->GetSrvSlot() != 0xFFFFFFFFu) {
                return Engine::ImGuiHandle->GetVulkanTextureId(texture->GetSrvGpuHandle());
            }
        }
        return ImTextureID{};
    default:
        return ImTextureID{};
    }
    return ImTextureID{};
}

ImGuiEditorView::ImGuiEditorView() {
    IsEnabled = false;
    Mode = EM_IDLE;
    
    DraggedBoxMinLocal = XMFLOAT3(-700, -500, -700);
    DraggedBoxMaxLocal = XMFLOAT3(700, 500, 700);
    DraggedBoxCenter = XMFLOAT3(0, 0, 0);

    memset(SelectedTriangle, 0, sizeof(SelectedTriangle));

    Selection.Reset();

    TracedMesh = nullptr;
    TracedMaterial = nullptr;
    TracedVobInfo = nullptr;
    TracedSkeletalVobInfo = nullptr;
    TracedVegetationBox = nullptr;
    TracedPosition = XMFLOAT3(0, 0, 0);
    
    CPitch = 0.0f;
    CYaw = 0.0f;
    VegLastUniformScale = 1.0f;
    memset(&CStartWorld, 0, sizeof(CStartWorld));

    CStartMousePosition.x = CStartMousePosition.y = 0;
    MMovedAfterClick = false;
    MMWDelta = 0.0f;

    SelectedSomething = false;

    // Vegetation settings
    VegRestrictByTexture = false;
    VegCircularShape = false;
    VegBrushActive = false;
    SelectTrianglesOnly = false;

    // Slider defaults
    SelectedVegSize = 1.0f;
    SelectedVegAmount = 1.0f;
    SelectedTexNrmStr = 1.0f;
    SelectedTexSpecIntens = 1.0f;
    SelectedTexSpecPower = 90.0f;
    SelectedMeshTessAmount = 1.0f;
    SelectedMeshRoundness = 0.0f;
    SelectedMeshDisplacement = 1.0f;
    SelectedTessMesh = UINT_MAX;
    SelectedTessSectionX = SelectedTessSectionY = 0;

    MainTabIndex = 0;
    SelectionTabIndex = 0;
    ShowVobSettingsDialog = false;
    ShowMaterialInfoDialog = false;

    Widgets = new WidgetContainer;
}

ImGuiEditorView::~ImGuiEditorView() {
    delete Widgets;
}

void ImGuiEditorView::Render() {
    if (!IsEnabled) {
        return;
    }

    RenderMainPanel();

    RenderVobSettingsDialog();
}

void ImGuiEditorView::RenderMainPanel() {
    // Set window position to the left side
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(370, 800), ImGuiCond_FirstUseEver);

    if (ImGui::Begin("GD3D11 Editor", nullptr, ImGuiWindowFlags_NoCollapse)) {
        
        // Display mode and help text
        const char* modeText = "";
        switch (Mode) {
        case EM_IDLE:
            modeText = "Mode: Idle";
            break;
        case EM_SELECT_POLY:
            modeText = "Mode: Select Polygon";
            break;
        case EM_PLACE_VEGETATION:
            modeText = "Mode: Place Vegetation";
            break;
        case EM_REMOVE_VEGETATION:
            modeText = "Mode: Remove Vegetation";
            break;
        }
        ImGui::Text("%s", modeText);

        // Camera position
        XMFLOAT3 camPos = GetCameraPosition();
        ImGui::Text("Pos: %.0f, %.0f, %.0f", camPos.x, camPos.y, camPos.z);

        // Time
        if (oCGame::GetGame() && oCGame::GetGame()->_zCSession_world) {
            float time = oCGame::GetGame()->_zCSession_world->GetSkyControllerOutdoor()->GetMasterTime();
            ImGui::Text("Time: %.2f", time);
        }

        ImGui::Text("Wetness: %.2f", Engine::GAPI->GetSceneWetness());

        ImGui::Separator();

        // Help text
        ImGui::TextWrapped(
            "Controls:\n"
            "LMB - Move Forward/Strafe\n"
            "RMB - Look Around\n"
            "MMB/LMB+RMB - Pan\n"
            "Mousewheel - Zoom\n"
            "F1 - Close editor\n"
            "Shift-Click - Place Hero"
        );

        ImGui::Separator();

        // Main tabs
        if (ImGui::BeginTabBar("MainTabs")) {
            if (ImGui::BeginTabItem("Vegetation")) {
                MainTabIndex = 0;
                RenderVegetationTab();
                RenderVegetationSelectionPanel();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Selection")) {
                MainTabIndex = 1;
                RenderSelectionTab();
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }

        ImGui::Separator();

        // Save/Load buttons
        if (ImGui::Button("Save Level", ImVec2(125, 30))) {
            Engine::GAPI->SaveCustomZENResources();
        }
        ImGui::SameLine();
        if (ImGui::Button("Load Level", ImVec2(125, 30))) {
            Selection.Reset();
            SelectionTabIndex = 0;
            Engine::GAPI->LoadCustomZENResources();
        }
    }
    ImGui::End();
}

void ImGuiEditorView::RenderVegetationTab() {
    if (Mode == EM_PLACE_VEGETATION) {
        if (ImGui::Button("Stop Painting", ImVec2(125, 30))) {
            SetEditorMode(EM_IDLE);
        }
    } else if (ImGui::Button("Paint Vegetation", ImVec2(125, 30))) {
        MMWDelta = 0;
        SetEditorMode(EM_PLACE_VEGETATION);
    }
    ImGui::SameLine();
    if (ImGui::Button("Fill Selection", ImVec2(125, 30))) {
        if (Selection.SelectedMesh && !FindVegetationFromMeshInfo(Selection.SelectedMesh)) {
            Logging::Inf( "Filling selected mesh with vegetation" );

            GVegetationBox* box = new GVegetationBox;
            if (XR_SUCCESS == box->InitVegetationBox(Selection.SelectedMesh, "", 1.0f, 1.0f, Selection.SelectedMaterial->GetTextureSingle())) {
                Engine::GAPI->AddVegetationBox(box);
            } else {
                delete box;
            }
        }
    }

    ImGui::Checkbox("Texture aware", &VegRestrictByTexture);
    ImGui::Checkbox("Circular shape", &VegCircularShape);

    ImGui::Spacing();

    if (Mode == EM_REMOVE_VEGETATION) {
        if (ImGui::Button("Stop Removing", ImVec2(125, 30))) {
            SetEditorMode(EM_IDLE);
        }
    } else {
        if (ImGui::Button("Remove", ImVec2(125, 30))) {
            MMWDelta = 0;
            SetEditorMode(EM_REMOVE_VEGETATION);
        }
    }
}

void ImGuiEditorView::RenderSelectionTab() {
    ImGui::Checkbox("Select Triangles Only", &SelectTrianglesOnly);

    ImGui::Separator();

    // Selection sub-tabs
    if (ImGui::BeginTabBar("SelectionTabs")) {
        if (ImGui::BeginTabItem("Texture")) {
            SelectionTabIndex = 0;
            RenderTextureSelectionPanel();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
}

void ImGuiEditorView::RenderTextureSelectionPanel() {
    // Thumbnail image, resolved per frame: a texture purge (e.g. toggling normal maps) frees the engine texture
    GfxTexture* thumbnail = nullptr;
    if (zCTexture* tx = Selection.SelectedMaterial ? Selection.SelectedMaterial->GetTextureSingle() : nullptr) {
        // With texture streaming a texture never goes through CacheIn, so its surface stays empty.
        TextureStreamer::Resident streamed;
        if (TextureStreamer::Peek(tx, streamed) == TextureStreamer::Result::Ready) {
            thumbnail = streamed.Diffuse;
        } else if (MyDirectDrawSurface7* surface = tx->GetSurface(); surface && surface->IsSurfaceReady()) {
            thumbnail = surface->GetEngineTexture();
        }
    }
    if (ImTextureID id = thumbnail ? GetImTextureIdFromGfx(thumbnail) : ImTextureID{}) {
        ImGui::Image(id, ImVec2(128, 128));
    } else {
        ImGui::Dummy(ImVec2(128, 128));
    }

    // Texture name
    if (Selection.SelectedMaterial && Selection.SelectedMaterial->GetTextureSingle()) {
        ImGui::TextUnformatted(Selection.SelectedMaterial->GetTextureSingle()->GetNameWithoutExt().c_str());
    } else {
        ImGui::TextUnformatted("No texture selected");
    }

    ImGui::Separator();

    // Texture properties
    bool matChanged = false;
    ImGui::TextUnformatted("Normalmap:");
    ImGui::SameLine(80);
    if (ImGui::SliderFloat("##NrmStr", &SelectedTexNrmStr, -2.0f, 2.0f, "%.2f")) {
        matChanged = true;
    }

    ImGui::TextUnformatted("Spec intens:");
    ImGui::SameLine(80);
    if (ImGui::SliderFloat("##SpecIntens", &SelectedTexSpecIntens, 0.0f, 5.0f, "%.2f")) {
        matChanged = true;
    }

    ImGui::TextUnformatted("Spec power:");
    ImGui::SameLine(80);
    if (ImGui::SliderFloat("##SpecPower", &SelectedTexSpecPower, 0.1f, 200.0f, "%.1f")) {
        matChanged = true;
    }
    
    if (matChanged) {
        if (Selection.SelectedMaterial && Selection.SelectedMaterial->GetTextureSingle()) {
            MaterialInfo* info = Engine::GAPI->GetMaterialInfoFrom(Selection.SelectedMaterial);
            if (info) {
                info->buffer.NormalmapStrength = SelectedTexNrmStr;
                info->buffer.SpecularIntensity = SelectedTexSpecIntens;
                info->buffer.SpecularPower = SelectedTexSpecPower;
                
                auto matName = Selection.SelectedMaterial->GetNameView();
                if (matName.empty()) {
                    // TODO: see how its loaded and then compute the same write-path
                    matName = Selection.SelectedMaterial->GetTextureSingle()->GetNameWithoutExtView();
                }
                info->WriteToFile(Selection.SelectedMaterial->GetTextureSingle()->GetNameWithoutExtView());
            }
        }
    }

    // Per-material roughness (D3D12/Vulkan): picks the same 1x1 ORM steps as the default roughness.
    bool roughChanged = false;
    ImGui::TextUnformatted("Roughness:");
    ImGui::SameLine(80);
    if (ImGui::Checkbox("Override##RoughOverride", &SelectedTexRoughOverride)) {
        roughChanged = true;
    }
    ImGui::BeginDisabled(!SelectedTexRoughOverride);
    if (ImGui::SliderFloat("##RoughValue", &SelectedTexRoughness, DefaultRoughness::kMin, DefaultRoughness::kMax, "%.2f")) {
        SelectedTexRoughness = DefaultRoughness::ForStep(DefaultRoughness::StepFor(SelectedTexRoughness));
    }
    roughChanged |= ImGui::IsItemDeactivatedAfterEdit();
    ImGui::EndDisabled();
    ImGui::TextDisabled("(only for materials without an _FX/_ORM map; D3D12/Vulkan)");
    if (Selection.SelectedMaterial) {
        zCTexture* roughTex = Selection.SelectedMaterial->GetTextureSingle();
        MyDirectDrawSurface7* roughSurface = roughTex && roughTex->GetCacheState() == zRES_CACHED_IN ? roughTex->GetSurface() : nullptr;
        if (roughSurface && roughSurface->GetFxMap()) {
            ImGui::TextDisabled("This texture has an _FX/_ORM map: the map takes precedence.");
        }
    }

    if (roughChanged && Selection.SelectedMaterial && Selection.SelectedMaterial->GetTextureSingle()) {
        if (MaterialInfo* info = Engine::GAPI->GetMaterialInfoFrom(Selection.SelectedMaterial)) {
            info->buffer.Roughness = SelectedTexRoughOverride ? SelectedTexRoughness : -1.0f;
            g_MaterialInfoEpoch.fetch_add(1, std::memory_order_relaxed);
            info->WriteToFile(Selection.SelectedMaterial->GetTextureSingle()->GetNameWithoutExtView());
        }
    }

    RenderWorldTessellationGroup();
}

void ImGuiEditorView::RenderWorldTessellationGroup() {
    auto& overrides = GetWorldTessOverrides();
    if (!Selection.SelectedMesh || SelectedTessMesh >= overrides.GetMeshCount()) {
        return;
    }

    ImGui::Separator();
    ImGui::TextUnformatted("World tessellation");
    ImGui::Text("Section %d/%d  %s", SelectedTessSectionX, SelectedTessSectionY, SelectedTessKey.c_str());

    const auto& rs = Engine::GAPI->GetRendererState().RendererSettings;
    if (!Engine::IsModernBackend()) {
        ImGui::TextWrapped("Needs the D3D12 or Vulkan backend.");
    } else if (!rs.VertexPulling) {
        ImGui::TextWrapped("Needs Vertex Pulling to be enabled.");
    } else if (!rs.WorldTessellation) {
        ImGui::TextWrapped("World Tessellation is off in the settings; values are stored but not visible.");
    }

    // Applied on slider release: every change rebuilds the GPU table.
    ImGui::TextUnformatted("Roundness:");
    ImGui::SameLine(80);
    ImGui::SliderFloat("##TessRoundness", &SelectedMeshRoundness, 0.0f, 1.0f, "%.2f");
    bool changed = ImGui::IsItemDeactivatedAfterEdit();

    ImGui::TextUnformatted("Tessellation:");
    ImGui::SameLine(80);
    ImGui::SliderFloat("##TessFactor", &SelectedMeshTessAmount, 0.0f, 8.0f, "%.2f");
    changed |= ImGui::IsItemDeactivatedAfterEdit();

    ImGui::TextUnformatted("Displacement:");
    ImGui::SameLine(80);
    ImGui::SliderFloat("##TessDisplacement", &SelectedMeshDisplacement, 0.0f, 4.0f, "%.2f");
    changed |= ImGui::IsItemDeactivatedAfterEdit();

    if (changed) {
        WorldTessParams p = overrides.Get(SelectedTessMesh);
        p.Roundness = SelectedMeshRoundness;
        p.Factor = SelectedMeshTessAmount;
        p.Displacement = SelectedMeshDisplacement;
        overrides.Set(SelectedTessMesh, p);
    }

    zCTexture* meshTex = overrides.GetMeshTexture(SelectedTessMesh);
    TextureStreamer::Resident streamed;
    const bool isStreamed = meshTex && TextureStreamer::Peek(meshTex, streamed) == TextureStreamer::Result::Ready;
    MyDirectDrawSurface7* heightSurface = meshTex && meshTex->GetCacheState() == zRES_CACHED_IN ? meshTex->GetSurface() : nullptr;
    if (Engine::IsModernBackend() && isStreamed) {
        // A streamed texture (never cached in) brings its maps along once its full chain is in.
        ImGui::TextUnformatted(streamed.Height ? "Height map: loaded (streamed)"
                               : streamed.FullRes ? "Height map: none"
                               : "Height map: not loaded yet (streaming)");
    } else if (!Engine::IsModernBackend() || !heightSurface || !heightSurface->HasHeightmapFile()) {
        ImGui::TextUnformatted("Height map: none");
    } else {
        ImGui::TextUnformatted(heightSurface->GetHeightmap() ? "Height map: loaded" : "Height map: not loaded");
    }

    zCTexture* tex = Selection.SelectedMaterial ? Selection.SelectedMaterial->GetTextureSingle() : nullptr;
    if (tex && ImGui::Button("Apply to all meshes with this texture")) {
        WorldTessParams p = overrides.Get(SelectedTessMesh);
        p.Roundness = SelectedMeshRoundness;
        p.Factor = SelectedMeshTessAmount;
        p.Displacement = SelectedMeshDisplacement;
        overrides.SetForTexture(tex, p);
    }
    if (ImGui::Button("Reset mesh")) {
        overrides.ResetMesh(SelectedTessMesh);
        SelectedMeshRoundness = 0.0f;
        SelectedMeshTessAmount = 1.0f;
        SelectedMeshDisplacement = 1.0f;
    }

    if (overrides.IsDirty()) {
        ImGui::TextWrapped("Unsaved changes: press Save Level.");
    }
}

void ImGuiEditorView::RenderVegetationSelectionPanel() {
    const size_t selCount = Selection.SelectedVegetationBoxes.size();

    if (selCount > 1) {
        ImGui::Text("%zu patches selected", selCount);
    }
    ImGui::TextWrapped("Ctrl+Click a patch to add/remove it from the selection.");
    ImGui::Spacing();

    ImGui::Text("Vegetation size:");
    if (ImGui::SliderFloat("##VegSize", &SelectedVegSize, 0.0f, 3.0f, "%.2f")) {
        if (!Selection.SelectedVegetationBoxes.empty()) {
            float factor = 1 + (SelectedVegSize - VegLastUniformScale);
            for (GVegetationBox* box : Selection.SelectedVegetationBoxes)
                box->ApplyUniformScaling(factor);
            VegLastUniformScale = SelectedVegSize;
        }
    }

    ImGui::Text("Vegetation density:");
    if (ImGui::SliderFloat("##VegAmount", &SelectedVegAmount, 0.0f, 20.0f, "%.2f")) {
        for (GVegetationBox* box : Selection.SelectedVegetationBoxes) {
            XMFLOAT3 min, max;
            box->GetBoundingBox(&min, &max);
            box->ResetVegetationWithDensity(SelectedVegAmount);
            box->SetBoundingBox(min, max);
        }
    }

    bool anyModified = false;
    for (GVegetationBox* box : Selection.SelectedVegetationBoxes) {
        if (box->HasBeenModified()) { anyModified = true; break; }
    }
    if (anyModified) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 0, 0, 1));
        ImGui::TextWrapped("You may lose changes made to the volume after changing its density!");
        ImGui::PopStyleColor();
    }
}

void ImGuiEditorView::RenderVobSettingsDialog() {
    
    if (Selection.SelectedVobInfo || Selection.SelectedSkeletalVob) {
        ImGui::SetNextWindowPos(ImVec2(320, 10), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSize(ImVec2(300, 400), ImGuiCond_FirstUseEver);
        if (ImGui::Begin("Vob Settings", &ShowVobSettingsDialog, ImGuiWindowFlags_NoCollapse)) {
            if (Selection.SelectedVobInfo) {
                ImGui::Text("Vob: %s", Selection.SelectedVobInfo->Vob->GetName().c_str());
                // Add more vob settings here as needed
            } else if (Selection.SelectedSkeletalVob) {
                ImGui::Text("Skeletal Vob: %s", Selection.SelectedSkeletalVob->Vob->GetName().c_str());
                // Add more skeletal vob settings here as needed
            } else {
                ImGui::Text("No vob selected");
            }
        }
        ImGui::End();
    }
    if (Selection.SelectedMaterial) {
        ImGui::SetNextWindowPos(ImVec2(320, 10), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSize(ImVec2(300, 400), ImGuiCond_FirstUseEver);
        if (ImGui::Begin("Material Info", &ShowMaterialInfoDialog, ImGuiWindowFlags_NoCollapse)) {
            const auto mat = Selection.SelectedMaterial;
            static std::string builder = "__________________________________________________";

            ImGui::Text("%s: %s", "Name", mat->__GetName().Length() ? mat->__GetName().ToChar() : "<NO NAME>");
            builder.clear();
            builder.append(magic_enum::enum_name(static_cast<zTMat_Group>(mat->GetMatGroup())));
            ImGui::Text("%s: %s", "Group", builder.c_str());
            builder.clear();
            builder.append(magic_enum::enum_name(mat->GetWaveMode()));
            ImGui::Text("%s: %s", "Wave Mode", builder.c_str());
            ImGui::Text("%s: %f", "Wave Speed", mat->GetWaveSpeed());
            ImGui::Text("%s: %f", "Wave Max Amplitude", mat->GetWaveMaxAmplitude());
            ImGui::Text("%s: %f", "Wave Grid Size", mat->GetWaveGridSize());
            const auto col = zColor( mat->GetColor() );
            ImGui::Text("%s: r(%d), g(%d), b(%d), a(%d)", "Color", col.bgra.r, col.bgra.g, col.bgra.b, col.bgra.alpha );
            ImGui::SeparatorText("Flags");
            const auto& flags = mat->GetFlags();
            ImGui::Text("%s: %d", "smooth", flags.smooth);
            ImGui::Text("%s: %d", "dontUseLightmaps", flags.dontUseLightmaps);
            ImGui::Text("%s: %d", "texAniMap", flags.texAniMap);
            ImGui::Text("%s: %d", "lodDontCollapse", flags.lodDontCollapse);
            ImGui::Text("%s: %d", "noCollDet", flags.noCollDet);
            ImGui::Text("%s: %d", "forceOccluder", flags.forceOccluder);
            ImGui::Text("%s: %d", "m_bEnvironmentalMapping", flags.m_bEnvironmentalMapping);
            ImGui::Text("%s: %d", "polyListNeedsSort", flags.polyListNeedsSort);
            ImGui::Text("%s: %d", "matUsage", flags.matUsage);
            ImGui::Text("%s: %d", "libFlag", flags.libFlag);
            builder.clear();
            builder.append(magic_enum::enum_name(flags.rndAlphaBlendFunc));
            ImGui::Text("%s: %s", "rndAlphaBlendFunc", builder.c_str());
            ImGui::Text("%s: %d", "m_bIgnoreSun", flags.m_bIgnoreSun);
        }
        ImGui::End();
    }
}

void ImGuiEditorView::Update(float deltaTime) {
    // Vegetation boxes have no handle; GothicAPI frees them all at once (ResetVegetation, also on every world load).
    const uint32_t generation = Engine::GAPI->GetWorldGeneration();
    if (VegetationGeneration != generation) {
        VegetationGeneration = generation;
        Selection.SelectedVegetationBox = nullptr;
        Selection.SelectedVegetationBoxes.clear();
        TracedVegetationBox = nullptr;
        StrokeBoxes.clear();
        VegBrushActive = false;
    }

    if (!IsEnabled/* || Engine::AntTweakBar->GetActive()*/)
        return;

    Widgets->Render();

    // D3D12/Vulkan outline the selection from the visibility buffer; without one the line overlays stand in.
    GpuOutline = UpdateHighlight();
    if (Selection.SelectedMesh && !GpuOutline) {
        VisualizeMeshInfo(Selection.SelectedMesh, XMFLOAT4(1, 0, 0, 1));
    }

    for (GVegetationBox* box : Selection.SelectedVegetationBoxes) {
        // Highlight the primary box in red, the rest in orange so the user can
        // tell which one drives the displayed slider values.
        XMFLOAT4 c = (box == Selection.SelectedVegetationBox) ? XMFLOAT4(1, 0, 0, 1) : XMFLOAT4(1, 0.5f, 0, 1);
        box->VisualizeGrass(c);
    }

    // Check if ImGui wants the mouse
    ImGuiIO& io = ImGui::GetIO();
    if (io.WantCaptureMouse || io.WantCaptureKeyboard) {
        return;
    }

    bool ctrlHeld = io.KeyCtrl;

    // Dragging the move gizmo: it warps the cursor every frame, which must neither pick nor fly the camera.
    if (Widgets->IsWidgetClicked()) {
        return;
    }

    // Handle selection and placement modes
    if (Mode == EM_PLACE_VEGETATION) {
        // Acts like a paint brush: visualizes the brush and paints while LMB is
        // held. Runs even while the mouse is moving (so dragging paints instead
        // of moving the camera).
        DoVegetationPlacement();
    } else if (!MMovedAfterClick) {
        if (Mode == EM_SELECT_POLY || Mode == EM_IDLE) {
            DoSelection();
        }
    } else if (Mode == EM_REMOVE_VEGETATION) {
        DoVegetationRemove();
    } else if (!ctrlHeld) {
        // Clicked and moving - editor movement
        DoEditorMovement();
    }
}

void ImGuiEditorView::DoVegetationRemove() {
    XMFLOAT3 hit;
    XMFLOAT3 hitTri[3];

    float removeRange = 250.0f * (1.0f + MMWDelta * 0.01f);

    ImGuiIO& io = ImGui::GetIO();
    bool leftDown = io.MouseDown[0];
    bool rightDown = io.MouseDown[1];
    bool ctrlHeld = io.KeyCtrl;
    
    if (Selection.SelectedVegetationBox) {
        if (CursorWorldHit(hit, nullptr, hitTri)) {
            XMFLOAT4 c;

            // Do this when only Mouse1 and CTRL are pressed
            if (leftDown && !rightDown && ctrlHeld) {
                Selection.SelectedVegetationBox->RemoveVegetationAt(hit, removeRange);

                // Delete if empty
                if (Selection.SelectedVegetationBox->IsEmpty()) {
                    GVegetationBox* removed = Selection.SelectedVegetationBox;
                    Engine::GAPI->RemoveVegetationBox(removed);
                    Selection.RemoveVegetationBox(removed);
                    DoSelection();
                }

                c = XMFLOAT4(1, 0, 0, 1);
            } else {
                c = XMFLOAT4(1, 1, 1, 1);
            }

            Engine::GraphicsEngine->GetLineRenderer()->AddAABB(hit, XMFLOAT3(removeRange, removeRange, removeRange), c);
        }
    }
}

void ImGuiEditorView::DoVegetationPlacement() {
    XMFLOAT3 hit;
    XMFLOAT3 hitTri[3] = {};

    TracedTexture = "";

    // Check for restricted by texture
    std::string* rtp = nullptr;
    if (VegRestrictByTexture)
        rtp = &TracedTexture;

    ImGuiIO& io = ImGui::GetIO();
    bool leftDown = io.MouseDown[0];

    // Trace the worldmesh from the cursor
    if (CursorWorldHit(hit, rtp, hitTri)) {
        // Update the position if successful
        DraggedBoxCenter = hit;

        // Compute the brush footprint
        XMFLOAT3 minAABB;
        XMFLOAT3 maxAABB;
        XMStoreFloat3(&minAABB, XMLoadFloat3(&DraggedBoxCenter) + XMLoadFloat3(&DraggedBoxMinLocal) * (1 + MMWDelta * 0.01f));
        XMStoreFloat3(&maxAABB, XMLoadFloat3(&DraggedBoxCenter) + XMLoadFloat3(&DraggedBoxMaxLocal) * (1 + MMWDelta * 0.01f));

        // Paint while the left mouse button is held, but only where there is no
        // vegetation yet so we don't over-draw existing regions.
        XMFLOAT4 brushColor(1, 1, 1, 1);
        if (leftDown) {
            // Lock onto the texture under the cursor at the start of the stroke.
            // When "texture aware" is enabled we only paint where the traced
            // texture matches it, ignoring all others.
            if (!VegBrushActive) {
                VegBrushActive = true;
                VegBrushTexture = TracedTexture;
            }

            bool textureMismatch = VegRestrictByTexture && TracedTexture != VegBrushTexture;

            // Only refuse to paint where there really is grass close to the cursor. Scaling the range
            // with the brush keeps a stroke from stacking boxes on top of each other, while a smaller
            // brush can still be used to patch up holes inside an existing box.
            const float coverRange = (maxAABB.x - minAABB.x) * 0.10f;

            if (VegetationCoversPosition(hit, coverRange) || textureMismatch) {
                // Already covered or wrong texture - show red, don't paint here
                brushColor = XMFLOAT4(1, 0, 0, 1);
            } else {
                if (GVegetationBox* placed = PlaceVegetationBox(minAABB, maxAABB))
                    StrokeBoxes.push_back(placed);
                brushColor = XMFLOAT4(0, 1, 0, 1);
            }
        }
        Engine::GraphicsEngine->GetLineRenderer()->AddAABBMinMax(minAABB, maxAABB, brushColor);

        // Visualize triangle
        XMVECTOR nrm = Toolbox::ComputeNormal(hitTri[0], hitTri[1], hitTri[2]);
        XMFLOAT3 hitTri0_XMFLOAT3;
        XMFLOAT3 hitTri1_XMFLOAT3;
        XMFLOAT3 hitTri2_XMFLOAT3;
        XMStoreFloat3(&hitTri0_XMFLOAT3, XMLoadFloat3(&hitTri[0]) + nrm);
        XMStoreFloat3(&hitTri1_XMFLOAT3, XMLoadFloat3(&hitTri[1]) + nrm);
        XMStoreFloat3(&hitTri2_XMFLOAT3, XMLoadFloat3(&hitTri[2]) + nrm);
        Engine::GraphicsEngine->GetLineRenderer()->AddTriangle(hitTri0_XMFLOAT3, hitTri1_XMFLOAT3, hitTri2_XMFLOAT3);
    }
}

GVegetationBox* ImGuiEditorView::FindVegetationFromMeshInfo(MeshInfo* info) {
    for (GVegetationBox* vegetationBox : Engine::GAPI->GetVegetationBoxes()) {
        if (vegetationBox->GetWorldMeshPart() == info)
            return vegetationBox;
    }

    return nullptr;
}

void ImGuiEditorView::DoSelection() {
    HoverItem = {};
    TracedTexture = "";
    TracedSkeletalVobInfo = nullptr;
    TracedVobInfo = nullptr;
    TracedMaterial = nullptr;
    TracedVegetationBox = nullptr;

    enum class EHit { None, Vegetation, World, Skeletal, Vob };
    EHit winner = EHit::None;
    XMFLOAT3 hitWorld(FLT_MAX, FLT_MAX, FLT_MAX);
    XMFLOAT3 hitTri[3] = {};
    bool hasTri = false;
    MeshInfo* hitMesh = nullptr;
    zCMaterial* hitMaterial = nullptr, *hitMaterialVob = nullptr;
    GVegetationBox* tVegBox = nullptr;
    VobInfo* tVob = nullptr;
    SkeletalVobInfo* tSkelVob = nullptr;

    // D3D12/Vulkan with the visibility buffer: the object under the cursor is a readback, a few frames behind
    // the cursor, and the only answer: no ray casts. Only a backend without one (D3D11) traces on the CPU.
    VisPickHit pick;
    const POINT cursor = Engine::GAPI->GetCursorPosition();
    const bool visPick = Engine::GraphicsEngine->PickVisibilityBuffer(cursor.x, cursor.y, pick);
    bool picked = false;
    if (visPick && pick.Valid) {
        picked = true;
        switch (pick.Kind) {
        case VisPickHit::EKind::None:
            break;   // sky, water, particles: nothing to select
        case VisPickHit::EKind::Vegetation:
            tVegBox = pick.VegetationBox;
            winner = EHit::Vegetation;
            break;
        case VisPickHit::EKind::WorldMesh:
            hitWorld = pick.Position;
            hitMesh = pick.Mesh;
            hitMaterial = pick.Material;
            hasTri = pick.HasTriangle;
            memcpy(hitTri, pick.Triangle, sizeof(hitTri));
            if (hitMaterial && hitMaterial->GetTextureSingle())
                TracedTexture = hitMaterial->GetTextureSingle()->GetNameWithoutExt();
            winner = EHit::World;
            break;
        case VisPickHit::EKind::Skeletal:
            tSkelVob = pick.SkeletalVob;
            winner = tSkelVob ? EHit::Skeletal : EHit::None;
            break;
        case VisPickHit::EKind::Vob:
            tVob = pick.Vob;
            hitMaterialVob = pick.Material;
            winner = tVob ? EHit::Vob : EHit::None;
            break;
        }
    }

    if (!visPick) {
        XMFLOAT3 wDir; XMStoreFloat3(&wDir, Engine::GAPI->UnprojectCursorXM());
        XMFLOAT3 hitVob(FLT_MAX, FLT_MAX, FLT_MAX), hitSkel(FLT_MAX, FLT_MAX, FLT_MAX);

        // Trace mesh-less vegetationboxes. This tests the grass instances themselves, so an empty spot
        // between two boxes lets the click through to whatever is behind it.
        float lenVeg = FLT_MAX;
        tVegBox = TraceVegetationBoxes(GetCameraPosition(), wDir, &lenVeg);

        // Trace vobs
        tVob = Engine::GAPI->TraceStaticMeshVobsBB(GetCameraPosition(), wDir, hitVob, &hitMaterialVob);
        tSkelVob = Engine::GAPI->TraceSkeletalMeshVobsBB(GetCameraPosition(), wDir, hitSkel);

        // Trace the worldmesh from the cursor
        bool hasWorldHit = Engine::GAPI->TraceWorldMesh(GetCameraPosition(), wDir, hitWorld, &TracedTexture, hitTri, &hitMesh, &hitMaterial);
        hasTri = hasWorldHit;

        float lenVob;
        XMStoreFloat(&lenVob, XMVector3Length(GetCameraPositionXM() - XMLoadFloat3(&hitVob)));
        float lenSkel;
        XMStoreFloat(&lenSkel, XMVector3Length(GetCameraPositionXM() - XMLoadFloat3(&hitSkel)));
        float lenWorld = FLT_MAX;
        if (hasWorldHit)
            XMStoreFloat(&lenWorld, XMVector3Length(GetCameraPositionXM() - XMLoadFloat3(&hitWorld)));

        // Vegetation only wins when the grass is actually the nearest thing under the cursor, so it can't
        // steal the selection from a mesh standing in front of it.
        if (tVegBox && lenVeg < lenVob && lenVeg < lenSkel && lenVeg < lenWorld)
            winner = EHit::Vegetation;
        else if (hasWorldHit && lenWorld < lenVob && lenWorld < lenSkel)
            winner = EHit::World;
        else if (tSkelVob && lenSkel < lenVob && lenSkel < lenWorld)
            winner = EHit::Skeletal;
        else if (tVob && lenVob < lenSkel && lenVob < lenWorld)
            winner = EHit::Vob;
    }

    switch (winner) {
    case EHit::None:
        return;

    case EHit::Vegetation:
        TracedVegetationBox = tVegBox;
        TracedVegetationBox->VisualizeGrass(XMFLOAT4(1, 1, 1, 1));
        return;

    case EHit::World:
        TracedPosition = hitWorld;

        if (SelectTrianglesOnly) {
            if (hasTri) {
                memcpy(SelectedTriangle, hitTri, sizeof(SelectedTriangle));

                // Visualize triangle
                FXMVECTOR nrm = Toolbox::ComputeNormal(hitTri[0], hitTri[1], hitTri[2]);
                XMFLOAT3 hitTri0_XMFLOAT3;
                XMFLOAT3 hitTri1_XMFLOAT3;
                XMFLOAT3 hitTri2_XMFLOAT3;
                XMStoreFloat3(&hitTri0_XMFLOAT3, XMLoadFloat3(&hitTri[0]) + nrm);
                XMStoreFloat3(&hitTri1_XMFLOAT3, XMLoadFloat3(&hitTri[1]) + nrm);
                XMStoreFloat3(&hitTri2_XMFLOAT3, XMLoadFloat3(&hitTri[2]) + nrm);
                Engine::GraphicsEngine->GetLineRenderer()->AddTriangle(hitTri0_XMFLOAT3, hitTri1_XMFLOAT3, hitTri2_XMFLOAT3);
            }

            TracedMaterial = hitMaterial;
        } else {
            // Try to find a vegetationbox for this mesh
            TracedVegetationBox = FindVegetationFromMeshInfo(hitMesh);
            if (TracedVegetationBox) {
                if (Selection.SelectedVegetationBox != TracedVegetationBox)
                    TracedVegetationBox->VisualizeGrass(XMFLOAT4(1, 1, 1, 1));
                return; // Vegetation has priority over mesh
            }

            TracedMesh = hitMesh;
            TracedMaterial = hitMaterial;

            if (hitMesh && Selection.SelectedMesh != TracedMesh) {
                HoverItem.WorldMesh = hitMesh;
                if (!GpuOutline) VisualizeMeshInfo(hitMesh);
            }
        }
        return;

    case EHit::Skeletal: {
        TracedSkeletalVobInfo = tSkelVob;
        if (Selection.SelectedSkeletalVob != tSkelVob) HoverItem.SkeletalVob = tSkelVob;
        if (!GpuOutline) {
            XMFLOAT3 minAABB;
            XMFLOAT3 maxAABB;
            XMStoreFloat3(&minAABB, XMVectorSet(TracedSkeletalVobInfo->Vob->GetBBoxLocal().Min.x, TracedSkeletalVobInfo->Vob->GetBBoxLocal().Min.y, TracedSkeletalVobInfo->Vob->GetBBoxLocal().Min.z, 0) + TracedSkeletalVobInfo->Vob->GetPositionWorldXM());
            XMStoreFloat3(&maxAABB, XMVectorSet(TracedSkeletalVobInfo->Vob->GetBBoxLocal().Max.x, TracedSkeletalVobInfo->Vob->GetBBoxLocal().Max.y, TracedSkeletalVobInfo->Vob->GetBBoxLocal().Max.z, 0) + TracedSkeletalVobInfo->Vob->GetPositionWorldXM());
            Engine::GraphicsEngine->GetLineRenderer()->AddAABBMinMax(minAABB, maxAABB, XMFLOAT4(1, 1, 1, 1));
        }

        if (picked && pick.Material)
            TracedMaterial = pick.Material;
        else if (!TracedSkeletalVobInfo->VisualInfo->Meshes.empty())
            TracedMaterial = (*TracedSkeletalVobInfo->VisualInfo->Meshes.begin()).first;
        return;
    }

    case EHit::Vob: {
        TracedVobInfo = tVob;
        TracedMaterial = hitMaterialVob;
        if (Selection.SelectedVobInfo != tVob) HoverItem.Vob = tVob;
        if (GpuOutline) return;

        XMFLOAT3 min_XMFloat3;
        XMFLOAT3 max_XMFloat3;
        XMStoreFloat3(&min_XMFloat3, XMVectorSet(TracedVobInfo->Vob->GetBBoxLocal().Min.x, TracedVobInfo->Vob->GetBBoxLocal().Min.y, TracedVobInfo->Vob->GetBBoxLocal().Min.z, 0) + TracedVobInfo->Vob->GetPositionWorldXM());
        XMStoreFloat3(&max_XMFloat3, XMVectorSet(TracedVobInfo->Vob->GetBBoxLocal().Max.x, TracedVobInfo->Vob->GetBBoxLocal().Max.y, TracedVobInfo->Vob->GetBBoxLocal().Max.z, 0) + TracedVobInfo->Vob->GetPositionWorldXM());
        Engine::GraphicsEngine->GetLineRenderer()->AddAABBMinMax(min_XMFloat3, max_XMFloat3, XMFLOAT4(1, 1, 1, 1));

        if (Selection.SelectedVobInfo != TracedVobInfo && hitMaterialVob) {
            auto meshes = TracedVobInfo->VisualInfo->Meshes.find(hitMaterialVob);
            if (meshes != TracedVobInfo->VisualInfo->Meshes.end() && !meshes->second.empty()) {
                XMFLOAT4X4 world;
                XMStoreFloat4x4(&world, XMMatrixTranspose(XMLoadFloat4x4(TracedVobInfo->Vob->GetWorldMatrixPtr())));
                VisualizeMeshInfo(meshes->second[0].get(), XMFLOAT4(1, 1, 1, 1), false, &world);
            }
        }
        return;
    }
    }
}

bool ImGuiEditorView::UpdateHighlight() {
    EditorHighlight h;
    h.Selected.WorldMesh = Selection.SelectedMesh;
    h.Selected.Vob = Selection.SelectedVobInfo;
    h.Selected.SkeletalVob = Selection.SelectedSkeletalVob;
    h.Hovered.WorldMesh = HoverItem.WorldMesh;
    h.Hovered.Vob = HoverItem.Vob;
    h.Hovered.SkeletalVob = HoverItem.SkeletalVob;
    HoverItem = {};   // DoSelection finds it again while the cursor rests
    return Engine::GraphicsEngine->SetEditorHighlight(h);
}

bool ImGuiEditorView::CursorWorldHit(XMFLOAT3& hit, std::string* texture, XMFLOAT3* tri) {
    VisPickHit pick;
    const POINT cursor = Engine::GAPI->GetCursorPosition();
    if (Engine::GraphicsEngine->PickVisibilityBuffer(cursor.x, cursor.y, pick)) {
        if (!pick.Valid || pick.Kind != VisPickHit::EKind::WorldMesh) return false;
        hit = pick.Position;
        if (texture) {
            *texture = pick.Material && pick.Material->GetTextureSingle()
                ? pick.Material->GetTextureSingle()->GetNameWithoutExt() : std::string();
        }
        if (tri) {
            if (pick.HasTriangle) memcpy(tri, pick.Triangle, sizeof(pick.Triangle));
            else tri[0] = tri[1] = tri[2] = hit;
        }
        return true;
    }
    XMFLOAT3 wDir; XMStoreFloat3(&wDir, Engine::GAPI->UnprojectCursorXM());
    return Engine::GAPI->TraceWorldMesh(GetCameraPosition(), wDir, hit, texture, tri);
}

void ImGuiEditorView::VisualizeMeshInfo(MeshInfo* m, const XMFLOAT4& color, bool showBounds, const XMFLOAT4X4* world) {
    // World meshes dropped their full vertices after upload and serve the slim copy instead; everything
    // else (VOB sub-meshes, BSP node boxes) still has Vertices. Resolved once, not per triangle.
    const std::vector<WorldVertexCPU>* slim = m->GetCpuVertices();
    if ((slim ? slim->empty() : m->Vertices.empty())) {
        return;
    }

    auto position = [&](VERTEX_INDEX idx) -> const float3& {
        return slim ? (*slim)[idx].Position : m->Vertices[idx].Position;
    };
    auto edgeMark = [&](VERTEX_INDEX idx) -> float {
        return slim ? 1.0f : m->Vertices[idx].TexCoord2.x;   // the slim world copy keeps no edge marks
    };

    for (unsigned int i = 0; i < m->Indices.size(); i += 3) {
        XMFLOAT3 tri[3];
        float edge[3];

        tri[0] = position(m->Indices[i]);
        tri[1] = position(m->Indices[i + 1]);
        tri[2] = position(m->Indices[i + 2]);

        edge[0] = edgeMark(m->Indices[i]);
        edge[1] = edgeMark(m->Indices[i + 1]);
        edge[2] = edgeMark(m->Indices[i + 2]);

        if (world) {
            XMMATRIX XMV_world = XMLoadFloat4x4(world);
            XMStoreFloat3(&tri[0], XMVector3TransformCoord(XMLoadFloat3(&tri[0]), XMV_world));
            XMStoreFloat3(&tri[1], XMVector3TransformCoord(XMLoadFloat3(&tri[1]), XMV_world));
            XMStoreFloat3(&tri[2], XMVector3TransformCoord(XMLoadFloat3(&tri[2]), XMV_world));
        }

        if (showBounds) {
            Engine::GraphicsEngine->GetLineRenderer()->AddLine(LineVertex(tri[0], XMFLOAT4(1, edge[0], 0, 1)), LineVertex(tri[1], XMFLOAT4(1, edge[1], 0, 1)));
            Engine::GraphicsEngine->GetLineRenderer()->AddLine(LineVertex(tri[0], XMFLOAT4(1, edge[0], 0, 1)), LineVertex(tri[2], XMFLOAT4(1, edge[2], 0, 1)));
            Engine::GraphicsEngine->GetLineRenderer()->AddLine(LineVertex(tri[1], XMFLOAT4(1, edge[1], 0, 1)), LineVertex(tri[2], XMFLOAT4(1, edge[2], 0, 1)));
        } else {
            Engine::GraphicsEngine->GetLineRenderer()->AddLine(LineVertex(tri[0], color), LineVertex(tri[1], color));
            Engine::GraphicsEngine->GetLineRenderer()->AddLine(LineVertex(tri[0], color), LineVertex(tri[2], color));
            Engine::GraphicsEngine->GetLineRenderer()->AddLine(LineVertex(tri[1], color), LineVertex(tri[2], color));
        }
    }
}

void ImGuiEditorView::OnMouseClick(int button) {
    ImGuiIO& io = ImGui::GetIO();
    bool shiftHeld = io.KeyShift;

    if (button == 0) {
        SelectionTabIndex = 0; // Default to texture tab

        if (shiftHeld) {
            XMFLOAT3 hit;
            if (CursorWorldHit(hit, nullptr, nullptr)) {
                XMFLOAT3 pos = hit;
                Logging::Inf( "Setting player position to: {}", float3(pos).toString() );
                pos.y += 370.0f; // Spawn above ground to avoid getting stuck in terrain
                Engine::GAPI->SetPlayerPosition(pos);
            }
        } else if (Mode == EM_PLACE_VEGETATION) {
            // Painting is handled continuously in DoVegetationPlacement while
            // the left mouse button is held, so nothing to do on click release.
        } else if (Mode == EM_SELECT_POLY || Mode == EM_IDLE) {
            // Ctrl+Click on a vegetation box adds/removes it from the current
            // multi-selection instead of replacing the whole selection.
            bool multiSelectVeg = io.KeyCtrl && TracedVegetationBox;

            if (!multiSelectVeg) {
                // Reset selection and apply what ever has the most priority
                MMWDelta = 0;
                Selection.Reset();

                // VegLastUniformScale = 1.0f;
                // SelectedVegAmount = 1.0f;
                // SelectedVegSize = 1.0f;
            }

            if (multiSelectVeg) {
                Selection.ToggleVegetationBox(TracedVegetationBox);

                SelectionTabIndex = 1; // Vegetation tab

                // Reflect the (new) primary box on the sliders. Scaling is
                // relative, so reset its baseline; this does not modify the box.
                VegLastUniformScale = 1.0f;
                SelectedVegSize = 1.0f;
                if (Selection.SelectedVegetationBox)
                    SelectedVegAmount = Selection.SelectedVegetationBox->GetDensity();
            } else if (TracedVobInfo) {
                Selection.SelectedVobInfo = TracedVobInfo;
                Selection.SelectedMaterial = TracedMaterial;

                ShowVobSettingsDialog = true;
                UpdateSelectionPanel();

                Widgets->ClearSelection();
                Widgets->AddSelection(TracedVobInfo);

            } else if (TracedSkeletalVobInfo) {
                Selection.SelectedSkeletalVob = TracedSkeletalVobInfo;

                ShowVobSettingsDialog = true;
                Selection.SelectedMaterial = TracedMaterial;
                UpdateSelectionPanel();

                Widgets->ClearSelection();
                Widgets->AddSelection(TracedSkeletalVobInfo);
            } else if (TracedVegetationBox) {
                Selection.AddVegetationBox(TracedVegetationBox);

                SelectionTabIndex = 1; // Vegetation tab

                // Show the selected volume's density on the slider
                SelectedVegAmount = TracedVegetationBox->GetDensity();
            } else {
                // Vegetation has priority over mesh
                Selection.SelectedMesh = TracedMesh;
                Selection.SelectedMaterial = TracedMaterial;

                UpdateSelectionPanel();
            }
        }
    }

    if (button == 1) {
        POINT p; GetCursorPos(&p);
        LPARAM lp = static_cast<LPARAM>((p.y << 16) | p.x);

        // Notify the game about a rightclick
        Engine::GAPI->SendMessageToGameWindow(WM_RBUTTONDOWN, 0, lp);
        Engine::GAPI->SendMessageToGameWindow(WM_RBUTTONUP, 0, lp);
    }
}

void ImGuiEditorView::UpdateSelectionPanel() {
    // Update selection panel
    ShowMaterialInfoDialog = Selection.SelectedMaterial != nullptr;
    ShowVobSettingsDialog = Selection.SelectedSkeletalVob != nullptr || Selection.SelectedVobInfo != nullptr;
    
    if (Selection.SelectedMaterial && Selection.SelectedMaterial->GetTextureSingle()) {
        // Load texture settings
        MaterialInfo* info = Engine::GAPI->GetMaterialInfoFrom(Selection.SelectedMaterial);
        if (info) {
            SelectedTexNrmStr = info->buffer.NormalmapStrength;
            SelectedTexSpecIntens = info->buffer.SpecularIntensity;
            SelectedTexSpecPower = info->buffer.SpecularPower;
            SelectedTexRoughOverride = info->buffer.Roughness >= 0.0f;
            if (SelectedTexRoughOverride) {
                SelectedTexRoughness = DefaultRoughness::ForStep(DefaultRoughness::StepFor(info->buffer.Roughness));
            }
        }
    }

    // World tessellation overrides of the selected mesh (looked up once per selection, not per frame)
    SelectedTessMesh = UINT_MAX;
    if (auto* worldMesh = dynamic_cast<WorldMeshInfo*>(Selection.SelectedMesh.Get())) {
        auto& overrides = GetWorldTessOverrides();
        if (worldMesh->TessMeshIndex < overrides.GetMeshCount()
            && overrides.GetMeshInfo(worldMesh->TessMeshIndex, SelectedTessSectionX, SelectedTessSectionY, SelectedTessKey)) {
            SelectedTessMesh = worldMesh->TessMeshIndex;
            const WorldTessParams p = overrides.Get(SelectedTessMesh);
            SelectedMeshRoundness = p.Roundness;
            SelectedMeshTessAmount = p.Factor;
            SelectedMeshDisplacement = p.Displacement;
        }
    }
}

void ImGuiEditorView::ResetEditorCamera() {
    if (!oCGame::GetGame() || !oCGame::GetGame()->_zCSession_camVob)
        return;

    // Save current camera-matrix
    CStartWorld = *oCGame::GetGame()->_zCSession_camVob->GetWorldMatrixPtr();
    
    // Extract yaw and pitch from the camera's current orientation
    // The world matrix is transposed, so we need to handle it accordingly
    XMMATRIX worldMat = XMMatrixTranspose(XMLoadFloat4x4(&CStartWorld));
    
    // Extract forward direction (third column in row-major, or third row in column-major)
    XMFLOAT4X4 worldFloat;
    XMStoreFloat4x4(&worldFloat, worldMat);
    
    // Forward vector is typically the Z-axis of the rotation part
    XMFLOAT3 forward(worldFloat._31, worldFloat._32, worldFloat._33);
    
    // Calculate yaw from the forward vector (angle in XZ plane)
    CYaw = atan2f(forward.x, forward.z);
    
    // Calculate pitch (angle from horizontal)
    float horizontalLength = sqrtf(forward.x * forward.x + forward.z * forward.z);
    CPitch = atan2f(-forward.y, horizontalLength);
    
    // Clamp pitch
    const float maxPitch = XM_PIDIV2 - 0.01f;
    if (CPitch > maxPitch) CPitch = maxPitch;
    if (CPitch < -maxPitch) CPitch = -maxPitch;
}

void ImGuiEditorView::DoEditorMovement() {
    ImGuiIO& io = ImGui::GetIO();
    
    // Use ImGui's mouse delta
    ImVec2 mouseDelta = io.MouseDelta;
    
    bool leftDown = io.MouseDown[0];
    bool rightDown = io.MouseDown[1];
    bool middleDown = io.MouseDown[2];

    // Move the camera-vob
    zCVob* cVob = oCGame::GetGame()->_zCSession_camVob;
    XMFLOAT4X4* m = cVob->GetWorldMatrixPtr();

    float rSpeed = 0.003f;
    float mSpeed = 10.0f;

    XMFLOAT3 position = GetCameraPosition();

    // Clamp pitch to avoid gimbal lock (-89 to +89 degrees)
    auto clampPitch = [this]() {
        const float maxPitch = XM_PIDIV2 - 0.01f;
        if (CPitch > maxPitch) CPitch = maxPitch;
        if (CPitch < -maxPitch) CPitch = -maxPitch;
    };

    // Calculate camera direction vectors based on current yaw and pitch
    // Forward vector in camera space
    XMVECTOR forward = XMVectorSet(
        cosf(CPitch) * sinf(CYaw),
        -sinf(CPitch),
        cosf(CPitch) * cosf(CYaw),
        0.0f
    );
    forward = XMVector3Normalize(forward);

    // Right vector (perpendicular to forward on XZ plane)
    XMVECTOR right = XMVectorSet(cosf(CYaw), 0.0f, -sinf(CYaw), 0.0f);
    right = XMVector3Normalize(right);

    // Up vector (cross product of right and forward)
    XMVECTOR up = XMVector3Cross(forward, right);
    up = XMVector3Normalize(up);

    // Blender-style navigation:
    // Right mouse button: Rotate/Look around (FPS-style)
    // Middle mouse button OR Left+Right: Pan (move sideways and up/down)
    // Left mouse button: Move forward/backward and strafe
    // Mouse wheel: Zoom (move forward/backward)

    if (rightDown && !leftDown && !middleDown) {
        // Right-click only: Rotate camera (look around)
        CYaw += mouseDelta.x * rSpeed;
        CPitch += mouseDelta.y * rSpeed;
        clampPitch();

    } else if (middleDown || (leftDown && rightDown)) {
        // Middle mouse or both buttons: Pan (move in camera-local X/Y plane)
        XMFLOAT3 movement;
        XMStoreFloat3(&movement, (right * -mouseDelta.x + up * mouseDelta.y) * mSpeed);
        position.x += movement.x;
        position.y += movement.y;
        position.z += movement.z;

    } else if (leftDown && !rightDown && !middleDown) {
        // Left-click only: Move forward/backward with Y, strafe with X
        XMFLOAT3 movement;
        XMStoreFloat3(&movement, (forward * -mouseDelta.y + right * -mouseDelta.x) * mSpeed);
        position.x += movement.x;
        position.y += movement.y;
        position.z += movement.z;
    }

    // Build world matrix with rotation and translation
    // The rotation is the inverse of the view rotation (camera looks along -Z in view space)
    XMMATRIX rotationMatrix = XMMatrixRotationRollPitchYaw(CPitch, CYaw, 0.0f);
    XMMATRIX translationMatrix = XMMatrixTranslation(position.x, position.y, position.z);
    XMMATRIX world = rotationMatrix * translationMatrix;

    XMStoreFloat4x4(&*m, XMMatrixTranspose(world));

    // Update camera
    zCCamera::GetCamera()->Activate();

    // Update GAPI
    Engine::GAPI->SetViewTransformXM(Engine::GAPI->GetViewMatrixXM());
}

bool ImGuiEditorView::IsMouseInsideEditorWindow() {
    ImGuiIO& io = ImGui::GetIO();
    return io.WantCaptureMouse;
}

bool ImGuiEditorView::VegetationCoversPosition(const XMFLOAT3& p, float range) {
    for (GVegetationBox* vegetationBox : Engine::GAPI->GetVegetationBoxes()) {
        // Ask for actual grass instances instead of the bounding-box, otherwise painting into a hole
        // inside (or between) existing boxes is impossible - their AABBs cover the hole as well.
        if (vegetationBox->HasVegetationNear(p, range))
            return true;
    }

    return false;
}

GVegetationBox* ImGuiEditorView::PlaceVegetationBox(const XMFLOAT3& minp, const XMFLOAT3& maxp) {
    GVegetationBox::EShape shape = GVegetationBox::S_Box;
    if (VegCircularShape)
        shape = GVegetationBox::S_Circle;

    GVegetationBox* box = new GVegetationBox;
    if (XR_SUCCESS == box->InitVegetationBox(minp, maxp, "", SelectedVegAmount, 1.0f, TracedTexture, shape)) {
        // Apply the size set on the slider (the per-instance scale baseline is 1.0)
        if (SelectedVegSize != 1.0f)
            box->ApplyUniformScaling(SelectedVegSize);
        Engine::GAPI->AddVegetationBox(box);
        return box;
    }

    SAFE_DELETE(box);
    return nullptr;
}

void ImGuiEditorView::ConsolidateStrokeBoxes() {
    // Merge every box painted during the stroke into the first one so a long
    // stroke ends up as a single vegetation box instead of dozens of small ones.
    if (StrokeBoxes.size() > 1) {
        GVegetationBox* target = StrokeBoxes.front();
        for (size_t i = 1; i < StrokeBoxes.size(); i++) {
            target->MergeVegetation(StrokeBoxes[i]);
            Engine::GAPI->RemoveVegetationBox(StrokeBoxes[i]); // removes from the world and deletes it
        }
        target->RebuildInstancingBuffer();
    }

    StrokeBoxes.clear();
}

bool ImGuiEditorView::OnWindowMessage(HWND hWnd, unsigned int msg, WPARAM wParam, LPARAM lParam) {
    // Don't do anything if the AntTweakBar is open
    // if (Engine::AntTweakBar->GetActive())
    //     return true;

    // Don't process any messages when disabled
    if (!IsEnabled)
        return true;

    ImGuiIO& io = ImGui::GetIO();

    switch (msg) {
    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            // Clear selection on ESC
            Selection.Reset();
            Selection.SelectedMesh = nullptr;
            Widgets->ClearSelection();
            TracedTexture = "";
            SelectedSomething = false;
            SelectedTriangle[0] = {0,0,0};
            SelectedTriangle[1] = {0,0,0};
            SelectedTriangle[2] = {0,0,0};
            TracedPosition = {0,0,0};
            TracedMesh = nullptr;
            TracedVegetationBox = nullptr;
            TracedMaterial = nullptr;
            TracedVobInfo = nullptr;
            TracedSkeletalVobInfo = nullptr;
            SetEditorMode(EM_IDLE);
        }
        if (wParam == VK_DELETE && !io.WantCaptureKeyboard) {
            OnDelete();
        }
        break;

    case WM_LBUTTONDOWN:
        if (!io.WantCaptureMouse) {
            MMovedAfterClick = false;
            GetCursorPos(&CStartMousePosition);
        }
        break;

    case WM_LBUTTONUP:
        // Releasing a gizmo drag (Widgets hears the release after this) keeps the selection it moved.
        if (!io.WantCaptureMouse && !MMovedAfterClick && !Widgets->IsWidgetClicked()) {
            OnMouseClick(0);
        }
        MMovedAfterClick = false;
        VegBrushActive = false; // End the current paint stroke
        ConsolidateStrokeBoxes();
        break;

    case WM_RBUTTONDOWN:
        if (!io.WantCaptureMouse) {
            MMovedAfterClick = false;
            GetCursorPos(&CStartMousePosition);
        }
        break;

    case WM_RBUTTONUP:
        if (!io.WantCaptureMouse && !MMovedAfterClick) {
            OnMouseClick(1);
        }
        MMovedAfterClick = false;
        break;

    case WM_MBUTTONDOWN:
        if (!io.WantCaptureMouse) {
            MMovedAfterClick = false;
            GetCursorPos(&CStartMousePosition);
        }
        break;

    case WM_MBUTTONUP:
        MMovedAfterClick = false;
        break;

    case WM_MOUSEMOVE:
        if (!io.WantCaptureMouse) {
            if ((io.MouseDown[0] || io.MouseDown[1] || io.MouseDown[2]) && !MMovedAfterClick) {
                // Check if mouse has moved significantly
                POINT currentPos;
                GetCursorPos(&currentPos);
                int dx = abs(currentPos.x - CStartMousePosition.x);
                int dy = abs(currentPos.y - CStartMousePosition.y);
                if (dx > 3 || dy > 3) {
                    MMovedAfterClick = true;
                }
            }
        }
        break;

    case WM_MOUSEWHEEL:
        if (!io.WantCaptureMouse) {
            float delta = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wParam)) * 0.1f;
            MMWDelta += delta;

            if (Selection.SelectedVegetationBox) {
                // Adjust size of grassblades if not in removing-mode
                if (Mode == EM_IDLE) {
                    for (GVegetationBox* box : Selection.SelectedVegetationBoxes)
                        box->ApplyUniformScaling(delta < 0 ? 0.9f : 1.1f);
                }
            } else if (!io.KeyCtrl) {
                // no editor movement if we hold CTRL
                // Zoom camera forward/backward
                float zoomSpeed = io.KeyShift ? 50.0f : 20.0f;
                float zoomAmount = delta * zoomSpeed;
                
                zCVob* cVob = oCGame::GetGame()->_zCSession_camVob;
                if (cVob) {
                    XMFLOAT3 position = GetCameraPosition();
                    
                    // Calculate forward vector from current yaw/pitch
                    XMVECTOR forward = XMVectorSet(
                        cosf(CPitch) * sinf(CYaw),
                        -sinf(CPitch),
                        cosf(CPitch) * cosf(CYaw),
                        0.0f
                    );
                    forward = XMVector3Normalize(forward);
                    
                    XMFLOAT3 movement;
                    XMStoreFloat3(&movement, forward * zoomAmount);
                    position.x += movement.x;
                    position.y += movement.y;
                    position.z += movement.z;
                    
                    // Update camera position
                    XMFLOAT4X4* m = cVob->GetWorldMatrixPtr();
                    XMMATRIX rotationMatrix = XMMatrixRotationRollPitchYaw(CPitch, CYaw, 0.0f);
                    XMMATRIX translationMatrix = XMMatrixTranslation(position.x, position.y, position.z);
                    XMMATRIX world = rotationMatrix * translationMatrix;
                    XMStoreFloat4x4(&*m, XMMatrixTranspose(world));
                    
                    zCCamera::GetCamera()->Activate();
                    Engine::GAPI->SetViewTransformXM(Engine::GAPI->GetViewMatrixXM());
                }
            }
        }
        break;

    default:
        break;
    }

    Widgets->OnWindowMessage(hWnd, msg, wParam, lParam);

    return true;
}

void ImGuiEditorView::SetEditorMode(EditorMode mode) {
    Mode = mode;
}

void ImGuiEditorView::OnDelete() {
    // Find out what we have selected
    if (Selection.SelectedVegetationBox) {
        // Delete all selected boxes and their attachments
        for (GVegetationBox* box : Selection.SelectedVegetationBoxes)
            Engine::GAPI->RemoveVegetationBox(box);

        Selection.SelectedVegetationBoxes.clear();
        Selection.SelectedVegetationBox = nullptr;
        return;
    }

    if (Selection.SelectedMesh && Selection.SelectedMaterial && Selection.SelectedMaterial->GetTextureSingle()) {
        // Find the section of this mesh. Selected meshes come from TraceWorldMesh, so they are world
        // meshes serving the slim copy; the Vertices branch covers anything else that gets selected.
        const std::vector<WorldVertexCPU>* slim = Selection.SelectedMesh->GetCpuVertices();
        const size_t vertexCount = slim ? slim->size() : Selection.SelectedMesh->Vertices.size();
        if (vertexCount < 3) {
            return;
        }
        auto vpos = [&](size_t idx) -> const float3& {
            return slim ? (*slim)[idx].Position : Selection.SelectedMesh->Vertices[idx].Position;
        };
        XMVECTOR Position0 = XMVectorSet(vpos(0).x, vpos(0).y, vpos(0).z, 0);
        XMVECTOR Position1 = XMVectorSet(vpos(1).x, vpos(1).y, vpos(1).z, 0);
        XMVECTOR Position2 = XMVectorSet(vpos(2).x, vpos(2).y, vpos(2).z, 0);
        XMFLOAT3 avgPos;
        XMStoreFloat3(&avgPos, (Position0 + Position1 + Position2) / 3.0f);

        INT2 s = WorldConverter::GetSectionOfPos(avgPos);
        WorldMeshSectionInfo* section = &Engine::GAPI->GetWorldSections()[s.x][s.y];

        // Remove the texture from rendering
        Engine::GAPI->SupressTexture(section, Selection.SelectedMaterial->GetTextureSingle()->GetNameWithoutExt());
    }

    SelectionTabIndex = 0; // Texture tab
}

GVegetationBox* ImGuiEditorView::TraceVegetationBoxes(const XMFLOAT3& wPos, const XMFLOAT3& wDir, float* distance) {
    float nearest = FLT_MAX;
    GVegetationBox* b = nullptr;

    for (GVegetationBox* vegetationBox : Engine::GAPI->GetVegetationBoxes()) {
        if (vegetationBox->GetWorldMeshPart())
            continue; // Only take the usual boxes

        // Test the grass instances themselves, not the bounding-box. A refitted box can span a large
        // empty area and would otherwise steal every click that passes through the gap.
        float t;
        if (vegetationBox->TraceVegetationSpots(wPos, wDir, t)) {
            if (t < nearest) {
                b = vegetationBox;
                nearest = t;
            }
        }
    }

    if (distance)
        *distance = nearest;

    return b;
}

void ImGuiEditorView::OnMaterialDeleted(const zCMaterial* mat) {
    if (mat && Selection.SelectedMaterial == mat) {
        Selection.Reset();
        ShowVobSettingsDialog = false;
    }
}

// The selection, trace and hover are refs (WrapperRef.h): a freed wrapper reads as null without any notice. The
// handlers below only close what was open for the object (the selection's material, the vob dialog), and compare
// addresses without dereferencing anything.
void ImGuiEditorView::OnMeshInfoDestroyed(const MeshInfo* mesh) {
    if (Selection.SelectedMesh.Names(mesh)) {
        Selection.Reset();
        ShowVobSettingsDialog = false;
    }
    // A world mesh dies only with its world, which the ref's generation already covers; a mesh freed on its own
    // must not stay hovered or traced either.
    if (HoverItem.WorldMesh.Names(mesh)) HoverItem.WorldMesh.Reset();
    if (TracedMesh.Names(mesh)) TracedMesh.Reset();
}

void ImGuiEditorView::OnVobsReset() {
    Selection.Reset();
    ShowVobSettingsDialog = false;
}

XRESULT ImGuiEditorView::OnVobRemovedFromWorld(zCVob* vob) {
    if (Selection.SelectedSkeletalVob.Names(vob) || Selection.SelectedVobInfo.Names(vob)) {
        Selection.Reset();
        ShowVobSettingsDialog = false;
    }

    return XR_SUCCESS;
}

