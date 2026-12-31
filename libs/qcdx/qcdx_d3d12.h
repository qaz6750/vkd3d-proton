/* Shared state for the QCDX D3D12 DDI bridge. */
#pragma once

#include <windows.h>
#include <d3d12.h>
#include <d3d12umddi.h>
#include <memory>
#include <qcdx_escape.h>

struct QcdxAdapter
{
    LUID              luid;
    UINT32            features;
    ID3D12Device     *pDevice;
    D3D12DDI_HRTTABLE hCommandTable;
};

struct QcdxDevice
{
    ID3D12Device                                  *pDevice;
    QcdxAdapter                                   *pAdapter;
    D3DDDI_DEVICECALLBACKS                         kernelCallbacks;
    D3D12DDI_HRTDEVICE                             hRuntimeDevice;
    const D3D12DDI_CORELAYER_DEVICECALLBACKS_0022 *pCallbacks;
    SRWLOCK                                        pagingLock;
    D3DDDICB_CREATEPAGINGQUEUE                     pagingQueue;
    BOOL                                           hasPagingQueue;
    volatile LONG                                  gpuPublishEnabled;
};

_IRQL_requires_(PASSIVE_LEVEL)
HRESULT
QcdxMakeAllocationResident(
    _In_ QcdxDevice    *pDevice,
    _In_ D3DKMT_HANDLE  hAllocation
    );

_IRQL_requires_(PASSIVE_LEVEL)
VOID
QcdxEvictAllocation(
    _In_ QcdxDevice    *pDevice,
    _In_ D3DKMT_HANDLE  hAllocation
    );

_IRQL_requires_(PASSIVE_LEVEL)
HRESULT APIENTRY QcdxGetCaps(_In_ D3D12DDI_HADAPTER          hAdapter,
                             _In_ const D3D12DDIARG_GETCAPS *pArgs);

_IRQL_requires_(PASSIVE_LEVEL)
VOID QcdxFillCommandPoolTable(_Inout_ D3D12DDI_DEVICE_FUNCS_CORE_0040 *pTable);

_IRQL_requires_(PASSIVE_LEVEL)
VOID QcdxFillCommandListTable(_Out_ D3D12DDI_COMMAND_LIST_FUNCS_3D_0040 *pTable);

struct QcdxHeap
{
    ID3D12Heap     *pHeap;
    ID3D12Resource *pMappedResource;
    UINT64          sizeInBytes;
    BOOL            cpuAccessible;
    BOOL            allowBuffers;
};

struct QcdxPresentSurface;
struct QcdxPresentSource;
struct QcdxPresentTransfer;

struct QcdxBlitFence
{
    QcdxDevice            *pDevice;
    D3DKMT_HANDLE          hFence;
    const volatile UINT64 *pCpuVa;

    ~QcdxBlitFence()
    {
        if (hFence && pDevice && pDevice->kernelCallbacks.pfnDestroySynchronizationObjectCb) {
            D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT destroy = {};
            destroy.hSyncObject = hFence;
            pDevice->kernelCallbacks.pfnDestroySynchronizationObjectCb(
                pDevice->hRuntimeDevice.handle, &destroy);
        }
    }
};

struct QcdxResource
{
    ID3D12Resource                    *pResource;
    QcdxHeap                          *pHeap;
    UINT64                             heapOffset;
    std::shared_ptr<QcdxPresentSurface> pSurface;
};

_IRQL_requires_(PASSIVE_LEVEL)
VOID QcdxFillResourceTable(_Inout_ D3D12DDI_DEVICE_FUNCS_CORE_0040 *pTable);

_IRQL_requires_(PASSIVE_LEVEL)
ID3D12CommandList *QcdxGetCommandList(_In_ D3D12DDI_HCOMMANDLIST hList);

_IRQL_requires_(PASSIVE_LEVEL)
VOID QcdxFillQueueCoreTable(_Inout_ D3D12DDI_DEVICE_FUNCS_CORE_0040 *pTable);

_IRQL_requires_(PASSIVE_LEVEL)
VOID QcdxFillQueueTable(_Out_ D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 *pTable);

_IRQL_requires_(PASSIVE_LEVEL)
VOID QcdxLogFailure(_In_ const VOID   *pInstance,
                    _In_z_ const CHAR *pStep,
                    _In_ HRESULT       status);

struct QcdxQueryHeap
{
    ID3D12QueryHeap *pHeap;
};

struct QcdxCommandSignature
{
    ID3D12CommandSignature *pSignature;
};

struct QcdxDescriptorHeap
{
    ID3D12DescriptorHeap *pHeap;
};

_IRQL_requires_(PASSIVE_LEVEL)
VOID QcdxFillDescriptorTable(_Inout_ D3D12DDI_DEVICE_FUNCS_CORE_0040 *pTable);

struct QcdxRootSignature
{
    ID3D12RootSignature *pSignature;
    UINT32               parameterCount;
    D3D12DDI_ROOT_PARAMETER_0013 parameters[64];
};

_IRQL_requires_(PASSIVE_LEVEL)
VOID QcdxFillRootSignatureTable(_Inout_ D3D12DDI_DEVICE_FUNCS_CORE_0040 *pTable);

