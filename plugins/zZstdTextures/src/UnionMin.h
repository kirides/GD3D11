#pragma once
// The Union SDK 1.0m core (hooks, engine version) without the ZenGin class headers: this plugin only needs two
// function addresses per engine. Same as the SDK's UnionAfx.h minus "ZenGin\zGothicAPI.h".

#define UNION_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#pragma warning( disable : 4005 4244 4251 4275 4305 4595 4715 4800 4805 )

extern "C" {
#include <Windows.h>
#include <Psapi.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
}

#pragma comment( lib, "Psapi.lib" )
#pragma comment( lib, "Shw32.lib" )
#pragma comment( lib, "Vdfs32g.lib" )

#define SHWAPI __declspec( dllimport )
#define ASTAPI __declspec( dllimport )
#define VDFAPI __declspec( dllimport )

#include "Memory\Shw32.h"
#include "Common\Common.h"
using namespace Common;
#include "Core\Core.h"
using namespace UnionCore;
