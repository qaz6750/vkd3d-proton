/* Exercise QCDX DDI lifetime, GPU readback and asynchronous queue ordering. */
#include <windows.h>
#include <d3d12.h>
#include <d3d12umddi.h>
#include <dxgi1_4.h>
#include <cstdio>
#include <cstring>
#include <qcdx_escape.h>
#include "shaders/pso/headers/cs_create_pso.h"
#include "shaders/pso/headers/vs_triangle_fan.h"
#include "shaders/pso/headers/gs_topology_triangle.h"
#include "shaders/mesh_shader/headers/ps_green.h"

struct QcdxFixtureInfo
{
    UINT32 magic, features;
    UINT64 minimum;
    LUID   luid;
};
_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxTestQuery(
    HANDLE                           handle,
    const D3DDDICB_QUERYADAPTERINFO *args
    )
{
    if (!args || args->PrivateDriverDataSize != sizeof(QcdxFixtureInfo))
        return E_INVALIDARG;
    std::memcpy(args->pPrivateDriverData, handle, sizeof(QcdxFixtureInfo));
    return S_OK;
}
static volatile LONG ErrorCount;
static D3D12DDI_HRTTABLE LastCommandTable;
_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxTestSetError(
    D3D12DDI_HRTDEVICE,
    HRESULT
    )
{
    InterlockedIncrement(&ErrorCount);
}
_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxTestListError(
    D3D12DDI_HRTCOMMANDLIST,
    HRESULT
    )
{
    InterlockedIncrement(&ErrorCount);
}
_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxTestSetTable(
    D3D12DDI_HRTCOMMANDLIST,
    D3D12DDI_HRTTABLE hTable
    )
{
    LastCommandTable = hTable;
}
static HANDLE hCompletionEvent;
static HANDLE hAdmissionEvent;
static UINT64 CompletedFence;
_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxTestCreateContext(
    D3D12DDI_HRTCOMMANDQUEUE,
    D3DDDICB_CREATECONTEXT *args
    )
{
    if (args->EngineAffinity != 1) {
        return E_INVALIDARG;
    }

    args->hContext = &CompletedFence;
    return S_OK;
}
_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxTestDestroyContext(
    D3D12DDI_HRTCOMMANDQUEUE,
    const D3DDDICB_DESTROYCONTEXT *
    )
{
    return S_OK;
}
_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxTestCreateSync(
    HANDLE,
    D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 *args
    )
{
    args->hSyncObject = 1;
    return S_OK;
}
_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxTestDestroySync(
    HANDLE,
    const D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT *
    )
{
    return S_OK;
}
_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxTestAdmission(
    HANDLE,
    const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2 *args
    )
{
    hAdmissionEvent = args->CpuEventHandle;
    return S_OK;
}
_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxTestCompletionWait(
    HANDLE,
    const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU *
    )
{
    return S_OK;
}
_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxTestCompletion(
    HANDLE,
    const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMCPU *args
    )
{
    CompletedFence = args->FenceValueArray[0];
    SetEvent(hCompletionEvent);
    return S_OK;
}
_IRQL_requires_(PASSIVE_LEVEL)
static const UINT *
QcdxTestShaderProgram(
    _In_reads_bytes_(bytes) const VOID *pCode,
    _In_ SIZE_T                         bytes
    )
{
    const UINT32 *pContainer = static_cast<const UINT32 *>(pCode);
    const UINT32 *pChunk;
    UINT          index;
    UINT32        offset;

    if (bytes < 32 || pContainer[0] != 0x43425844 || pContainer[7] > (bytes - 32) / 4) {
        return nullptr;
    }

    for (index = 0; index < pContainer[7]; ++index) {
        offset = pContainer[8 + index];
        if (offset > bytes - 8) {
            return nullptr;
        }

        pChunk = reinterpret_cast<const UINT32 *>(static_cast<const BYTE *>(pCode) + offset);
        if (pChunk[1] > bytes - offset - 8) {
            return nullptr;
        }
        if (pChunk[0] == 0x58454853 || pChunk[0] == 0x4c495844) {
            return reinterpret_cast<const UINT *>(pChunk + 2);
        }
    }

    return nullptr;
}

