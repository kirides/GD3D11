#include "pch.h"

#if defined(__clang__)
#pragma clang diagnostic ignored "-Wwritable-strings"
#endif

#include "ddraw.h"
#include "D3D7/MyDirectDraw.h"
#include "Logger.h"
#include "Detours/detours.h"
#include "DbgHelp.h"
#include "VdfsLock.h"
#include "HookedFunctions.h"
#include <csignal>
#include "VersionCheck.h"
#include "InstructionSet.h"
#include "D3D11GraphicsEngine.h"
#include "CrashDump.h"
#include "AddressSpace.h"
#include "AutomationInput.h"
#include "ZTexGztxHooks.h"
#include "../GDX_Fixes/GdxFixes.h"
#include "RenderHost/RenderHostClient.h"

#include <shlwapi.h>
#include <psapi.h>
#include "GSky.h"

#pragma comment(lib, "Imagehlp.lib") // Used in VersionCheck.cpp to get Gothic.exe Checksum.
#pragma comment(lib, "shlwapi.lib")

ZQuantizeHalfFloat QuantizeHalfFloat;
ZQuantizeHalfFloat_X4 QuantizeHalfFloat_X4;
ZUnquantizeHalfFloat UnquantizeHalfFloat;
ZUnquantizeHalfFloat_X4 UnquantizeHalfFloat_X4;
ZUnquantizeHalfFloat_X4 UnquantizeHalfFloat_X8;

static HINSTANCE hLThis = 0;
static bool comInitialized = false;
#if defined(BUILD_GOTHIC_1_CLASSIC)
bool haveWindAnimations = false;
#endif
bool userHaveAMDGPU = false;

typedef void (WINAPI* DirectDrawSimple)();
typedef HRESULT( WINAPI* DirectDrawCreateEx_type )(GUID FAR*, LPVOID*, REFIID, IUnknown FAR*);

// Game builds init from the exe entry point: after the loader lock, before Union's WinMain hook loads plugins.
#if !defined(BUILD_SPACER) && !defined(BUILD_SPACER_NET)
#define GD3D11_INIT_AT_ENTRY_POINT
using EntryPointFunc = void( __cdecl* )();
EntryPointFunc originalEntryPoint = nullptr;
#endif

#if defined(BUILD_GOTHIC_2_6_fix)
using WinMainFunc = decltype(&WinMain);
WinMainFunc originalWinMain = reinterpret_cast<WinMainFunc>(GothicMemoryLocations::Functions::WinMain);
#endif

bool GMPModeActive = false;

unsigned short QuantizeHalfFloat_Scalar( float input )
{
    union { float f; unsigned int ui; } u = { input };
    unsigned int ui = u.ui;

    int s = ( ui >> 16 ) & 0x8000;
    int em = ui & 0x7fffffff;

    int h = ( em - ( 112 << 23 ) + ( 1 << 12 ) ) >> 13;
    h = ( em < ( 113 << 23 ) ) ? 0 : h;
    h = ( em >= ( 143 << 23 ) ) ? 0x7c00 : h;
    h = ( em > ( 255 << 23 ) ) ? 0x7e00 : h;
    return static_cast<unsigned short>(s | h);
}

void QuantizeHalfFloats_X4_SSE2( float* input, unsigned short* output )
{
    __m128i v = _mm_castps_si128( _mm_load_ps( input ) );
    __m128i s = _mm_and_si128( _mm_srli_epi32( v, 16 ), _mm_set1_epi32( 0x8000 ) );
    __m128i em = _mm_and_si128( v, _mm_set1_epi32( 0x7FFFFFFF ) );
    __m128i h = _mm_srli_epi32( _mm_sub_epi32( em, _mm_set1_epi32( 0x37FFF000 ) ), 13 );

    __m128i mask = _mm_cmplt_epi32( em, _mm_set1_epi32( 0x38800000 ) );
    h = _mm_or_si128( _mm_and_si128( mask, _mm_setzero_si128() ), _mm_andnot_si128( mask, h ) );

    mask = _mm_cmpgt_epi32( em, _mm_set1_epi32( 0x47800000 - 1 ) );
    h = _mm_or_si128( _mm_and_si128( mask, _mm_set1_epi32( 0x7C00 ) ), _mm_andnot_si128( mask, h ) );

    mask = _mm_cmpgt_epi32( em, _mm_set1_epi32( 0x7F800000 ) );
    h = _mm_or_si128( _mm_and_si128( mask, _mm_set1_epi32( 0x7E00 ) ), _mm_andnot_si128( mask, h ) );

    // We need to stay in int16_t range due to signed saturation
    __m128i halfs = _mm_sub_epi32( _mm_or_si128( s, h ), _mm_set1_epi32( 32768 ) );
    _mm_store_sd( reinterpret_cast<double*>(output), _mm_castsi128_pd( _mm_add_epi16( _mm_packs_epi32( halfs, halfs ), _mm_set1_epi16( 32768u ) ) ) );
}

void QuantizeHalfFloats_X4_SSE41( float* input, unsigned short* output )
{
    QuantizeHalfFloats_X4_SSE2( input, output );
}

#ifdef _XM_AVX2_INTRINSICS_
unsigned short QuantizeHalfFloat_F16C( float input )
{
    return static_cast<unsigned short>(_mm_cvtsi128_si32( _mm_cvtps_ph( _mm_set_ss( input ), _MM_FROUND_CUR_DIRECTION ) ));
}

void QuantizeHalfFloats_X4_F16C( float* input, unsigned short* output )
{
    _mm_store_sd( reinterpret_cast<double*>(output), _mm_castsi128_pd( _mm_cvtps_ph( _mm_load_ps( input ), _MM_FROUND_CUR_DIRECTION ) ) );
}
#endif

float UnquantizeHalfFloat_Scalar( unsigned short input )
{
    unsigned int s = input & 0x8000;
    unsigned int m = input & 0x03FF;
    unsigned int e = input & 0x7C00;
    e += 0x0001C000;

    float out;
    unsigned int r = (s << 16) | (m << 13) | (e << 13);
    memcpy( &out, &r, sizeof( float ) );
    return out;
}

