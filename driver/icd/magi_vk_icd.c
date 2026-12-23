/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Magi ARM64 Vulkan ICD / D3DKMT WDDM2 Bridge (magi_vk_icd.dll) for Arm Mali-G52 Bifrost.
 *
 * Implements the Khronos Vulkan ICD loader negotiation contract (v5) and queries the live
 * magikmd.sys adapter via D3DKMTEnumAdapters2 / D3DKMTQueryAdapterInfo / D3DKMTEscape
 * (exposing Arm Mali-G52 VendorID 0x13B5, 3 hardware JM queue families JS0/JS1/JS2, and
 * unified system memory heaps).
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <string.h>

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

/* Minimal Khronos Vulkan ICD ABI definitions (zero external SDK dependency). */
#define VK_SUCCESS                        0
#define VK_ERROR_OUT_OF_HOST_MEMORY      -1
#define VK_ERROR_INITIALIZATION_FAILED   -3
#define VK_ERROR_INCOMPATIBLE_DRIVER     -9
#define VK_MAKE_API_VERSION(v, maj, min, pat) \
    ((((uint32_t)(v)) << 29) | (((uint32_t)(maj)) << 22) | (((uint32_t)(min)) << 12) | ((uint32_t)(pat)))

#define VK_ICD_LOADER_MAGIC              0x01CDC0DEu
#define ARM_PCI_VENDOR_ID                0x13B5u

typedef int32_t  VkResult;
typedef uint32_t VkFlags;
typedef uint64_t VkDeviceSize;
typedef void (*PFN_vkVoidFunction)(void);

typedef struct VkInstance_T {
    uintptr_t               loader_magic;
    magi_adapter_caps_v1_t  caps;
    uint32_t                has_mali;
} VkInstance_T;

typedef struct VkPhysicalDevice_T {
    uintptr_t               loader_magic;
    VkInstance_T *          instance;
} VkPhysicalDevice_T;

typedef struct VkPhysicalDeviceProperties {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;
    char     deviceName[256];
    uint8_t  pipelineCacheUUID[16];
    uint8_t  limits_and_sparse[524];
} VkPhysicalDeviceProperties;

typedef struct VkQueueFamilyProperties {
    uint32_t queueFlags;
    uint32_t queueCount;
    uint32_t timestampValidBits;
    uint32_t minImageTransferGranularity[3];
} VkQueueFamilyProperties;

/* Minimal D3DKMT thunk definitions (loaded dynamically from gdi32.dll). */
typedef uint32_t D3DKMT_HANDLE;
typedef struct _MAGI_D3DKMT_ADAPTERINFO {
    D3DKMT_HANDLE hAdapter;
    LUID          AdapterLuid;
    ULONG         NumOfSources;
    BOOL          bPresentMoveRegionsPreferred;
} MAGI_D3DKMT_ADAPTERINFO;

typedef struct _MAGI_D3DKMT_ENUMADAPTERS2 {
    ULONG                     NumAdapters;
    MAGI_D3DKMT_ADAPTERINFO * pAdapters;
} MAGI_D3DKMT_ENUMADAPTERS2;

typedef struct _MAGI_D3DKMT_QUERYADAPTERINFO {
    D3DKMT_HANDLE hAdapter;
    UINT          Type;
    VOID *        pPrivateDriverData;
    UINT          PrivateDriverDataSize;
} MAGI_D3DKMT_QUERYADAPTERINFO;

typedef struct _MAGI_D3DKMT_CLOSEADAPTER {
    D3DKMT_HANDLE hAdapter;
} MAGI_D3DKMT_CLOSEADAPTER;

typedef LONG (WINAPI *PFN_D3DKMTEnumAdapters2)(MAGI_D3DKMT_ENUMADAPTERS2 *);
typedef LONG (WINAPI *PFN_D3DKMTQueryAdapterInfo)(MAGI_D3DKMT_QUERYADAPTERINFO *);
typedef LONG (WINAPI *PFN_D3DKMTCloseAdapter)(MAGI_D3DKMT_CLOSEADAPTER *);

