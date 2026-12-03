#include "WidgetContainer.h"

#include "Widget_TransRot.h"
#include "WorldObjects.h"
#include "Engine.h"
#include "BaseGraphicsEngine.h"

WidgetContainer::WidgetContainer() {
    Widgets.push_back( new Widget_TransRot( this ) );
}

WidgetContainer::~WidgetContainer() {
    Toolbox::DeleteElements( Widgets );
}

/** The widgets draw with D3D11 line primitives only (EditorLinePrimitive). Elsewhere they would be invisible yet
    still grab clicks: a second click on a selected NPC or MOB hit the move gizmo inside its body. */
static bool WidgetsUsable() {
    return Engine::GraphicsEngine->GetBackendAPI() == EGraphicsEngineBackend::D3D11;
}

/** Renders the active widget */
void WidgetContainer::Render() {
    if ( !WidgetsUsable() ) return;
    for ( auto it = Widgets.cbegin(); it != Widgets.cend(); ++it ) {
        (*it)->RenderWidget();
    }
}

/** Adds a selectiontarget */
void WidgetContainer::AddSelection( BaseVobInfo* vob ) {
    Selection.insert( vob );

    for ( auto it = Widgets.cbegin(); it != Widgets.cend(); ++it ) {
        (*it)->OnSelectionAdded( vob->Vob );
    }
}

/** Clears the selection */
void WidgetContainer::ClearSelection() {
    Selection.clear();
}

/** Removes a single object from the selection */
void WidgetContainer::RemoveSelection( BaseVobInfo* vob ) {
    Selection.erase( vob );
}

/** Returns the current selection-set */
std::set<BaseVobInfo*>& WidgetContainer::GetSelection() {
    return Selection;
}

/** Returns if one of the widgets is currently clicked */
bool WidgetContainer::IsWidgetClicked() const {
    for ( auto it = Widgets.cbegin(); it != Widgets.cend(); ++it ) {
        if ( (*it)->IsActive() )
            return true;
    }

    return false;
}

/** Called when the owning window got a message */
void WidgetContainer::OnWindowMessage( HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam ) {
    if ( !WidgetsUsable() ) return;
    for ( auto it = Widgets.cbegin(); it != Widgets.cend(); ++it ) {
        (*it)->OnWindowMessage( hWnd, msg, wParam, lParam );
    }
}