void UnquantizeHalfFloat_X4_SSE2( unsigned short* input, float* output )
{
    const __m128i mask_zero = _mm_setzero_si128();
    const __m128i mask_s = _mm_set1_epi16( 0x8000u );
    const __m128i mask_m = _mm_set1_epi16( 0x03FF );
    const __m128i mask_e = _mm_set1_epi16( 0x7C00 );
    const __m128i bias_e = _mm_set1_epi32( 0x0001C000 );

    __m128i halfs = _mm_loadl_epi64( reinterpret_cast<const __m128i*>(input) );

    __m128i s = _mm_and_si128( halfs, mask_s );
    __m128i m = _mm_and_si128( halfs, mask_m );
    __m128i e = _mm_and_si128( halfs, mask_e );

    __m128i s4 = _mm_unpacklo_epi16( s, mask_zero );
    s4 = _mm_slli_epi32( s4, 16 );

    __m128i m4 = _mm_unpacklo_epi16( m, mask_zero );
    m4 = _mm_slli_epi32( m4, 13 );

    __m128i e4 = _mm_unpacklo_epi16( e, mask_zero );
    e4 = _mm_add_epi32( e4, bias_e );
    e4 = _mm_slli_epi32( e4, 13 );

    _mm_store_si128( reinterpret_cast<__m128i*>(output), _mm_or_si128( s4, _mm_or_si128( e4, m4 ) ) );
}

void UnquantizeHalfFloat_X8_SSE2( unsigned short* input, float* output )
{
    const __m128i mask_zero = _mm_setzero_si128();
    const __m128i mask_s = _mm_set1_epi16( 0x8000u );
    const __m128i mask_m = _mm_set1_epi16( 0x03FF );
    const __m128i mask_e = _mm_set1_epi16( 0x7C00 );
    const __m128i bias_e = _mm_set1_epi32( 0x0001C000 );

    __m128i halfs = _mm_load_si128( reinterpret_cast<const __m128i*>(input) );

    __m128i s = _mm_and_si128( halfs, mask_s );
    __m128i m = _mm_and_si128( halfs, mask_m );
    __m128i e = _mm_and_si128( halfs, mask_e );

    __m128i s4 = _mm_unpacklo_epi16( s, mask_zero );
    s4 = _mm_slli_epi32( s4, 16 );

    __m128i m4 = _mm_unpacklo_epi16( m, mask_zero );
    m4 = _mm_slli_epi32( m4, 13 );

    __m128i e4 = _mm_unpacklo_epi16( e, mask_zero );
    e4 = _mm_add_epi32( e4, bias_e );
    e4 = _mm_slli_epi32( e4, 13 );

    _mm_store_si128( reinterpret_cast<__m128i*>(output + 0), _mm_or_si128( s4, _mm_or_si128( e4, m4 ) ) );

    s4 = _mm_unpackhi_epi16( s, mask_zero );
    s4 = _mm_slli_epi32( s4, 16 );

    m4 = _mm_unpackhi_epi16( m, mask_zero );
    m4 = _mm_slli_epi32( m4, 13 );

    e4 = _mm_unpackhi_epi16( e, mask_zero );
    e4 = _mm_add_epi32( e4, bias_e );
    e4 = _mm_slli_epi32( e4, 13 );

    _mm_store_si128( reinterpret_cast<__m128i*>(output + 4), _mm_or_si128( s4, _mm_or_si128( e4, m4 ) ) );
}

#ifdef _XM_AVX2_INTRINSICS_
float UnquantizeHalfFloat_F16C( unsigned short input )
{
    return _mm_cvtss_f32( _mm_cvtph_ps( _mm_cvtsi32_si128( input ) ) );
}

void UnquantizeHalfFloat_X4_F16C( unsigned short* input, float* output )
{
    _mm_store_ps( output, _mm_cvtph_ps( _mm_loadl_epi64( reinterpret_cast<const __m128i*>(input) ) ) );
}

void UnquantizeHalfFloat_X8_F16C( unsigned short* input, float* output )
{
    _mm256_store_ps( output, _mm256_cvtph_ps( _mm_load_si128( reinterpret_cast<const __m128i*>(input) ) ) );
}
#endif

void SignalHandler( int signal ) {
    Logging::Inf( "Signal:{}", signal );
    throw "!Access Violation!";
}

struct ddraw_dll {
    HMODULE dll = NULL;
    FARPROC	AcquireDDThreadLock;
    FARPROC	CheckFullscreen;
    FARPROC	CompleteCreateSysmemSurface;
    FARPROC	D3DParseUnknownCommand;
    FARPROC	DDGetAttachedSurfaceLcl;
    FARPROC	DDInternalLock;
    FARPROC	DDInternalUnlock;
    FARPROC	DSoundHelp;
    FARPROC	DirectDrawCreate;
    FARPROC	DirectDrawCreateClipper;
    FARPROC	DirectDrawCreateEx;
    FARPROC	DirectDrawEnumerateA;
    FARPROC	DirectDrawEnumerateExA;
    FARPROC	DirectDrawEnumerateExW;
    FARPROC	DirectDrawEnumerateW;
    FARPROC	DllCanUnloadNow;
    FARPROC	DllGetClassObject;
    FARPROC	GetDDSurfaceLocal;
    FARPROC	GetOLEThunkData;
    FARPROC	GetSurfaceFromDC;
    FARPROC	RegisterSpecialCase;
    FARPROC	ReleaseDDThreadLock;
    FARPROC	UpdateCustomFontMultiplier;
    FARPROC	SetCustomSkyTexture;
    FARPROC	LoadMenuSettings;
} ddraw;

HRESULT DoHookedDirectDrawCreateEx( GUID FAR* lpGuid, LPVOID* lplpDD, REFIID  iid, IUnknown FAR* pUnkOuter ) {
    *lplpDD = new MyDirectDraw( nullptr );

    if ( !Engine::GraphicsEngine ) {
        Engine::GAPI->OnGameStart();
        Engine::CreateGraphicsEngine();
    }

    return S_OK;
}

