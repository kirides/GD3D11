#pragma once

/** Memory location switch */
//#define BUILD_GOTHIC_1_08k
//#define BUILD_GOTHIC_2_6_fix

#define PTR_OFFSET(ptr, x) (reinterpret_cast<DWORD>(ptr) + (x))
#define THISPTR_OFFSET(x) PTR_OFFSET(this, x)

#include "PatchGuard.h"

// Checked writes (PatchGuard): applied over the original or our own bytes only, logged otherwise.
template<typename T, size_t n >
static void PatchAddr( unsigned int adr, const T( &v )[n] ) {
    PatchGuard::Write( adr, v, n - 1, "PatchAddr" );
}

static void PatchCall( unsigned int adr, unsigned int func ) {
    unsigned char code[5] = { 0xE8 };
    const DWORD rel = func - adr - 5;
    memcpy( code + 1, &rel, 4 );
    PatchGuard::Write( adr, code, 5, "PatchCall" );
}

static void PatchJMP( unsigned int adr, unsigned int jmp ) {
    unsigned char code[5] = { 0xE9 };
    const DWORD rel = jmp - adr - 5;
    memcpy( code + 1, &rel, 4 );
    PatchGuard::Write( adr, code, 5, "PatchJMP" );
}

#define INST_NOP 0x90
#define REPLACE_OP(addr, op) {unsigned char* a = (unsigned char*)addr; *a = op;}
#define REPLACE_RANGE(start, end_incl, op) {for(int i=start; i<=end_incl;i++){REPLACE_OP(i, op);}}

#ifdef BUILD_GOTHIC_1_08k
#ifdef BUILD_1_12F
#include "GothicMemoryLocations1_12f.h"
#else
#include "GothicMemoryLocations1_08k.h"
#endif
#endif

#ifdef BUILD_GOTHIC_2_6_fix
#ifdef BUILD_SPACER
#include "GothicMemoryLocations2_6_fix_Spacer.h"
#else
#include "GothicMemoryLocations2_6_fix.h"
#endif
#endif
