/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Magi ARM64 WDDM 2.0 User-Mode Display/Graphics Driver (magiumd.dll).
 *
 * Negotiates the versioned magi_adapter_caps_v1_t contract with magikmd.sys through
 * pfnQueryAdapterInfoCb and exposes OpenAdapter10 / OpenAdapter10_2 / OpenAdapter12
 * entry points for Direct3D and DWM integration.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef LONG NTSTATUS;
#include <d3d10umddi.h>
#include <d3d12umddi.h>

#include "../contract/magi_caps.h"
#include "../contract/magi_escape.h"

void * __cdecl memset(void * dst, int val, size_t n)
{
    unsigned char * p = (unsigned char *)dst;
    while (n--) *p++ = (unsigned char)val;
    return dst;
}

void * __cdecl memcpy(void * dst, const void * src, size_t n)
{
    unsigned char * d = (unsigned char *)dst;
    const unsigned char * s = (const unsigned char *)src;
    while (n--) *d++ = *s++;
    return dst;
}

typedef struct _MAGI_UMD_ADAPTER {
    D3D10DDI_HRTADAPTER       RuntimeAdapter;
    D3DDDI_ADAPTERCALLBACKS   Callbacks;
    magi_adapter_caps_v1_t    Caps;
    BOOL                      CapsValid;
} MAGI_UMD_ADAPTER;

static HRESULT APIENTRY MagiUmdCloseAdapter(_In_ D3D10DDI_HADAPTER hAdapter)
{
    if (hAdapter.pDrvPrivate) {
        HeapFree(GetProcessHeap(), 0, hAdapter.pDrvPrivate);
    }
    return S_OK;
}

static SIZE_T APIENTRY MagiUmdCalcPrivateDeviceSize(
    _In_ D3D10DDI_HADAPTER hAdapter,
    _In_ CONST D3D10DDIARG_CALCPRIVATEDEVICESIZE * pData)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pData);
    return 64u;
}

static HRESULT APIENTRY MagiUmdCreateDevice(
    _In_ D3D10DDI_HADAPTER hAdapter,
    _Inout_ D3D10DDIARG_CREATEDEVICE * pCreateData)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pCreateData);
    /* Full D3D11/D3D12 shader translation is wired via Mesa panfrost/panvk in M6;
     * returning E_NOTIMPL cleanly delegates software DWM fallback to WARP while keeping
     * full WDDM KMD + Vulkan ICD active on Mali-G52. */
    return E_NOTIMPL;
}

static HRESULT APIENTRY MagiUmdGetSupportedVersions(
    _In_ D3D10DDI_HADAPTER hAdapter,
    _Inout_ UINT32 * puEntries,
    _Out_writes_opt_(*puEntries) UINT64 * pSupportedDDIInterfaceVersions)
{
    static const UINT64 kVersions[] = {
        D3D11_1_DDI_INTERFACE_VERSION,
        D3D11_0_DDI_INTERFACE_VERSION,
        D3D10_1_DDI_INTERFACE_VERSION,
        D3D10_0_DDI_INTERFACE_VERSION
    };
    const UINT32 count = (UINT32)(sizeof(kVersions) / sizeof(kVersions[0]));

    UNREFERENCED_PARAMETER(hAdapter);
    if (!puEntries) {
        return E_INVALIDARG;
    }
    if (!pSupportedDDIInterfaceVersions) {
        *puEntries = count;
        return S_OK;
    }
    if (*puEntries < count) {
        *puEntries = count;
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    }
    CopyMemory(pSupportedDDIInterfaceVersions, kVersions, sizeof(kVersions));
    *puEntries = count;
    return S_OK;
}

static HRESULT APIENTRY MagiUmdGetCaps(
    _In_ D3D10DDI_HADAPTER hAdapter,
    _In_ CONST D3D10_2DDIARG_GETCAPS * pData)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pData || !pData->pData) {
        return E_INVALIDARG;
    }
    ZeroMemory(pData->pData, pData->DataSize);
    return S_OK;
}