static BYTE *pPresentPixels;
static UINT PresentPitch;
static UINT PresentRows;
static volatile LONG PresentAllocations;
static volatile LONG PresentLocks;
static BYTE PresentSnapshot[4096];
static BOOL FailPresentAllocate;
static BOOL FailPresentLock;
static BOOL FailPresentUnlock;

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxTestAllocate(
    D3D12DDI_HRTDEVICE,
    D3D12DDICB_ALLOCATE_0022 *pArgs
    )
{
    const qcdx_alloc *pLayout;

    if (pArgs->NumAllocations != 1 ||
        !pArgs->pAllocationInfo ||
        pArgs->pAllocationInfo->PrivateDriverDataSize != sizeof(qcdx_alloc) ||
        pPresentPixels) {
        return E_INVALIDARG;
    }

    pLayout = static_cast<const qcdx_alloc *>(pArgs->pAllocationInfo->pPrivateDriverData);
    if (pLayout->magic != QCDX_ALLOC_MAGIC ||
        !(pLayout->flags & QCDX_ALLOC_F_PRIMARY) ||
        (pLayout->pitch & 31)) {
        return E_INVALIDARG;
    }

    pPresentPixels = static_cast<BYTE *>(HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, pLayout->size));
    if (!pPresentPixels) {
        return E_OUTOFMEMORY;
    }

    PresentPitch = pLayout->pitch;
    PresentRows = pLayout->height;
    pArgs->pAllocationInfo->hAllocation = 2;
    InterlockedIncrement(&PresentAllocations);
    return FailPresentAllocate ? E_OUTOFMEMORY : S_OK;
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxTestDeallocate(
    D3D12DDI_HRTDEVICE,
    const D3D12DDICB_DEALLOCATE_0022 *pArgs
    )
{
    if (!pPresentPixels ||
        !pArgs->hResource ||
        pArgs->NumAllocations ||
        pArgs->HandleList) {
        return E_INVALIDARG;
    }

    HeapFree(GetProcessHeap(), 0, pPresentPixels);
    pPresentPixels = nullptr;
    InterlockedDecrement(&PresentAllocations);
    return S_OK;
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxTestLock(
    HANDLE,
    D3DDDICB_LOCK2 *pArgs
    )
{
    if (pArgs->hAllocation != 2 || !pPresentPixels) {
        return E_INVALIDARG;
    }

    if (FailPresentLock) {
        return E_OUTOFMEMORY;
    }

    pArgs->pData = pPresentPixels;
    InterlockedIncrement(&PresentLocks);
    return S_OK;
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxTestUnlock(
    HANDLE,
    const D3DDDICB_UNLOCK2 *pArgs
    )
{
    if (pArgs->hAllocation != 2 || !pPresentPixels) {
        return E_INVALIDARG;
    }

    if (FailPresentUnlock) {
        return E_FAIL;
    }

    std::memcpy(PresentSnapshot, pPresentPixels, SIZE_T(PresentPitch) * PresentRows);
    return S_OK;
}

INT
wmain(
    _In_ INT                 argc,
    _In_reads_(argc) WCHAR **ppArgv
    )
{
    IDXGIFactory1           *pFactory = nullptr;
    IDXGIAdapter1           *pAdapter = nullptr;
    DXGI_ADAPTER_DESC1       adapterDesc = {};
    QcdxFixtureInfo          info = {0x55504754, 0x800};
    D3DDDI_ADAPTERCALLBACKS  callbacks = {};
    D3D12DDI_ADAPTERFUNCS    adapterFunctions = {};
    D3D12DDIARG_OPENADAPTER  args = {};
    WCHAR                    modulePath[32768];
    DWORD                    pathLength;
    HMODULE                  hModule;
    PFND3D12DDI_OPENADAPTER  pOpen;
    HRESULT                  status;
    D3D12DDI_3DPIPELINELEVEL level = {};
    D3D12DDIARG_GETCAPS      caps = {D3D12DDICAPS_TYPE_3DPIPELINESUPPORT, nullptr, &level, sizeof(level)};
    D3D12DDIARG_CALCPRIVATEDEVICESIZE       size = {};
    SIZE_T                                  bytes;
    VOID                                   *pDeviceStorage;
    D3DDDI_DEVICECALLBACKS                  kernelCallbacks = {};
    D3D12DDI_CORELAYER_DEVICECALLBACKS_0022 runtimeCallbacks = {};
    D3D12DDI_DEVICE_FUNCS_CORE_0040         deviceFunctions = {};
    D3D12DDI_COMMAND_LIST_FUNCS_3D_0040     commandFunctions = {};
    D3D12DDI_HRTTABLE                       runtimeTable = {};
    D3D12DDIARG_CREATEDEVICE_0003           deviceArgs = {};
    D3D12DDI_EXTENDED_FEATURES_FUNCS_0021   extendedFunctions = {};
    D3D12DDI_EXTENDED_FEATURES_FUNCS_0020   oldExtendedFunctions = {};
    UINT32                                 extendedCount = 1;
    D3D12DDI_HRTTABLE                       extraRuntimeTable = {};
    D3D12DDI_ROOT_SIGNATURE_0013            rootDesc = {};
    D3D12DDI_ROOT_PARAMETER_0013            rootParameter = {};
    D3D12DDIARG_CREATE_ROOT_SIGNATURE_0013  rootArgs = {};
    D3D12DDI_HROOTSIGNATURE                 hRootSignature = {};
    D3D12DDIARG_CREATE_SHADER_0026          shaderArgs = {};
    D3D12DDI_HSHADER                        hComputeShader = {};
    D3D12DDIARG_CREATE_PIPELINE_STATE_0033  pipelineArgs = {};
    D3D12DDI_HPIPELINESTATE                 hComputePipeline = {};
    D3D12DDI_HRTPIPELINESTATE               runtimePipeline = {};
    const UINT32               *pComputeContainer = reinterpret_cast<const UINT32 *>(cs_create_pso_code_dxbc);
    const UINT32               *pChunk;
    UINT                        chunkIndex;
    D3D12DDIARG_CREATEHEAP_0001 heapArgs = {};
    D3D12DDIARG_CREATERESOURCE_0003                resourceArgs = {};
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030        session = {};
    D3D12DDI_HEAP_AND_RESOURCE_SIZES               resourceSizes;
    D3D12DDI_HHEAP                                 hUploadHeap = {};
    D3D12DDI_HRESOURCE                             hUploadResource = {};
    D3D12DDI_HRTRESOURCE                           runtimeResource = {};
    VOID                                          *pMapped = nullptr;
    UINT                                           i;
    D3D12DDIARG_CREATE_QUERY_HEAP_0001             queryArgs = {};
    D3D12DDI_HQUERYHEAP                            hQueryHeap = {};
    D3D12DDI_HQUERYHEAP                            hTimestampHeap = {};
    D3D12DDI_HHEAP                                 hReadbackHeap = {};
    D3D12DDI_HRESOURCE                             hReadbackResource = {};
    D3D12DDIARG_CREATE_COMMAND_POOL_0040           poolArgs = {};
    D3D12DDIARG_CREATE_COMMAND_RECORDER_0040       recorderArgs = {};
    D3D12DDIARG_CREATE_COMMAND_LIST_0040           listArgs = {};
    D3D12DDI_HCOMMANDPOOL_0040                     hCommandPool = {};
    D3D12DDI_HCOMMANDRECORDER_0040                 hCommandRecorder = {};
    D3D12DDI_HCOMMANDLIST                          hCommandList = {};
    D3D12DDI_HRTCOMMANDLIST                        runtimeList = {};
    D3D12DDIARG_RESETCOMMANDLIST_0040              reset = {};
    D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001         queueFunctions = {};
    D3D12DDIARG_CREATECOMMANDQUEUE_0023            queueArgs = {};
    D3D12DDI_HCOMMANDQUEUE                         hQueue = {};
    D3D12DDI_HRTCOMMANDQUEUE                       hRuntimeQueue = {};
    D3D12DDIARG_BUFFER_PLACEMENT                   destination = {};
    D3D12DDIARG_BUFFER_PLACEMENT                   source = {};
    D3D12DDI_HHEAP                                 hTextureHeap = {};
    D3D12DDI_HRESOURCE                             hTexture = {};
    D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001        descriptorArgs = {};
    D3D12DDI_HDESCRIPTORHEAP                       hDescriptorHeap = {};
    D3D12DDI_CPU_DESCRIPTOR_HANDLE                 rtv;
    D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002     rtvArgs = {};
    D3D12DDIARG_SIGNATURE_ENTRY_0012               inputEntry = {};
    D3D12DDIARG_SIGNATURE_ENTRY_0012               outputEntry = {};
    D3D12DDIARG_STAGE_IO_SIGNATURES                vertexIo = {};
    D3D12DDIARG_STAGE_IO_SIGNATURES                pixelIo = {};
    D3D12DDIARG_CREATE_SHADER_0026                 vertexArgs = {};
    D3D12DDIARG_CREATE_SHADER_0026                 pixelArgs = {};
    D3D12DDI_HSHADER                               hVertexShader = {};
    D3D12DDI_HSHADER                               hPixelShader = {};
    D3D12DDIARG_INPUT_ELEMENT_DESC                 inputElement = {};
    D3D12DDIARG_CREATEELEMENTLAYOUT_0010           inputArgs = {};
    D3D12DDI_HELEMENTLAYOUT                        hInputLayout = {};
    D3D12DDI_RASTERIZER_DESC_0010                  rasterArgs = {};
    D3D12DDI_HRASTERIZERSTATE                      hRasterizer = {};
    D3D12DDIARG_CREATE_PIPELINE_STATE_0033         drawArgs = {};
    D3D12DDI_HPIPELINESTATE                        hDrawPipeline = {};
    const FLOAT                                    vertices[6] = {-1, -1, -1, 3, 3, -1};
    const FLOAT                                    red[4] = {1, 0, 0, 1};
    D3D12DDI_VIEWPORT                              viewport = {0, 0, 16, 16, 0, 1};
    D3D12DDI_RECT                                  scissor = {0, 0, 16, 16};
    D3D12DDI_VERTEX_BUFFER_VIEW                    vertexView = {};
    D3D12DDIARG_RESOURCE_BARRIER_0022              barrier = {};
    D3D12DDIARG_VIRTUAL_SUBRESOURCE_PITCHED_LAYOUT pitched = {};
    D3D12DDIARG_PLACED_RESOURCE                    pitchedLayout = {};
    D3D12DDIARG_PLACED_RESOURCE                    textureLayout = {};
    UINT                                           y;
    UINT                                           x;
    UINT32                                         versionCount = 0;
    UINT64                                         version = 0;
    D3D12DDI_INDIRECT_ARGUMENT_DESC                drawArgument = {};
    D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001      signatureArgs = {};
    D3D12DDI_HCOMMANDSIGNATURE                     hDrawSignature = {};
    D3D12DDIARG_BUFFER_PLACEMENT                   argumentPlacement = {};
    D3D12DDIARG_BUFFER_PLACEMENT                   countPlacement = {};
    const UINT                                     indirectDraw[4] = {3, 1, 0, 0};
    const UINT                                     indirectCount = 1;
    D3D12DDIARG_CREATE_PIPELINE_LIBRARY_0010       libraryArgs = {};
    D3D12DDI_HPIPELINELIBRARY                       hLibrary = {};
    D3D12DDI_HPIPELINESTATE                         hCachedPipeline = {};
    SIZE_T                                          libraryBytes;
    VOID                                           *pLibraryData;
    D3D12DDI_HANDLE_AND_TYPE                       residentObjects[2] = {};
    D3D12DDIARG_MAKERESIDENT_0001                  residentArgs = {};
    D3D12DDIARG_EVICT                              evictArgs = {};
    D3D12DDIARG_OFFERRESOURCES                     offerArgs = {};
    D3D12DDIARG_RECLAIMRESOURCES_0001              reclaimArgs = {};
    D3D12DDI_HRTPAGINGQUEUE                        pagingQueue = {};
    UINT64                                         pagingFenceValue = 0;
    BOOL                                           discarded[2] = {TRUE, TRUE};
    D3D12DDI_ARG_PRESENTSURFACE                    presentSurface = {};
    D3D12DDIARG_PRESENT_0001                       presentArgs = {};
    D3D12DDI_PRESENT_0028                          present = {};
    D3D10DDI_HRESOURCE                            allocationResource = {};
    D3D12DDIARG_OPENHEAP_0003                      openArgs = {};
    D3DDDI_OPENALLOCATIONINFO                      openAllocation = {};
    D3D12DDI_HHEAP                                 hOpenedHeap = {};
    D3D12DDI_HRESOURCE                             hOpenedResource = {};
    qcdx_alloc                                     openLayout = {};
    D3D12DDIARG_CREATE_GEOMETRY_SHADER_WITH_STREAM_OUTPUT_0026 streamArgs = {};
    D3D12DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY     streamEntry = {};
    D3D12DDIARG_STAGE_IO_SIGNATURES                geometryIo = {};
    D3D12DDI_HSHADER                               hGeometryShader = {};
    D3D12DDI_HPIPELINESTATE                        hStreamPipeline = {};
    UINT                                           streamStride = 16;
    D3D12DDI_HANDLE_AND_TYPE                       debugObject = {};
    D3D12DDI_DEBUG_VIRTUAL_ADDRESS_ALLOCATION_INFO_0012 debugVirtual = {};
    D3D12DDI_DEBUG_KMT_ALLOCATION_INFO_0014         debugKernel = {};
    UINT                                           debugVirtualCount = 1;
    UINT                                           debugKernelCount = 1;
    SIZE_T                                         commentCharacters = 0;
    WCHAR                                          comment[64];
    D3D12DDI_HCOMMANDQUEUE                         hFailureQueue = {};


    if (argc != 2) {
        printf("Usage: qcdx-ddi-check <absolute UMD DLL path>\n");
        return 1;
    }

    pathLength = GetFullPathNameW(ppArgv[1], ARRAYSIZE(modulePath), modulePath, nullptr);
    if (!pathLength || pathLength >= ARRAYSIZE(modulePath)) {
        return 1;
    }

    SetEnvironmentVariableW(L"VKD3D_CONFIG", L"pipeline_library_app_cache");
    SetEnvironmentVariableW(L"QCDX_D3D12_DIAGNOSTICS", L"1");
    hModule =
        LoadLibraryExW(modulePath, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!hModule) {
        printf("UMD load failed %lu\n", GetLastError());
        return 1;
    }
    pOpen = reinterpret_cast<PFND3D12DDI_OPENADAPTER>(GetProcAddress(hModule, "OpenAdapter12"));
    if (!pOpen || pOpen(nullptr) != E_INVALIDARG)
        return 2;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&pFactory))))
        return 3;
    if (FAILED(pFactory->EnumAdapters1(0, &pAdapter)))
        return 4;
    pAdapter->GetDesc1(&adapterDesc);
    info.luid = adapterDesc.AdapterLuid;
    callbacks.pfnQueryAdapterInfoCb = QcdxTestQuery;
    args.hRTAdapter.handle = &info;
    args.pAdapterCallbacks = &callbacks;
    args.pAdapterFuncs = &adapterFunctions;
    info.magic = 0;
    if (pOpen(&args) != DXGI_ERROR_UNSUPPORTED || args.hAdapter.pDrvPrivate)
        return 5;
    info.magic = 0x55504754;
    status = pOpen(&args);
    if (FAILED(status)) {
        printf("adapter open %08lx\n", status);
        return 6;
    }
    if (FAILED(adapterFunctions.pfnGetSupportedVersions(args.hAdapter, &versionCount, nullptr)) ||
        versionCount != 1) {
        return 45;
    }

    versionCount = 0;
    if (SUCCEEDED(adapterFunctions.pfnGetSupportedVersions(args.hAdapter, &versionCount, &version)) ||
        versionCount != 1) {
        return 46;
    }

    if (FAILED(adapterFunctions.pfnGetSupportedVersions(args.hAdapter, &versionCount, &version)) ||
        version != D3D12DDI_SUPPORTED_0040) {
        return 47;
    }


    if (FAILED(adapterFunctions.pfnGetCaps(args.hAdapter, &caps)))
        return 7;

    size.Interface = D3D12DDI_INTERFACE_VERSION_R4;
    size.Version = static_cast<UINT>(D3D12DDI_SUPPORTED_0040) | (1u << 16);
    if (adapterFunctions.pfnCalcPrivateDeviceSize(args.hAdapter, &size)) {
        return 70;
    }

    size.Version = static_cast<UINT>(D3D12DDI_SUPPORTED_0040);
    bytes = adapterFunctions.pfnCalcPrivateDeviceSize(args.hAdapter, &size);
    if (!bytes)
        return 8;
    pDeviceStorage = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, bytes);

    runtimeCallbacks.pfnAllocateCb = QcdxTestAllocate;
    runtimeCallbacks.pfnDeallocateCb = QcdxTestDeallocate;
    kernelCallbacks.pfnLock2Cb = QcdxTestLock;
    kernelCallbacks.pfnUnlock2Cb = QcdxTestUnlock;
    runtimeCallbacks.pfnCreateContextCb = QcdxTestCreateContext;
    runtimeCallbacks.pfnDestroyContextCb = QcdxTestDestroyContext;
    kernelCallbacks.pfnCreateSynchronizationObject2Cb = QcdxTestCreateSync;
    kernelCallbacks.pfnDestroySynchronizationObjectCb = QcdxTestDestroySync;
    kernelCallbacks.pfnSignalSynchronizationObjectFromGpu2Cb = QcdxTestAdmission;
    kernelCallbacks.pfnWaitForSynchronizationObjectFromGpuCb = QcdxTestCompletionWait;
    kernelCallbacks.pfnSignalSynchronizationObjectFromCpuCb = QcdxTestCompletion;
    runtimeCallbacks.pfnSetErrorCb = QcdxTestSetError;
    runtimeCallbacks.pfnSetCommandListErrorCb = QcdxTestListError;
    runtimeCallbacks.pfnSetCommandListDDITableCb = QcdxTestSetTable;

    runtimeTable.handle = &info;
    if (FAILED(adapterFunctions.pfnFillDDITable(args.hAdapter, D3D12DDI_TABLE_TYPE_DEVICE_CORE,
                                                &deviceFunctions, sizeof(deviceFunctions), 0, runtimeTable)))
        return 11;
    if (FAILED(adapterFunctions.pfnFillDDITable(args.hAdapter, D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D,
                                                &commandFunctions, sizeof(commandFunctions), 0,
                                                runtimeTable)))
        return 12;

    extraRuntimeTable.handle = &extendedCount;
    status = adapterFunctions.pfnFillDDITable(args.hAdapter, D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D,
        &commandFunctions, sizeof(commandFunctions), 1, extraRuntimeTable);
    if (FAILED(status)) {
        return 85;
    }

    status = adapterFunctions.pfnFillDDITable(args.hAdapter, D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D,
        &commandFunctions, sizeof(commandFunctions) - 1, 1, extraRuntimeTable);
    if (status != E_INVALIDARG) {
        return 86;
    }

    status = adapterFunctions.pfnFillDDITable(args.hAdapter, D3D12DDI_TABLE_TYPE_0020_EXTENDED_FEATURES,
        &extendedFunctions, sizeof(extendedFunctions), 0, runtimeTable);
    if (FAILED(status)) {
        return 87;
    }

    status = adapterFunctions.pfnFillDDITable(args.hAdapter, D3D12DDI_TABLE_TYPE_0020_EXTENDED_FEATURES,
        &oldExtendedFunctions, sizeof(oldExtendedFunctions), 0, runtimeTable);
    if (FAILED(status)) {
        return 88;
    }

    deviceArgs.hRTDevice.handle = &info;
    deviceArgs.Interface = size.Interface;
    deviceArgs.Version = size.Version;
    deviceArgs.pKTCallbacks = &kernelCallbacks;
    deviceArgs.p12UMCallbacks_0022 = &runtimeCallbacks;
    deviceArgs.hDrvDevice.pDrvPrivate = pDeviceStorage;
    status = adapterFunctions.pfnCreateDevice(args.hAdapter, &deviceArgs);
    if (FAILED(status))
        return 9;

    status = extendedFunctions.pfnGetSupportedExtendedFeatures(deviceArgs.hDrvDevice,
                                                                &extendedCount, nullptr);
    if (FAILED(status) || extendedCount) {
        return 89;
    }

    extendedCount = 1;
    status = oldExtendedFunctions.pfnGetSupportedExtendedFeatureVersions(deviceArgs.hDrvDevice,
        D3D12DDI_FEATURE_0020_VIDEO, &extendedCount, nullptr);
    if (FAILED(status) || extendedCount ||
        SUCCEEDED(extendedFunctions.pfnEnableExtendedFeature(deviceArgs.hDrvDevice,
            D3D12DDI_FEATURE_0020_VIDEO, 0))) {
        return 90;
    }

    rootParameter.ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rootParameter.Constants.Num32BitValues = 4;
    rootParameter.ShaderVisibility = D3D12DDI_SHADER_VISIBILITY_ALL;
    rootDesc.NumParameters = 1;
    rootDesc.pRootParameters = &rootParameter;
    rootDesc.Flags = D3D12DDI_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
                     D3D12DDI_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT;
    rootArgs.Version = D3D12DDI_ROOT_SIGNATURE_VERSION_1_1;
    rootArgs.pRootSignature_1_1 = &rootDesc;
    hRootSignature.pDrvPrivate =
        HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                  deviceFunctions.pfnCalcPrivateRootSignatureSize(deviceArgs.hDrvDevice, &rootArgs));
    status = deviceFunctions.pfnCreateRootSignature(deviceArgs.hDrvDevice, &rootArgs, hRootSignature);
    if (FAILED(status))
        return 34;

    for (chunkIndex = 0; chunkIndex < pComputeContainer[7]; ++chunkIndex) {
        pChunk = pComputeContainer + pComputeContainer[8 + chunkIndex] / sizeof(UINT32);
        if (pChunk[0] == 0x58454853) {
            shaderArgs.pShaderCode = reinterpret_cast<const UINT *>(pChunk + 2);
        }
    }
    if (!shaderArgs.pShaderCode)
        return 35;
    shaderArgs.hRootSignature = hRootSignature;
    hComputeShader.pDrvPrivate =
        HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                  deviceFunctions.pfnCalcPrivateShaderSize(deviceArgs.hDrvDevice, &shaderArgs));
    deviceFunctions.pfnCreateComputeShader(deviceArgs.hDrvDevice, &shaderArgs, hComputeShader);
    if (ErrorCount)
        return 36;
    pipelineArgs.hRootSignature = hRootSignature;
    pipelineArgs.hComputeShader = hComputeShader;
    hComputePipeline.pDrvPrivate =
        HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                  deviceFunctions.pfnCalcPrivatePipelineStateSize(deviceArgs.hDrvDevice, &pipelineArgs));
    status = deviceFunctions.pfnCreatePipelineState(deviceArgs.hDrvDevice, &pipelineArgs, hComputePipeline,
                                                    runtimePipeline);
    if (FAILED(status)) {
        printf("compute pipeline %08lx\n", status);
        return 37;
    }

    hLibrary.pDrvPrivate = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
        deviceFunctions.pfnCalcPrivatePipelineLibrarySize(deviceArgs.hDrvDevice, &libraryArgs));
    status = deviceFunctions.pfnCreatePipelineLibrary(deviceArgs.hDrvDevice, &libraryArgs, hLibrary);
    if (FAILED(status)) {
        printf("pipeline library %08lx\n", status);
        return 51;
    }

    status = deviceFunctions.pfnAddPipelineStateToLibrary(deviceArgs.hDrvDevice, hLibrary,
                                                          hComputePipeline, 7);
    if (FAILED(status)) {
        printf("store compute pipeline %08lx\n", status);
        return 52;
    }

    libraryBytes = deviceFunctions.pfnCalcSerializedLibrarySize(deviceArgs.hDrvDevice, hLibrary);
    pLibraryData = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, libraryBytes);
    if (!libraryBytes || !pLibraryData) {
        return 53;
    }

    status = deviceFunctions.pfnSerializeLibrary(deviceArgs.hDrvDevice, hLibrary, pLibraryData);
    if (FAILED(status)) {
        printf("serialize pipeline library %08lx\n", status);
        return 54;
    }

    deviceFunctions.pfnDestroyPipelineLibrary(deviceArgs.hDrvDevice, hLibrary);
    libraryArgs.InitialDataSize = libraryBytes;
    libraryArgs.pInitialData = pLibraryData;
    status = deviceFunctions.pfnCreatePipelineLibrary(deviceArgs.hDrvDevice, &libraryArgs, hLibrary);
    std::memset(pLibraryData, 0, libraryBytes);
    HeapFree(GetProcessHeap(), 0, pLibraryData);
    if (FAILED(status)) {
        printf("reload pipeline library %08lx\n", status);
        return 55;
    }

    pipelineArgs.LibraryReference.hLibrary = hLibrary;
    pipelineArgs.LibraryReference.PipelineIndex = 7;
    hCachedPipeline.pDrvPrivate = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
        deviceFunctions.pfnCalcPrivatePipelineStateSize(deviceArgs.hDrvDevice, &pipelineArgs));
    status = deviceFunctions.pfnCreatePipelineState(deviceArgs.hDrvDevice, &pipelineArgs,
                                                    hCachedPipeline, runtimePipeline);
    if (FAILED(status)) {
        printf("cached compute pipeline %08lx\n", status);
        return 56;
    }

    deviceFunctions.pfnDestroyPipelineState(deviceArgs.hDrvDevice, hComputePipeline);
    HeapFree(GetProcessHeap(), 0, hComputePipeline.pDrvPrivate);
    hComputePipeline = hCachedPipeline;
    deviceFunctions.pfnDestroyPipelineLibrary(deviceArgs.hDrvDevice, hLibrary);
    HeapFree(GetProcessHeap(), 0, hLibrary.pDrvPrivate);

    heapArgs.ByteSize = 65536;
    heapArgs.Alignment = 65536;
    heapArgs.Flags = D3D12DDI_HEAP_FLAG_BUFFERS;
    heapArgs.CPUPageProperty = D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE;
    heapArgs.MemoryPool = D3D12DDI_MEMORY_POOL_L0;
    heapArgs.CreationNodeMask = 1;
    heapArgs.VisibleNodeMask = 1;
    resourceArgs.ResourceType = D3D12DDI_RT_BUFFER;
    resourceArgs.Width = 4096;
    resourceArgs.Height = 1;
    resourceArgs.DepthOrArraySize = 1;
    resourceArgs.MipLevels = 1;
    resourceArgs.SampleDesc.Count = 1;
    resourceArgs.Layout = D3D12DDI_TL_ROW_MAJOR;
    resourceArgs.InitialResourceState =
        static_cast<D3D12DDI_RESOURCE_STATES>(D3D12_RESOURCE_STATE_GENERIC_READ);
    resourceSizes = deviceFunctions.pfnCalcPrivateHeapAndResourceSizes(deviceArgs.hDrvDevice, &heapArgs,
                                                                       &resourceArgs, session);

    hUploadHeap.pDrvPrivate = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, resourceSizes.Heap);
    hUploadResource.pDrvPrivate = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, resourceSizes.Resource);
    status = deviceFunctions.pfnCreateHeapAndResource(deviceArgs.hDrvDevice, &heapArgs, hUploadHeap,
                                                      runtimeResource, &resourceArgs, nullptr, session,
                                                      hUploadResource);
    if (FAILED(status)) {
        printf("buffer deviceArgs %08lx\n", status);
        return 17;
    }

    if (FAILED(deviceFunctions.pfnMapHeap(deviceArgs.hDrvDevice, hUploadHeap, &pMapped)) || !pMapped)
        return 18;
    for (i = 0; i < 1024; ++i)
        static_cast<UINT *>(pMapped)[i] = 0xa6600000u + i;
    deviceFunctions.pfnUnmapHeap(deviceArgs.hDrvDevice, hUploadHeap);
    if (!deviceFunctions.pfnCheckResourceVirtualAddress(deviceArgs.hDrvDevice, hUploadResource))
        return 19;

    hReadbackHeap.pDrvPrivate = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, resourceSizes.Heap);
    hReadbackResource.pDrvPrivate = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, resourceSizes.Resource);
    heapArgs.CPUPageProperty = D3D12DDI_CPU_PAGE_PROPERTY_WRITE_BACK;
    resourceArgs.InitialResourceState = D3D12DDI_RESOURCE_STATE_COPY_DEST;
    status = deviceFunctions.pfnCreateHeapAndResource(deviceArgs.hDrvDevice, &heapArgs, hReadbackHeap,
                                                      runtimeResource, &resourceArgs, nullptr, session,
                                                      hReadbackResource);
    if (FAILED(status))
        return 20;

    listArgs.QueueFlags = D3D12DDI_COMMAND_QUEUE_FLAG_3D;

    runtimeList.handle = &info;
    hCommandPool.pDrvPrivate =
        HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                  deviceFunctions.pfnCalcPrivateCommandPoolSize(deviceArgs.hDrvDevice, &poolArgs));
    hCommandRecorder.pDrvPrivate =
        HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                  deviceFunctions.pfnCalcPrivateCommandRecorderSize(deviceArgs.hDrvDevice, &recorderArgs));
    hCommandList.pDrvPrivate =
        HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                  deviceFunctions.pfnCalcPrivateCommandListSize(deviceArgs.hDrvDevice, &listArgs));
    if (FAILED(deviceFunctions.pfnCreateCommandPool(deviceArgs.hDrvDevice, &poolArgs, hCommandPool)))
        return 13;
    if (FAILED(
            deviceFunctions.pfnCreateCommandRecorder(deviceArgs.hDrvDevice, &recorderArgs, hCommandRecorder)))
        return 14;
    deviceFunctions.pfnCommandRecorderSetCommandPoolAsTarget(deviceArgs.hDrvDevice, hCommandRecorder,
                                                             hCommandPool);
    if (FAILED(deviceFunctions.pfnCreateCommandList(deviceArgs.hDrvDevice, &listArgs, hCommandList,
                                                    runtimeList)))
        return 15;
    if (LastCommandTable.handle != runtimeTable.handle) {
        return 91;
    }

    reset.hDrvCommandRecorder = hCommandRecorder;
    for (i = 0; i < 3; ++i) {
        deviceFunctions.pfnResetCommandPool(deviceArgs.hDrvDevice, hCommandPool);
        commandFunctions.pfnResetCommandList(hCommandList, &reset);
        commandFunctions.pfnSetGraphicsRootSignature(hCommandList, hRootSignature);
        commandFunctions.pfnSetComputeRootSignature(hCommandList, hRootSignature);
        commandFunctions.pfnCloseCommandList(hCommandList);
    }

    if (FAILED(adapterFunctions.pfnFillDDITable(args.hAdapter, D3D12DDI_TABLE_TYPE_COMMAND_QUEUE_3D,
                                                &queueFunctions, sizeof(queueFunctions), 0, runtimeTable)))
        return 21;

    queueArgs.QueueFlags = D3D12DDI_COMMAND_QUEUE_FLAG_3D;

    residentObjects[0].Handle = hUploadHeap.pDrvPrivate;
    residentObjects[0].Type = D3D12DDI_HT_HEAP;
    residentObjects[1].Handle = hReadbackResource.pDrvPrivate;
    residentObjects[1].Type = D3D12DDI_HT_0012_RESOURCE;
    residentArgs.NumAdapters = 1;
    residentArgs.pRTPagingQueue = &pagingQueue;
    residentArgs.NumObjects = ARRAYSIZE(residentObjects);
    residentArgs.pObjects = residentObjects;
    residentArgs.pPagingFenceValue = &pagingFenceValue;
    residentArgs.WaitMask = 1;
    status = deviceFunctions.pfnMakeResident(deviceArgs.hDrvDevice, &residentArgs);
    if (FAILED(status) || residentArgs.WaitMask || pagingFenceValue) {
        printf("make resident %08lx\n", status);
        return 57;
    }

    offerArgs.NumObjects = ARRAYSIZE(residentObjects);
    offerArgs.pObjects = residentObjects;
    offerArgs.Priority = D3DDDI_OFFER_PRIORITY_LOW;
    status = deviceFunctions.pfnOfferResources(deviceArgs.hDrvDevice, &offerArgs);
    if (FAILED(status)) {
        return 58;
    }

    reclaimArgs.NumAdapters = 1;
    reclaimArgs.pRTPagingQueue = &pagingQueue;
    reclaimArgs.NumObjects = ARRAYSIZE(residentObjects);
    reclaimArgs.pObjects = residentObjects;
    reclaimArgs.pPagingFenceValue = &pagingFenceValue;
    reclaimArgs.pDiscarded = discarded;
    reclaimArgs.WaitMask = 1;
    status = deviceFunctions.pfnReclaimResources(deviceArgs.hDrvDevice, &reclaimArgs);
    if (FAILED(status) || reclaimArgs.WaitMask || pagingFenceValue || discarded[0] || discarded[1]) {
        printf("reclaim resources %08lx\n", status);
        return 59;
    }

    evictArgs.NumObjects = ARRAYSIZE(residentObjects);
    evictArgs.pObjects = residentObjects;
    status = deviceFunctions.pfnEvict(deviceArgs.hDrvDevice, &evictArgs);
    if (FAILED(status)) {
        return 60;
    }

    status = deviceFunctions.pfnMakeResident(deviceArgs.hDrvDevice, &residentArgs);
    if (FAILED(status)) {
        return 61;
    }

    hRuntimeQueue.handle = &info;
    hQueue.pDrvPrivate =
        HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                  deviceFunctions.pfnCalcPrivateCommandQueueSize(deviceArgs.hDrvDevice, &queueArgs));
    status = deviceFunctions.pfnCreateCommandQueue(deviceArgs.hDrvDevice, &queueArgs, hQueue, hRuntimeQueue);
    if (FAILED(status)) {
        printf("hQueue deviceArgs %08lx\n", status);
        return 22;
    }
    hCompletionEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    destination.BaseAddress.UMD.hResource = hReadbackResource;
    source.BaseAddress.UMD.hResource = hUploadResource;
    deviceFunctions.pfnResetCommandPool(deviceArgs.hDrvDevice, hCommandPool);
    commandFunctions.pfnResetCommandList(hCommandList, &reset);
    commandFunctions.pfnSetComputeRootSignature(hCommandList, hRootSignature);
    commandFunctions.pfnSetPipelineState(hCommandList, hComputePipeline);
    commandFunctions.pfnSetComputeRoot32BitConstant(hCommandList, 0, 0x12345678, 0);
    commandFunctions.pfnClearRootArguments(hCommandList);
    commandFunctions.pfnSetMarker(hCommandList, 0xa66012345678);
    commandFunctions.pfnDispatch(hCommandList, 1, 1, 1);
    commandFunctions.pfnCopyBufferRegion(hCommandList, destination, source, 4096);
    commandFunctions.pfnCloseCommandList(hCommandList);
    queueFunctions.pfnExecuteCommandLists(hQueue, 1, &hCommandList);
    if (WaitForSingleObject(hCompletionEvent, 50) != WAIT_TIMEOUT)
        return 23;
    if (!hAdmissionEvent)
        return 24;
    // Resetting the submitted hCommandList is legal when its allocator remains alive.
    commandFunctions.pfnResetCommandList(hCommandList, &reset);
    commandFunctions.pfnCloseCommandList(hCommandList);
    SetEvent(hAdmissionEvent);
    if (WaitForSingleObject(hCompletionEvent, 10000) != WAIT_OBJECT_0 || CompletedFence != 1)
        return 25;
    if (FAILED(deviceFunctions.pfnMapHeap(deviceArgs.hDrvDevice, hReadbackHeap, &pMapped)))
        return 26;
    for (i = 0; i < 1024; ++i) {
        if (static_cast<UINT *>(pMapped)[i] != 0xa6600000u + i)
            return 27;
    }
    deviceFunctions.pfnUnmapHeap(deviceArgs.hDrvDevice, hReadbackHeap);

    heapArgs.CPUPageProperty = D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
    heapArgs.Flags = D3D12DDI_HEAP_FLAG_RT_DS_TEXTURES;
    resourceArgs.ResourceType = D3D12DDI_RT_TEXTURE2D;
    resourceArgs.Width = 17;
    resourceArgs.Height = 16;
    resourceArgs.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    resourceArgs.Layout = D3D12DDI_TL_UNDEFINED;
    resourceArgs.Flags = D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET;
    resourceArgs.InitialResourceState = D3D12DDI_RESOURCE_STATE_RENDER_TARGET;
    heapArgs.Flags |= D3D12DDI_HEAP_FLAG_PRIMARY;
    runtimeResource.handle = &presentArgs;
    hTextureHeap.pDrvPrivate = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, resourceSizes.Heap);
    hTexture.pDrvPrivate = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, resourceSizes.Resource);
    FailPresentAllocate = TRUE;
    status = deviceFunctions.pfnCreateHeapAndResource(deviceArgs.hDrvDevice, &heapArgs, hTextureHeap,
        runtimeResource, &resourceArgs, nullptr, session, hTexture);
    FailPresentAllocate = FALSE;
    if (status != E_OUTOFMEMORY || PresentAllocations || pPresentPixels) {
        return 79;
    }

    status =
        deviceFunctions.pfnCreateHeapAndResource(deviceArgs.hDrvDevice, &heapArgs, hTextureHeap,
                                                 runtimeResource, &resourceArgs, nullptr, session, hTexture);
    if (FAILED(status)) {
        printf("hTexture deviceArgs %08lx\n", status);
        return 29;
    }

    descriptorArgs.Type = D3D12DDI_DESCRIPTOR_HEAP_TYPE_RTV;
    descriptorArgs.NumDescriptors = 1;
    descriptorArgs.Flags = D3D12DDI_DESCRIPTOR_HEAP_FLAG_CPU_VISIBLE;

    hDescriptorHeap.pDrvPrivate =
        HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                  deviceFunctions.pfnCalcPrivateDescriptorHeapSize(deviceArgs.hDrvDevice, &descriptorArgs));
    status = deviceFunctions.pfnCreateDescriptorHeap(deviceArgs.hDrvDevice, &descriptorArgs, hDescriptorHeap);
    if (FAILED(status))
        return 30;
    rtv = deviceFunctions.pfnGetCPUDescriptorHandleForHeapStart(deviceArgs.hDrvDevice, hDescriptorHeap);

    rtvArgs.hDrvResource = hTexture;
    rtvArgs.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rtvArgs.ResourceDimension = D3D12DDI_RD_TEXTURE2D;
    rtvArgs.Tex2D.ArraySize = 1;
    deviceFunctions.pfnCreateRenderTargetView(deviceArgs.hDrvDevice, &rtvArgs, rtv);

    inputEntry.Mask = 3;
    inputEntry.RegisterComponentType = D3D10_SB_REGISTER_COMPONENT_FLOAT32;
    outputEntry.Mask = 15;
    outputEntry.RegisterComponentType = D3D10_SB_REGISTER_COMPONENT_FLOAT32;
    outputEntry.SystemValue = D3D10_SB_NAME_POSITION;
    vertexIo.pInputSignature = &inputEntry;
    vertexIo.NumInputSignatureEntries = 1;
    vertexIo.pOutputSignature = &outputEntry;
    vertexIo.NumOutputSignatureEntries = 1;
    vertexArgs.pShaderCode =
        QcdxTestShaderProgram(vs_triangle_fan_code_dxbc, sizeof(vs_triangle_fan_code_dxbc));
    vertexArgs.IOSignatures.Standard = &vertexIo;
    vertexArgs.hRootSignature = hRootSignature;
    pixelArgs.pShaderCode = QcdxTestShaderProgram(ps_green_code_dxil, sizeof(ps_green_code_dxil));
    pixelArgs.IOSignatures.Standard = &pixelIo;
    pixelArgs.hRootSignature = hRootSignature;
    hVertexShader.pDrvPrivate =
        HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                  deviceFunctions.pfnCalcPrivateShaderSize(deviceArgs.hDrvDevice, &vertexArgs));
    hPixelShader.pDrvPrivate =
        HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                  deviceFunctions.pfnCalcPrivateShaderSize(deviceArgs.hDrvDevice, &pixelArgs));
    deviceFunctions.pfnCreateVertexShader(deviceArgs.hDrvDevice, &vertexArgs, hVertexShader);
    deviceFunctions.pfnCreatePixelShader(deviceArgs.hDrvDevice, &pixelArgs, hPixelShader);

    inputElement.Format = DXGI_FORMAT_R32G32_FLOAT;
    inputArgs.NumElements = 1;
    inputArgs.pVertexElements = &inputElement;
    hInputLayout.pDrvPrivate =
        HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                  deviceFunctions.pfnCalcPrivateElementLayoutSize(deviceArgs.hDrvDevice, &inputArgs));
    deviceFunctions.pfnCreateElementLayout(deviceArgs.hDrvDevice, &inputArgs, hInputLayout);

    rasterArgs.FillMode = static_cast<D3D12DDI_FILL_MODE>(D3D12_FILL_MODE_SOLID);
    rasterArgs.CullMode = static_cast<D3D12DDI_CULL_MODE>(D3D12_CULL_MODE_NONE);
    rasterArgs.DepthClipEnable = TRUE;
    hRasterizer.pDrvPrivate =
        HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                  deviceFunctions.pfnCalcPrivateRasterizerStateSize(deviceArgs.hDrvDevice, &rasterArgs));
    deviceFunctions.pfnCreateRasterizerState(deviceArgs.hDrvDevice, &rasterArgs, hRasterizer);

    drawArgs.hRootSignature = hRootSignature;
    drawArgs.hVertexShader = hVertexShader;
    drawArgs.hPixelShader = hPixelShader;
    drawArgs.hElementLayout = hInputLayout;
    drawArgs.hRasterizerState = hRasterizer;
    drawArgs.SampleMask = MAXUINT32;
    drawArgs.PrimitiveTopologyType =
        static_cast<D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE>(D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    drawArgs.NumRenderTargets = 1;
    drawArgs.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    drawArgs.SampleDesc.Count = 1;
    hDrawPipeline.pDrvPrivate =
        HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                  deviceFunctions.pfnCalcPrivatePipelineStateSize(deviceArgs.hDrvDevice, &drawArgs));
    status = deviceFunctions.pfnCreatePipelineState(deviceArgs.hDrvDevice, &drawArgs, hDrawPipeline,
                                                    runtimePipeline);
    if (FAILED(status)) {
        printf("graphics pipeline %08lx\n", status);
        return 38;
    }
    geometryIo.pInputSignature = &outputEntry;
    geometryIo.NumInputSignatureEntries = 1;
    geometryIo.pOutputSignature = &outputEntry;
    geometryIo.NumOutputSignatureEntries = 1;
    streamEntry.RegisterMask = 15;
    streamArgs.CreateShader = vertexArgs;
    streamArgs.CreateShader.pShaderCode = QcdxTestShaderProgram(gs_topology_triangle_code_dxbc,
                                                                sizeof(gs_topology_triangle_code_dxbc));
    streamArgs.CreateShader.IOSignatures.Standard = &geometryIo;
    streamArgs.NumEntries = 1;
    streamArgs.pOutputStreamDecl = &streamEntry;
    streamArgs.NumStrides = 1;
    streamArgs.BufferStridesInBytes = &streamStride;
    streamArgs.RasterizedStream = 0;
    hGeometryShader.pDrvPrivate = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
        deviceFunctions.pfnCalcPrivateGeometryShaderWithStreamOutput(deviceArgs.hDrvDevice, &streamArgs));
    deviceFunctions.pfnCreateGeometryShaderWithStreamOutput(deviceArgs.hDrvDevice, &streamArgs,
                                                             hGeometryShader);
    if (ErrorCount) {
        return 74;
    }

    drawArgs.hGeometryShader = hGeometryShader;
    hStreamPipeline.pDrvPrivate = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
        deviceFunctions.pfnCalcPrivatePipelineStateSize(deviceArgs.hDrvDevice, &drawArgs));
    status = deviceFunctions.pfnCreatePipelineState(deviceArgs.hDrvDevice, &drawArgs, hStreamPipeline,
                                                    runtimePipeline);
    if (FAILED(status)) {
        printf("stream output pipeline %08lx\n", status);
        return 75;
    }

    deviceFunctions.pfnDestroyPipelineState(deviceArgs.hDrvDevice, hStreamPipeline);
    deviceFunctions.pfnDestroyShader(deviceArgs.hDrvDevice, hGeometryShader);
    HeapFree(GetProcessHeap(), 0, hStreamPipeline.pDrvPrivate);
    HeapFree(GetProcessHeap(), 0, hGeometryShader.pDrvPrivate);
    drawArgs.hGeometryShader = {};

    drawArgument.Type = D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW;
    signatureArgs.ByteStride = sizeof(indirectDraw);
    signatureArgs.NumArgumentDescs = 1;
    signatureArgs.pArgumentDescs = &drawArgument;
    hDrawSignature.pDrvPrivate = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
        deviceFunctions.pfnCalcPrivateCommandSignatureSize(deviceArgs.hDrvDevice, &signatureArgs));
    if (!hDrawSignature.pDrvPrivate) {
        return 48;
    }

    signatureArgs.NumArgumentDescs = 0;
    if (deviceFunctions.pfnCreateCommandSignature(deviceArgs.hDrvDevice, &signatureArgs,
                                                  hDrawSignature) != E_INVALIDARG) {
        return 49;
    }

    signatureArgs.NumArgumentDescs = 1;
    status = deviceFunctions.pfnCreateCommandSignature(deviceArgs.hDrvDevice, &signatureArgs,
                                                       hDrawSignature);
    if (FAILED(status)) {
        printf("draw signature %08lx\n", status);
        return 50;
    }

    if (FAILED(deviceFunctions.pfnMapHeap(deviceArgs.hDrvDevice, hUploadHeap, &pMapped)))
        return 39;

    std::memcpy(pMapped, vertices, sizeof(vertices));
    std::memcpy(static_cast<BYTE *>(pMapped) + 64, indirectDraw, sizeof(indirectDraw));
    std::memcpy(static_cast<BYTE *>(pMapped) + 96, &indirectCount, sizeof(indirectCount));
    deviceFunctions.pfnUnmapHeap(deviceArgs.hDrvDevice, hUploadHeap);
    deviceFunctions.pfnResetCommandPool(deviceArgs.hDrvDevice, hCommandPool);
    commandFunctions.pfnResetCommandList(hCommandList, &reset);

    queryArgs.Type = D3D12DDI_QUERY_HEAP_TYPE_OCCLUSION;
    queryArgs.Count = 2;
    hQueryHeap.pDrvPrivate = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
        deviceFunctions.pfnCalcPrivateQueryHeapSize(deviceArgs.hDrvDevice, &queryArgs));
    queryArgs.Count = 0;
    if (deviceFunctions.pfnCreateQueryHeap(deviceArgs.hDrvDevice, &queryArgs, hQueryHeap) != E_INVALIDARG) {
        return 40;
    }

    queryArgs.Count = 2;
    status = deviceFunctions.pfnCreateQueryHeap(deviceArgs.hDrvDevice, &queryArgs, hQueryHeap);
    if (FAILED(status)) {
        printf("query heap %08lx\n", status);
        return 41;
    }

    queryArgs.Type = D3D12DDI_QUERY_HEAP_TYPE_TIMESTAMP;
    queryArgs.Count = 2;
    hTimestampHeap.pDrvPrivate = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
        deviceFunctions.pfnCalcPrivateQueryHeapSize(deviceArgs.hDrvDevice, &queryArgs));
    status = deviceFunctions.pfnCreateQueryHeap(deviceArgs.hDrvDevice, &queryArgs, hTimestampHeap);
    if (FAILED(status)) {
        printf("timestamp heap %08lx\n", status);
        return 43;
    }

    commandFunctions.pfnEndQuery(hCommandList, hTimestampHeap, D3D12DDI_QUERY_TYPE_TIMESTAMP, 0);
    commandFunctions.pfnSetPredication(hCommandList, {}, 0, D3D12DDI_PREDICATION_OP_EQUAL_ZERO);
    commandFunctions.pfnClearRenderTargetView(hCommandList, rtv, red, 0, nullptr);
    commandFunctions.pfnSetGraphicsRootSignature(hCommandList, hRootSignature);
    commandFunctions.pfnSetPipelineState(hCommandList, hDrawPipeline);
    commandFunctions.pfnIaSetTopology(
        hCommandList, static_cast<D3D12DDI_PRIMITIVE_TOPOLOGY>(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST));

    commandFunctions.pfnRsSetViewports(hCommandList, 1, &viewport);
    commandFunctions.pfnRsSetScissorRects(hCommandList, 1, &scissor);
    commandFunctions.pfnOMSetRenderTargets(hCommandList, 1, &rtv, FALSE, nullptr);

    vertexView.BufferLocation =
        deviceFunctions.pfnCheckResourceVirtualAddress(deviceArgs.hDrvDevice, hUploadResource);
    vertexView.SizeInBytes = sizeof(vertices);
    vertexView.StrideInBytes = sizeof(FLOAT) * 2;
    commandFunctions.pfnIASetVertexBuffers(hCommandList, 0, 1, &vertexView);
    argumentPlacement.BaseAddress.UMD.hResource = hUploadResource;
    argumentPlacement.BaseAddress.UMD.Offset = 64;
    commandFunctions.pfnSOSetTargets(hCommandList, 0, 0, nullptr);
    commandFunctions.pfnBeginQuery(hCommandList, hQueryHeap, D3D12DDI_QUERY_TYPE_OCCLUSION, 0);
    commandFunctions.pfnExecuteIndirect(hCommandList, hDrawSignature, 1, argumentPlacement, countPlacement);
    commandFunctions.pfnEndQuery(hCommandList, hQueryHeap, D3D12DDI_QUERY_TYPE_OCCLUSION, 0);
    commandFunctions.pfnClearRenderTargetView(hCommandList, rtv, red, 0, nullptr);

    countPlacement.BaseAddress.UMD.hResource = hUploadResource;
    countPlacement.BaseAddress.UMD.Offset = 96;
    commandFunctions.pfnBeginQuery(hCommandList, hQueryHeap, D3D12DDI_QUERY_TYPE_OCCLUSION, 1);
    commandFunctions.pfnExecuteIndirect(hCommandList, hDrawSignature, 1, argumentPlacement, countPlacement);
    commandFunctions.pfnEndQuery(hCommandList, hQueryHeap, D3D12DDI_QUERY_TYPE_OCCLUSION, 1);

    barrier.Type = D3D12DDI_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.hResource = hTexture;
    barrier.Transition.StateBefore = D3D12DDI_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12DDI_RESOURCE_STATE_COPY_SOURCE;
    commandFunctions.pfnResourceBarrier(hCommandList, 1, &barrier);

    pitched.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    pitched.VirtualWidth = pitched.PhysicalWidth = 17;
    pitched.VirtualHeight = pitched.PhysicalHeight = 16;
    pitched.VirtualDepth = pitched.PhysicalDepth = 1;
    pitched.Pitch = 256;
    pitched.SlicePitch = 4096;

    pitchedLayout.Layout = D3D12DDI_RL_PLACED_VIRTUAL_SUBRESOURCE_PITCHED;
    pitchedLayout.pLayout = &pitched;

    textureLayout.Layout = D3D12DDI_RL_SELECT_SUBRESOURCE;
    source.BaseAddress.UMD.hResource = hTexture;
    commandFunctions.pfnCopyTextureRegion(hCommandList, &destination, pitchedLayout, 0, 0, 0, &source,
                                          textureLayout, nullptr);
    commandFunctions.pfnEndQuery(hCommandList, hTimestampHeap, D3D12DDI_QUERY_TYPE_TIMESTAMP, 1);
    commandFunctions.pfnResolveQueryData(hCommandList, hTimestampHeap, D3D12DDI_QUERY_TYPE_TIMESTAMP,
                                          0, 2, hReadbackResource, 80);
    commandFunctions.pfnResolveQueryData(hCommandList, hQueryHeap, D3D12DDI_QUERY_TYPE_OCCLUSION,
                                          0, 2, hReadbackResource, 64);
    commandFunctions.pfnCloseCommandList(hCommandList);
    queueFunctions.pfnExecuteCommandLists(hQueue, 1, &hCommandList);
    SetEvent(hAdmissionEvent);
    if (WaitForSingleObject(hCompletionEvent, 10000) != WAIT_OBJECT_0 || CompletedFence != 2)
        return 31;
    if (FAILED(deviceFunctions.pfnMapHeap(deviceArgs.hDrvDevice, hReadbackHeap, &pMapped)))
        return 32;
    for (y = 0; y < 16; ++y) {
        for (x = 0; x < 16; ++x) {
            if (static_cast<UINT *>(pMapped)[y * 64 + x] != 0xff00ff00u) {
                printf("clear mismatch %u %u %08x\n", x, y, static_cast<UINT *>(pMapped)[y * 64 + x]);
                return 33;
            }
        }
    }
    if (!static_cast<UINT64 *>(pMapped)[8] || !static_cast<UINT64 *>(pMapped)[9]) {
        printf("occlusion query returned zero samples\n");
        return 42;
    }

    if (!static_cast<UINT64 *>(pMapped)[10] ||
        static_cast<UINT64 *>(pMapped)[11] < static_cast<UINT64 *>(pMapped)[10]) {
        printf("timestamp query order invalid\n");
        return 44;
    }

    allocationResource.pDrvPrivate = hTexture.pDrvPrivate;
    if (deviceFunctions.pfnCheckResourceAllocationHandle(deviceArgs.hDrvDevice, allocationResource) != 2) {
        return 62;
    }

    debugObject.Type = D3D12DDI_HT_0012_RESOURCE;
    debugObject.Handle = hTexture.pDrvPrivate;
    deviceFunctions.pfnGetDebugAllocationInfo(deviceArgs.hDrvDevice, debugObject,
        &debugVirtualCount, &debugVirtual, &debugKernelCount, &debugKernel);
    if (debugVirtualCount || debugKernelCount != 1 || debugKernel.hAllocation != 2 ||
        debugKernel.Size != 96 * 16) {
        return 76;
    }

    status = deviceFunctions.pfnRetrieveShaderComment(deviceArgs.hDrvDevice, hDrawPipeline, nullptr,
                                                       &commentCharacters);
    if (FAILED(status) || !commentCharacters || commentCharacters > ARRAYSIZE(comment)) {
        return 77;
    }

    status = deviceFunctions.pfnRetrieveShaderComment(deviceArgs.hDrvDevice, hDrawPipeline, comment,
                                                       &commentCharacters);
    if (FAILED(status) || comment[commentCharacters - 1]) {
        return 78;
    }

    openLayout.magic = QCDX_ALLOC_MAGIC;
    openLayout.kind = QCDX_ALLOC_SHAREDPRIMARY;
    openLayout.width = 17;
    openLayout.height = 16;
    openLayout.pitch = 96;
    openLayout.format = 32;
    openLayout.size = 96 * 16;
    openAllocation.hAllocation = 2;
    openAllocation.pPrivateDriverData = &openLayout;
    openAllocation.PrivateDriverDataSize = sizeof(openLayout);
    openArgs.NumAllocations = 1;
    openArgs.pOpenAllocationInfo = &openAllocation;
    openArgs.InitialResourceState = D3D12DDI_RESOURCE_STATE_RENDER_TARGET;
    resourceSizes = deviceFunctions.pfnCalcPrivateOpenedHeapAndResourceSizes(deviceArgs.hDrvDevice, &openArgs);
    hOpenedHeap.pDrvPrivate = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, resourceSizes.Heap);
    hOpenedResource.pDrvPrivate = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, resourceSizes.Resource);
    openLayout.size = 1;
    if (deviceFunctions.pfnOpenHeapAndResource(deviceArgs.hDrvDevice, &openArgs, hOpenedHeap,
                                               runtimeResource, hOpenedResource) != E_INVALIDARG) {
        return 71;
    }

    openLayout.size = 96 * 16;
    status = deviceFunctions.pfnOpenHeapAndResource(deviceArgs.hDrvDevice, &openArgs, hOpenedHeap,
                                                    runtimeResource, hOpenedResource);
    if (FAILED(status)) {
        printf("open primary %08lx\n", status);
        return 72;
    }

    deviceFunctions.pfnDestroyHeapAndResource(deviceArgs.hDrvDevice, hOpenedHeap, hOpenedResource);
    HeapFree(GetProcessHeap(), 0, hOpenedHeap.pDrvPrivate);
    HeapFree(GetProcessHeap(), 0, hOpenedResource.pDrvPrivate);
    if (PresentAllocations != 1) {
        return 73;
    }

    deviceFunctions.pfnResetCommandPool(deviceArgs.hDrvDevice, hCommandPool);
    commandFunctions.pfnResetCommandList(hCommandList, &reset);
    barrier.Transition.StateBefore = D3D12DDI_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.StateAfter = static_cast<D3D12DDI_RESOURCE_STATES>(D3D12_RESOURCE_STATE_PRESENT);
    commandFunctions.pfnResourceBarrier(hCommandList, 1, &barrier);
    presentSurface.hSurface = hTexture;
    presentArgs.phSurfacesToPresent = &presentSurface;
    presentArgs.SurfacesToPresent = 1;
    commandFunctions.pfnPresent(hCommandList, hQueue, &presentArgs, &present);
    if (present.hSrcAllocation != 2 || !present.hContext || !present.AddedGpuWork) {
        return 63;
    }

    commandFunctions.pfnCloseCommandList(hCommandList);
    hFailureQueue.pDrvPrivate = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
        deviceFunctions.pfnCalcPrivateCommandQueueSize(deviceArgs.hDrvDevice, &queueArgs));
    status = deviceFunctions.pfnCreateCommandQueue(deviceArgs.hDrvDevice, &queueArgs,
                                                   hFailureQueue, hRuntimeQueue);
    if (FAILED(status)) {
        return 80;
    }

    FailPresentLock = TRUE;
    queueFunctions.pfnExecuteCommandLists(hFailureQueue, 1, &hCommandList);
    FailPresentLock = FALSE;
    deviceFunctions.pfnDestroyCommandQueue(deviceArgs.hDrvDevice, hFailureQueue);
    HeapFree(GetProcessHeap(), 0, hFailureQueue.pDrvPrivate);
    if (ErrorCount != 1 || PresentAllocations != 1 || PresentLocks) {
        return 81;
    }

    InterlockedExchange(&ErrorCount, 0);
    hFailureQueue.pDrvPrivate = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
        deviceFunctions.pfnCalcPrivateCommandQueueSize(deviceArgs.hDrvDevice, &queueArgs));
    status = deviceFunctions.pfnCreateCommandQueue(deviceArgs.hDrvDevice, &queueArgs,
                                                   hFailureQueue, hRuntimeQueue);
    if (FAILED(status)) {
        return 82;
    }

    FailPresentUnlock = TRUE;
    queueFunctions.pfnExecuteCommandLists(hFailureQueue, 1, &hCommandList);
    SetEvent(hAdmissionEvent);
    if (WaitForSingleObject(hCompletionEvent, 10000) != WAIT_OBJECT_0 || ErrorCount != 1) {
        return 83;
    }

    FailPresentUnlock = FALSE;
    deviceFunctions.pfnDestroyCommandQueue(deviceArgs.hDrvDevice, hFailureQueue);
    HeapFree(GetProcessHeap(), 0, hFailureQueue.pDrvPrivate);
    if (PresentAllocations != 1) {
        return 84;
    }

    CompletedFence = 2;
    InterlockedExchange(&ErrorCount, 0);
    queueFunctions.pfnExecuteCommandLists(hQueue, 1, &hCommandList);
    commandFunctions.pfnResetCommandList(hCommandList, &reset);
    commandFunctions.pfnCloseCommandList(hCommandList);
    deviceFunctions.pfnDestroyHeapAndResource(deviceArgs.hDrvDevice, hTextureHeap, hTexture);
    HeapFree(GetProcessHeap(), 0, hTexture.pDrvPrivate);
    HeapFree(GetProcessHeap(), 0, hTextureHeap.pDrvPrivate);
    if (PresentAllocations != 1) {
        return 68;
    }

    SetEvent(hAdmissionEvent);
    if (WaitForSingleObject(hCompletionEvent, 10000) != WAIT_OBJECT_0 || CompletedFence != 3) {
        return 64;
    }

    if (PresentLocks != 2 || PresentRows != 16 || PresentPitch != 96) {
        return 65;
    }

    for (y = 0; y < PresentRows; ++y) {
        for (x = 0; x < 16; ++x) {
            if (reinterpret_cast<UINT *>(PresentSnapshot + SIZE_T(y) * PresentPitch)[x] != 0xff00ff00u) {
                printf("present mismatch %u %u\n", x, y);
                return 66;
            }
        }
        if (reinterpret_cast<UINT *>(PresentSnapshot + SIZE_T(y) * PresentPitch)[16] != 0xff0000ffu) {
            return 69;
        }
    }

    deviceFunctions.pfnDestroyCommandSignature(deviceArgs.hDrvDevice, hDrawSignature);
    HeapFree(GetProcessHeap(), 0, hDrawSignature.pDrvPrivate);
    deviceFunctions.pfnDestroyQueryHeap(deviceArgs.hDrvDevice, hTimestampHeap);
    HeapFree(GetProcessHeap(), 0, hTimestampHeap.pDrvPrivate);
    deviceFunctions.pfnDestroyQueryHeap(deviceArgs.hDrvDevice, hQueryHeap);
    HeapFree(GetProcessHeap(), 0, hQueryHeap.pDrvPrivate);
    deviceFunctions.pfnUnmapHeap(deviceArgs.hDrvDevice, hReadbackHeap);
    deviceFunctions.pfnDestroyPipelineState(deviceArgs.hDrvDevice, hDrawPipeline);
    deviceFunctions.pfnDestroyRasterizerState(deviceArgs.hDrvDevice, hRasterizer);
    deviceFunctions.pfnDestroyElementLayout(deviceArgs.hDrvDevice, hInputLayout);
    deviceFunctions.pfnDestroyShader(deviceArgs.hDrvDevice, hVertexShader);
    deviceFunctions.pfnDestroyShader(deviceArgs.hDrvDevice, hPixelShader);
    HeapFree(GetProcessHeap(), 0, hDrawPipeline.pDrvPrivate);
    HeapFree(GetProcessHeap(), 0, hRasterizer.pDrvPrivate);
    HeapFree(GetProcessHeap(), 0, hInputLayout.pDrvPrivate);
    HeapFree(GetProcessHeap(), 0, hVertexShader.pDrvPrivate);
    HeapFree(GetProcessHeap(), 0, hPixelShader.pDrvPrivate);
    deviceFunctions.pfnDestroyDescriptorHeap(deviceArgs.hDrvDevice, hDescriptorHeap);
    HeapFree(GetProcessHeap(), 0, hDescriptorHeap.pDrvPrivate);
    queueFunctions.pfnExecuteCommandLists(hQueue, 0, nullptr);
    deviceFunctions.pfnDestroyCommandQueue(deviceArgs.hDrvDevice, hQueue);
    if (ErrorCount != 1 || CompletedFence != 4)
        return 28;
    if (PresentAllocations || pPresentPixels) {
        return 67;
    }

    InterlockedExchange(&ErrorCount, 0);
    HeapFree(GetProcessHeap(), 0, hQueue.pDrvPrivate);
    CloseHandle(hCompletionEvent);
    deviceFunctions.pfnDestroyHeapAndResource(deviceArgs.hDrvDevice, hReadbackHeap, hReadbackResource);
    deviceFunctions.pfnDestroyHeapAndResource(deviceArgs.hDrvDevice, hUploadHeap, hUploadResource);
    HeapFree(GetProcessHeap(), 0, hUploadResource.pDrvPrivate);
    HeapFree(GetProcessHeap(), 0, hUploadHeap.pDrvPrivate);
    HeapFree(GetProcessHeap(), 0, hReadbackResource.pDrvPrivate);
    HeapFree(GetProcessHeap(), 0, hReadbackHeap.pDrvPrivate);
    if (ErrorCount)
        return 16;
    deviceFunctions.pfnDestroyPipelineState(deviceArgs.hDrvDevice, hComputePipeline);
    deviceFunctions.pfnDestroyShader(deviceArgs.hDrvDevice, hComputeShader);
    HeapFree(GetProcessHeap(), 0, hComputePipeline.pDrvPrivate);
    HeapFree(GetProcessHeap(), 0, hComputeShader.pDrvPrivate);
    deviceFunctions.pfnDestroyRootSignature(deviceArgs.hDrvDevice, hRootSignature);
    HeapFree(GetProcessHeap(), 0, hRootSignature.pDrvPrivate);
    deviceFunctions.pfnDestroyCommandList(deviceArgs.hDrvDevice, hCommandList);
    deviceFunctions.pfnDestroyCommandRecorder(deviceArgs.hDrvDevice, hCommandRecorder);
    deviceFunctions.pfnDestroyCommandPool(deviceArgs.hDrvDevice, hCommandPool);
    HeapFree(GetProcessHeap(), 0, hCommandList.pDrvPrivate);
    HeapFree(GetProcessHeap(), 0, hCommandRecorder.pDrvPrivate);
    HeapFree(GetProcessHeap(), 0, hCommandPool.pDrvPrivate);
    if (FAILED(adapterFunctions.pfnCloseAdapter(args.hAdapter)))
        return 10;
    adapterFunctions.pfnDestroyDevice(deviceArgs.hDrvDevice);
    HeapFree(GetProcessHeap(), 0, pDeviceStorage);
    pAdapter->Release();
    pFactory->Release();
    FreeLibrary(hModule);
    printf("QCDX DDI adapter lifetime, async copy, list reuse, cancellation, "
           "pipeline library, residency, compute, indirect triangle, queries and present readback passed\n");
    return 0;
}
