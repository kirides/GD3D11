#pragma once

#ifndef __FUNCSIG__
#define __FUNCSIG__ __builtin_FUNCSIG()
#endif

#pragma warning(disable: 4731) // Change of ebp from inline assembly
#pragma warning(disable: 4244) // Loss of data during conversion

#if !PUBLIC_RELEASE
#define DEBUG_D3D11
// assume SSE3 is available when compiling in debug mode for SSE2
#if _M_IX86_FP == 2 // SSE2
// #define _XM_SSE3_INTRINSICS_
#endif
#endif

#include <tracy/public/tracy/Tracy.hpp>
#include <tracy/public/client/TracyCallstack.hpp>
#include <tracy/public/tracy/TracyD3D11.hpp>
#include "MemoryTracker.h"
#include <Windows.h>
#include <wrl/client.h>
#include <chrono>
// magic_enum finds enum names by instantiating a template for every value in [MIN, MAX]; with its default
// [-128, 127] each reflected enum cost ~0.5 s of compile time per TU (the settings windows reflect ~20).
// Our reflected enums are small; a larger enum must declare its own range (see ShaderIDs.h, D3D12Texture.cpp),
// otherwise values outside this window get an empty name.
#define MAGIC_ENUM_RANGE_MIN -8
#define MAGIC_ENUM_RANGE_MAX 31
#include <magic_enum/magic_enum.hpp>
#include <d3d11_4.h>
#include <d3d12.h> // declarations only; d3d12.dll is still loaded dynamically
#include <DirectXMath.h>
#include <DirectXCollision.h>
#include <deque>
#include <queue>
#include <random>
#include <future>
#include <list>
#include <map>
#include <span>
#include <array>
#include <mmsystem.h>
#include <set>
#include <signal.h>
#include <unordered_map>
#include <unordered_set>
#include <filesystem>
#include <gtl/phmap.hpp>

#include "Logger.h"
#include "Logging.h"
#include "Types.h"
#include "VertexTypes.h"

using namespace DirectX;

#ifndef VERSION_NUMBER
#define VERSION_NUMBER "17.10-dev"
#define IS_DEV_BUILD
#endif
#ifndef BUILD_DATE
#define BUILD_DATE __DATE__
#endif

__declspec(selectany) const char* VERSION_NUMBER_STR = VERSION_NUMBER;

extern bool FeatureLevel10Compatibility;
extern bool GMPModeActive;

/** D3D7-Call logging */
#define DebugWriteValue(value, check) if (value == check) { Logging::Inf( " - {}", #check ); }
#define DebugWriteFlag(value, check) if ((value & check) == check) { Logging::Inf( " - {}", #check ); }
#define DebugWrite(debugMessage) DebugWrite_i(debugMessage, (void *) this);

/** Debugging */
#define SAFE_RELEASE(x) if (x) { x->Release(); x = nullptr; }
#define SAFE_DELETE(x) delete x; x = nullptr;
//#define V(x) x

// Makro to convert a makro value to a string literal
#define VALUE(string) #string
#define TO_LITERAL(string) VALUE(string)

/** zCObject Managing */
void zCObject_AddRef( void* o );
void zCObject_Release( void* o );

/** Called from the ExitProcess hook: the game's CRT has already run ZenGin's static destructors (zCClassDef
    and its object lists are gone), so deleting a zCObject now crashes. From here on zCObject_Release leaves
    the reference alone; the process is exiting, the leak is harmless. */
void zCObject_DisableReleasesForExit();

/** Writes a string of the D3D7-Call log */
void DebugWrite_i( LPCSTR lpDebugMessage, void* thisptr );

/** Computes the size in bytes of the given FVF */
int ComputeFVFSize( DWORD fvf );

typedef unsigned short (*ZQuantizeHalfFloat)(float input);
typedef void (*ZQuantizeHalfFloat_X4)(float* input, unsigned short* output);
typedef float (*ZUnquantizeHalfFloat)(unsigned short input);
typedef void (*ZUnquantizeHalfFloat_X4)(unsigned short* input, float* output);

extern ZQuantizeHalfFloat QuantizeHalfFloat;
extern ZQuantizeHalfFloat_X4 QuantizeHalfFloat_X4;
extern ZUnquantizeHalfFloat UnquantizeHalfFloat;
extern ZUnquantizeHalfFloat_X4 UnquantizeHalfFloat_X4;
extern ZUnquantizeHalfFloat_X4 UnquantizeHalfFloat_X8;

#ifdef BUILD_GOTHIC_2_6_fix
#define SWITCH_ENGINE(G1, G1A, G2A, OTHER) G2A
#elif defined(BUILD_GOTHIC_1_CLASSIC)
#define SWITCH_ENGINE(G1, G1A, G2A, OTHER) G1
#elif defined(BUILD_GOTHIC_1_08k) && defined(BUILD_1_12F)
#define SWITCH_ENGINE(G1, G1A, G2A, OTHER) G1A
#else
#define SWITCH_ENGINE(G1, G1A, G2A, OTHER) OTHER
#endif

#define SWITCH_ENGINE12(G1, G2) SWITCH_ENGINE(G1, G1, G2, G2)

template<typename T>
[[nodiscard]] constexpr T SwitchEngine( T g1, T g1a, T g2a, T other ) {
#ifdef BUILD_GOTHIC_2_6_fix
    return g2a;
#elif defined(BUILD_GOTHIC_1_CLASSIC)
    return g1;
#elif defined(BUILD_GOTHIC_1_08k) && defined(BUILD_1_12F)
    return g1a;
#else
    return g2;
#endif
}

template<typename T>
[[nodiscard]] constexpr T SwitchG1G2( T g1, T g2 ) {
#if defined(BUILD_GOTHIC_1_08k) // both G1 and G1 sequel
    return g1;
#else
    return g2;
#endif
}