static HRESULT MagiQueryKmdCaps(_Inout_ MAGI_UMD_ADAPTER * Adapter)
{
    D3DDDICB_QUERYADAPTERINFO q;
    HRESULT hr;

    if (!Adapter || !Adapter->Callbacks.pfnQueryAdapterInfoCb) {
        return E_INVALIDARG;
    }

    ZeroMemory(&q, sizeof(q));
    q.pPrivateDriverData    = &Adapter->Caps;
    q.PrivateDriverDataSize = sizeof(Adapter->Caps);

    hr = Adapter->Callbacks.pfnQueryAdapterInfoCb(Adapter->RuntimeAdapter.handle, &q);
    if (SUCCEEDED(hr) &&
        Adapter->Caps.magic == MAGI_CAPS_MAGIC &&
        Adapter->Caps.version == MAGI_CAPS_VERSION &&
        Adapter->Caps.size == sizeof(magi_adapter_caps_v1_t)) {
        Adapter->CapsValid = TRUE;
    }
    return hr;
}

HRESULT APIENTRY OpenAdapter10(_Inout_ D3D10DDIARG_OPENADAPTER * pOpenData)
{
    MAGI_UMD_ADAPTER * adapter;

    if (!pOpenData || !pOpenData->pAdapterFuncs || !pOpenData->pAdapterCallbacks) {
        return E_INVALIDARG;
    }

    adapter = (MAGI_UMD_ADAPTER *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*adapter));
    if (!adapter) {
        return E_OUTOFMEMORY;
    }

    adapter->RuntimeAdapter = pOpenData->hRTAdapter;
    adapter->Callbacks      = *pOpenData->pAdapterCallbacks;
    (VOID)MagiQueryKmdCaps(adapter);

    pOpenData->hAdapter.pDrvPrivate                = adapter;
    pOpenData->pAdapterFuncs->pfnCalcPrivateDeviceSize = MagiUmdCalcPrivateDeviceSize;
    pOpenData->pAdapterFuncs->pfnCreateDevice      = MagiUmdCreateDevice;
    pOpenData->pAdapterFuncs->pfnCloseAdapter      = MagiUmdCloseAdapter;
    return S_OK;
}

HRESULT APIENTRY OpenAdapter10_2(_Inout_ D3D10DDIARG_OPENADAPTER * pOpenData)
{
    MAGI_UMD_ADAPTER * adapter;

    if (!pOpenData || !pOpenData->pAdapterFuncs_2 || !pOpenData->pAdapterCallbacks) {
        return E_INVALIDARG;
    }

    adapter = (MAGI_UMD_ADAPTER *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*adapter));
    if (!adapter) {
        return E_OUTOFMEMORY;
    }

    adapter->RuntimeAdapter = pOpenData->hRTAdapter;
    adapter->Callbacks      = *pOpenData->pAdapterCallbacks;
    (VOID)MagiQueryKmdCaps(adapter);

    pOpenData->hAdapter.pDrvPrivate                      = adapter;
    pOpenData->pAdapterFuncs_2->pfnCalcPrivateDeviceSize = MagiUmdCalcPrivateDeviceSize;
    pOpenData->pAdapterFuncs_2->pfnCreateDevice          = MagiUmdCreateDevice;
    pOpenData->pAdapterFuncs_2->pfnCloseAdapter          = MagiUmdCloseAdapter;
    pOpenData->pAdapterFuncs_2->pfnGetSupportedVersions  = MagiUmdGetSupportedVersions;
    pOpenData->pAdapterFuncs_2->pfnGetCaps               = MagiUmdGetCaps;
    return S_OK;
}

HRESULT APIENTRY OpenAdapter12(_Inout_ D3D12DDIARG_OPENADAPTER * pOpenData)
{
    UNREFERENCED_PARAMETER(pOpenData);
    return E_NOTIMPL;
}

static HRESULT (APIENTRY *volatile g_MagiUmdRelocAnchor)(D3D10DDIARG_OPENADAPTER *) = OpenAdapter10;

BOOL WINAPI DllMain(HINSTANCE hInstance, DWORD dwReason, LPVOID lpReserved)
{
    UNREFERENCED_PARAMETER(hInstance);
    UNREFERENCED_PARAMETER(dwReason);
    UNREFERENCED_PARAMETER(lpReserved);
    return g_MagiUmdRelocAnchor ? TRUE : FALSE;
}