extern "C" HRESULT WINAPI HookedDirectDrawCreateEx( GUID FAR * lpGuid, LPVOID * lplpDD, REFIID  iid, IUnknown FAR * pUnkOuter ) {
    if ( Engine::PassThrough ) {
        return reinterpret_cast<DirectDrawCreateEx_type>(ddraw.DirectDrawCreateEx)( lpGuid, lplpDD, iid, pUnkOuter );
    }

    hook_infunc

        return DoHookedDirectDrawCreateEx( lpGuid, lplpDD, iid, pUnkOuter );

    hook_outfunc

    return S_OK;
}

extern "C" void WINAPI HookedAcquireDDThreadLock() {
    if ( Engine::PassThrough ) {
        reinterpret_cast<DirectDrawSimple>(ddraw.AcquireDDThreadLock)();
        return;
    }
    // Do nothing
    Logging::Inf( "AcquireDDThreadLock called!" );
}

extern "C" void WINAPI HookedReleaseDDThreadLock() {
    if ( Engine::PassThrough ) {
        reinterpret_cast<DirectDrawSimple>(ddraw.ReleaseDDThreadLock)();
        return;
    }
    // Do nothing
    Logging::Inf( "ReleaseDDThreadLock called!" );
}

extern "C" float WINAPI UpdateCustomFontMultiplierFontRendering( float multiplier ) {
    return Engine::GraphicsEngine ? Engine::GraphicsEngine->UpdateCustomFontMultiplierFontRendering( multiplier ) : 1.0f;
}

extern "C" void WINAPI SetCustomCloudAndNightTexture( int idxTexture, bool isNightTexture ) {
    GSky* sky = Engine::GAPI->GetSky();
    WorldInfo* currentWorld = Engine::GAPI->GetLoadedWorldInfo();
    if ( sky && currentWorld ) {
        sky->SetCustomCloudAndNightTexture( idxTexture, isNightTexture, currentWorld->WorldName == "OLDWORLD" || currentWorld->WorldName == "WORLD" );
    }
}

extern "C" void WINAPI SetCustomSkyTexture_ZenGin( bool isNightTexture, zCTexture* texture ) {
    GSky* sky = Engine::GAPI->GetSky();
    WorldInfo* currentWorld = Engine::GAPI->GetLoadedWorldInfo();
    if ( sky && currentWorld ) {
        sky->SetCustomSkyTexture_ZenGin( isNightTexture, texture, currentWorld->WorldName == "OLDWORLD" || currentWorld->WorldName == "WORLD" );
    }
}

extern "C" void WINAPI SetCustomSkyWavelengths( float X, float Y, float Z ) {
    GSky* sky = Engine::GAPI->GetSky();
    if ( sky ) {
        sky->SetCustomSkyWavelengths( X, Y, Z );
    }
}

extern "C" void WINAPI LoadMenuSettings(char* menuSettingsFile) {
    Engine::GAPI->LoadMenuSettings( !menuSettingsFile ? MENU_SETTINGS_FILE : menuSettingsFile );
    // The caller (Spacer) can't know what changed, so everything that depends on the settings is rebuilt.
    if ( !Engine::GraphicsEngine ) return;
    Engine::GAPI->UpdateTextureMaxSize();
    Engine::GraphicsEngine->ReloadShaders();
    Engine::GAPI->UpdateCompressBackBuffer();
}

extern "C" void WINAPI LoadCustomZENResources() {
    Engine::GAPI->ResetVegetation();   // an explicit reload always rereads the .veg
    Engine::GAPI->LoadCustomZENResources();
}

extern "C" void WINAPI EnableWindAnimations( void ) {
#if defined(BUILD_GOTHIC_1_CLASSIC)
    haveWindAnimations = true;
#endif
}

__declspec(naked) void FakeAcquireDDThreadLock() { _asm { jmp[ddraw.AcquireDDThreadLock] } }
__declspec(naked) void FakeCheckFullscreen() { _asm { jmp[ddraw.CheckFullscreen] } }
__declspec(naked) void FakeCompleteCreateSysmemSurface() { _asm { jmp[ddraw.CompleteCreateSysmemSurface] } }
__declspec(naked) void FakeD3DParseUnknownCommand() { _asm { jmp[ddraw.D3DParseUnknownCommand] } }
__declspec(naked) void FakeDDGetAttachedSurfaceLcl() { _asm { jmp[ddraw.DDGetAttachedSurfaceLcl] } }
__declspec(naked) void FakeDDInternalLock() { _asm { jmp[ddraw.DDInternalLock] } }
__declspec(naked) void FakeDDInternalUnlock() { _asm { jmp[ddraw.DDInternalUnlock] } }
__declspec(naked) void FakeDSoundHelp() { _asm { jmp[ddraw.DSoundHelp] } }
// HRESULT WINAPI DirectDrawCreate(GUID FAR *lpGUID, LPDIRECTDRAW FAR *lplpDD, IUnknown FAR *pUnkOuter);
__declspec(naked) void FakeDirectDrawCreate() { _asm { jmp[ddraw.DirectDrawCreate] } }
// HRESULT WINAPI DirectDrawCreateClipper(DWORD dwFlags, LPDIRECTDRAWCLIPPER FAR *lplpDDClipper, IUnknown FAR *pUnkOuter);
__declspec(naked) void FakeDirectDrawCreateClipper() { _asm { jmp[ddraw.DirectDrawCreateClipper] } }
// HRESULT WINAPI DirectDrawCreateEx(GUID FAR * lpGuid, LPVOID *lplpDD, REFIID iid,IUnknown FAR *pUnkOuter);
__declspec(naked) void FakeDirectDrawCreateEx() { _asm { jmp[ddraw.DirectDrawCreateEx] } }
// HRESULT WINAPI DirectDrawEnumerateA(LPDDENUMCALLBACKA lpCallback, LPVOID lpContext);

static char FakeDirectDrawEnumerateA_deviceName[] = "DirectX11";