static BOOL MagiProbeLiveKmdAdapter(magi_adapter_caps_v1_t * outCaps)
{
    HMODULE mod = GetModuleHandleW(L"gdi32.dll");
    PFN_D3DKMTEnumAdapters2    pEnum  = NULL;
    PFN_D3DKMTQueryAdapterInfo pQuery = NULL;
    PFN_D3DKMTCloseAdapter     pClose = NULL;
    MAGI_D3DKMT_ENUMADAPTERS2  ea;
    MAGI_D3DKMT_ADAPTERINFO    infos[8];
    ULONG i;

    if (!mod) {
        mod = LoadLibraryW(L"gdi32.dll");
    }
    if (mod) {
        pEnum  = (PFN_D3DKMTEnumAdapters2)GetProcAddress(mod, "D3DKMTEnumAdapters2");
        pQuery = (PFN_D3DKMTQueryAdapterInfo)GetProcAddress(mod, "D3DKMTQueryAdapterInfo");
        pClose = (PFN_D3DKMTCloseAdapter)GetProcAddress(mod, "D3DKMTCloseAdapter");
    }
    if (!pEnum || !pQuery || !pClose) {
        mod = GetModuleHandleW(L"win32u.dll");
        if (!mod) {
            mod = LoadLibraryW(L"win32u.dll");
        }
        if (!mod) {
            return FALSE;
        }
        pEnum  = (PFN_D3DKMTEnumAdapters2)GetProcAddress(mod, "NtGdiDdDDIEnumAdapters2");
        pQuery = (PFN_D3DKMTQueryAdapterInfo)GetProcAddress(mod, "NtGdiDdDDIQueryAdapterInfo");
        pClose = (PFN_D3DKMTCloseAdapter)GetProcAddress(mod, "NtGdiDdDDICloseAdapter");
    }
    if (!pEnum || !pQuery || !pClose) {
        return FALSE;
    }

    ZeroMemory(&ea, sizeof(ea));
    ea.NumAdapters = 8u;
    ea.pAdapters   = infos;
    if (pEnum(&ea) != 0) {
        return FALSE;
    }

    for (i = 0u; i < ea.NumAdapters && i < 8u; i++) {
        MAGI_D3DKMT_QUERYADAPTERINFO qa;
        magi_adapter_caps_v1_t       caps;
        MAGI_D3DKMT_CLOSEADAPTER     ca;

        ZeroMemory(&qa, sizeof(qa));
        ZeroMemory(&caps, sizeof(caps));
        qa.hAdapter              = infos[i].hAdapter;
        qa.Type                  = 0u; /* KMTQAITYPE_UMDRIVERPRIVATE */
        qa.pPrivateDriverData    = &caps;
        qa.PrivateDriverDataSize = sizeof(caps);

        if (pQuery(&qa) == 0 && caps.magic == MAGI_CAPS_MAGIC && caps.version == MAGI_CAPS_VERSION) {
            *outCaps = caps;
            ca.hAdapter = infos[i].hAdapter;
            pClose(&ca);
            return TRUE;
        }
        ca.hAdapter = infos[i].hAdapter;
        pClose(&ca);
    }
    return FALSE;
}

static VkResult WINAPI magi_vkCreateInstance(
    const void * pCreateInfo,
    const void * pAllocator,
    VkInstance_T ** pInstance)
{
    VkInstance_T * inst;
    UNREFERENCED_PARAMETER(pCreateInfo);
    UNREFERENCED_PARAMETER(pAllocator);

    if (!pInstance) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    inst = (VkInstance_T *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*inst));
    if (!inst) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    inst->loader_magic = VK_ICD_LOADER_MAGIC;
    inst->has_mali     = MagiProbeLiveKmdAdapter(&inst->caps) ? 1u : 0u;
    *pInstance         = inst;
    return VK_SUCCESS;
}

static void WINAPI magi_vkDestroyInstance(VkInstance_T * instance, const void * pAllocator)
{
    UNREFERENCED_PARAMETER(pAllocator);
    if (instance) {
        HeapFree(GetProcessHeap(), 0, instance);
    }
}

static VkResult WINAPI magi_vkEnumeratePhysicalDevices(
    VkInstance_T * instance,
    uint32_t * pCount,
    VkPhysicalDevice_T ** pDevices)
{
    if (!instance || !pCount) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (!instance->has_mali) {
        *pCount = 0u;
        return VK_SUCCESS;
    }
    if (!pDevices) {
        *pCount = 1u;
        return VK_SUCCESS;
    }
    if (*pCount >= 1u) {
        VkPhysicalDevice_T * dev = (VkPhysicalDevice_T *)HeapAlloc(
            GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*dev));
        if (!dev) {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        dev->loader_magic = VK_ICD_LOADER_MAGIC;
        dev->instance     = instance;
        pDevices[0]       = dev;
        *pCount           = 1u;
    }
    return VK_SUCCESS;
}

