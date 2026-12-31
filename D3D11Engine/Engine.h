#pragma once
#include "pch.h"

/** Global engine information */
class BaseGraphicsEngine;
class GothicAPI;
class ImGuiShim;
class GGame;
class ThreadPool;

__declspec(selectany) const char* ENGINE_BASE_DIR = "system\\GD3D11\\";

__declspec(selectany) const char* VERSION_STRING = "Version " VERSION_NUMBER " (" BUILD_DATE ")";

namespace Engine {
    /** If true, we will just pass everything to the usual ddraw.dll */
    __declspec(selectany) bool PassThrough;

    /** Global engine object */
    __declspec(selectany) BaseGraphicsEngine* GraphicsEngine;

    /** True only when the D3D12 backend was actually created AND initialized. Deliberately NOT
        RendererSettings.GraphicsAPI: that one mirrors what the ini/CLI *requested* and is rewritten
        again by LoadMenuSettings, so it still says D3D12 after a failed probe fell back to D3D11.
        Set once by CreateGraphicsEngine, before any world is converted.

        Used to keep D3D12-only scene data (the VOB LOD index lists) out of the D3D11 build entirely -
        D3D11 is the address-space-starved path and must not pay for buffers it never binds. */
    __declspec(selectany) bool IsD3D12Backend;

    /** True only when the Vulkan backend was actually created AND initialized. Same rules as IsD3D12Backend. */
    __declspec(selectany) bool IsVulkanBackend;

    /** The modern renderer (D3D12Engine/) is up, on either RHI backend. */
    inline bool IsModernBackend() { return IsD3D12Backend || IsVulkanBackend; }

    /** Global GothicAPI object */
    __declspec(selectany) GothicAPI* GAPI;

    /** Global ImGui object */
    __declspec(selectany) ImGuiShim* ImGuiHandle;

    /** Global rendering threadpool */
    __declspec(selectany) ThreadPool* RenderingThreadPool;

    /** Global worker threadpool */
    __declspec(selectany) ThreadPool* WorkerThreadPool;

    /** Creates main graphics engine */
    void CreateGraphicsEngine();

    /** Keeps the saved values of UserSettings.ini: Remember runs before any plugin code, Restore right before the first load. */
    void RememberUserSettings();
    void RestoreUserSettings();

    /** True when the ini/CLI asks for the D3D12 backend (before any probe or fallback). */
    bool IsD3D12Requested();

    /** True when the ini/CLI asks for the Vulkan backend (before any probe or fallback). */
    bool IsVulkanRequested();

    /** Creates the Global GAPI-Object */
    void CreateGothicAPI();

    /** Called from the CGameManager::Done hook, the last point where ZenGin is fully alive: hands back every
        reference we hold on engine objects (world, vobs, visuals). Must not wait for ExitProcess, which only
        runs after the game's CRT has destroyed ZenGin's class-defs. */
    void OnGameManagerDone();

    /** Called from the ExitProcess hook, before the loader detaches any DLL: tears everything down in order. */
    void OnProcessExit( UINT exitCode );

    /** Called from DLL_PROCESS_DETACH under the loader lock: only flushes what OnProcessExit didn't. */
    void OnProcessDetach();
};

