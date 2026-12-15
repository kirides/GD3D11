#pragma once
#include <cfloat>
#include <cstdint>
#include <string_view>
#include "StringID.h"
#include "ShaderCategory.h"

/** Settings API for C callers (GetProcAddress on ddraw.dll) and Daedalus externals (GDX_Settings_*).
    Every GothicRendererSettings member is a case-insensitive key ("EnableLowClouds", "SunLightColor.x",
    "HbaoSettings.Radius"). Values are int32 (bools are 0/1, enums their integer value), float or string.
    Reads are immediate; writes and presets may come from any thread, so they are validated, queued and
    applied at the start of the next frame (GdxSettings::ApplyPendingChanges). Inside a frame callback,
    writes from the frame thread apply immediately instead: no lock, no allocation. */

struct GothicRendererState;
class zCParser;

enum class GdxSettingsValueType : uint32_t {
    Unknown = 0,
    Int = 1,
    Float = 2,
    String = 3,
};

enum class GdxSettingsResult : uint32_t {
    Success = 0,
    UnknownKey = 1,
    TypeMismatch = 2,
    NotAvailable = 3,   // no renderer yet, or the key needs a loaded world
    ReadOnly = 4,
    InvalidValue = 5,   // enum value out of range, unparsable or too long string
    UnknownPreset = 6,
    InvalidHandle = 7,
};

/** Called once per frame in BeginScene, after queued writes are applied. Keep it short. */
typedef void( __cdecl* GdxSettingsFrameCallback )( void* user );

constexpr uint32_t GDX_SETTINGS_INVALID_INDEX = 0xFFFFFFFFu;

struct GdxSettingsAccessor {
    using GetIntFn = int32_t( * )( const GothicRendererState& );
    using SetIntFn = void( * )( GothicRendererState&, int32_t );
    using GetFloatFn = float( * )( const GothicRendererState& );
    using SetFloatFn = void( * )( GothicRendererState&, float );
    using GetStringFn = std::string_view( * )( const GothicRendererState& );
    using SetStringFn = void( * )( GothicRendererState&, std::string_view );
    using OnWriteFn = void( * )( GothicRendererState& );

    enum EFlags : uint32_t {
        F_ReadOnly = 1 << 0,
        F_RequiresWorld = 1 << 1,
        F_ClampRange = 1 << 2,         // out-of-range numbers are clamped
        F_RejectRange = 1 << 3,        // out-of-range numbers are InvalidValue (enums)
        F_ReloadD3D11Only = 1 << 4,    // reloadShaders applies to the D3D11 backend only
        F_RefreshTextures = 1 << 5,    // GothicAPI::UpdateTextureMaxSize after a change
        F_KeepsPreset = 1 << 6,        // a change leaves GraphicsPreset as it is
        F_ShadowPresetValue = 1 << 7,  // a change makes ShadowQuality "Custom"
    };

    const char* key = nullptr;
    CIStringID keyId;
    GdxSettingsValueType type = GdxSettingsValueType::Unknown;
    uint32_t flags = 0;

    GetIntFn getInt = nullptr;
    SetIntFn setInt = nullptr;
    GetFloatFn getFloat = nullptr;
    SetFloatFn setFloat = nullptr;
    GetStringFn getString = nullptr;
    SetStringFn setString = nullptr;

    int32_t minInt = INT32_MIN, maxInt = INT32_MAX;
    float minFloat = -FLT_MAX, maxFloat = FLT_MAX;
    uint32_t maxLength = 0;        // string keys: longest accepted value, excluding the terminator

    OnWriteFn onWrite = nullptr;   // runs on the frame thread after the value changed
    ShaderCategory reloadShaders = ShaderCategory::None;

    GdxSettingsAccessor( const char* key, CIStringID keyId ) : key( key ), keyId( keyId ) {}

    // Chained modifiers used by the registration table.
    GdxSettingsAccessor& Range( int32_t lo, int32_t hi ) { minInt = lo; maxInt = hi; flags |= F_ClampRange; return *this; }
    GdxSettingsAccessor& Range( float lo, float hi ) { minFloat = lo; maxFloat = hi; flags |= F_ClampRange; return *this; }
    GdxSettingsAccessor& Values( int32_t lo, int32_t hi ) { minInt = lo; maxInt = hi; flags |= F_RejectRange; return *this; }
    GdxSettingsAccessor& ReadOnly() { flags |= F_ReadOnly; return *this; }
    GdxSettingsAccessor& RequiresWorld() { flags |= F_RequiresWorld; return *this; }
    GdxSettingsAccessor& Reload( ShaderCategory c ) { reloadShaders = c; return *this; }
    GdxSettingsAccessor& ReloadD3D11( ShaderCategory c ) { reloadShaders = c; flags |= F_ReloadD3D11Only; return *this; }
    GdxSettingsAccessor& RefreshTextures() { flags |= F_RefreshTextures; return *this; }
    GdxSettingsAccessor& KeepsPreset() { flags |= F_KeepsPreset; return *this; }
    GdxSettingsAccessor& ShadowPresetValue() { flags |= F_ShadowPresetValue; return *this; }
    GdxSettingsAccessor& OnWrite( OnWriteFn fn ) { onWrite = fn; return *this; }
};

