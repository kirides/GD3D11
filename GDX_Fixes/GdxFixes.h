#pragma once

/* GDX_Fixes.dll: renderer-independent Gothic fixes. Plain C API, __cdecl, safe to GetProcAddress. */

#ifdef __cplusplus
extern "C" {
#endif

#ifdef GDX_FIXES_EXPORTS
#define GDX_FIXES_API __declspec(dllexport)
#else
#define GDX_FIXES_API __declspec(dllimport)
#endif

enum GdxFixesLogLevel {
    GDX_FIXES_LOG_DEBUG = 0,
    GDX_FIXES_LOG_INFO = 1,
    GDX_FIXES_LOG_WARN = 2,
    GDX_FIXES_LOG_ERROR = 3,
};

typedef void( __cdecl* GdxFixesLogCallback )( int level, const char* message );

/* Applies the enabled fixes once (DllMain already calls it); returns how many are active. */
GDX_FIXES_API int __cdecl GdxFixes_Init( void );
/* 1 if the fix with this ini id was applied, else 0. */
GDX_FIXES_API int __cdecl GdxFixes_IsActive( const char* id );
/* Routes log lines to the host as well; lines logged before the call are replayed. NULL detaches. */
GDX_FIXES_API void __cdecl GdxFixes_SetLogCallback( GdxFixesLogCallback callback );
GDX_FIXES_API const char* __cdecl GdxFixes_Version( void );

typedef int( __cdecl* PFN_GdxFixes_Init )( void );
typedef int( __cdecl* PFN_GdxFixes_IsActive )( const char* id );
typedef void( __cdecl* PFN_GdxFixes_SetLogCallback )( GdxFixesLogCallback callback );
typedef const char* ( __cdecl* PFN_GdxFixes_Version )( void );

#ifdef __cplusplus
}
#endif