_IRQL_requires_(PASSIVE_LEVEL)
D3D12_SHADER_BYTECODE
QcdxGetShaderBytecode(_In_ D3D12DDI_HSHADER hShader);

_IRQL_requires_(PASSIVE_LEVEL)
VOID QcdxFillShaderTable(_Inout_ D3D12DDI_DEVICE_FUNCS_CORE_0040 *pTable);

_IRQL_requires_(PASSIVE_LEVEL)
D3D12_STREAM_OUTPUT_DESC
QcdxGetStreamOutput(_In_ D3D12DDI_HSHADER hShader);

struct QcdxPipeline
{
    ID3D12PipelineState *pState;
};

_IRQL_requires_(PASSIVE_LEVEL)
VOID QcdxFillPipelineTable(_Inout_ D3D12DDI_DEVICE_FUNCS_CORE_0040 *pTable);

_IRQL_requires_(PASSIVE_LEVEL)
VOID QcdxFillDeviceTable(_Inout_ D3D12DDI_DEVICE_FUNCS_CORE_0040 *pTable);

_IRQL_requires_(PASSIVE_LEVEL)
HRESULT
QcdxCreatePresentSurface(
    _In_ QcdxDevice                                      *pDevice,
    _In_ D3D12DDI_HRTRESOURCE                             hResource,
    _In_ const D3D12_RESOURCE_DESC                       *pDescription,
    _Out_ std::shared_ptr<QcdxPresentSurface>            *pSurface
    );

_IRQL_requires_(PASSIVE_LEVEL)
VOID QcdxFillPresentTable(_Inout_ D3D12DDI_DEVICE_FUNCS_CORE_0040 *pTable);

_IRQL_requires_(PASSIVE_LEVEL)
HRESULT
QcdxCreatePresentSource(
    _In_ QcdxResource                                   *pResource,
    _Out_ std::shared_ptr<QcdxPresentSource>             *pSource
    );

_IRQL_requires_(PASSIVE_LEVEL)
VOID
QcdxDescribePresent(
    _In_ const std::shared_ptr<QcdxPresentSource>        *pSource,
    _In_ D3D12DDI_HCOMMANDQUEUE                           hQueue,
    _Out_ D3D12DDI_PRESENT_0028                          *pPresent
    );

_IRQL_requires_(PASSIVE_LEVEL)
HRESULT
QcdxPreparePresentTransfer(
    _In_ D3D12DDI_HCOMMANDLIST                            hList,
    _In_ BOOL                                             allowGpuPublish,
    _Out_ std::shared_ptr<QcdxPresentTransfer>           *pTransfer,
    _Outptr_result_maybenull_ ID3D12CommandList          **ppCommands
    );

_IRQL_requires_(PASSIVE_LEVEL)
BOOL
QcdxIsGpuPublishTransfer(_In_ const std::shared_ptr<QcdxPresentTransfer> *pTransfer);

_IRQL_requires_(PASSIVE_LEVEL)
VOID
QcdxGetGpuPublishOperands(
    _In_ const std::shared_ptr<QcdxPresentTransfer> *pTransfer,
    _Out_ D3DKMT_HANDLE                             *pSourceAllocation,
    _Out_ D3DKMT_HANDLE                             *pDestinationAllocation,
    _Out_ UINT32                                    *pWidth,
    _Out_ UINT32                                    *pHeight
    );

_IRQL_requires_(PASSIVE_LEVEL)
VOID
QcdxAttachGpuPublishFence(
    _In_ const std::shared_ptr<QcdxPresentTransfer> *pTransfer,
    _In_ const std::shared_ptr<QcdxBlitFence>       *pBlitFence,
    _In_ UINT64                                      fenceValue
    );

_IRQL_requires_(PASSIVE_LEVEL)
HRESULT
QcdxFallbackPresentTransferToCpu(
    _In_ const std::shared_ptr<QcdxPresentTransfer> *pTransfer
    );

_IRQL_requires_(PASSIVE_LEVEL)
std::shared_ptr<QcdxPresentSource>
QcdxGetPresentSource(_In_ D3D12DDI_HCOMMANDLIST hList);

_IRQL_requires_(PASSIVE_LEVEL)
HRESULT
QcdxPublishPresentTransfer(_In_ const std::shared_ptr<QcdxPresentTransfer> *pTransfer);

_IRQL_requires_(PASSIVE_LEVEL)
HANDLE QcdxGetQueueContext(_In_ D3D12DDI_HCOMMANDQUEUE hQueue);

_IRQL_requires_(PASSIVE_LEVEL)
D3DKMT_HANDLE QcdxGetPresentAllocation(_In_ D3D10DDI_HRESOURCE hResource);

_IRQL_requires_(PASSIVE_LEVEL)
UINT64 QcdxGetPresentAllocationSize(_In_ D3D10DDI_HRESOURCE hResource);

_IRQL_requires_(PASSIVE_LEVEL)
VOID
QcdxTraceInitialization(
    _In_ const VOID   *pInstance,
    _In_z_ const CHAR *pStep,
    _In_ UINT64        detail0,
    _In_ UINT64        detail1,
    _In_ UINT64        detail2,
    _In_ HRESULT       status
    );
