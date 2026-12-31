/* Bridge Windows D3D12 adapter discovery to the paired vkd3d backend. */
#include <windows.h>
#include <d3d12.h>
#include <d3d12umddi.h>
#include <new>
#include <cstring>
#include <cstdio>
#include <qcdx_escape.h>

#include "qcdx_d3d12.h"

extern "C" HRESULT WINAPI Vkd3dCreateDeviceFromLuid(_In_ const LUID       *pAdapterLuid,
                                                    _In_ D3D_FEATURE_LEVEL minimumFeatureLevel,
                                                    _In_ REFIID            riid,
                                                    _Outptr_ VOID        **ppDevice);

static_assert(sizeof(qcdx_adapter_info_luid) == 24);

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxCloseAdapter(
    _In_ D3D12DDI_HADAPTER hAdapter
    )
{
    QcdxAdapter *pAdapter = static_cast<QcdxAdapter *>(hAdapter.pDrvPrivate);

    if (!pAdapter) {
        return E_INVALIDARG;
    }

    QcdxTraceInitialization(pAdapter, "adapter-close", 0, 0, 0, S_OK);
    pAdapter->pDevice->Release();
    delete pAdapter;
    return S_OK;
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxGetSupportedVersions(
    _In_ D3D12DDI_HADAPTER            hAdapter,
    _Inout_ UINT32                   *pCount,
    _Out_writes_opt_(*pCount) UINT64 *pVersions
    )
{
    if (!hAdapter.pDrvPrivate ||
        !pCount) {
        return E_INVALIDARG;
    }

    if (!pVersions) {
        *pCount = 1;
        return S_OK;
    }
    if (*pCount < 1) {
        *pCount = 1;
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    }

    pVersions[0] = D3D12DDI_SUPPORTED_0040;
    *pCount = 1;
    QcdxTraceInitialization(hAdapter.pDrvPrivate, "supported-version", pVersions[0], 1, 0, S_OK);
    return S_OK;
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxGetOptionalTables(
    _In_ D3D12DDI_HADAPTER                            hAdapter,
    _Inout_ UINT32                                   *pCount,
    _Out_writes_opt_(*pCount) D3D12DDI_TABLE_REQUEST *pRequests
    )
{
    if (!hAdapter.pDrvPrivate ||
        !pCount) {
        return E_INVALIDARG;
    }

    UNREFERENCED_PARAMETER(pRequests);
    *pCount = 0;
    QcdxTraceInitialization(hAdapter.pDrvPrivate, "optional-tables", 0, 0, 0, S_OK);
    return S_OK;
}

_IRQL_requires_(PASSIVE_LEVEL)
static SIZE_T APIENTRY
QcdxCalcPrivateDeviceSize(
    _In_ D3D12DDI_HADAPTER                        hAdapter,
    _In_ const D3D12DDIARG_CALCPRIVATEDEVICESIZE *pArgs
    )
{
    if (!hAdapter.pDrvPrivate ||
        !pArgs ||
        pArgs->Interface != D3D12DDI_INTERFACE_VERSION_R4 ||
        (pArgs->Version >> 16) != D3D12DDI_BUILD_VERSION_0040) {
        QcdxTraceInitialization(hAdapter.pDrvPrivate, "device-size", pArgs ? pArgs->Interface : 0,
                                  pArgs ? pArgs->Version : 0, 0, E_INVALIDARG);
        return 0;
    }

    QcdxTraceInitialization(hAdapter.pDrvPrivate, "device-size", pArgs->Interface,
                              pArgs->Version, sizeof(QcdxDevice), S_OK);
    return sizeof(QcdxDevice);
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxCreateDevice(
    _In_ D3D12DDI_HADAPTER                    hAdapter,
    _In_ const D3D12DDIARG_CREATEDEVICE_0003 *pArgs
    )
{
    QcdxAdapter                      *pAdapter = static_cast<QcdxAdapter *>(hAdapter.pDrvPrivate);
    QcdxDevice                       *pDevice;
    D3D12DDIARG_CALCPRIVATEDEVICESIZE sizeArgs = {};
    HRESULT                           status;

    if (!pAdapter ||
        !pArgs ||
        !pArgs->hDrvDevice.pDrvPrivate ||
        !pArgs->hRTDevice.handle ||
        !pArgs->pKTCallbacks ||
        !pArgs->p12UMCallbacks ||
        !pArgs->p12UMCallbacks->pfnSetErrorCb ||
        !pArgs->p12UMCallbacks->pfnSetCommandListErrorCb) {
        QcdxTraceInitialization(pAdapter, "device-create-arguments",
                                  pArgs ? pArgs->Interface : 0, pArgs ? pArgs->Version : 0,
                                  pArgs && pArgs->p12UMCallbacks ? 1 : 0, E_INVALIDARG);
        return E_INVALIDARG;
    }

    sizeArgs.Interface = pArgs->Interface;
    sizeArgs.Version = pArgs->Version;
    sizeArgs.Flags = pArgs->Flags;
    if (!QcdxCalcPrivateDeviceSize(hAdapter, &sizeArgs)) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    pDevice = new (pArgs->hDrvDevice.pDrvPrivate) QcdxDevice{};
    pDevice->pAdapter = pAdapter;
    QcdxTraceInitialization(pDevice, "backend-device-begin", pArgs->Interface,
                              pArgs->Version, pArgs->Flags, S_OK);
    status = Vkd3dCreateDeviceFromLuid(&pAdapter->luid, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device),
                                       reinterpret_cast<VOID **>(&pDevice->pDevice));
    if (FAILED(status)) {
        QcdxLogFailure(pDevice, "backend-device-create", status);
        pDevice->~QcdxDevice();
        return status;
    }

    pDevice->kernelCallbacks = *pArgs->pKTCallbacks;
    pDevice->hRuntimeDevice = pArgs->hRTDevice;
    pDevice->pCallbacks = pArgs->p12UMCallbacks_0022;
    InitializeSRWLock(&pDevice->pagingLock);
    {
        CHAR envVal[4] = {};
        BOOL envDisable =
            GetEnvironmentVariableA("QCDX_D3D12_GPU_PUBLISH", envVal, ARRAYSIZE(envVal)) == 1 &&
            envVal[0] == '0';
        UINT64 cbMask =
            (pDevice->kernelCallbacks.pfnRenderCb ? 1ULL : 0ULL) |
            (pDevice->kernelCallbacks.pfnCreatePagingQueueCb ? 2ULL : 0ULL) |
            (pDevice->kernelCallbacks.pfnMakeResidentCb ? 4ULL : 0ULL) |
            (pDevice->kernelCallbacks.pfnEvictCb ? 8ULL : 0ULL) |
            (pDevice->kernelCallbacks.pfnWaitForSynchronizationObjectFromCpuCb ? 16ULL : 0ULL);

        pDevice->gpuPublishEnabled =
            (!envDisable &&
             (pAdapter->features & QCDX_CAP_GPU_PUBLISH) != 0 &&
             pDevice->kernelCallbacks.pfnRenderCb != nullptr &&
             pDevice->pCallbacks &&
             pDevice->pCallbacks->pfnAllocateCb != nullptr &&
             pDevice->pCallbacks->pfnDeallocateCb != nullptr) ? 1 : 0;
        QcdxTraceInitialization(pDevice, "device-create", pArgs->Interface, cbMask,
                                  static_cast<UINT64>(pDevice->gpuPublishEnabled), S_OK);
    }
    return S_OK;
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxDestroyDevice(
    _In_ D3D12DDI_HDEVICE hDevice
    )
{
    QcdxDevice *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);

    if (pDevice &&
        pDevice->pDevice) {
        if (pDevice->hasPagingQueue &&
            pDevice->kernelCallbacks.pfnDestroyPagingQueueCb) {
            D3DDDI_DESTROYPAGINGQUEUE destroy = {};
            destroy.hPagingQueue = pDevice->pagingQueue.hPagingQueue;
            pDevice->kernelCallbacks.pfnDestroyPagingQueueCb(pDevice->hRuntimeDevice.handle, &destroy);
            pDevice->hasPagingQueue = FALSE;
        }
        pDevice->pDevice->Release();
        pDevice->~QcdxDevice();
    }
}

_Use_decl_annotations_
HRESULT
QcdxMakeAllocationResident(
    QcdxDevice    *pDevice,
    D3DKMT_HANDLE  hAllocation
    )
{
    D3DDDI_MAKERESIDENT resident = {};
    HRESULT             status = S_OK;

    if (!pDevice || !hAllocation) {
        return E_INVALIDARG;
    }
    if (!pDevice->kernelCallbacks.pfnCreatePagingQueueCb ||
        !pDevice->kernelCallbacks.pfnMakeResidentCb) {
        return S_OK;
    }

    AcquireSRWLockExclusive(&pDevice->pagingLock);
    if (!pDevice->hasPagingQueue) {
        pDevice->pagingQueue = {};
        pDevice->pagingQueue.Priority = D3DDDI_PAGINGQUEUE_PRIORITY_NORMAL;
        status = pDevice->kernelCallbacks.pfnCreatePagingQueueCb(
            pDevice->hRuntimeDevice.handle, &pDevice->pagingQueue);
        if (SUCCEEDED(status) && pDevice->pagingQueue.hPagingQueue) {
            pDevice->hasPagingQueue = TRUE;
        }
    }
    if (SUCCEEDED(status) && pDevice->hasPagingQueue) {
        resident.hPagingQueue = pDevice->pagingQueue.hPagingQueue;
        resident.NumAllocations = 1;
        resident.AllocationList = &hAllocation;
        resident.Flags.CantTrimFurther = TRUE;
        status = pDevice->kernelCallbacks.pfnMakeResidentCb(pDevice->hRuntimeDevice.handle, &resident);
    }
    ReleaseSRWLockExclusive(&pDevice->pagingLock);

    if (status == E_PENDING &&
        pDevice->pagingQueue.hSyncObject &&
        pDevice->kernelCallbacks.pfnWaitForSynchronizationObjectFromCpuCb) {
        D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU wait = {};
        wait.ObjectCount = 1;
        wait.ObjectHandleArray = &pDevice->pagingQueue.hSyncObject;
        wait.FenceValueArray = &resident.PagingFenceValue;
        status = pDevice->kernelCallbacks.pfnWaitForSynchronizationObjectFromCpuCb(
            pDevice->hRuntimeDevice.handle, &wait);
    }
    return status;
}

_Use_decl_annotations_
VOID
QcdxEvictAllocation(
    QcdxDevice    *pDevice,
    D3DKMT_HANDLE  hAllocation
    )
{
    if (pDevice && hAllocation && pDevice->kernelCallbacks.pfnEvictCb) {
        D3DDDICB_EVICT evict = {};
        evict.NumAllocations = 1;
        evict.AllocationList = &hAllocation;
        pDevice->kernelCallbacks.pfnEvictCb(pDevice->hRuntimeDevice.handle, &evict);
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxGetSupportedExtendedFeatures(
    _In_ D3D12DDI_HDEVICE                         hDevice,
    _Inout_ UINT32                              *pCount,
    _Out_writes_opt_(*pCount) D3D12DDI_FEATURE_0020 *pFeatures
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pFeatures);
    if (!pCount) {
        return E_INVALIDARG;
    }

    *pCount = 0;
    return S_OK;
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxGetSupportedExtendedFeatureVersions(
    _In_ D3D12DDI_HDEVICE            hDevice,
    _In_ D3D12DDI_FEATURE_0020       feature,
    _Inout_ UINT32                 *pCount,
    _Out_writes_opt_(*pCount) UINT32 *pVersions
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(feature);
    UNREFERENCED_PARAMETER(pVersions);
    if (!pCount) {
        return E_INVALIDARG;
    }

    *pCount = 0;
    return S_OK;
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxEnableExtendedFeature(
    _In_ D3D12DDI_HDEVICE      hDevice,
    _In_ D3D12DDI_FEATURE_0020 feature,
    _In_ UINT32                version
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(feature);
    UNREFERENCED_PARAMETER(version);
    return DXGI_ERROR_UNSUPPORTED;
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxSetExtendedFeatureCallbacks(
    _In_ D3D12DDI_HDEVICE                   hDevice,
    _In_ D3D12DDI_TABLE_TYPE                table,
    _In_reads_bytes_(tableBytes) const VOID *pTable,
    _In_ SIZE_T                             tableBytes
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(table);
    UNREFERENCED_PARAMETER(pTable);
    UNREFERENCED_PARAMETER(tableBytes);
    return DXGI_ERROR_UNSUPPORTED;
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxFillTable(
    _In_ D3D12DDI_HADAPTER     hAdapter,
    _In_ D3D12DDI_TABLE_TYPE   tableType,
    _Inout_ VOID              *pTable,
    _In_ SIZE_T                tableBytes,
    _In_ UINT                  tableIndex,
    _In_opt_ D3D12DDI_HRTTABLE hTable
    )
{
    QcdxAdapter                           *pAdapter = static_cast<QcdxAdapter *>(hAdapter.pDrvPrivate);
    D3D12DDI_DEVICE_FUNCS_CORE_0040        functions = {};
    D3D12DDI_COMMAND_LIST_FUNCS_3D_0040    commandFunctions = {};
    D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 queueFunctions = {};
    D3D12DDI_EXTENDED_FEATURES_FUNCS_0021  extendedFunctions = {};

    if (!pAdapter ||
        !pTable) {
        return E_INVALIDARG;
    }

    switch (tableType) {
    case D3D12DDI_TABLE_TYPE_DEVICE_CORE:
        if (tableBytes != sizeof(functions)) {
            return E_INVALIDARG;
        }

        QcdxFillCommandPoolTable(&functions);
        QcdxFillResourceTable(&functions);
        QcdxFillQueueCoreTable(&functions);
        QcdxFillDescriptorTable(&functions);
        QcdxFillRootSignatureTable(&functions);
        QcdxFillShaderTable(&functions);
        QcdxFillPipelineTable(&functions);
        QcdxFillDeviceTable(&functions);
        QcdxFillPresentTable(&functions);
        std::memcpy(pTable, &functions, sizeof(functions));
        return S_OK;
    case D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D:
        if (tableBytes != sizeof(commandFunctions)) {
            return E_INVALIDARG;
        }

        QcdxFillCommandListTable(&commandFunctions);
        std::memcpy(pTable, &commandFunctions, sizeof(commandFunctions));
        /* Additional tables must preserve the runtime handle for the default recording path. */
        if (!tableIndex) {
            pAdapter->hCommandTable = hTable;
        }
        return S_OK;
    case D3D12DDI_TABLE_TYPE_COMMAND_QUEUE_3D:
        if (tableBytes != sizeof(queueFunctions)) {
            return E_INVALIDARG;
        }

        QcdxFillQueueTable(&queueFunctions);
        std::memcpy(pTable, &queueFunctions, sizeof(queueFunctions));
        return S_OK;
    case D3D12DDI_TABLE_TYPE_0020_EXTENDED_FEATURES:
        if (tableBytes != sizeof(D3D12DDI_EXTENDED_FEATURES_FUNCS_0020) &&
            tableBytes != sizeof(extendedFunctions)) {
            return E_INVALIDARG;
        }

        extendedFunctions.pfnGetSupportedExtendedFeatures = QcdxGetSupportedExtendedFeatures;
        extendedFunctions.pfnGetSupportedExtendedFeatureVersions = QcdxGetSupportedExtendedFeatureVersions;
        extendedFunctions.pfnEnableExtendedFeature = QcdxEnableExtendedFeature;
        extendedFunctions.pfnSetExtendedFeatureCallbacks = QcdxSetExtendedFeatureCallbacks;
        std::memcpy(pTable, &extendedFunctions, tableBytes);
        return S_OK;
    default:
        return DXGI_ERROR_UNSUPPORTED;
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxFillTableWithDiagnostics(
    _In_ D3D12DDI_HADAPTER     hAdapter,
    _In_ D3D12DDI_TABLE_TYPE   type,
    _Inout_ VOID               *pTable,
    _In_ SIZE_T                tableBytes,
    _In_ UINT                  index,
    _In_opt_ D3D12DDI_HRTTABLE hTable
    )
{
    HRESULT status;

    status = QcdxFillTable(hAdapter, type, pTable, tableBytes, index, hTable);
    QcdxTraceInitialization(hAdapter.pDrvPrivate, "fill-table-result", type, tableBytes, index, status);
    return status;
}

extern "C"
    _IRQL_requires_(PASSIVE_LEVEL)
    HRESULT APIENTRY
    OpenAdapter12(
        _Inout_ D3D12DDIARG_OPENADAPTER *pArgs
    )
{
    qcdx_adapter_info_luid    info = {};
    LUID                      luid = {};
    D3DDDICB_QUERYADAPTERINFO query = {};
    D3D12DDI_ADAPTERFUNCS     functions = {};
    QcdxAdapter              *pAdapter;
    HRESULT                   status;

    if (!pArgs) {
        return E_INVALIDARG;
    }

    pArgs->hAdapter.pDrvPrivate = nullptr;
    if (!pArgs->hRTAdapter.handle ||
        !pArgs->pAdapterCallbacks ||
        !pArgs->pAdapterCallbacks->pfnQueryAdapterInfoCb ||
        !pArgs->pAdapterFuncs) {
        return E_INVALIDARG;
    }

    query.pPrivateDriverData = &info;
    query.PrivateDriverDataSize = sizeof(info);
    status = pArgs->pAdapterCallbacks->pfnQueryAdapterInfoCb(pArgs->hRTAdapter.handle, &query);
    if (status != S_OK) {
        return FAILED(status) ? status : DXGI_ERROR_UNSUPPORTED;
    }
    if (info.base.magic != QCDX_ESC_MAGIC ||
        !(info.base.features & QCDX_CAP_VIDMM_GPUVA) ||
        !(info.luid_low || info.luid_high)) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    pAdapter = new (std::nothrow) QcdxAdapter{};
    if (!pAdapter) {
        return E_OUTOFMEMORY;
    }

    luid.LowPart = info.luid_low;
    luid.HighPart = info.luid_high;
    pAdapter->luid = luid;
    pAdapter->features = info.base.features;
    status = Vkd3dCreateDeviceFromLuid(&luid, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device),
                                       reinterpret_cast<VOID **>(&pAdapter->pDevice));
    if (FAILED(status)) {
        QcdxLogFailure(pAdapter, "backend-adapter-create", status);
        delete pAdapter;
        return status;
    }

    functions.pfnCalcPrivateDeviceSize = QcdxCalcPrivateDeviceSize;
    functions.pfnCreateDevice = QcdxCreateDevice;
    functions.pfnCloseAdapter = QcdxCloseAdapter;
    functions.pfnGetSupportedVersions = QcdxGetSupportedVersions;
    functions.pfnGetCaps = QcdxGetCaps;
    functions.pfnGetOptionalDDITables = QcdxGetOptionalTables;
    functions.pfnFillDDITable = QcdxFillTableWithDiagnostics;
    functions.pfnDestroyDevice = QcdxDestroyDevice;
    QcdxTraceInitialization(pAdapter, "adapter-open", info.base.features, info.luid_low,
                              static_cast<UINT32>(info.luid_high), S_OK);
    *pArgs->pAdapterFuncs = functions;
    pArgs->hAdapter.pDrvPrivate = pAdapter;
    return S_OK;
}

_Use_decl_annotations_
VOID
QcdxLogFailure(
    const VOID *pInstance,
    const CHAR *pStep,
    HRESULT     status
    )
{
    CHAR message[256];

    _snprintf_s(message, sizeof(message), _TRUNCATE, "[qcdx_d3d12] instance=%p step=%s status=%08lx\n",
                pInstance, pStep, status);
    OutputDebugStringA(message);
    fputs(message, stderr);
}

_Use_decl_annotations_
VOID
QcdxTraceInitialization(
    const VOID *pInstance,
    const CHAR *pStep,
    UINT64      detail0,
    UINT64      detail1,
    UINT64      detail2,
    HRESULT     status
    )
{
    CHAR enabled[2];
    CHAR message[384];

    if (GetEnvironmentVariableA("QCDX_D3D12_DIAGNOSTICS", enabled, ARRAYSIZE(enabled)) != 1 ||
        enabled[0] != '1') {
        return;
    }

    _snprintf_s(message, sizeof(message), _TRUNCATE,
                "[qcdx_d3d12] instance=%p step=%s data=%llx,%llx,%llx status=%08lx\n",
                pInstance, pStep, detail0, detail1, detail2, status);
    OutputDebugStringA(message);
    fputs(message, stderr);
}
