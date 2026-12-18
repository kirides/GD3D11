#pragma once

// -GLOADPROFILE: savegame load timing. Phase scopes add up wall time per name; a sampler thread records the
// main thread's call stacks during the load into System\GD3D11\loadprofile_<n>.txt (tools/loadprofile.py).
namespace LoadProfiler {
    bool Enabled();
    void BeginLoad( int slot );
    void EndLoad();
    bool Active();
    // Per world frame: times the first frames after a load.
    void OnFrame();

    class Scope {
    public:
        explicit Scope( const char* name );
        ~Scope();
    private:
        const char* m_Name;
        long long m_Start;
    };
}
