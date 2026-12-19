#pragma once
#include <cstddef>
#include <cstdint>

/** Checked code writes: a patch is applied only over the exe's original bytes (read from the file on disk) or
    over bytes we wrote ourselves; bytes that already hold the patch are left alone, anything else is logged. */
namespace PatchGuard {
    enum class Result { Applied, AlreadyPatched, Unchecked, Collision, Overridden };
    Result Write( uintptr_t address, const void* data, size_t size, const char* kind );
    /** Known exception: writes even over another module's patch and names that module once in the log. */
    Result Override( uintptr_t address, const void* data, size_t size, const char* what, const char* why );
    /** Prologue of a function about to be detoured: logs an existing hook there. False if that hook is ours. */
    bool CheckHookTarget( const void* target );
    void LogSummary();
}
