/* Manage D3D12 DDI command pools and recorders over vkd3d allocators. */
#include "qcdx_d3d12.h"
#include <new>
#include <vector>

struct QcdxCommandPool
{
    QcdxDevice             *pDevice;
    ID3D12CommandAllocator *pAllocators[4];
};

struct QcdxCommandRecorder
{
    QcdxCommandPool *pPool;
};

_IRQL_requires_(PASSIVE_LEVEL)
static SIZE_T APIENTRY
QcdxCalcCommandPoolSize(
    _In_ D3D12DDI_HDEVICE                            hDevice,
    _In_ const D3D12DDIARG_CREATE_COMMAND_POOL_0040 *pArgs
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pArgs);
    return sizeof(QcdxCommandPool);
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxCreateCommandPool(
    _In_ D3D12DDI_HDEVICE                            hDevice,
    _In_ const D3D12DDIARG_CREATE_COMMAND_POOL_0040 *pArgs,
    _In_ D3D12DDI_HCOMMANDPOOL_0040                  hPool
    )
{
    QcdxCommandPool *pPool;

    if (!hDevice.pDrvPrivate ||
        !pArgs ||
        !hPool.pDrvPrivate ||
        pArgs->PoolFlags != D3D12DDI_COMMAND_POOL_FLAG_NONE) {
        return E_INVALIDARG;
    }

    pPool = new (hPool.pDrvPrivate) QcdxCommandPool{};
    pPool->pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    return S_OK;
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxDestroyCommandPool(
    _In_ D3D12DDI_HDEVICE           hDevice,
    _In_ D3D12DDI_HCOMMANDPOOL_0040 hPool
    )
{
    QcdxCommandPool *pPool = static_cast<QcdxCommandPool *>(hPool.pDrvPrivate);

    UNREFERENCED_PARAMETER(hDevice);
    for (ID3D12CommandAllocator *pAllocator : pPool->pAllocators) {
        if (pAllocator) {
            pAllocator->Release();
        }
    }

    pPool->~QcdxCommandPool();
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxResetCommandPool(
    _In_ D3D12DDI_HDEVICE           hDevice,
    _In_ D3D12DDI_HCOMMANDPOOL_0040 hPool
    )
{
    QcdxDevice      *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    QcdxCommandPool *pPool = static_cast<QcdxCommandPool *>(hPool.pDrvPrivate);
    HRESULT          status;

    for (ID3D12CommandAllocator *pAllocator : pPool->pAllocators) {
        if (!pAllocator) {
            continue;
        }

        status = pAllocator->Reset();
        if (FAILED(status)) {
            pDevice->pCallbacks->pfnSetErrorCb(pDevice->hRuntimeDevice, status);
            return;
        }
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static SIZE_T APIENTRY
QcdxCalcCommandRecorderSize(
    _In_ D3D12DDI_HDEVICE                                hDevice,
    _In_ const D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 *pArgs
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pArgs);
    return sizeof(QcdxCommandRecorder);
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxCreateCommandRecorder(
    _In_ D3D12DDI_HDEVICE                                hDevice,
    _In_ const D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 *pArgs,
    _In_ D3D12DDI_HCOMMANDRECORDER_0040                  hRecorder
    )
{
    if (!hDevice.pDrvPrivate ||
        !pArgs ||
        !hRecorder.pDrvPrivate ||
        pArgs->RecorderFlags != D3D12DDI_COMMAND_RECORDER_FLAG_NONE) {
        return E_INVALIDARG;
    }

    new (hRecorder.pDrvPrivate) QcdxCommandRecorder{};
    return S_OK;
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxDestroyCommandRecorder(
    _In_ D3D12DDI_HDEVICE               hDevice,
    _In_ D3D12DDI_HCOMMANDRECORDER_0040 hRecorder
    )
{
    QcdxCommandRecorder *pRecorder = static_cast<QcdxCommandRecorder *>(hRecorder.pDrvPrivate);

    UNREFERENCED_PARAMETER(hDevice);
    pRecorder->~QcdxCommandRecorder();
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetCommandPool(
    _In_ D3D12DDI_HDEVICE               hDevice,
    _In_ D3D12DDI_HCOMMANDRECORDER_0040 hRecorder,
    _In_ D3D12DDI_HCOMMANDPOOL_0040     hPool
    )
{
    QcdxCommandRecorder *pRecorder = static_cast<QcdxCommandRecorder *>(hRecorder.pDrvPrivate);

    UNREFERENCED_PARAMETER(hDevice);
    pRecorder->pPool = static_cast<QcdxCommandPool *>(hPool.pDrvPrivate);
}

struct QcdxCommandList
{
    QcdxDevice                       *pDevice;
    ID3D12GraphicsCommandList         *pCommands;
    D3D12DDI_HRTCOMMANDLIST            hRuntimeList;
    D3D12_COMMAND_LIST_TYPE            type;
    std::shared_ptr<QcdxPresentSource> pPresentSource;
    QcdxRootSignature                 graphicsRoot;
    QcdxRootSignature                 computeRoot;
};

_IRQL_requires_(PASSIVE_LEVEL)
static SIZE_T APIENTRY
QcdxCalcQueryHeapSize(
    _In_ D3D12DDI_HDEVICE                         hDevice,
    _In_ const D3D12DDIARG_CREATE_QUERY_HEAP_0001 *pArgs
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pArgs);
    return sizeof(QcdxQueryHeap);
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxCreateQueryHeap(
    _In_ D3D12DDI_HDEVICE                         hDevice,
    _In_ const D3D12DDIARG_CREATE_QUERY_HEAP_0001 *pArgs,
    _In_ D3D12DDI_HQUERYHEAP                      hHeap
    )
{
    QcdxDevice           *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    QcdxQueryHeap        *pHeap;
    D3D12_QUERY_HEAP_DESC description = {};
    HRESULT               status;

    if (!pDevice ||
        !pArgs ||
        !hHeap.pDrvPrivate ||
        !pArgs->Count ||
        pArgs->NodeMask > 1) {
        return E_INVALIDARG;
    }

    description.Type = static_cast<D3D12_QUERY_HEAP_TYPE>(pArgs->Type);
    description.Count = pArgs->Count;
    description.NodeMask = pArgs->NodeMask;
    pHeap = new (hHeap.pDrvPrivate) QcdxQueryHeap{};
    status = pDevice->pDevice->CreateQueryHeap(&description, IID_PPV_ARGS(&pHeap->pHeap));
    if (FAILED(status)) {
        QcdxLogFailure(pDevice, "create-query-heap", status);
        pHeap->~QcdxQueryHeap();
        return status;
    }

    return S_OK;
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxDestroyQueryHeap(
    _In_ D3D12DDI_HDEVICE    hDevice,
    _In_ D3D12DDI_HQUERYHEAP hHeap
    )
{
    QcdxQueryHeap *pHeap = static_cast<QcdxQueryHeap *>(hHeap.pDrvPrivate);

    UNREFERENCED_PARAMETER(hDevice);
    pHeap->pHeap->Release();
    pHeap->~QcdxQueryHeap();
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxBeginQuery(
    _In_ D3D12DDI_HCOMMANDLIST hList,
    _In_ D3D12DDI_HQUERYHEAP   hHeap,
    _In_ D3D12DDI_QUERY_TYPE   type,
    _In_ UINT                  index
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    QcdxQueryHeap   *pHeap = static_cast<QcdxQueryHeap *>(hHeap.pDrvPrivate);

    pList->pCommands->BeginQuery(pHeap->pHeap, static_cast<D3D12_QUERY_TYPE>(type), index);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxEndQuery(
    _In_ D3D12DDI_HCOMMANDLIST hList,
    _In_ D3D12DDI_HQUERYHEAP   hHeap,
    _In_ D3D12DDI_QUERY_TYPE   type,
    _In_ UINT                  index
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    QcdxQueryHeap   *pHeap = static_cast<QcdxQueryHeap *>(hHeap.pDrvPrivate);

    pList->pCommands->EndQuery(pHeap->pHeap, static_cast<D3D12_QUERY_TYPE>(type), index);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxResolveQueryData(
    _In_ D3D12DDI_HCOMMANDLIST hList,
    _In_ D3D12DDI_HQUERYHEAP   hHeap,
    _In_ D3D12DDI_QUERY_TYPE   type,
    _In_ UINT                  startIndex,
    _In_ UINT                  count,
    _In_ D3D12DDI_HRESOURCE    hDestination,
    _In_ UINT64                destinationOffset
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    QcdxQueryHeap   *pHeap = static_cast<QcdxQueryHeap *>(hHeap.pDrvPrivate);
    QcdxResource    *pDestination = static_cast<QcdxResource *>(hDestination.pDrvPrivate);

    pList->pCommands->ResolveQueryData(pHeap->pHeap,
                                       static_cast<D3D12_QUERY_TYPE>(type),
                                       startIndex,
                                       count,
                                       pDestination->pResource,
                                       destinationOffset);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetPredication(
    _In_ D3D12DDI_HCOMMANDLIST   hList,
    _In_ D3D12DDI_HRESOURCE      hBuffer,
    _In_ UINT64                  offset,
    _In_ D3D12DDI_PREDICATION_OP operation
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    QcdxResource    *pBuffer = static_cast<QcdxResource *>(hBuffer.pDrvPrivate);

    pList->pCommands->SetPredication(
        pBuffer ? pBuffer->pResource : nullptr, offset, static_cast<D3D12_PREDICATION_OP>(operation));
}

_IRQL_requires_(PASSIVE_LEVEL)
static SIZE_T APIENTRY
QcdxCalcCommandListSize(
    _In_ D3D12DDI_HDEVICE                            hDevice,
    _In_ const D3D12DDIARG_CREATE_COMMAND_LIST_0040 *pArgs
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pArgs);
    return sizeof(QcdxCommandList);
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxCreateCommandList(
    _In_ D3D12DDI_HDEVICE                            hDevice,
    _In_ const D3D12DDIARG_CREATE_COMMAND_LIST_0040 *pArgs,
    _In_ D3D12DDI_HCOMMANDLIST                       hList,
    _In_ D3D12DDI_HRTCOMMANDLIST                     hRuntimeList
    )
{
    QcdxDevice             *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    QcdxCommandList        *pList;
    ID3D12Device4          *pDevice4 = nullptr;
    D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    D3D12DDI_HRTTABLE       hCommandTable = {};
    HRESULT                 status;

    if (pDevice &&
        pDevice->pAdapter) {
        hCommandTable = pDevice->pAdapter->hCommandTable;
    }
    if (!pDevice ||
        !pArgs ||
        !hList.pDrvPrivate ||
        !pDevice->pCallbacks->pfnSetCommandListDDITableCb ||
        !hCommandTable.handle) {
        return E_INVALIDARG;
    }

    if (pArgs->Type == D3D12DDI_COMMAND_LIST_TYPE_BUNDLE) {
        type = D3D12_COMMAND_LIST_TYPE_BUNDLE;
    }
    else if (pArgs->QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_3D) {
        type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    }
    else if (pArgs->QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE) {
        type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    }
    else if (pArgs->QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_COPY) {
        type = D3D12_COMMAND_LIST_TYPE_COPY;
    }

    status = pDevice->pDevice->QueryInterface(IID_PPV_ARGS(&pDevice4));
    if (FAILED(status)) {
        return status;
    }

    pList = new (hList.pDrvPrivate) QcdxCommandList{};
    pList->pDevice = pDevice;
    pList->hRuntimeList = hRuntimeList;
    pList->type = type;
    status = pDevice4->CreateCommandList1(pArgs->NodeMask, type, D3D12_COMMAND_LIST_FLAG_NONE,
                                          IID_PPV_ARGS(&pList->pCommands));
    pDevice4->Release();
    if (FAILED(status)) {
        pList->~QcdxCommandList();
        return status;
    }

    pDevice->pCallbacks->pfnSetCommandListDDITableCb(hRuntimeList, hCommandTable);
    return S_OK;
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxDestroyCommandList(
    _In_ D3D12DDI_HDEVICE      hDevice,
    _In_ D3D12DDI_HCOMMANDLIST hList
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    UNREFERENCED_PARAMETER(hDevice);
    pList->pCommands->Release();
    pList->~QcdxCommandList();
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID
QcdxSetCommandError(
    _In_ QcdxCommandList *pList,
    _In_ HRESULT          status
    )
{
    QcdxLogFailure(pList, "command-list-record", status);
    pList->pDevice->pCallbacks->pfnSetCommandListErrorCb(pList->hRuntimeList, status);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxCloseCommandList(
    _In_ D3D12DDI_HCOMMANDLIST hList
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    HRESULT          status;

    status = pList->pCommands->Close();
    if (FAILED(status)) {
        QcdxSetCommandError(pList, status);
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxResetCommandList(
    _In_ D3D12DDI_HCOMMANDLIST                    hList,
    _In_ const D3D12DDIARG_RESETCOMMANDLIST_0040 *pArgs
    )
{
    QcdxCommandList         *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    QcdxCommandRecorder     *pRecorder;
    QcdxCommandPool         *pPool;
    ID3D12CommandAllocator **ppAllocator;
    HRESULT                  status;

    if (!pArgs ||
        !pArgs->hDrvCommandRecorder.pDrvPrivate) {
        QcdxSetCommandError(pList, E_INVALIDARG);
        return;
    }

    pRecorder = static_cast<QcdxCommandRecorder *>(pArgs->hDrvCommandRecorder.pDrvPrivate);
    pPool = pRecorder->pPool;
    if (!pPool ||
        pPool->pDevice != pList->pDevice) {
        QcdxSetCommandError(pList, E_INVALIDARG);
        return;
    }

    ppAllocator = &pPool->pAllocators[pList->type];
    if (!*ppAllocator) {
        status = pList->pDevice->pDevice->CreateCommandAllocator(pList->type, IID_PPV_ARGS(ppAllocator));
        if (FAILED(status)) {
            QcdxSetCommandError(pList, status);
            return;
        }
    }

    pList->graphicsRoot = {};
    pList->computeRoot = {};
    pList->pPresentSource.reset();
    status = pList->pCommands->Reset(*ppAllocator, nullptr);
    if (FAILED(status)) {
        QcdxSetCommandError(pList, status);
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxDrawInstanced(
    _In_ D3D12DDI_HCOMMANDLIST hList,
    _In_ UINT                  vertexCount,
    _In_ UINT                  instanceCount,
    _In_ UINT                  firstVertex,
    _In_ UINT                  firstInstance
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    pList->pCommands->DrawInstanced(vertexCount, instanceCount, firstVertex, firstInstance);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxDrawIndexedInstanced(
    _In_ D3D12DDI_HCOMMANDLIST hList,
    _In_ UINT                  indexCount,
    _In_ UINT                  instanceCount,
    _In_ UINT                  firstIndex,
    _In_ INT                   baseVertex,
    _In_ UINT                  firstInstance
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    pList->pCommands->DrawIndexedInstanced(indexCount, instanceCount, firstIndex, baseVertex, firstInstance);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxDispatch(
    _In_ D3D12DDI_HCOMMANDLIST hList,
    _In_ UINT                  groupCountX,
    _In_ UINT                  groupCountY,
    _In_ UINT                  groupCountZ
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    pList->pCommands->Dispatch(groupCountX, groupCountY, groupCountZ);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetTopology(
    _In_ D3D12DDI_HCOMMANDLIST       hList,
    _In_ D3D12DDI_PRIMITIVE_TOPOLOGY topology
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    if (static_cast<D3D_PRIMITIVE_TOPOLOGY>(topology) == D3D_PRIMITIVE_TOPOLOGY_UNDEFINED) {
        return;
    }

    pList->pCommands->IASetPrimitiveTopology(static_cast<D3D_PRIMITIVE_TOPOLOGY>(topology));
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetViewports(
    _In_ D3D12DDI_HCOMMANDLIST                 hList,
    _In_ UINT                                  count,
    _In_reads_(count) const D3D12DDI_VIEWPORT *pViewports
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    D3D12_VIEWPORT   viewports[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT             index;

    if (count > ARRAYSIZE(viewports) ||
        (count && !pViewports)) {
        QcdxSetCommandError(pList, E_INVALIDARG);
        return;
    }

    for (index = 0; index < count; ++index) {
        viewports[index] = {pViewports[index].TopLeftX, pViewports[index].TopLeftY,
                            pViewports[index].Width,    pViewports[index].Height,
                            pViewports[index].MinDepth, pViewports[index].MaxDepth};
    }

    pList->pCommands->RSSetViewports(count, viewports);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetScissorRects(
    _In_ D3D12DDI_HCOMMANDLIST             hList,
    _In_ UINT                              count,
    _In_reads_(count) const D3D12DDI_RECT *pRects
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    D3D12_RECT       rects[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT             index;

    if (count > ARRAYSIZE(rects) ||
        (count && !pRects)) {
        QcdxSetCommandError(pList, E_INVALIDARG);
        return;
    }

    for (index = 0; index < count; ++index) {
        rects[index] = {pRects[index].left, pRects[index].top, pRects[index].right, pRects[index].bottom};
    }

    pList->pCommands->RSSetScissorRects(count, rects);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetBlendFactor(
    _In_ D3D12DDI_HCOMMANDLIST hList,
    _In_reads_(4) const FLOAT *pFactor
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    pList->pCommands->OMSetBlendFactor(pFactor);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetStencilRef(
    _In_ D3D12DDI_HCOMMANDLIST hList,
    _In_ UINT                  stencilRef
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    pList->pCommands->OMSetStencilRef(stencilRef);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxCopyBufferRegion(
    _In_ D3D12DDI_HCOMMANDLIST        hList,
    _In_ D3D12DDIARG_BUFFER_PLACEMENT destination,
    _In_ D3D12DDIARG_BUFFER_PLACEMENT source,
    _In_ UINT64                       bytes
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    QcdxResource    *pDestination =
        static_cast<QcdxResource *>(destination.BaseAddress.UMD.hResource.pDrvPrivate);
    QcdxResource *pSource = static_cast<QcdxResource *>(source.BaseAddress.UMD.hResource.pDrvPrivate);

    if (!pDestination ||
        !pSource) {
        QcdxSetCommandError(pList, E_INVALIDARG);
        return;
    }

    pList->pCommands->CopyBufferRegion(pDestination->pResource, destination.BaseAddress.UMD.Offset,
                                       pSource->pResource, source.BaseAddress.UMD.Offset, bytes);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxCopyResource(
    _In_ D3D12DDI_HCOMMANDLIST hList,
    _In_ D3D12DDI_HRESOURCE    hDestination,
    _In_ D3D12DDI_HRESOURCE    hSource
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    QcdxResource    *pDestination = static_cast<QcdxResource *>(hDestination.pDrvPrivate);
    QcdxResource    *pSource = static_cast<QcdxResource *>(hSource.pDrvPrivate);

    if (!pDestination ||
        !pSource) {
        QcdxSetCommandError(pList, E_INVALIDARG);
        return;
    }

    pList->pCommands->CopyResource(pDestination->pResource, pSource->pResource);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxResourceBarriers(
    _In_ D3D12DDI_HCOMMANDLIST                                 hList,
    _In_ UINT                                                  count,
    _In_reads_(count) const D3D12DDIARG_RESOURCE_BARRIER_0022 *pBarriers
    )
{
    QcdxCommandList                    *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    D3D12_RESOURCE_BARRIER              stackBarriers[32];
    std::vector<D3D12_RESOURCE_BARRIER> heapBarriers;
    D3D12_RESOURCE_BARRIER             *pOutBarriers = stackBarriers;
    QcdxResource                       *pResource;
    UINT                                index;

    if (!count) {
        return;
    }
    if (!pBarriers) {
        QcdxSetCommandError(pList, E_INVALIDARG);
        return;
    }

    if (count > ARRAYSIZE(stackBarriers)) {
        try {
            heapBarriers.resize(count);
        }
        catch (const std::bad_alloc &) {
            QcdxSetCommandError(pList, E_OUTOFMEMORY);
            return;
        }
        pOutBarriers = heapBarriers.data();
    }

    for (index = 0; index < count; ++index) {
        D3D12_RESOURCE_BARRIER &barrier = pOutBarriers[index];

        barrier = {};
        barrier.Flags = static_cast<D3D12_RESOURCE_BARRIER_FLAGS>(
            pBarriers[index].Flags &
            (D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY | D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY));
        switch (pBarriers[index].Type) {
        case D3D12DDI_RESOURCE_BARRIER_TYPE_TRANSITION:
            pResource = static_cast<QcdxResource *>(pBarriers[index].Transition.hResource.pDrvPrivate);
            if (!pResource) {
                QcdxSetCommandError(pList, E_INVALIDARG);
                return;
            }

            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = pResource->pResource;
            barrier.Transition.Subresource = pBarriers[index].Transition.Subresource;
            barrier.Transition.StateBefore =
                static_cast<D3D12_RESOURCE_STATES>(pBarriers[index].Transition.StateBefore);
            barrier.Transition.StateAfter =
                static_cast<D3D12_RESOURCE_STATES>(pBarriers[index].Transition.StateAfter);
            break;
        case D3D12DDI_RESOURCE_BARRIER_TYPE_UAV:
            pResource = static_cast<QcdxResource *>(pBarriers[index].UAV.hResource.pDrvPrivate);
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            barrier.UAV.pResource = pResource ? pResource->pResource : nullptr;
            break;
        case D3D12DDI_RESOURCE_BARRIER_TYPE_0022_RANGED:
            /* A whole-heap barrier covers the DDI's aliasing range conservatively. */
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
            break;
        default:
            QcdxSetCommandError(pList, E_INVALIDARG);
            return;
        }
    }

    pList->pCommands->ResourceBarrier(count, pOutBarriers);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxClearRenderTarget(
    _In_ D3D12DDI_HCOMMANDLIST             hList,
    _In_ D3D12DDI_CPU_DESCRIPTOR_HANDLE    descriptor,
    _In_reads_(4) const FLOAT             *pColor,
    _In_ UINT                              count,
    _In_reads_(count) const D3D12DDI_RECT *pRects
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    pList->pCommands->ClearRenderTargetView({descriptor.ptr}, pColor, count, pRects);
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT
QcdxTextureCopyLocation(
    _In_ const D3D12DDIARG_BUFFER_PLACEMENT *pPlacement,
    _In_ D3D12DDIARG_PLACED_RESOURCE         layout,
    _Out_ D3D12_TEXTURE_COPY_LOCATION       *pLocation
    )
{
    QcdxResource                                          *pResource;
    const D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT *pPhysical;
    const D3D12DDIARG_VIRTUAL_SUBRESOURCE_PITCHED_LAYOUT  *pVirtual;
    UINT                                                   blockSize;

    if (!pPlacement ||
        !pPlacement->BaseAddress.UMD.hResource.pDrvPrivate) {
        return E_INVALIDARG;
    }

    pResource = static_cast<QcdxResource *>(pPlacement->BaseAddress.UMD.hResource.pDrvPrivate);
    *pLocation = {};
    pLocation->pResource = pResource->pResource;
    if (layout.Layout == D3D12DDI_RL_SELECT_SUBRESOURCE) {
        if (pPlacement->BaseAddress.UMD.Offset > MAXUINT32) {
            return E_INVALIDARG;
        }

        pLocation->Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        pLocation->SubresourceIndex = static_cast<UINT>(pPlacement->BaseAddress.UMD.Offset);
        return S_OK;
    }
    if (!layout.pLayout) {
        return E_INVALIDARG;
    }

    pLocation->Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    pLocation->PlacedFootprint.Offset = pPlacement->BaseAddress.UMD.Offset;
    switch (layout.Layout) {
    case D3D12DDI_RL_PLACED_VIRTUAL_SUBRESOURCE_PITCHED:
        pVirtual = static_cast<const D3D12DDIARG_VIRTUAL_SUBRESOURCE_PITCHED_LAYOUT *>(layout.pLayout);
        pLocation->PlacedFootprint.Footprint = {pVirtual->Format, pVirtual->VirtualWidth,
                                                pVirtual->VirtualHeight, pVirtual->VirtualDepth,
                                                pVirtual->Pitch};
        return S_OK;
    case D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED:
        pPhysical = static_cast<const D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT *>(layout.pLayout);
        blockSize = 1;
        if ((pPhysical->Format >= DXGI_FORMAT_BC1_TYPELESS && pPhysical->Format <= DXGI_FORMAT_BC5_SNORM) ||
            (pPhysical->Format >= DXGI_FORMAT_BC6H_TYPELESS &&
             pPhysical->Format <= DXGI_FORMAT_BC7_UNORM_SRGB)) {
            blockSize = 4;
        }
        if (pPhysical->PhysicalWidth > MAXUINT32 / blockSize ||
            pPhysical->PhysicalHeight > MAXUINT32 / blockSize) {
            return E_INVALIDARG;
        }

        pLocation->PlacedFootprint.Footprint = {pPhysical->Format, pPhysical->PhysicalWidth * blockSize,
                                                pPhysical->PhysicalHeight * blockSize,
                                                pPhysical->PhysicalDepth, pPhysical->Pitch};
        return S_OK;
    default:
        return E_INVALIDARG;
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxCopyTextureRegion(
    _In_ D3D12DDI_HCOMMANDLIST               hList,
    _In_ const D3D12DDIARG_BUFFER_PLACEMENT *pDestination,
    _In_ D3D12DDIARG_PLACED_RESOURCE         destinationLayout,
    _In_ UINT                                destinationX,
    _In_ UINT                                destinationY,
    _In_ UINT                                destinationZ,
    _In_ const D3D12DDIARG_BUFFER_PLACEMENT *pSource,
    _In_ D3D12DDIARG_PLACED_RESOURCE         sourceLayout,
    _In_opt_ const D3D12DDI_BOX             *pBox
    )
{
    QcdxCommandList            *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    D3D12_TEXTURE_COPY_LOCATION destination = {};
    D3D12_TEXTURE_COPY_LOCATION source = {};
    D3D12_BOX                   box = {};
    const D3D12_BOX            *pSourceBox = nullptr;
    HRESULT                     status;

    status = QcdxTextureCopyLocation(pDestination, destinationLayout, &destination);
    if (FAILED(status)) {
        QcdxSetCommandError(pList, status);
        return;
    }

    status = QcdxTextureCopyLocation(pSource, sourceLayout, &source);
    if (FAILED(status)) {
        QcdxSetCommandError(pList, status);
        return;
    }

    if (pBox) {
        box = {static_cast<UINT>(pBox->Left),   static_cast<UINT>(pBox->Top),
               static_cast<UINT>(pBox->Front),  static_cast<UINT>(pBox->Right),
               static_cast<UINT>(pBox->Bottom), static_cast<UINT>(pBox->Back)};
        pSourceBox = &box;
    }

    pList->pCommands->CopyTextureRegion(&destination, destinationX, destinationY, destinationZ, &source,
                                        pSourceBox);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID
QcdxCopyRootSignature(
    _Out_ QcdxRootSignature          *pDestination,
    _In_opt_ const QcdxRootSignature *pSource
    )
{
    if (!pSource) {
        pDestination->pSignature = nullptr;
        pDestination->parameterCount = 0;
        return;
    }

    pDestination->pSignature = pSource->pSignature;
    pDestination->parameterCount = pSource->parameterCount;
    if (pSource->parameterCount) {
        std::memcpy(pDestination->parameters, pSource->parameters,
                    SIZE_T(pSource->parameterCount) * sizeof(pSource->parameters[0]));
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetGraphicsRootSignature(
    _In_ D3D12DDI_HCOMMANDLIST   hList,
    _In_ D3D12DDI_HROOTSIGNATURE hSignature
    )
{
    QcdxCommandList   *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    QcdxRootSignature *pSignature = static_cast<QcdxRootSignature *>(hSignature.pDrvPrivate);

    QcdxCopyRootSignature(&pList->graphicsRoot, pSignature);
    pList->pCommands->SetGraphicsRootSignature(pSignature ? pSignature->pSignature : nullptr);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetComputeRootSignature(
    _In_ D3D12DDI_HCOMMANDLIST   hList,
    _In_ D3D12DDI_HROOTSIGNATURE hSignature
    )
{
    QcdxCommandList   *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    QcdxRootSignature *pSignature = static_cast<QcdxRootSignature *>(hSignature.pDrvPrivate);

    QcdxCopyRootSignature(&pList->computeRoot, pSignature);
    pList->pCommands->SetComputeRootSignature(pSignature ? pSignature->pSignature : nullptr);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetPipeline(
    _In_ D3D12DDI_HCOMMANDLIST   hList,
    _In_ D3D12DDI_HPIPELINESTATE hPipeline
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    QcdxPipeline    *pPipeline = static_cast<QcdxPipeline *>(hPipeline.pDrvPrivate);

    if (!pPipeline) {
        QcdxSetCommandError(pList, E_INVALIDARG);
        return;
    }

    pList->pCommands->SetPipelineState(pPipeline->pState);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetVertexBuffers(
    _In_ D3D12DDI_HCOMMANDLIST                               hList,
    _In_ UINT                                                firstSlot,
    _In_ UINT                                                count,
    _In_reads_opt_(count) const D3D12DDI_VERTEX_BUFFER_VIEW *pViews
    )
{
    QcdxCommandList         *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    D3D12_VERTEX_BUFFER_VIEW views[D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
    UINT                     index;

    if (firstSlot > ARRAYSIZE(views) ||
        count > ARRAYSIZE(views) - firstSlot) {
        QcdxSetCommandError(pList, E_INVALIDARG);
        return;
    }

    if (pViews) {
        for (index = 0; index < count; ++index) {
            views[index] = {pViews[index].BufferLocation, pViews[index].SizeInBytes,
                            pViews[index].StrideInBytes};
        }
    }

    pList->pCommands->IASetVertexBuffers(firstSlot, count, views);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetRenderTargets(
    _In_ D3D12DDI_HCOMMANDLIST                                               hList,
    _In_ UINT                                                                count,
    _In_reads_(contiguous ? 1 : count) const D3D12DDI_CPU_DESCRIPTOR_HANDLE *pTargets,
    _In_ BOOL                                                                contiguous,
    _In_opt_ const D3D12DDI_CPU_DESCRIPTOR_HANDLE                           *pDepth
    )
{
    QcdxCommandList            *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    D3D12_CPU_DESCRIPTOR_HANDLE targets[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    D3D12_CPU_DESCRIPTOR_HANDLE depth = {};
    UINT                        handles;
    UINT                        index;

    if (count > ARRAYSIZE(targets) ||
        (count && !pTargets)) {
        QcdxSetCommandError(pList, E_INVALIDARG);
        return;
    }

    handles = contiguous && count ? 1 : count;
    for (index = 0; index < handles; ++index) {
        targets[index].ptr = pTargets[index].ptr;
    }
    if (pDepth) {
        depth.ptr = pDepth->ptr;
    }

    pList->pCommands->OMSetRenderTargets(count, targets, contiguous, pDepth ? &depth : nullptr);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetIndexBuffer(
    _In_ D3D12DDI_HCOMMANDLIST                 hList,
    _In_opt_ const D3D12DDI_INDEX_BUFFER_VIEW *pView
    )
{
    QcdxCommandList        *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    D3D12_INDEX_BUFFER_VIEW view = {};

    if (pView) {
        view = {pView->BufferLocation, pView->SizeInBytes, pView->Format};
    }

    pList->pCommands->IASetIndexBuffer(pView ? &view : nullptr);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetGraphicsRootConstantBufferView(
    _In_ D3D12DDI_HCOMMANDLIST        hList,
    _In_ UINT                         parameterIndex,
    _In_ D3D12DDI_GPU_VIRTUAL_ADDRESS address
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    pList->pCommands->SetGraphicsRootConstantBufferView(parameterIndex, address);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetGraphicsRootShaderResourceView(
    _In_ D3D12DDI_HCOMMANDLIST        hList,
    _In_ UINT                         parameterIndex,
    _In_ D3D12DDI_GPU_VIRTUAL_ADDRESS address
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    pList->pCommands->SetGraphicsRootShaderResourceView(parameterIndex, address);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetGraphicsRootUnorderedAccessView(
    _In_ D3D12DDI_HCOMMANDLIST        hList,
    _In_ UINT                         parameterIndex,
    _In_ D3D12DDI_GPU_VIRTUAL_ADDRESS address
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    pList->pCommands->SetGraphicsRootUnorderedAccessView(parameterIndex, address);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetGraphicsRoot32BitConstants(
    _In_ D3D12DDI_HCOMMANDLIST                           hList,
    _In_ UINT                                            parameterIndex,
    _In_ UINT                                            count,
    _In_reads_bytes_(count * sizeof(UINT32)) const VOID *pValues,
    _In_ UINT                                            offset
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    pList->pCommands->SetGraphicsRoot32BitConstants(parameterIndex, count, pValues, offset);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetGraphicsRoot32BitConstant(
    _In_ D3D12DDI_HCOMMANDLIST hList,
    _In_ UINT                  parameterIndex,
    _In_ UINT                  value,
    _In_ UINT                  offset
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    pList->pCommands->SetGraphicsRoot32BitConstant(parameterIndex, value, offset);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetComputeRootConstantBufferView(
    _In_ D3D12DDI_HCOMMANDLIST        hList,
    _In_ UINT                         parameterIndex,
    _In_ D3D12DDI_GPU_VIRTUAL_ADDRESS address
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    pList->pCommands->SetComputeRootConstantBufferView(parameterIndex, address);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetComputeRootShaderResourceView(
    _In_ D3D12DDI_HCOMMANDLIST        hList,
    _In_ UINT                         parameterIndex,
    _In_ D3D12DDI_GPU_VIRTUAL_ADDRESS address
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    pList->pCommands->SetComputeRootShaderResourceView(parameterIndex, address);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetComputeRootUnorderedAccessView(
    _In_ D3D12DDI_HCOMMANDLIST        hList,
    _In_ UINT                         parameterIndex,
    _In_ D3D12DDI_GPU_VIRTUAL_ADDRESS address
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    pList->pCommands->SetComputeRootUnorderedAccessView(parameterIndex, address);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetComputeRoot32BitConstants(
    _In_ D3D12DDI_HCOMMANDLIST                           hList,
    _In_ UINT                                            parameterIndex,
    _In_ UINT                                            count,
    _In_reads_bytes_(count * sizeof(UINT32)) const VOID *pValues,
    _In_ UINT                                            offset
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    pList->pCommands->SetComputeRoot32BitConstants(parameterIndex, count, pValues, offset);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetComputeRoot32BitConstant(
    _In_ D3D12DDI_HCOMMANDLIST hList,
    _In_ UINT                  parameterIndex,
    _In_ UINT                  value,
    _In_ UINT                  offset
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    pList->pCommands->SetComputeRoot32BitConstant(parameterIndex, value, offset);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetDescriptorHeaps(
    _In_ D3D12DDI_HCOMMANDLIST                  hList,
    _In_ UINT                                   count,
    _In_reads_(count) D3D12DDI_HDESCRIPTORHEAP *pHeaps
    )
{
    QcdxCommandList      *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    ID3D12DescriptorHeap *pNativeHeaps[2] = {};
    QcdxDescriptorHeap   *pHeap;
    UINT                  index;

    if (count > ARRAYSIZE(pNativeHeaps) ||
        (count && !pHeaps)) {
        QcdxSetCommandError(pList, E_INVALIDARG);
        return;
    }

    for (index = 0; index < count; ++index) {
        pHeap = static_cast<QcdxDescriptorHeap *>(pHeaps[index].pDrvPrivate);
        if (!pHeap) {
            QcdxSetCommandError(pList, E_INVALIDARG);
            return;
        }

        pNativeHeaps[index] = pHeap->pHeap;
    }

    pList->pCommands->SetDescriptorHeaps(count, pNativeHeaps);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetGraphicsRootDescriptorTable(
    _In_ D3D12DDI_HCOMMANDLIST          hList,
    _In_ UINT                           parameterIndex,
    _In_ D3D12DDI_GPU_DESCRIPTOR_HANDLE descriptor
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    pList->pCommands->SetGraphicsRootDescriptorTable(parameterIndex, {descriptor.ptr});
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetComputeRootDescriptorTable(
    _In_ D3D12DDI_HCOMMANDLIST          hList,
    _In_ UINT                           parameterIndex,
    _In_ D3D12DDI_GPU_DESCRIPTOR_HANDLE descriptor
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    pList->pCommands->SetComputeRootDescriptorTable(parameterIndex, {descriptor.ptr});
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxClearDepthStencil(
    _In_ D3D12DDI_HCOMMANDLIST            hList,
    _In_ D3D12DDI_CPU_DESCRIPTOR_HANDLE   descriptor,
    _In_ UINT                             flags,
    _In_ FLOAT                            depth,
    _In_ UINT8                            stencil,
    _In_ UINT                             count,
    _In_reads_(count) const D3D12DDI_RECT *pRects
    )
{
    QcdxCommandList             *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    D3D12_CPU_DESCRIPTOR_HANDLE handle = {descriptor.ptr};

    pList->pCommands->ClearDepthStencilView(handle, static_cast<D3D12_CLEAR_FLAGS>(flags), depth,
                                           stencil, count, reinterpret_cast<const D3D12_RECT *>(pRects));
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxDiscardResource(
    _In_ D3D12DDI_HCOMMANDLIST                       hList,
    _In_ D3D12DDI_HRESOURCE                          hResource,
    _In_opt_ const D3D12DDIARG_DISCARD_RESOURCE_0003 *pArgs
    )
{
    QcdxCommandList    *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    QcdxResource       *pResource = static_cast<QcdxResource *>(hResource.pDrvPrivate);
    D3D12_DISCARD_REGION region = {};

    if (pArgs) {
        region.NumRects = pArgs->NumRects;
        region.pRects = reinterpret_cast<const D3D12_RECT *>(pArgs->pRects);
        region.FirstSubresource = pArgs->FirstSubresource;
        region.NumSubresources = pArgs->NumSubresources;
    }

    pList->pCommands->DiscardResource(pResource->pResource, pArgs ? &region : nullptr);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxResolveSubresource(
    _In_ D3D12DDI_HCOMMANDLIST hList,
    _In_ D3D12DDI_HRESOURCE    hDestination,
    _In_ UINT                  destinationSubresource,
    _In_ D3D12DDI_HRESOURCE    hSource,
    _In_ UINT                  sourceSubresource,
    _In_ DXGI_FORMAT           format
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    QcdxResource    *pDestination = static_cast<QcdxResource *>(hDestination.pDrvPrivate);
    QcdxResource    *pSource = static_cast<QcdxResource *>(hSource.pDrvPrivate);

    pList->pCommands->ResolveSubresource(pDestination->pResource, destinationSubresource,
                                        pSource->pResource, sourceSubresource, format);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxExecuteBundle(
    _In_ D3D12DDI_HCOMMANDLIST hList,
    _In_ D3D12DDI_HCOMMANDLIST hBundle
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    QcdxCommandList *pBundle = static_cast<QcdxCommandList *>(hBundle.pDrvPrivate);

    pList->pCommands->ExecuteBundle(pBundle->pCommands);
}

_IRQL_requires_(PASSIVE_LEVEL)
static SIZE_T APIENTRY
QcdxCalcCommandSignatureSize(
    _In_ D3D12DDI_HDEVICE                                hDevice,
    _In_ const D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001 *pArgs
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pArgs);
    return sizeof(QcdxCommandSignature);
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxCreateCommandSignature(
    _In_ D3D12DDI_HDEVICE                                hDevice,
    _In_ const D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001 *pArgs,
    _In_ D3D12DDI_HCOMMANDSIGNATURE                      hSignature
    )
{
    QcdxDevice                               *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    QcdxCommandSignature                     *pSignature;
    QcdxRootSignature                        *pRoot;
    std::vector<D3D12_INDIRECT_ARGUMENT_DESC> arguments;
    D3D12_COMMAND_SIGNATURE_DESC              description = {};
    const D3D12DDI_INDIRECT_ARGUMENT_DESC    *pArgument;
    UINT                                      index;
    HRESULT                                   status;

    if (!pDevice ||
        !pArgs ||
        !hSignature.pDrvPrivate ||
        !pArgs->ByteStride ||
        !pArgs->NumArgumentDescs ||
        !pArgs->pArgumentDescs) {
        return E_INVALIDARG;
    }

    try {
        arguments.resize(pArgs->NumArgumentDescs);
    }
    catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
    }

    for (index = 0; index < pArgs->NumArgumentDescs; ++index) {
        pArgument = &pArgs->pArgumentDescs[index];
        arguments[index].Type = static_cast<D3D12_INDIRECT_ARGUMENT_TYPE>(pArgument->Type);
        switch (pArgument->Type) {
        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW:
        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:
        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH:
        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW:
            break;
        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
            arguments[index].VertexBuffer.Slot = pArgument->VertexBuffer.Slot;
            break;
        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_CONSTANT:
            arguments[index].Constant.RootParameterIndex = pArgument->Constant.RootParameterIndex;
            arguments[index].Constant.DestOffsetIn32BitValues = pArgument->Constant.DestOffsetIn32BitValues;
            arguments[index].Constant.Num32BitValuesToSet = pArgument->Constant.Num32BitValuesToSet;
            break;
        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
            arguments[index].ConstantBufferView.RootParameterIndex =
                pArgument->ConstantBufferView.RootParameterIndex;
            break;
        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
            arguments[index].ShaderResourceView.RootParameterIndex =
                pArgument->ShaderResourceView.RootParameterIndex;
            break;
        case D3D12DDI_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW:
            arguments[index].UnorderedAccessView.RootParameterIndex =
                pArgument->UnorderedAccessView.RootParameterIndex;
            break;
        default:
            return E_INVALIDARG;
        }
    }

    description.ByteStride = pArgs->ByteStride;
    description.NumArgumentDescs = pArgs->NumArgumentDescs;
    description.pArgumentDescs = arguments.data();
    description.NodeMask = pArgs->NodeMask;
    pRoot = static_cast<QcdxRootSignature *>(pArgs->hRootSignature.pDrvPrivate);
    pSignature = new (hSignature.pDrvPrivate) QcdxCommandSignature{};
    status = pDevice->pDevice->CreateCommandSignature(
        &description, pRoot ? pRoot->pSignature : nullptr, IID_PPV_ARGS(&pSignature->pSignature));
    if (FAILED(status)) {
        QcdxLogFailure(pDevice, "command-signature-create", status);
        pSignature->~QcdxCommandSignature();
        return status;
    }

    return S_OK;
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxDestroyCommandSignature(
    _In_ D3D12DDI_HDEVICE           hDevice,
    _In_ D3D12DDI_HCOMMANDSIGNATURE hSignature
    )
{
    QcdxCommandSignature *pSignature = static_cast<QcdxCommandSignature *>(hSignature.pDrvPrivate);

    UNREFERENCED_PARAMETER(hDevice);
    pSignature->pSignature->Release();
    pSignature->~QcdxCommandSignature();
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxExecuteIndirect(
    _In_ D3D12DDI_HCOMMANDLIST        hList,
    _In_ D3D12DDI_HCOMMANDSIGNATURE   hSignature,
    _In_ UINT                         maximumCount,
    _In_ D3D12DDIARG_BUFFER_PLACEMENT arguments,
    _In_ D3D12DDIARG_BUFFER_PLACEMENT count
    )
{
    QcdxCommandList      *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    QcdxCommandSignature *pSignature = static_cast<QcdxCommandSignature *>(hSignature.pDrvPrivate);
    QcdxResource *pArguments = static_cast<QcdxResource *>(arguments.BaseAddress.UMD.hResource.pDrvPrivate);
    QcdxResource *pCount = static_cast<QcdxResource *>(count.BaseAddress.UMD.hResource.pDrvPrivate);

    if (!pSignature ||
        !pArguments) {
        QcdxSetCommandError(pList, E_INVALIDARG);
        return;
    }

    pList->pCommands->ExecuteIndirect(pSignature->pSignature,
                                      maximumCount,
                                      pArguments->pResource,
                                      arguments.BaseAddress.UMD.Offset,
                                      pCount ? pCount->pResource : nullptr,
                                      pCount ? count.BaseAddress.UMD.Offset : 0);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxClearUnorderedAccessUint(
    _In_ D3D12DDI_HCOMMANDLIST            hList,
    _In_ D3D12DDI_GPU_DESCRIPTOR_HANDLE   gpuDescriptor,
    _In_ D3D12DDI_CPU_DESCRIPTOR_HANDLE   cpuDescriptor,
    _In_ D3D12DDI_HRESOURCE               hResource,
    _In_reads_(4) const UINT              *pValues,
    _In_ UINT                             count,
    _In_reads_(count) const D3D12DDI_RECT *pRects
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    QcdxResource    *pResource = static_cast<QcdxResource *>(hResource.pDrvPrivate);

    pList->pCommands->ClearUnorderedAccessViewUint({gpuDescriptor.ptr},
                                                   {cpuDescriptor.ptr},
                                                   pResource->pResource,
                                                   pValues,
                                                   count,
                                                   reinterpret_cast<const D3D12_RECT *>(pRects));
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxClearUnorderedAccessFloat(
    _In_ D3D12DDI_HCOMMANDLIST            hList,
    _In_ D3D12DDI_GPU_DESCRIPTOR_HANDLE   gpuDescriptor,
    _In_ D3D12DDI_CPU_DESCRIPTOR_HANDLE   cpuDescriptor,
    _In_ D3D12DDI_HRESOURCE               hResource,
    _In_reads_(4) const FLOAT             *pValues,
    _In_ UINT                             count,
    _In_reads_(count) const D3D12DDI_RECT *pRects
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    QcdxResource    *pResource = static_cast<QcdxResource *>(hResource.pDrvPrivate);

    pList->pCommands->ClearUnorderedAccessViewFloat({gpuDescriptor.ptr},
                                                    {cpuDescriptor.ptr},
                                                    pResource->pResource,
                                                    pValues,
                                                    count,
                                                    reinterpret_cast<const D3D12_RECT *>(pRects));
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetStreamOutputTargets(
    _In_ D3D12DDI_HCOMMANDLIST                                     hList,
    _In_ UINT                                                      startSlot,
    _In_ UINT                                                      count,
    _In_reads_opt_(count) const D3D12DDI_STREAM_OUTPUT_BUFFER_VIEW *pViews
    )
{
    QcdxCommandList                *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    D3D12_STREAM_OUTPUT_BUFFER_VIEW views[D3D12_SO_BUFFER_SLOT_COUNT] = {};
    UINT                            index;

    if (startSlot > ARRAYSIZE(views) ||
        count > ARRAYSIZE(views) - startSlot) {
        QcdxSetCommandError(pList, E_INVALIDARG);
        return;
    }

    if (pViews) {
        for (index = 0; index < count; ++index) {
            views[index].BufferLocation = pViews[index].BufferLocation;
            views[index].SizeInBytes = pViews[index].SizeInBytes;
            views[index].BufferFilledSizeLocation = pViews[index].BufferFilledSizeLocation;
        }
    }

    pList->pCommands->SOSetTargets(startSlot, count, views);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxPresent(
    _In_ D3D12DDI_HCOMMANDLIST             hList,
    _In_ D3D12DDI_HCOMMANDQUEUE            hQueue,
    _In_ const D3D12DDIARG_PRESENT_0001   *pArgs,
    _Out_ D3D12DDI_PRESENT_0028           *pPresent
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    QcdxResource    *pResource;
    HRESULT          status;

    *pPresent = {};
    if (!pArgs ||
        pArgs->SurfacesToPresent != 1 ||
        !pArgs->phSurfacesToPresent ||
        pArgs->phSurfacesToPresent[0].SubResourceIndex ||
        pArgs->hDstResource.pDrvPrivate ||
        pList->type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        QcdxSetCommandError(pList, DXGI_ERROR_UNSUPPORTED);
        return;
    }

    pResource = static_cast<QcdxResource *>(pArgs->phSurfacesToPresent[0].hSurface.pDrvPrivate);
    status = QcdxCreatePresentSource(pResource, &pList->pPresentSource);
    if (FAILED(status)) {
        QcdxLogFailure(pList, "present-source", status);
        QcdxSetCommandError(pList, status);
        return;
    }

    QcdxDescribePresent(&pList->pPresentSource, hQueue, pPresent);
}

_Use_decl_annotations_
std::shared_ptr<QcdxPresentSource>
QcdxGetPresentSource(
    D3D12DDI_HCOMMANDLIST hList
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    return pList->pPresentSource;
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxBlt(
    _In_ D3D12DDI_HCOMMANDLIST    hList,
    _In_ const D3D12DDIARG_BLT  *pArgs
    )
{
    QcdxCommandList          *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    QcdxResource             *pSource;
    QcdxResource             *pDestination;
    D3D12_TEXTURE_COPY_LOCATION source = {};
    D3D12_TEXTURE_COPY_LOCATION destination = {};
    D3D12_BOX                 box = {};

    if (!pArgs ||
        !pArgs->hSrcResource.pDrvPrivate ||
        !pArgs->hDstResource.pDrvPrivate ||
        (pArgs->Rotate != DXGI_DDI_MODE_ROTATION_IDENTITY &&
         pArgs->Rotate != DXGI_DDI_MODE_ROTATION_UNSPECIFIED) ||
        pArgs->Flags.Convert ||
        pArgs->Flags.Stretch ||
        pArgs->Flags.Resolve ||
        pArgs->SrcRight <= pArgs->SrcLeft ||
        pArgs->SrcBottom <= pArgs->SrcTop ||
        pArgs->DstRight < pArgs->DstLeft ||
        pArgs->DstBottom < pArgs->DstTop ||
        pArgs->SrcRight - pArgs->SrcLeft != pArgs->DstRight - pArgs->DstLeft ||
        pArgs->SrcBottom - pArgs->SrcTop != pArgs->DstBottom - pArgs->DstTop) {
        QcdxSetCommandError(pList, DXGI_ERROR_UNSUPPORTED);
        return;
    }

    pSource = static_cast<QcdxResource *>(pArgs->hSrcResource.pDrvPrivate);
    pDestination = static_cast<QcdxResource *>(pArgs->hDstResource.pDrvPrivate);
    source.pResource = pSource->pResource;
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    source.SubresourceIndex = pArgs->SrcSubresource;
    destination.pResource = pDestination->pResource;
    destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    destination.SubresourceIndex = pArgs->DstSubresource;
    box.left = pArgs->SrcLeft;
    box.top = pArgs->SrcTop;
    box.right = pArgs->SrcRight;
    box.bottom = pArgs->SrcBottom;
    box.back = 1;
    pList->pCommands->CopyTextureRegion(&destination, pArgs->DstLeft, pArgs->DstTop, 0, &source, &box);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxResolveSubresourceRegion(
    _In_ D3D12DDI_HCOMMANDLIST hList,
    _In_ D3D12DDI_HRESOURCE    hDestination,
    _In_ UINT                  destinationSubresource,
    _In_ UINT                  destinationX,
    _In_ UINT                  destinationY,
    _In_ D3D12DDI_HRESOURCE    hSource,
    _In_ UINT                  sourceSubresource,
    _In_opt_ D3D12DDI_RECT    *pSourceRect,
    _In_ DXGI_FORMAT           format,
    _In_ D3D12DDI_RESOLVE_MODE mode
    )
{
    QcdxCommandList            *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);
    QcdxResource               *pDestination = static_cast<QcdxResource *>(hDestination.pDrvPrivate);
    QcdxResource               *pSource = static_cast<QcdxResource *>(hSource.pDrvPrivate);
    ID3D12GraphicsCommandList1 *pCommands = nullptr;
    HRESULT                    status;

    status = pList->pCommands->QueryInterface(IID_PPV_ARGS(&pCommands));
    if (FAILED(status)) {
        QcdxSetCommandError(pList, status);
        return;
    }

    pCommands->ResolveSubresourceRegion(pDestination->pResource, destinationSubresource,
                                         destinationX, destinationY, pSource->pResource,
                                         sourceSubresource, pSourceRect, format,
                                         static_cast<D3D12_RESOLVE_MODE>(mode));
    pCommands->Release();
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxSetMarker(
    _In_ D3D12DDI_HCOMMANDLIST hList,
    _In_ UINT64               marker
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    pList->pCommands->SetMarker(0, &marker, sizeof(marker));
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID
QcdxClearRootParameters(
    _In_ QcdxCommandList   *pList,
    _In_ QcdxRootSignature *pSignature,
    _In_ BOOL              graphics
    )
{
    const D3D12DDI_ROOT_PARAMETER_0013 *pParameter;
    UINT32                            zeros[64] = {};
    UINT32                            index;

    if (!pSignature) {
        return;
    }

    for (index = 0; index < pSignature->parameterCount; ++index) {
        pParameter = &pSignature->parameters[index];
        switch (pParameter->ParameterType) {
        case D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
            if (graphics) {
                pList->pCommands->SetGraphicsRootDescriptorTable(index, {});
            }
            else {
                pList->pCommands->SetComputeRootDescriptorTable(index, {});
            }
            break;
        case D3D12DDI_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
            if (graphics) {
                pList->pCommands->SetGraphicsRoot32BitConstants(index, pParameter->Constants.Num32BitValues,
                                                                zeros, 0);
            }
            else {
                pList->pCommands->SetComputeRoot32BitConstants(index, pParameter->Constants.Num32BitValues,
                                                               zeros, 0);
            }
            break;
        case D3D12DDI_ROOT_PARAMETER_TYPE_CBV:
            if (graphics) {
                pList->pCommands->SetGraphicsRootConstantBufferView(index, 0);
            }
            else {
                pList->pCommands->SetComputeRootConstantBufferView(index, 0);
            }
            break;
        case D3D12DDI_ROOT_PARAMETER_TYPE_SRV:
            if (graphics) {
                pList->pCommands->SetGraphicsRootShaderResourceView(index, 0);
            }
            else {
                pList->pCommands->SetComputeRootShaderResourceView(index, 0);
            }
            break;
        case D3D12DDI_ROOT_PARAMETER_TYPE_UAV:
            if (graphics) {
                pList->pCommands->SetGraphicsRootUnorderedAccessView(index, 0);
            }
            else {
                pList->pCommands->SetComputeRootUnorderedAccessView(index, 0);
            }
            break;
        }
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxClearRootArguments(
    _In_ D3D12DDI_HCOMMANDLIST hList
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    QcdxClearRootParameters(pList, &pList->graphicsRoot, TRUE);
    QcdxClearRootParameters(pList, &pList->computeRoot, FALSE);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxUnsupportedCopyTiles(
    _In_ D3D12DDI_HCOMMANDLIST                     hList,
    _In_ D3D12DDI_HRESOURCE                        hResource,
    _In_ const D3D12DDI_TILED_RESOURCE_COORDINATE *pRegionStartCoord,
    _In_ const D3D12DDI_TILE_REGION_SIZE          *pRegionSize,
    _In_ D3D12DDI_HRESOURCE                        hBuffer,
    _In_ UINT64                                    bufferStartOffsetInBytes,
    _In_ D3D12DDI_TILE_COPY_FLAGS                  flags
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    UNREFERENCED_PARAMETER(hResource);
    UNREFERENCED_PARAMETER(pRegionStartCoord);
    UNREFERENCED_PARAMETER(pRegionSize);
    UNREFERENCED_PARAMETER(hBuffer);
    UNREFERENCED_PARAMETER(bufferStartOffsetInBytes);
    UNREFERENCED_PARAMETER(flags);
    QcdxSetCommandError(pList, DXGI_ERROR_UNSUPPORTED);
}

_Use_decl_annotations_
VOID
QcdxFillCommandListTable(
    D3D12DDI_COMMAND_LIST_FUNCS_3D_0040 *pTable
    )
{
    *pTable = {};
    pTable->pfnBlt = QcdxBlt;
    pTable->pfnCopyTiles = QcdxUnsupportedCopyTiles;
    pTable->pfnResourceResolveSubresourceRegion = QcdxResolveSubresourceRegion;
    pTable->pfnClearRootArguments = QcdxClearRootArguments;
    pTable->pfnSetMarker = QcdxSetMarker;
    pTable->pfnPresent = QcdxPresent;
    pTable->pfnExecuteIndirect = QcdxExecuteIndirect;
    pTable->pfnClearUnorderedAccessViewUint = QcdxClearUnorderedAccessUint;
    pTable->pfnClearUnorderedAccessViewFloat = QcdxClearUnorderedAccessFloat;
    pTable->pfnSOSetTargets = QcdxSetStreamOutputTargets;
    pTable->pfnClearDepthStencilView = QcdxClearDepthStencil;
    pTable->pfnDiscardResource = QcdxDiscardResource;
    pTable->pfnResourceResolveSubresource = QcdxResolveSubresource;
    pTable->pfnExecuteBundle = QcdxExecuteBundle;
    pTable->pfnBeginQuery = QcdxBeginQuery;
    pTable->pfnEndQuery = QcdxEndQuery;
    pTable->pfnResolveQueryData = QcdxResolveQueryData;
    pTable->pfnSetPredication = QcdxSetPredication;
    pTable->pfnCloseCommandList = QcdxCloseCommandList;
    pTable->pfnResetCommandList = QcdxResetCommandList;
    pTable->pfnDrawInstanced = QcdxDrawInstanced;
    pTable->pfnDrawIndexedInstanced = QcdxDrawIndexedInstanced;
    pTable->pfnDispatch = QcdxDispatch;
    pTable->pfnIASetVertexBuffers = QcdxSetVertexBuffers;
    pTable->pfnIASetIndexBuffer = QcdxSetIndexBuffer;
    pTable->pfnOMSetRenderTargets = QcdxSetRenderTargets;
    pTable->pfnSetGraphicsRootConstantBufferView = QcdxSetGraphicsRootConstantBufferView;
    pTable->pfnSetGraphicsRootShaderResourceView = QcdxSetGraphicsRootShaderResourceView;
    pTable->pfnSetGraphicsRootUnorderedAccessView = QcdxSetGraphicsRootUnorderedAccessView;
    pTable->pfnSetGraphicsRoot32BitConstants = QcdxSetGraphicsRoot32BitConstants;
    pTable->pfnSetGraphicsRoot32BitConstant = QcdxSetGraphicsRoot32BitConstant;
    pTable->pfnSetComputeRootConstantBufferView = QcdxSetComputeRootConstantBufferView;
    pTable->pfnSetComputeRootShaderResourceView = QcdxSetComputeRootShaderResourceView;
    pTable->pfnSetComputeRootUnorderedAccessView = QcdxSetComputeRootUnorderedAccessView;
    pTable->pfnSetComputeRoot32BitConstants = QcdxSetComputeRoot32BitConstants;
    pTable->pfnSetComputeRoot32BitConstant = QcdxSetComputeRoot32BitConstant;
    pTable->pfnSetPipelineState = QcdxSetPipeline;
    pTable->pfnSetDescriptorHeaps = QcdxSetDescriptorHeaps;
    pTable->pfnSetGraphicsRootDescriptorTable = QcdxSetGraphicsRootDescriptorTable;
    pTable->pfnSetComputeRootDescriptorTable = QcdxSetComputeRootDescriptorTable;
    pTable->pfnCopyBufferRegion = QcdxCopyBufferRegion;
    pTable->pfnResourceCopy = QcdxCopyResource;
    pTable->pfnResourceBarrier = QcdxResourceBarriers;
    pTable->pfnClearRenderTargetView = QcdxClearRenderTarget;
    pTable->pfnCopyTextureRegion = QcdxCopyTextureRegion;
    pTable->pfnSetGraphicsRootSignature = QcdxSetGraphicsRootSignature;
    pTable->pfnSetComputeRootSignature = QcdxSetComputeRootSignature;
    pTable->pfnIaSetTopology = QcdxSetTopology;
    pTable->pfnRsSetViewports = QcdxSetViewports;
    pTable->pfnRsSetScissorRects = QcdxSetScissorRects;
    pTable->pfnOmSetBlendFactor = QcdxSetBlendFactor;
    pTable->pfnOmSetStencilRef = QcdxSetStencilRef;
}

_Use_decl_annotations_
VOID
QcdxFillCommandPoolTable(
    D3D12DDI_DEVICE_FUNCS_CORE_0040 *pTable
    )
{
    pTable->pfnCalcPrivateCommandSignatureSize = QcdxCalcCommandSignatureSize;
    pTable->pfnCreateCommandSignature = QcdxCreateCommandSignature;
    pTable->pfnDestroyCommandSignature = QcdxDestroyCommandSignature;
    pTable->pfnCalcPrivateQueryHeapSize = QcdxCalcQueryHeapSize;
    pTable->pfnCreateQueryHeap = QcdxCreateQueryHeap;
    pTable->pfnDestroyQueryHeap = QcdxDestroyQueryHeap;
    pTable->pfnCalcPrivateCommandListSize = QcdxCalcCommandListSize;
    pTable->pfnCreateCommandList = QcdxCreateCommandList;
    pTable->pfnDestroyCommandList = QcdxDestroyCommandList;
    pTable->pfnCalcPrivateCommandPoolSize = QcdxCalcCommandPoolSize;
    pTable->pfnCreateCommandPool = QcdxCreateCommandPool;
    pTable->pfnDestroyCommandPool = QcdxDestroyCommandPool;
    pTable->pfnResetCommandPool = QcdxResetCommandPool;
    pTable->pfnCalcPrivateCommandRecorderSize = QcdxCalcCommandRecorderSize;
    pTable->pfnCreateCommandRecorder = QcdxCreateCommandRecorder;
    pTable->pfnDestroyCommandRecorder = QcdxDestroyCommandRecorder;
    pTable->pfnCommandRecorderSetCommandPoolAsTarget = QcdxSetCommandPool;
}

_Use_decl_annotations_
ID3D12CommandList *
QcdxGetCommandList(
    D3D12DDI_HCOMMANDLIST hList
    )
{
    QcdxCommandList *pList = static_cast<QcdxCommandList *>(hList.pDrvPrivate);

    return pList ? pList->pCommands : nullptr;
}
