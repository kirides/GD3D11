/*  VarReferenceReset: deleting an item or NPC checks the script's instance variables in one tight loop.

    What: zCParser::ResetWithVarReferenceList (G2 2.6 0x00796BC0, G1 1.08k 0x006ED540, the same code) sets every
    instance symbol of a list that points to a dying object to null. It is replaced by the same loop without the
    three calls per symbol, and with the symbols further on in the list prefetched.

    Why it is exact: same symbols, same order, same test (type instance, address equals the object), same write.

    Why it helps: ~oCItem and ~oCNpc call it with every variable of their class, more than 1000 symbols spread over
    the heap; a savegame load deletes thousands of objects and spends 3-4% of its time here.  */
#include "../Fixes.h"

#include <xmmintrin.h>

namespace Gdx::Fixes {
    namespace {
        constexpr Code kFunctions_G2[] = { { 0x00796BC0, "\x56\x57\x8B\x7C\x24\x0C"sv } };
        constexpr Code kFunctions_G1[] = { { 0x006ED540, "\x56\x57\x8B\x7C\x24\x0C"sv } };

        struct Symbol {             // zCPar_Symbol
            char Name[0x1C];
            void* Instance;
            uint32_t Flags;
        };
        static_assert( offsetof( Symbol, Instance ) == 0x1C && offsetof( Symbol, Flags ) == 0x20 );
        template<class T> struct Array { T* Data; int Allocated, Count; };   // zCArray
        struct Parser {
            char Before[0x18];
            Array<Symbol*> Symbols;     // zCPar_SymbolTable at 0x10
        };
        static_assert( offsetof( Parser, Symbols ) == 0x18 );
        constexpr uint32_t kTypeMask = 0xF000, kTypeInstance = 0x7000;

        using ResetFn = void( __fastcall* )( Parser*, void* edx, const Array<int>* references, const void* object );
        ResetFn g_reset;

        void __fastcall HookedReset( Parser* parser, void*, const Array<int>* references, const void* object ) {
            Symbol* const* const symbols = parser->Symbols.Data;
            const uint32_t symbolCount = parser->Symbols.Count > 0 ? static_cast<uint32_t>( parser->Symbols.Count ) : 0;
            const int count = references->Count;
            constexpr int kAhead = 16;
            for ( int i = 0; i < count; ++i ) {
                if ( i + kAhead < count ) {
                    if ( const uint32_t ahead = static_cast<uint32_t>( references->Data[i + kAhead] ); ahead < symbolCount && symbols[ahead] )
                        _mm_prefetch( reinterpret_cast<const char*>( &symbols[ahead]->Instance ), _MM_HINT_T0 );
                }
                const uint32_t index = static_cast<uint32_t>( references->Data[i] );
                Symbol* symbol = index < symbolCount ? symbols[index] : nullptr;
                if ( symbol && ( symbol->Flags & kTypeMask ) == kTypeInstance && symbol->Instance == object ) symbol->Instance = nullptr;
            }
        }

        FixResult Install( Game game ) {
            const auto functions = PerGame( game, kFunctions_G2, kFunctions_G1 );
            g_reset = reinterpret_cast<ResetFn>( functions[0].Address );
            HookTransaction tx( "VarReferenceReset" );
            tx.Attach( reinterpret_cast<void**>( &g_reset ), reinterpret_cast<void*>( &HookedReset ), functions[0].Bytes );
            return tx.Commit();
        }
    }

    extern const FixDef VarReferenceReset = {
        "VarReferenceReset", "Deleting items and NPCs: script variables pointing to them are cleared in one tight loop (exact)",
        true, GameG2_26 | GameG1_108k, &Install, "-GNOVARREFERENCERESET" };
}
