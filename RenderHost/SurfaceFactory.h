#pragma once
#include "../D3D11Engine/pch.h"
#include <dxgi1_6.h>

/** AMD's and NVIDIA's frame generation swapchains only know windows, but create the real one through the DXGI factory they are
    given: this one makes it on our composition surface. */
class SurfaceFactory final : public IDXGIFactory7 {
public:
    static HRESULT Create( HANDLE surface, SurfaceFactory** out ) {
        Microsoft::WRL::ComPtr<IDXGIFactory5> factory;
        Microsoft::WRL::ComPtr<IDXGIFactoryMedia> media;
        HRESULT hr = CreateDXGIFactory1( IID_PPV_ARGS( factory.GetAddressOf() ) );
        if ( SUCCEEDED( hr ) ) hr = factory.As( &media );
        if ( SUCCEEDED( hr ) ) *out = new SurfaceFactory( factory, media, surface );
        return hr;
    }
    DXGI_SWAP_CHAIN_DESC1 Created = {};   // what was asked for; BufferCount 0: this factory was not used

    SurfaceFactory( Microsoft::WRL::ComPtr<IDXGIFactory5> factory, Microsoft::WRL::ComPtr<IDXGIFactoryMedia> media, HANDLE surface )
        : m_Factory( std::move( factory ) ), m_Media( std::move( media ) ), m_Surface( surface ) { m_Factory.As( &m_Factory7 ); }
    HRESULT STDMETHODCALLTYPE CreateSwapChainForHwnd( IUnknown* queue, HWND, const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*,
        IDXGIOutput*, IDXGISwapChain1** out ) override {
        Created = *desc;
        return m_Media->CreateSwapChainForCompositionSurfaceHandle( queue, m_Surface, desc, nullptr, out );
    }

    HRESULT STDMETHODCALLTYPE QueryInterface( REFIID id, void** out ) override {
        if ( !out ) return E_POINTER;
        if ( id != __uuidof( IUnknown ) && id != __uuidof( IDXGIObject ) && id != __uuidof( IDXGIFactory ) && id != __uuidof( IDXGIFactory1 )
            && id != __uuidof( IDXGIFactory2 ) && id != __uuidof( IDXGIFactory3 ) && id != __uuidof( IDXGIFactory4 ) && id != __uuidof( IDXGIFactory5 )
            && !( m_Factory7 && ( id == __uuidof( IDXGIFactory6 ) || id == __uuidof( IDXGIFactory7 ) ) ) ) {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        *out = static_cast<IDXGIFactory7*>( this );
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_Refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG refs = --m_Refs;
        if ( !refs ) delete this;
        return refs;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData( REFGUID a, UINT b, const void* c ) override { return m_Factory->SetPrivateData( a, b, c ); }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface( REFGUID a, const IUnknown* b ) override { return m_Factory->SetPrivateDataInterface( a, b ); }
    HRESULT STDMETHODCALLTYPE GetPrivateData( REFGUID a, UINT* b, void* c ) override { return m_Factory->GetPrivateData( a, b, c ); }
    HRESULT STDMETHODCALLTYPE GetParent( REFIID a, void** b ) override { return m_Factory->GetParent( a, b ); }
    HRESULT STDMETHODCALLTYPE EnumAdapters( UINT a, IDXGIAdapter** b ) override { return m_Factory->EnumAdapters( a, b ); }
    HRESULT STDMETHODCALLTYPE MakeWindowAssociation( HWND, UINT ) override { return S_OK; }   // the window belongs to the game
    HRESULT STDMETHODCALLTYPE GetWindowAssociation( HWND* a ) override { return m_Factory->GetWindowAssociation( a ); }
    HRESULT STDMETHODCALLTYPE CreateSwapChain( IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain** ) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateSoftwareAdapter( HMODULE a, IDXGIAdapter** b ) override { return m_Factory->CreateSoftwareAdapter( a, b ); }
    HRESULT STDMETHODCALLTYPE EnumAdapters1( UINT a, IDXGIAdapter1** b ) override { return m_Factory->EnumAdapters1( a, b ); }
    BOOL STDMETHODCALLTYPE IsCurrent() override { return m_Factory->IsCurrent(); }
    BOOL STDMETHODCALLTYPE IsWindowedStereoEnabled() override { return m_Factory->IsWindowedStereoEnabled(); }
    HRESULT STDMETHODCALLTYPE CreateSwapChainForCoreWindow( IUnknown*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*, IDXGISwapChain1** ) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetSharedResourceAdapterLuid( HANDLE a, LUID* b ) override { return m_Factory->GetSharedResourceAdapterLuid( a, b ); }
    HRESULT STDMETHODCALLTYPE RegisterStereoStatusWindow( HWND a, UINT b, DWORD* c ) override { return m_Factory->RegisterStereoStatusWindow( a, b, c ); }
    HRESULT STDMETHODCALLTYPE RegisterStereoStatusEvent( HANDLE a, DWORD* b ) override { return m_Factory->RegisterStereoStatusEvent( a, b ); }
    void STDMETHODCALLTYPE UnregisterStereoStatus( DWORD a ) override { m_Factory->UnregisterStereoStatus( a ); }
    HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusWindow( HWND a, UINT b, DWORD* c ) override { return m_Factory->RegisterOcclusionStatusWindow( a, b, c ); }
    HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusEvent( HANDLE a, DWORD* b ) override { return m_Factory->RegisterOcclusionStatusEvent( a, b ); }
    void STDMETHODCALLTYPE UnregisterOcclusionStatus( DWORD a ) override { m_Factory->UnregisterOcclusionStatus( a ); }
    HRESULT STDMETHODCALLTYPE CreateSwapChainForComposition( IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*, IDXGISwapChain1** ) override { return E_NOTIMPL; }
    UINT STDMETHODCALLTYPE GetCreationFlags() override { return m_Factory->GetCreationFlags(); }
    HRESULT STDMETHODCALLTYPE EnumAdapterByLuid( LUID a, REFIID b, void** c ) override { return m_Factory->EnumAdapterByLuid( a, b, c ); }
    HRESULT STDMETHODCALLTYPE EnumWarpAdapter( REFIID a, void** b ) override { return m_Factory->EnumWarpAdapter( a, b ); }
    HRESULT STDMETHODCALLTYPE CheckFeatureSupport( DXGI_FEATURE a, void* b, UINT c ) override { return m_Factory->CheckFeatureSupport( a, b, c ); }
    HRESULT STDMETHODCALLTYPE EnumAdapterByGpuPreference( UINT a, DXGI_GPU_PREFERENCE b, REFIID c, void** d ) override { return m_Factory7 ? m_Factory7->EnumAdapterByGpuPreference( a, b, c, d ) : E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE RegisterAdaptersChangedEvent( HANDLE a, DWORD* b ) override { return m_Factory7 ? m_Factory7->RegisterAdaptersChangedEvent( a, b ) : E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE UnregisterAdaptersChangedEvent( DWORD a ) override { return m_Factory7 ? m_Factory7->UnregisterAdaptersChangedEvent( a ) : E_NOTIMPL; }
private:
    Microsoft::WRL::ComPtr<IDXGIFactory7> m_Factory7;   // Windows 10 1809
    Microsoft::WRL::ComPtr<IDXGIFactory5> m_Factory;
    Microsoft::WRL::ComPtr<IDXGIFactoryMedia> m_Media;
    HANDLE m_Surface;   // only used while the swapchain is created
    std::atomic<ULONG> m_Refs = 1;
};