HRESULT WINAPI FakeDirectDrawEnumerateA( LPDDENUMCALLBACKA lpCallback, LPVOID lpContext )
{
    GUID deviceGUID = { 0xF5049E78, 0x4861, 0x11D2, {0xA4, 0x07, 0x00, 0xA0, 0xC9, 0x06, 0x29, 0xA8} };
    lpCallback( &deviceGUID, FakeDirectDrawEnumerateA_deviceName, FakeDirectDrawEnumerateA_deviceName, lpContext );
    return S_OK;
}
// HRESULT WINAPI DirectDrawEnumerateExA(LPDDENUMCALLBACKEXA lpCallback, LPVOID lpContext, DWORD dwFlags);
HRESULT WINAPI FakeDirectDrawEnumerateExA( LPDDENUMCALLBACKEXA lpCallback, LPVOID lpContext, DWORD dwFlags )
{
    GUID deviceGUID = { 0xF5049E78, 0x4861, 0x11D2, {0xA4, 0x07, 0x00, 0xA0, 0xC9, 0x06, 0x29, 0xA8} };
    lpCallback( &deviceGUID, FakeDirectDrawEnumerateA_deviceName, FakeDirectDrawEnumerateA_deviceName, lpContext, nullptr );
    return S_OK;
}
// HRESULT WINAPI DirectDrawEnumerateExW(LPDDENUMCALLBACKEXW lpCallback, LPVOID lpContext, DWORD dwFlags);
__declspec(naked) void FakeDirectDrawEnumerateExW() { _asm { jmp[ddraw.DirectDrawEnumerateExW] } }
// HRESULT WINAPI DirectDrawEnumerateW(LPDDENUMCALLBACKW lpCallback, LPVOID lpContext);
__declspec(naked) void FakeDirectDrawEnumerateW() { _asm { jmp[ddraw.DirectDrawEnumerateW] } }
__declspec(naked) void FakeDllCanUnloadNow() { _asm { jmp[ddraw.DllCanUnloadNow] } }
__declspec(naked) void FakeDllGetClassObject() { _asm { jmp[ddraw.DllGetClassObject] } }
__declspec(naked) void FakeGetDDSurfaceLocal() { _asm { jmp[ddraw.GetDDSurfaceLocal] } }
__declspec(naked) void FakeGetOLEThunkData() { _asm { jmp[ddraw.GetOLEThunkData] } }
__declspec(naked) void FakeGetSurfaceFromDC() { _asm { jmp[ddraw.GetSurfaceFromDC] } }
__declspec(naked) void FakeRegisterSpecialCase() { _asm { jmp[ddraw.RegisterSpecialCase] } }
__declspec(naked) void FakeReleaseDDThreadLock() { _asm { jmp[ddraw.ReleaseDDThreadLock] } }

void SetupWorkingDirectory() {
    // Set current working directory to the one with executable
    char executablePath[MAX_PATH];
    GetModuleFileNameA( GetModuleHandleA( nullptr ), executablePath, sizeof( executablePath ) );
    PathRemoveFileSpecA( executablePath );
    SetCurrentDirectoryA( executablePath );
}

void EnableCrashingOnCrashes() {
    typedef BOOL( WINAPI* tGetPolicy )(LPDWORD lpFlags);
    typedef BOOL( WINAPI* tSetPolicy )(DWORD dwFlags);
    const DWORD EXCEPTION_SWALLOWING = 0x1;

    HMODULE kernel32 = LoadLibraryA( "kernel32.dll" );
    if ( kernel32 ) {
        tGetPolicy pGetPolicy = (tGetPolicy)GetProcAddress( kernel32,
            "GetProcessUserModeExceptionPolicy" );
        tSetPolicy pSetPolicy = (tSetPolicy)GetProcAddress( kernel32,
            "SetProcessUserModeExceptionPolicy" );
        if ( pGetPolicy && pSetPolicy ) {
            DWORD dwFlags;
            if ( pGetPolicy( &dwFlags ) ) {
                // Turn off the filter
                pSetPolicy( dwFlags & ~EXCEPTION_SWALLOWING );
            }
        }
    }
}

void CheckPlatformSupport() {
    LogInstructionSet();
    auto support_message = []( std::string isa_feature, bool is_supported ) {
        if ( !is_supported ) {
            ErrorBox( (std::string( "Incompatible System, wrong DLL?\n\n" + isa_feature + " required, but not supported on:\n" ) + InstructionSet::Brand()).c_str() );
            exit( 1 );
        }
    };
#if __AVX2__
    support_message( "AVX2", InstructionSet::AVX2() );
#elif __AVX__
    support_message( "AVX", InstructionSet::AVX() );
#elif __SSE2__
    support_message( "SSE2", InstructionSet::SSE2() );
#elif __SSE__
    support_message( "SSE", InstructionSet::SSE() );
#endif

#ifdef _XM_AVX2_INTRINSICS_
    if ( InstructionSet::F16C() ) {
        QuantizeHalfFloat = QuantizeHalfFloat_F16C;
        QuantizeHalfFloat_X4 = QuantizeHalfFloats_X4_F16C;
        UnquantizeHalfFloat = UnquantizeHalfFloat_F16C;
        UnquantizeHalfFloat_X4 = UnquantizeHalfFloat_X4_F16C;
        UnquantizeHalfFloat_X8 = UnquantizeHalfFloat_X8_F16C;
    } else
#endif
    if ( InstructionSet::SSE41() ) {
        QuantizeHalfFloat = QuantizeHalfFloat_Scalar;
        QuantizeHalfFloat_X4 = QuantizeHalfFloats_X4_SSE41;
        UnquantizeHalfFloat = UnquantizeHalfFloat_Scalar;
        UnquantizeHalfFloat_X4 = UnquantizeHalfFloat_X4_SSE2;
        UnquantizeHalfFloat_X8 = UnquantizeHalfFloat_X8_SSE2;
    } else {
        QuantizeHalfFloat = QuantizeHalfFloat_Scalar;
        QuantizeHalfFloat_X4 = QuantizeHalfFloats_X4_SSE2;
        UnquantizeHalfFloat = UnquantizeHalfFloat_Scalar;
        UnquantizeHalfFloat_X4 = UnquantizeHalfFloat_X4_SSE2;
        UnquantizeHalfFloat_X8 = UnquantizeHalfFloat_X8_SSE2;
    }
}

static void __cdecl GdxFixesLog( int level, const char* message ) {
    if ( level >= GDX_FIXES_LOG_WARN ) Logging::Wrn( "GDX_Fixes: {}", message );
    else Logging::Inf( "GDX_Fixes: {}", message );
}