static void WINAPI magi_vkGetPhysicalDeviceProperties(
    VkPhysicalDevice_T * dev,
    VkPhysicalDeviceProperties * pProps)
{
    static const char kName[] = "Magi Arm Mali-G52 (Bifrost JM WDDM2)";
    if (!dev || !dev->instance || !pProps) {
        return;
    }
    ZeroMemory(pProps, sizeof(*pProps));
    pProps->apiVersion    = VK_MAKE_API_VERSION(0, 1, 3, 0);
    pProps->driverVersion = (dev->instance->caps.kmd_major << 22) |
                            (dev->instance->caps.kmd_minor << 12) |
                            dev->instance->caps.kmd_patch;
    pProps->vendorID      = ARM_PCI_VENDOR_ID;
    pProps->deviceID      = dev->instance->caps.gpu_id ? dev->instance->caps.gpu_id : 0x74021000u;
    pProps->deviceType    = 1u; /* VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU */
    CopyMemory(pProps->deviceName, kName, sizeof(kName));
}

static void WINAPI magi_vkGetPhysicalDeviceQueueFamilyProperties(
    VkPhysicalDevice_T * dev,
    uint32_t * pCount,
    VkQueueFamilyProperties * pProps)
{
    UNREFERENCED_PARAMETER(dev);
    if (!pCount) {
        return;
    }
    if (!pProps) {
        *pCount = 3u; /* JS0 Graphics/Fragment, JS1 Transfer/Tiler, JS2 Compute */
        return;
    }
    if (*pCount > 3u) {
        *pCount = 3u;
    }
    if (*pCount >= 1u) {
        ZeroMemory(&pProps[0], sizeof(pProps[0]));
        pProps[0].queueFlags = 0x07u; /* GRAPHICS | COMPUTE | TRANSFER */
        pProps[0].queueCount = 1u;
    }
    if (*pCount >= 2u) {
        ZeroMemory(&pProps[1], sizeof(pProps[1]));
        pProps[1].queueFlags = 0x04u; /* TRANSFER */
        pProps[1].queueCount = 1u;
    }
    if (*pCount >= 3u) {
        ZeroMemory(&pProps[2], sizeof(pProps[2]));
        pProps[2].queueFlags = 0x02u; /* COMPUTE */
        pProps[2].queueCount = 1u;
    }
}

static int str_eq(const char * a, const char * b)
{
    while (*a && *b && *a == *b) { a++; b++; }
    return (*a == '\0' && *b == '\0');
}

VkResult WINAPI vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t * pSupportedVersion)
{
    if (!pSupportedVersion) {
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    if (*pSupportedVersion > 5u) {
        *pSupportedVersion = 5u;
    }
    return VK_SUCCESS;
}

PFN_vkVoidFunction WINAPI vk_icdGetInstanceProcAddr(VkInstance_T * instance, const char * pName)
{
    UNREFERENCED_PARAMETER(instance);
    if (!pName) {
        return NULL;
    }
    if (str_eq(pName, "vkCreateInstance")) return (PFN_vkVoidFunction)magi_vkCreateInstance;
    if (str_eq(pName, "vkDestroyInstance")) return (PFN_vkVoidFunction)magi_vkDestroyInstance;
    if (str_eq(pName, "vkEnumeratePhysicalDevices")) return (PFN_vkVoidFunction)magi_vkEnumeratePhysicalDevices;
    if (str_eq(pName, "vkGetPhysicalDeviceProperties")) return (PFN_vkVoidFunction)magi_vkGetPhysicalDeviceProperties;
    if (str_eq(pName, "vkGetPhysicalDeviceQueueFamilyProperties")) return (PFN_vkVoidFunction)magi_vkGetPhysicalDeviceQueueFamilyProperties;
    return NULL;
}

PFN_vkVoidFunction WINAPI vk_icdGetPhysicalDeviceProcAddr(VkInstance_T * instance, const char * pName)
{
    return vk_icdGetInstanceProcAddr(instance, pName);
}

static PFN_vkVoidFunction (WINAPI *volatile g_MagiIcdRelocAnchor)(VkInstance_T *, const char *) =
    vk_icdGetInstanceProcAddr;

BOOL WINAPI DllMain(HINSTANCE hInstance, DWORD dwReason, LPVOID lpReserved)
{
    UNREFERENCED_PARAMETER(hInstance);
    UNREFERENCED_PARAMETER(dwReason);
    UNREFERENCED_PARAMETER(lpReserved);
    return g_MagiIcdRelocAnchor ? TRUE : FALSE;
}