namespace GdxSettings {
    /** Index of a key, GDX_SETTINGS_INVALID_INDEX if unknown. Stable for one DLL build only. */
    uint32_t FindIndex( std::string_view key );
    uint32_t Count();
    /** nullptr for an invalid index. */
    const GdxSettingsAccessor* Get( uint32_t index );

    // Queued until the next frame, or applied immediately when called from inside a frame callback.
    GdxSettingsResult SetInt( uint32_t index, int32_t value );
    GdxSettingsResult SetFloat( uint32_t index, float value );
    /** String keys take the string; int/float keys parse it (locale independent). */
    GdxSettingsResult SetString( uint32_t index, std::string_view value );
    GdxSettingsResult ApplyPreset( std::string_view presetKey, int32_t p0 );

    /** Returns a handle, 0 when fn is null or all slots are taken. Any thread. */
    uint32_t RegisterFrameCallback( GdxSettingsFrameCallback fn, void* user );
    /** Waits for a call in flight to return, so the caller may unload afterwards. Callable from inside a callback. */
    GdxSettingsResult UnregisterFrameCallback( uint32_t handle );

    /** Applies queued writes/presets, then the shader reloads and texture refreshes they asked for.
        Frame thread only; called from BeginScene. */
    void ApplyPendingChanges();

    void DefineExternals( zCParser* parser );
}

#ifdef __cplusplus
extern "C" {
#endif
// Keys are NUL-terminated. A string value length of 0 means valueStr is NUL-terminated.
// Results are GdxSettingsResult, types GdxSettingsValueType. Get* on an unknown key returns 0.
__declspec(dllexport) DWORD __cdecl GDX_Settings_ApplyPreset( const char* presetKey, DWORD p0 );
__declspec(dllexport) DWORD __cdecl GDX_Settings_GetType( const char* key );
__declspec(dllexport) DWORD __cdecl GDX_Settings_GetDword( const char* key );
__declspec(dllexport) float __cdecl GDX_Settings_GetFloat( const char* key );
__declspec(dllexport) DWORD __cdecl GDX_Settings_GetStringLength( const char* key );
__declspec(dllexport) DWORD __cdecl GDX_Settings_GetStringInto( const char* key, DWORD outSize, char* outBuf );
__declspec(dllexport) DWORD __cdecl GDX_Settings_SetDword( const char* key, DWORD value );
__declspec(dllexport) DWORD __cdecl GDX_Settings_SetFloat( const char* key, float value );
__declspec(dllexport) DWORD __cdecl GDX_Settings_SetString( const char* key, const char* valueStr, DWORD strLen );

// Frame callbacks: Set*/ApplyPreset called from inside one apply immediately and Get* reads them back.
__declspec(dllexport) DWORD __cdecl GDX_Settings_RegisterFrameCallback( GdxSettingsFrameCallback fn, void* user );
__declspec(dllexport) DWORD __cdecl GDX_Settings_UnregisterFrameCallback( DWORD handle );

// Hash-less access: resolve a key once, then use its index. Indices are not stable across GD3D11 versions.
__declspec(dllexport) DWORD __cdecl GDX_Settings_GetKeyIndex( const char* key );
__declspec(dllexport) DWORD __cdecl GDX_Settings_GetKeyCount();
__declspec(dllexport) const char* __cdecl GDX_Settings_GetKeyNameIndexed( DWORD keyIndex );
__declspec(dllexport) DWORD __cdecl GDX_Settings_GetTypeIndexed( DWORD keyIndex );
__declspec(dllexport) DWORD __cdecl GDX_Settings_GetDwordIndexed( DWORD keyIndex );
__declspec(dllexport) float __cdecl GDX_Settings_GetFloatIndexed( DWORD keyIndex );
__declspec(dllexport) DWORD __cdecl GDX_Settings_GetStringLengthIndexed( DWORD keyIndex );
__declspec(dllexport) DWORD __cdecl GDX_Settings_GetStringIntoIndexed( DWORD keyIndex, DWORD outSize, char* outBuf );
__declspec(dllexport) DWORD __cdecl GDX_Settings_SetDwordIndexed( DWORD keyIndex, DWORD value );
__declspec(dllexport) DWORD __cdecl GDX_Settings_SetFloatIndexed( DWORD keyIndex, float value );
__declspec(dllexport) DWORD __cdecl GDX_Settings_SetStringIndexed( DWORD keyIndex, const char* valueStr, DWORD strLen );
#ifdef __cplusplus
}
#endif