/** GDX_Fixes.dll holds the renderer-independent game fixes: from our own folder, else beside the exe. */
static void LoadGdxFixes() {
    HMODULE gdx = GetModuleHandleW( L"GDX_Fixes.dll" );   // already loaded by another plugin loader
    for ( HMODULE base : { static_cast<HMODULE>( hLThis ), static_cast<HMODULE>( nullptr ) } ) {
        if ( gdx ) break;
        wchar_t path[MAX_PATH] = {};
        const DWORD n = GetModuleFileNameW( base, path, MAX_PATH );
        if ( !n || n >= MAX_PATH ) continue;
        PathRemoveFileSpecW( path );
        if ( PathAppendW( path, L"GDX_Fixes.dll" ) && GetFileAttributesW( path ) != INVALID_FILE_ATTRIBUTES )
            gdx = LoadLibraryW( path );
    }
    if ( !gdx ) {
        Logging::Wrn( "GDX_Fixes.dll not found: the game fixes it holds (resource manager, savegame speed, crash fixes) are off." );
        return;
    }
    const auto setLog = reinterpret_cast<PFN_GdxFixes_SetLogCallback>( GetProcAddress( gdx, "GdxFixes_SetLogCallback" ) );
    const auto init = reinterpret_cast<PFN_GdxFixes_Init>( GetProcAddress( gdx, "GdxFixes_Init" ) );
    if ( !setLog || !init ) {
        Logging::Wrn( "GDX_Fixes.dll lacks the expected exports, ignoring it." );
        return;
    }
    setLog( GdxFixesLog );
    Logging::Inf( "GDX_Fixes: {} fixes active", init() );
}

/** Everything that used to run in DllMain(DLL_PROCESS_ATTACH). Call inside a Detours transaction. */
void InitializeEngine() {
    SetupWorkingDirectory();
    if ( Engine::PassThrough ) {
        return;
    }

    Logging::ClearFile();
    Logging::Inf( "Starting DDRAW Proxy DLL." );

    HRESULT hr = CoInitializeEx( NULL, COINIT_APARTMENTTHREADED );
    if ( hr == RPC_E_CHANGED_MODE ) {
        hr = CoInitializeEx( NULL, COINIT_MULTITHREADED );
    }

    if ( hr == S_FALSE || hr == S_OK ) {
        comInitialized = true;
        Logging::Inf( "COM initialized" );
    }

    ZoneScoped;

    // Check for right version
    VersionCheck::CheckExecutable();
    CheckPlatformSupport();

    // Before our own hooks: GDX_Fixes commits its hooks and patches first
    LoadGdxFixes();

    Engine::GAPI = nullptr;
    Engine::GraphicsEngine = nullptr;

    // Create GothicAPI here to make all hooks work
    Engine::CreateGothicAPI();
    // Our worker threads read VDFS too: zFILE_VDFS needs its engine lock even where Union left it out
    VdfsLock::Install();
    HookedFunctions::OriginalFunctions.InitHooks();

    EnableCrashingOnCrashes();
    CrashDump::Install();

    if ( AddressSpace::IsLimitedTo2GB() ) {
        Logging::Wrn( "The game can only use 2 GB of memory: its exe lacks the Large Address Aware flag. "
            "Large texture packs can use that up and crash the game; a 4 GB patch for the exe avoids it." );
    }

    // 32-bit address space: new threads reserve 2 MiB of stack instead of Gothic2.exe's 8 MiB (see AddressSpace.h).
    // 2 MiB, not the Windows default of 1: shader compilers (DXC, the driver's LLVM) recurse deeply on our compile threads.
    // -GNOSTACKTRIM keeps the exe's value, for A/B or if a third-party thread ever needs the deeper stack.
    if ( !strstr( GetCommandLineA(), "-GNOSTACKTRIM" ) ) {
        if ( const SIZE_T previous = AddressSpace::SetDefaultThreadStackReserve( 2u << 20 ) )
            Logging::Inf( "Thread stacks: default reserve lowered from {} KiB to 2048 KiB (-GNOSTACKTRIM keeps it).", previous / 1024 );
    }

    // -GAUTOMATION only (nothing otherwise): no window activation, -GLOADSAVE redirect
    AutomationInput::InstallEarly();
    ZTexGztxHooks::Install();
    PatchGuard::LogSummary();
}

static decltype(&ExitProcess) originalExitProcess = ExitProcess;

/** Runs before the loader's DLL_PROCESS_DETACH pass, while every thread is still alive and no loader lock is held. */
static void WINAPI hooked_ExitProcess( UINT exitCode ) {
    Engine::OnProcessExit( exitCode );
    originalExitProcess( exitCode );
}

#if defined(BUILD_GOTHIC_2_6_fix)
int WINAPI hooked_WinMain( HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nShowCmd ) {
    if ( GetModuleHandleA( "gmp.dll" ) ) {
        GMPModeActive = true;
        Logging::Inf( "GMP Mode Enabled" );
    }
    // Remove automatic volume change of sounds regarding whether the camera is indoor or outdoor
    // TODO: Implement!
    if ( !GMPModeActive ) {
        DetourTransactionBegin();
        DetourAttachTyped( &HookedFunctions::OriginalFunctions.original_zCActiveSndAutoCalcObstruction, HookedFunctionInfo::hooked_zCActiveSndAutoCalcObstruction  );
        DetourTransactionCommit();
    }
    return originalWinMain( hInstance, hPrevInstance, lpCmdLine, nShowCmd );
}
#endif

#if defined(GD3D11_INIT_AT_ENTRY_POINT)
/** Logs whether a union-api plugin is already live, i.e. whether its DLL-load callback beat our preload. */
static void LogUnionApiPresence() {
    HMODULE modules[1024];
    DWORD bytesNeeded = 0;
    if ( !EnumProcessModules( GetCurrentProcess(), modules, sizeof( modules ), &bytesNeeded ) ) {
        return;
    }

    const DWORD count = std::min<DWORD>( bytesNeeded / sizeof( HMODULE ), static_cast<DWORD>( std::size( modules ) ) );
    for ( DWORD i = 0; i < count; i++ ) {
        auto instance = reinterpret_cast<void**>(GetProcAddress( modules[i], "UnionSharedMemoryInstance" ));
        if ( instance && *instance ) {
            char name[MAX_PATH] = {};
            GetModuleFileNameA( modules[i], name, MAX_PATH );
            Logging::Wrn( "union-api is already active at startup ({}); preloaded DLLs will still be scanned by it.", name );
            return;
        }
    }
    Logging::Inf( "No union-api plugin active at startup; preloading game-folder DLLs ahead of its DLL-load scanner." );
}

