#pragma once
#include "pch.h"
#include "WrapperRef.h"

struct BaseVobInfo;
class BaseWidget;

class WidgetContainer {
public:
    WidgetContainer();
    ~WidgetContainer();

    /** Renders the active widget */
    void Render();

    /** Adds a selectiontarget */
    void AddSelection( BaseVobInfo* vob );

    /** Clears the selection */
    void ClearSelection();

    /** Removes a single object from the selection */
    void RemoveSelection( BaseVobInfo* vob );

    /** Returns if one of the widgets is currently clicked */
    bool IsWidgetClicked() const;

    /** Called when the owning window got a message */
    void OnWindowMessage( HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam );

    /** The selection's wrappers that are still alive now (resolved on every call: use them this frame only). */
    std::vector<BaseVobInfo*> GetSelection() const;

protected:
    std::vector<VobWrapperRef<BaseVobInfo>> Selection;   // kept across frames: refs, not wrapper pointers

    std::vector<BaseWidget*> Widgets;
};