/** The Vulkan validation layer is a game-folder DLL too when VK_ADD_LAYER_PATH / VK_LAYER_PATH points inside the game
    directory (the parent of System, where a copied layer usually lands): the loader would load it after union-api is up,
    and the scan of that large DLL is the same risk as dxcompiler.dll's. Loaded early by full path, the loader's later
    LoadLibrary of the same file just takes another reference. */
template<typename Preload>
static void PreloadValidationLayer( Preload&& preload ) {
    char exe[MAX_PATH];
    const DWORD len = GetModuleFileNameA( nullptr, exe, MAX_PATH );
    if ( !len || len >= MAX_PATH ) return;
    std::error_code ec;
    const std::filesystem::path gameDir = std::filesystem::weakly_canonical( std::filesystem::path( exe ).parent_path().parent_path(), ec );
    if ( ec || gameDir.empty() ) return;
    auto lower = []( std::wstring s ) { CharLowerBuffW( s.data(), static_cast<DWORD>( s.size() ) ); return s; };
    std::wstring root = lower( gameDir.wstring() );
    if ( !root.empty() && root.back() != L'\\' ) root += L'\\';

    for ( const char* var : { "VK_ADD_LAYER_PATH", "VK_LAYER_PATH" } ) {
        char value[4096];
        const DWORD n = GetEnvironmentVariableA( var, value, sizeof( value ) );
        if ( !n || n >= sizeof( value ) ) continue;
        std::string list( value, n );
        for ( size_t start = 0; start <= list.size(); ) {
            size_t end = list.find( ';', start );
            if ( end == std::string::npos ) end = list.size();
            const std::string entry = list.substr( start, end - start );
            start = end + 1;
            if ( entry.empty() ) continue;
            std::filesystem::path dir = std::filesystem::weakly_canonical( std::filesystem::path( entry ), ec );
            if ( ec ) continue;
            if ( std::filesystem::is_regular_file( dir, ec ) ) dir = dir.parent_path();   // a layer .json named directly
            std::wstring d = lower( dir.wstring() );
            if ( !d.empty() && d.back() != L'\\' ) d += L'\\';
            if ( d.rfind( root, 0 ) != 0 ) continue;   // outside the game directory: union-api doesn't scan it
            const std::filesystem::path dll = dir / "VkLayer_khronos_validation.dll";
            if ( std::filesystem::is_regular_file( dll, ec ) ) {
                preload( dll.string().c_str() );
                return;
            }
        }
    }
}

/** Loads game-folder DLLs we would otherwise load lazily. union-api plugins scan (and patch) every
    game-folder DLL loaded after them, and the scan overflows its stack on dxcompiler.dll. */
static void PreloadGameFolderDlls() {
    LogUnionApiPresence();

    auto preload = []( const char* path ) {
        if ( LoadLibraryA( path ) ) {
            Logging::Inf( "Preloaded {}", path );
        } else {
            Logging::Wrn( "Could not preload {} (error {})", path, GetLastError() );
        }
    };

    // Vulkan compiles SPIR-V with the same dxcompiler.dll but never needs dxil.dll (it only signs DXIL).
    if ( Engine::IsVulkanRequested() ) {
        preload( "dxcompiler.dll" );
        preload( "ffx_fsr3upscaler_vk_x86.dll" );
        PreloadValidationLayer( preload );
        return;
    }

    // D3D12-only DLLs are large; keep them out of the address space of D3D11 sessions.
    if ( !Engine::IsD3D12Requested() ) {
        return;
    }

    // dxil.dll first: dxcompiler.dll then resolves it by name to the already-loaded module.
    preload( "dxil.dll" );
    preload( "dxcompiler.dll" );
    if ( RenderHostClient::Requested() ) return;   // the D3D12 runtime stays out of this process
    preload( "ffx_fsr3upscaler_dx12_x86.dll" );

    // Agility SDK core, same location D3D12Device.cpp hands to CreateDeviceFactory.
    char corePath[MAX_PATH];
    DWORD len = GetModuleFileNameA( nullptr, corePath, MAX_PATH );
    if ( len && len < MAX_PATH ) {
        PathRemoveFileSpecA( corePath );
        if ( PathAppendA( corePath, "GD3D11\\D3D12\\D3D12Core.dll" ) && PathFileExistsA( corePath ) ) {
            preload( corePath );
        }
    }
    // DirectStorage (optional, .ZTX textures): dstoragecore.dll first, dstorage.dll then binds to it by name.
    for ( const char* ds : { "GD3D11\\DirectStorage\\dstoragecore.dll", "GD3D11\\DirectStorage\\dstorage.dll" } ) {
        char path[MAX_PATH];
        const DWORD n = GetModuleFileNameA( nullptr, path, MAX_PATH );
        if ( n && n < MAX_PATH && PathRemoveFileSpecA( path ) && PathAppendA( path, ds ) && PathFileExistsA( path ) ) preload( path );
    }
}

/** Makes the process per-monitor DPI aware before Gothic creates its window. DPI-unaware, Windows hands
    every window API scaled (virtual) pixels on a scaled monitor while DXGI's mode list is physical: a 4K
    monitor at 150% reports a 2560x1440 desktop, so the resolution was clamped, the window sized and the
    borderless check made against the wrong numbers, and DWM bitmap-stretched the result. Per-monitor
    aware, all of them are physical pixels on whichever monitor the window is on. */
static void EnablePerMonitorDpiAwareness() {
    const HMODULE user32 = GetModuleHandleA( "user32.dll" );
    using SetContextFn = BOOL( WINAPI* )( HANDLE );
    if ( const auto setContext = user32 ? reinterpret_cast<SetContextFn>( GetProcAddress( user32, "SetProcessDpiAwarenessContext" ) ) : nullptr ) {
        // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 (Windows 10 1703+), then V1.
        if ( setContext( reinterpret_cast<HANDLE>( -4 ) ) || setContext( reinterpret_cast<HANDLE>( -3 ) ) ) {
            Logging::Inf( "DPI awareness: per-monitor." );
            return;
        }
        if ( GetLastError() == ERROR_ACCESS_DENIED ) {
            Logging::Inf( "DPI awareness was already set for this process (manifest or compatibility setting)." );
            return;
        }
    }
    if ( const HMODULE shcore = LoadLibraryA( "Shcore.dll" ) ) {
        using SetAwarenessFn = HRESULT( WINAPI* )( int );
        const auto setAwareness = reinterpret_cast<SetAwarenessFn>( GetProcAddress( shcore, "SetProcessDpiAwareness" ) );
        const HRESULT hr = setAwareness ? setAwareness( 2 /* PROCESS_PER_MONITOR_DPI_AWARE */ ) : E_NOTIMPL;
        FreeLibrary( shcore );
        if ( SUCCEEDED( hr ) || hr == E_ACCESSDENIED ) {
            Logging::Inf( "DPI awareness: per-monitor (Windows 8.1 API)." );
            return;
        }
    }
    SetProcessDPIAware();
    Logging::Inf( "DPI awareness: system." );
}

extern bool g_HoldGameWindowHidden;

namespace GameWindowHold {
    /** Gothic's main window class (DirectDraw-era zengine). */
    constexpr char kGameWindowClass[] = "DDWndClass";
    /** Fallback: give the window back if the renderer never took it over (it then has no SetWindow()). */
    constexpr UINT_PTR kHoldTimerId = 0x6D3E;
    constexpr UINT kHoldTimeoutMs = 60000;

    decltype(&CreateWindowExA) originalCreateWindowExA = CreateWindowExA;
    WNDPROC originalWndProc = nullptr;
    HWND heldWindow = nullptr;

    /** Sits under Gothic's window procedure (GothicAPI subclasses on top of it later) and drops every
        attempt to show the window until the renderer reveals it on its first Present. */
    LRESULT CALLBACK HoldWndProc( HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam ) {
        if ( msg == WM_WINDOWPOSCHANGING && g_HoldGameWindowHidden && lParam ) {
            reinterpret_cast<WINDOWPOS*>( lParam )->flags &= ~SWP_SHOWWINDOW;
        } else if ( msg == WM_TIMER && wParam == kHoldTimerId ) {
            KillTimer( hWnd, kHoldTimerId );
            if ( g_HoldGameWindowHidden && !( Engine::GraphicsEngine && Engine::GraphicsEngine->GetOutputWindow() ) ) {
                Logging::Wrn( "The renderer never took over the game window; showing it." );
                g_HoldGameWindowHidden = false;
                ShowWindow( hWnd, SW_SHOW );
            }
            return 0;
        }
        if ( msg == WM_GETMINMAXINFO && lParam ) {
            // Gothic's window procedure sets a minimum track size of its own 800x600 window (821x644 outer), which
            // also clamps SetWindowPos: a smaller fixed-frame window for 800x600 (806x629) became 821x644, client
            // 815x615. Once the renderer owns the window it sizes it itself, so give back the system minimum.
            const LRESULT result = CallWindowProcA( originalWndProc, hWnd, msg, wParam, lParam );
            if ( Engine::GraphicsEngine && Engine::GraphicsEngine->GetOutputWindow() == hWnd ) {
                auto* minMax = reinterpret_cast<MINMAXINFO*>( lParam );
                minMax->ptMinTrackSize.x = GetSystemMetrics( SM_CXMINTRACK );
                minMax->ptMinTrackSize.y = GetSystemMetrics( SM_CYMINTRACK );
            }
            return result;
        }
        return CallWindowProcA( originalWndProc, hWnd, msg, wParam, lParam );
    }

    /** Gothic creates and shows its window seconds before the renderer gets it (SetClipper): an unpainted
        window at 0,0 that takes clicks while the Union splash and plugins load. Create it hidden instead. */
    HWND WINAPI hooked_CreateWindowExA( DWORD exStyle, LPCSTR className, LPCSTR windowName, DWORD style,
        int x, int y, int width, int height, HWND parent, HMENU menu, HINSTANCE instance, LPVOID param ) {
        const bool isGameWindow = !heldWindow && !parent && className && !IS_INTRESOURCE( className )
            && _stricmp( className, kGameWindowClass ) == 0;
        if ( !isGameWindow ) {
            return originalCreateWindowExA( exStyle, className, windowName, style, x, y, width, height, parent, menu, instance, param );
        }

        HWND hWnd = originalCreateWindowExA( exStyle, className, windowName, style & ~WS_VISIBLE, x, y, width, height, parent, menu, instance, param );
        if ( hWnd ) {
            heldWindow = hWnd;
            g_HoldGameWindowHidden = true;
            originalWndProc = reinterpret_cast<WNDPROC>( SetWindowLongPtrA( hWnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>( HoldWndProc ) ) );
            SetTimer( hWnd, kHoldTimerId, kHoldTimeoutMs, nullptr );
            Logging::Inf( "Game window created hidden; it is shown on the first presented frame." );
        }
        return hWnd;
    }
}

/** Replaces the exe's CRT entry point; runs before Gothic's static init and before Union's WinMain hook. */
static void __cdecl hooked_EntryPoint() {
    DetourTransactionBegin();
    InitializeEngine();
    if ( !Engine::PassThrough ) {
        DetourAttachTyped( &GameWindowHold::originalCreateWindowExA, GameWindowHold::hooked_CreateWindowExA );
    }
    DetourTransactionCommit();

    if ( !Engine::PassThrough ) {
        EnablePerMonitorDpiAwareness();
        PreloadGameFolderDlls();
    }
    originalEntryPoint();
}
#endif

[[noreturn]] void badAllocationHandler()
{
    while ( ShowCursor( true ) < 0 );
    if ( Engine::GraphicsEngine ) {
        if ( HWND outputWindow = Engine::GraphicsEngine->GetOutputWindow() ) {
            ShowWindow( outputWindow, SW_HIDE );
        }
    }

    BYTE* codeBase = reinterpret_cast<BYTE*>(GetModuleHandleA( nullptr ));
    PIMAGE_DOS_HEADER dos_header = reinterpret_cast<PIMAGE_DOS_HEADER>(codeBase);
    if ( dos_header->e_magic == IMAGE_DOS_SIGNATURE ) {
        PIMAGE_NT_HEADERS nt_header = reinterpret_cast<PIMAGE_NT_HEADERS>(&codeBase[dos_header->e_lfanew]);
        if ( nt_header->Signature == IMAGE_NT_SIGNATURE ) {
            if ( !(nt_header->FileHeader.Characteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE) ) {
                Logging::ErrBox( "Allocation failed due to running out of memory or virtual address space!\nLarge Address Aware flag in executable is missing.\nYou might want to patch your game with 4gb patch so that the game can use more memory." );
                exit( -1 );
            }
        }
    }

    if ( userHaveAMDGPU ) {
        Logging::ErrBox( "Allocation failed due to running out of memory or virtual address space!\nYou might experience random crashes when saving game due to heavy memory overhead caused by AMD drivers.\nIt is recommended to use 32-bit DXVK on top of GD3D11 for AMD users." );
    } else {
        Logging::ErrBox( "Allocation failed due to running out of memory or virtual address space!" );
    }
    exit( -1 );
}

BOOL WINAPI DllMain( HINSTANCE hInst, DWORD reason, LPVOID reserved ) {
    if ( DetourIsHelperProcess() ) {
        return TRUE;
    }

    if ( reason == DLL_PROCESS_ATTACH ) {
        DetourRestoreAfterWith();
        DetourTransactionBegin();

        // Setup bad allocation handler
        std::set_new_handler( badAllocationHandler );

        //DebugWrite_i("DDRAW Proxy DLL starting.\n", 0);
        hLThis = hInst;

        Engine::PassThrough = false;

        //_CrtSetDbgFlag (_CRTDBG_ALLOC_MEM_DF | _CRTDBG_LEAK_CHECK_DF);
        DetourAttachTyped( &originalExitProcess, hooked_ExitProcess );
#if defined(BUILD_GOTHIC_2_6_fix)
        DetourAttachTyped( &originalWinMain, hooked_WinMain  );
#endif
#if defined(GD3D11_INIT_AT_ENTRY_POINT)
        originalEntryPoint = reinterpret_cast<EntryPointFunc>(DetourGetEntryPoint( nullptr ));
        DetourAttachTyped( &originalEntryPoint, hooked_EntryPoint );
#else
        InitializeEngine();
#endif
        DetourTransactionCommit();

        char dllBuf[MAX_PATH];
        GetSystemDirectoryA( dllBuf, MAX_PATH );
        // We then append \ddraw.dll, which makes the string:
        // C:\windows\system32\ddraw.dll
        strcat_s( dllBuf, MAX_PATH, "\\ddraw.dll" );

        ddraw.dll = LoadLibraryA( dllBuf );
        if ( !ddraw.dll ) return FALSE;

        ddraw.AcquireDDThreadLock = GetProcAddress( ddraw.dll, "AcquireDDThreadLock" );
        ddraw.CheckFullscreen = GetProcAddress( ddraw.dll, "CheckFullscreen" );
        ddraw.CompleteCreateSysmemSurface = GetProcAddress( ddraw.dll, "CompleteCreateSysmemSurface" );
        ddraw.D3DParseUnknownCommand = GetProcAddress( ddraw.dll, "D3DParseUnknownCommand" );
        ddraw.DDGetAttachedSurfaceLcl = GetProcAddress( ddraw.dll, "DDGetAttachedSurfaceLcl" );
        ddraw.DDInternalLock = GetProcAddress( ddraw.dll, "DDInternalLock" );
        ddraw.DDInternalUnlock = GetProcAddress( ddraw.dll, "DDInternalUnlock" );
        ddraw.DSoundHelp = GetProcAddress( ddraw.dll, "DSoundHelp" );
        ddraw.DirectDrawCreate = GetProcAddress( ddraw.dll, "DirectDrawCreate" );
        ddraw.DirectDrawCreateClipper = GetProcAddress( ddraw.dll, "DirectDrawCreateClipper" );
        ddraw.DirectDrawCreateEx = GetProcAddress( ddraw.dll, "DirectDrawCreateEx" );
        ddraw.DirectDrawEnumerateA = GetProcAddress( ddraw.dll, "DirectDrawEnumerateA" );
        ddraw.DirectDrawEnumerateExA = GetProcAddress( ddraw.dll, "DirectDrawEnumerateExA" );
        ddraw.DirectDrawEnumerateExW = GetProcAddress( ddraw.dll, "DirectDrawEnumerateExW" );
        ddraw.DirectDrawEnumerateW = GetProcAddress( ddraw.dll, "DirectDrawEnumerateW" );
        ddraw.DllCanUnloadNow = GetProcAddress( ddraw.dll, "DllCanUnloadNow" );
        ddraw.DllGetClassObject = GetProcAddress( ddraw.dll, "DllGetClassObject" );
        ddraw.GetDDSurfaceLocal = GetProcAddress( ddraw.dll, "GetDDSurfaceLocal" );
        ddraw.GetOLEThunkData = GetProcAddress( ddraw.dll, "GetOLEThunkData" );
        ddraw.GetSurfaceFromDC = GetProcAddress( ddraw.dll, "GetSurfaceFromDC" );
        ddraw.RegisterSpecialCase = GetProcAddress( ddraw.dll, "RegisterSpecialCase" );
        ddraw.ReleaseDDThreadLock = GetProcAddress( ddraw.dll, "ReleaseDDThreadLock" );
    } else if ( reason == DLL_PROCESS_DETACH ) {
        Engine::OnProcessDetach();

        // Process exit: every other thread is already dead, so CoUninitialize could wait on one forever
        if ( reserved ) return TRUE;

        if ( comInitialized ) {
            comInitialized = false;
            CoUninitialize();
        }
        if ( ddraw.dll ) {
            FreeLibrary( ddraw.dll );
        }

        Logging::Inf( "DDRAW Proxy DLL signing off." );
    }
    return TRUE;
}
