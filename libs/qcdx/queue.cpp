/* Bridge runtime context ordering to the independent vkd3d command queue. */
#include "qcdx_d3d12.h"
#include <cstring>
#include <new>
#include <vector>
#include <mutex>

struct QcdxFence
{
    D3D12DDI_FENCE placement;
};

struct QcdxQueueJob
{
    QcdxQueueJob                    *pNext;
    std::vector<ID3D12CommandList *> lists;
    std::vector<std::shared_ptr<QcdxPresentTransfer>> presentTransfers;
    HANDLE                           hAdmission;
    UINT64                           value;

    ~QcdxQueueJob()
    {
        for (ID3D12CommandList *pList : lists) {
            if (pList) {
                pList->Release();
            }
        }
        if (hAdmission) {
            CloseHandle(hAdmission);
        }
    }
};

struct QcdxQueue
{
    QcdxDevice              *pDevice;
    ID3D12CommandQueue      *pQueue;
    ID3D12Fence             *pFence;
    ID3D12Fence             *pAdmissionFence;
    HANDLE                   hCompletion;
    HANDLE                   hContext;
    HANDLE                   hAdmissionWorker;
    HANDLE                   hCompletionWorker;
    HANDLE                   hAdmissionWake;
    HANDLE                   hCompletionWake;
    HANDLE                          hStop;
    D3DKMT_HANDLE                   hRuntimeFence;
    D3D12DDI_HRTCOMMANDQUEUE        hRuntimeQueue;
    D3DDDICB_RENDER                 renderBuffers;
    std::shared_ptr<QcdxBlitFence>  pBlitFence;
    UINT64                          blitSubmitted;
    BOOL                            gpuPublishReady;
    std::mutex                      submitMutex;
    SRWLOCK                  lock;
    QcdxQueueJob            *pAdmissionHead;
    QcdxQueueJob            *pAdmissionTail;
    QcdxQueueJob            *pCompletionHead;
    QcdxQueueJob            *pCompletionTail;
    QcdxQueueJob            *pRetired;
    std::vector<HANDLE>      freeEvents;
    UINT64                   submitted;
    volatile LONG            failed;
};

_IRQL_requires_(PASSIVE_LEVEL)
static VOID
QcdxReportQueueError(
    _In_ QcdxQueue    *pQueue,
    _In_ HRESULT       status,
    _In_z_ const CHAR *pStep
    )
{
    if (!InterlockedExchange(&pQueue->failed, 1)) {
        QcdxLogFailure(pQueue, pStep, status);
        pQueue->pDevice->pCallbacks->pfnSetErrorCb(pQueue->pDevice->hRuntimeDevice, status);
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT
QcdxSignalRuntimeCompletion(
    _In_ QcdxQueue *pQueue,
    _In_ UINT64     value
    )
{
    D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMCPU signal = {};

    signal.ObjectCount = 1;
    signal.ObjectHandleArray = &pQueue->hRuntimeFence;
    signal.FenceValueArray = &value;
    return pQueue->pDevice->kernelCallbacks.pfnSignalSynchronizationObjectFromCpuCb(
        pQueue->pDevice->hRuntimeDevice.handle, &signal);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID
QcdxRetainFailedQueueJob(
    _In_ QcdxQueue    *pQueue,
    _In_ QcdxQueueJob *pJob
    )
{
    /* Backend queue destruction drains GPU work before these resources are released. */
    AcquireSRWLockExclusive(&pQueue->lock);
    pJob->pNext = pQueue->pRetired;
    pQueue->pRetired = pJob;
    ReleaseSRWLockExclusive(&pQueue->lock);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID
QcdxRecycleAdmissionEvent(
    _In_ QcdxQueue    *pQueue,
    _In_ QcdxQueueJob *pJob
    )
{
    HANDLE hEvent = pJob->hAdmission;

    if (!hEvent) {
        return;
    }

    pJob->hAdmission = nullptr;
    ResetEvent(hEvent);
    AcquireSRWLockExclusive(&pQueue->lock);
    if (pQueue->freeEvents.size() < 16) {
        try {
            pQueue->freeEvents.push_back(hEvent);
            hEvent = nullptr;
        }
        catch (const std::bad_alloc &) {
        }
    }
    ReleaseSRWLockExclusive(&pQueue->lock);
    if (hEvent) {
        CloseHandle(hEvent);
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static HANDLE
QcdxAcquireAdmissionEvent(
    _In_ QcdxQueue *pQueue
    )
{
    HANDLE hEvent = nullptr;

    AcquireSRWLockExclusive(&pQueue->lock);
    if (!pQueue->freeEvents.empty()) {
        hEvent = pQueue->freeEvents.back();
        pQueue->freeEvents.pop_back();
    }
    ReleaseSRWLockExclusive(&pQueue->lock);
    if (hEvent) {
        return hEvent;
    }

    return CreateEventW(nullptr, FALSE, FALSE, nullptr);
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT
QcdxCompleteQueueJob(
    _In_ QcdxQueue    *pQueue,
    _In_ QcdxQueueJob *pJob
    )
{
    HANDLE  handles[2] = {pQueue->hStop, pQueue->hCompletion};
    DWORD   waitResult;
    HRESULT status;

    if (pQueue->pFence->GetCompletedValue() < pJob->value) {
        status = pQueue->pFence->SetEventOnCompletion(pJob->value, pQueue->hCompletion);
        if (FAILED(status)) {
            return status;
        }

        /* Keep backend completion separate from the runtime's context fence. */
        waitResult = WaitForMultipleObjects(ARRAYSIZE(handles), handles, FALSE, 30000);
        if (waitResult != WAIT_OBJECT_0 + 1) {
            if (waitResult == WAIT_OBJECT_0) {
                return DXGI_ERROR_DEVICE_REMOVED;
            }
            return waitResult == WAIT_TIMEOUT ? DXGI_ERROR_DEVICE_HUNG : HRESULT_FROM_WIN32(GetLastError());
        }
    }

    status = pQueue->pDevice->pDevice->GetDeviceRemovedReason();
    if (FAILED(status)) {
        return status;
    }

    for (const std::shared_ptr<QcdxPresentTransfer> &transfer : pJob->presentTransfers) {
        status = QcdxPublishPresentTransfer(&transfer);
        if (FAILED(status)) {
            return status;
        }
    }

    return S_OK;
}

_IRQL_requires_(PASSIVE_LEVEL)
static DWORD WINAPI
QcdxAdmissionWorker(
    _In_ VOID *pContext
    )
{
    QcdxQueue    *pQueue = static_cast<QcdxQueue *>(pContext);
    QcdxQueueJob *pJob;
    HANDLE        wakeHandles[2] = {pQueue->hStop, pQueue->hAdmissionWake};
    HANDLE        admissionHandles[2] = {pQueue->hStop, nullptr};
    HRESULT       status;
    DWORD         waitResult;

    for (;;) {
        AcquireSRWLockExclusive(&pQueue->lock);
        pJob = pQueue->pAdmissionHead;
        if (pJob) {
            pQueue->pAdmissionHead = pJob->pNext;
            pJob->pNext = nullptr;
            if (!pQueue->pAdmissionHead) {
                pQueue->pAdmissionTail = nullptr;
            }
        }
        ReleaseSRWLockExclusive(&pQueue->lock);

        if (!pJob) {
            waitResult = WaitForMultipleObjects(ARRAYSIZE(wakeHandles), wakeHandles, FALSE, INFINITE);
            if (waitResult == WAIT_OBJECT_0) {
                return 0;
            }
            if (waitResult == WAIT_FAILED) {
                QcdxReportQueueError(pQueue, HRESULT_FROM_WIN32(GetLastError()), "admission-worker-wait");
                return 1;
            }

            continue;
        }

        admissionHandles[1] = pJob->hAdmission;
        waitResult = WaitForMultipleObjects(ARRAYSIZE(admissionHandles), admissionHandles, FALSE, INFINITE);
        if (waitResult != WAIT_OBJECT_0 + 1) {
            /* Unblock the backend wait so teardown can drain cleanly. */
            pQueue->pAdmissionFence->Signal(pJob->value);
            if (waitResult == WAIT_OBJECT_0) {
                QcdxRetainFailedQueueJob(pQueue, pJob);
                return 0;
            }

            status = HRESULT_FROM_WIN32(GetLastError());
            QcdxReportQueueError(pQueue, status, "admission-wait");
        }
        else {
            status = pQueue->pAdmissionFence->Signal(pJob->value);
            if (FAILED(status)) {
                QcdxReportQueueError(pQueue, status, "admission-signal");
            }
        }

        QcdxRecycleAdmissionEvent(pQueue, pJob);

        /* Hand off to completion worker immediately so subsequent jobs can pipeline on the GPU. */
        AcquireSRWLockExclusive(&pQueue->lock);
        if (pQueue->pCompletionTail) {
            pQueue->pCompletionTail->pNext = pJob;
        }
        else {
            pQueue->pCompletionHead = pJob;
        }
        pQueue->pCompletionTail = pJob;
        ReleaseSRWLockExclusive(&pQueue->lock);
        SetEvent(pQueue->hCompletionWake);
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static DWORD WINAPI
QcdxCompletionWorker(
    _In_ VOID *pContext
    )
{
    QcdxQueue    *pQueue = static_cast<QcdxQueue *>(pContext);
    QcdxQueueJob *pJob;
    HANDLE        handles[2] = {pQueue->hStop, pQueue->hCompletionWake};
    HRESULT       status;
    DWORD         waitResult;
    UINT64        completionValue;

    for (;;) {
        AcquireSRWLockExclusive(&pQueue->lock);
        pJob = pQueue->pCompletionHead;
        if (pJob) {
            pQueue->pCompletionHead = pJob->pNext;
            pJob->pNext = nullptr;
            if (!pQueue->pCompletionHead) {
                pQueue->pCompletionTail = nullptr;
            }
        }
        ReleaseSRWLockExclusive(&pQueue->lock);

        if (!pJob) {
            waitResult = WaitForMultipleObjects(ARRAYSIZE(handles), handles, FALSE, INFINITE);
            if (waitResult == WAIT_OBJECT_0) {
                return 0;
            }
            if (waitResult == WAIT_FAILED) {
                QcdxReportQueueError(pQueue, HRESULT_FROM_WIN32(GetLastError()), "completion-worker-wait");
                return 1;
            }

            continue;
        }

        completionValue = pJob->value;
        status = QcdxCompleteQueueJob(pQueue, pJob);
        if (FAILED(status)) {
            if (WaitForSingleObject(pQueue->hStop, 0) != WAIT_OBJECT_0) {
                QcdxReportQueueError(pQueue, status, "backend-execute");
            }
            QcdxRetainFailedQueueJob(pQueue, pJob);
        }
        else {
            delete pJob;
        }

        /* Device removal also releases context waits so teardown can finish. */
        status = QcdxSignalRuntimeCompletion(pQueue, completionValue);
        if (FAILED(status)) {
            QcdxReportQueueError(pQueue, status, "runtime-completion-signal");
        }
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static SIZE_T APIENTRY
QcdxCalcQueueSize(
    _In_ D3D12DDI_HDEVICE                           hDevice,
    _In_ const D3D12DDIARG_CREATECOMMANDQUEUE_0023 *pArgs
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pArgs);
    return sizeof(QcdxQueue);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID
QcdxReleaseQueue(
    _In_ QcdxQueue *pQueue
    )
{
    D3DDDICB_DESTROYCONTEXT               destroy = {};
    D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT destroyFence = {};
    HRESULT                               status;
    QcdxQueueJob                          *pJob;

    if (pQueue->hStop) {
        SetEvent(pQueue->hStop);
    }
    if (pQueue->hAdmissionWake) {
        SetEvent(pQueue->hAdmissionWake);
    }
    if (pQueue->hCompletionWake) {
        SetEvent(pQueue->hCompletionWake);
    }
    if (pQueue->hAdmissionWorker) {
        WaitForSingleObject(pQueue->hAdmissionWorker, INFINITE);
        CloseHandle(pQueue->hAdmissionWorker);
    }
    if (pQueue->pAdmissionFence && pQueue->submitted) {
        pQueue->pAdmissionFence->Signal(pQueue->submitted);
    }
    if (pQueue->hCompletionWorker) {
        WaitForSingleObject(pQueue->hCompletionWorker, INFINITE);
        CloseHandle(pQueue->hCompletionWorker);
    }

    if (pQueue->hContext) {
        destroy.hContext = pQueue->hContext;
        status = pQueue->pDevice->pCallbacks->pfnDestroyContextCb(pQueue->hRuntimeQueue, &destroy);
        if (FAILED(status)) {
            QcdxLogFailure(pQueue, "context-destroy", status);
        }
    }
    if (pQueue->hRuntimeFence) {
        destroyFence.hSyncObject = pQueue->hRuntimeFence;
        status = pQueue->pDevice->kernelCallbacks.pfnDestroySynchronizationObjectCb(
            pQueue->pDevice->hRuntimeDevice.handle, &destroyFence);
        if (FAILED(status)) {
            QcdxLogFailure(pQueue, "runtime-fence-destroy", status);
        }
    }
    if (pQueue->pQueue) {
        pQueue->pQueue->Release();
    }
    while (pQueue->pAdmissionHead) {
        pJob = pQueue->pAdmissionHead;
        pQueue->pAdmissionHead = pJob->pNext;
        delete pJob;
    }
    while (pQueue->pCompletionHead) {
        pJob = pQueue->pCompletionHead;
        pQueue->pCompletionHead = pJob->pNext;
        delete pJob;
    }
    while (pQueue->pRetired) {
        pJob = pQueue->pRetired;
        pQueue->pRetired = pJob->pNext;
        delete pJob;
    }
    for (HANDLE hEvent : pQueue->freeEvents) {
        if (hEvent) {
            CloseHandle(hEvent);
        }
    }
    pQueue->freeEvents.clear();
    if (pQueue->hAdmissionWake) {
        CloseHandle(pQueue->hAdmissionWake);
    }
    if (pQueue->hCompletionWake) {
        CloseHandle(pQueue->hCompletionWake);
    }
    if (pQueue->hStop) {
        CloseHandle(pQueue->hStop);
    }
    if (pQueue->hCompletion) {
        CloseHandle(pQueue->hCompletion);
    }
    if (pQueue->pFence) {
        pQueue->pFence->Release();
    }
    if (pQueue->pAdmissionFence) {
        pQueue->pAdmissionFence->Release();
    }

    pQueue->~QcdxQueue();
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxCreateQueue(
    _In_ D3D12DDI_HDEVICE                           hDevice,
    _In_ const D3D12DDIARG_CREATECOMMANDQUEUE_0023 *pArgs,
    _In_ D3D12DDI_HCOMMANDQUEUE                     hQueue,
    _In_ D3D12DDI_HRTCOMMANDQUEUE                   hRuntimeQueue
    )
{
    QcdxDevice                           *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    QcdxQueue                            *pQueue;
    D3D12_COMMAND_QUEUE_DESC              desc = {};
    D3DDDICB_CREATECONTEXT                context = {};
    D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 runtimeFence = {};
    HRESULT                               status;

    if (!pDevice ||
        !pArgs ||
        !hQueue.pDrvPrivate ||
        !pDevice->pCallbacks->pfnCreateContextCb ||
        !pDevice->pCallbacks->pfnDestroyContextCb ||
        !pDevice->kernelCallbacks.pfnCreateSynchronizationObject2Cb ||
        !pDevice->kernelCallbacks.pfnDestroySynchronizationObjectCb ||
        !pDevice->kernelCallbacks.pfnSignalSynchronizationObjectFromGpu2Cb ||
        !pDevice->kernelCallbacks.pfnWaitForSynchronizationObjectFromGpuCb ||
        !pDevice->kernelCallbacks.pfnSignalSynchronizationObjectFromCpuCb) {
        return E_INVALIDARG;
    }

    if (pArgs->QueueFlags & ~(D3D12DDI_COMMAND_QUEUE_FLAG_3D |
                              D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE |
                              D3D12DDI_COMMAND_QUEUE_FLAG_COPY |
                              D3D12DDI_COMMAND_QUEUE_FLAG_PAGING)) {
        return E_INVALIDARG;
    }

    if (pArgs->QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_3D) {
        desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    }
    else if (pArgs->QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE) {
        desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    }
    else if (pArgs->QueueFlags & (D3D12DDI_COMMAND_QUEUE_FLAG_COPY | D3D12DDI_COMMAND_QUEUE_FLAG_PAGING)) {
        desc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    }
    else {
        return E_INVALIDARG;
    }

    desc.NodeMask = pArgs->NodeMask;
    pQueue = new (hQueue.pDrvPrivate) QcdxQueue{};
    pQueue->pDevice = pDevice;
    pQueue->hRuntimeQueue = hRuntimeQueue;
    status = pDevice->pDevice->CreateCommandQueue(&desc, IID_PPV_ARGS(&pQueue->pQueue));
    if (FAILED(status)) {
        goto failure;
    }

    status = pDevice->pDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&pQueue->pFence));
    if (FAILED(status)) {
        goto failure;
    }

    status = pDevice->pDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&pQueue->pAdmissionFence));
    if (FAILED(status)) {
        goto failure;
    }

    pQueue->hCompletion = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!pQueue->hCompletion) {
        status = HRESULT_FROM_WIN32(GetLastError());
        goto failure;
    }

    context.EngineAffinity = 1;
    status = pDevice->pCallbacks->pfnCreateContextCb(hRuntimeQueue, &context);
    if (FAILED(status)) {
        goto failure;
    }

    pQueue->hContext = context.hContext;
    pQueue->renderBuffers = {};
    pQueue->renderBuffers.pNewCommandBuffer = context.pCommandBuffer;
    pQueue->renderBuffers.NewCommandBufferSize = context.CommandBufferSize;
    pQueue->renderBuffers.pNewAllocationList = context.pAllocationList;
    pQueue->renderBuffers.NewAllocationListSize = context.AllocationListSize;
    pQueue->renderBuffers.pNewPatchLocationList = context.pPatchLocationList;
    pQueue->renderBuffers.NewPatchLocationListSize = context.PatchLocationListSize;
    runtimeFence.Info.Type = D3DDDI_MONITORED_FENCE;
    status = pDevice->kernelCallbacks.pfnCreateSynchronizationObject2Cb(pDevice->hRuntimeDevice.handle,
                                                                        &runtimeFence);
    if (FAILED(status)) {
        goto failure;
    }

    pQueue->hRuntimeFence = runtimeFence.hSyncObject;

    if (InterlockedCompareExchange(&pDevice->gpuPublishEnabled, 0, 0) != 0 &&
        pQueue->renderBuffers.pNewCommandBuffer &&
        pQueue->renderBuffers.NewCommandBufferSize >= sizeof(qcdx_region_command) &&
        pQueue->renderBuffers.pNewAllocationList &&
        pQueue->renderBuffers.NewAllocationListSize >= 2) {
        D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 blitFenceDesc = {};
        blitFenceDesc.Info.Type = D3DDDI_MONITORED_FENCE;
        if (SUCCEEDED(pDevice->kernelCallbacks.pfnCreateSynchronizationObject2Cb(
                pDevice->hRuntimeDevice.handle, &blitFenceDesc)) &&
            blitFenceDesc.hSyncObject &&
            blitFenceDesc.Info.MonitoredFence.FenceValueCPUVirtualAddress) {
            try {
                auto blitFence = std::make_shared<QcdxBlitFence>();
                blitFence->pDevice = pDevice;
                blitFence->hFence = blitFenceDesc.hSyncObject;
                blitFence->pCpuVa = static_cast<const volatile UINT64 *>(
                    blitFenceDesc.Info.MonitoredFence.FenceValueCPUVirtualAddress);
                pQueue->pBlitFence = std::move(blitFence);
                pQueue->gpuPublishReady = TRUE;
            }
            catch (const std::bad_alloc &) {
                D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT destroyBlit = {};
                destroyBlit.hSyncObject = blitFenceDesc.hSyncObject;
                pDevice->kernelCallbacks.pfnDestroySynchronizationObjectCb(
                    pDevice->hRuntimeDevice.handle, &destroyBlit);
            }
        }
    }
    pQueue->hAdmissionWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!pQueue->hAdmissionWake) {
        status = HRESULT_FROM_WIN32(GetLastError());
        goto failure;
    }

    pQueue->hCompletionWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!pQueue->hCompletionWake) {
        status = HRESULT_FROM_WIN32(GetLastError());
        goto failure;
    }

    pQueue->hStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!pQueue->hStop) {
        status = HRESULT_FROM_WIN32(GetLastError());
        goto failure;
    }

    pQueue->hCompletionWorker = CreateThread(nullptr, 0, QcdxCompletionWorker, pQueue, 0, nullptr);
    if (!pQueue->hCompletionWorker) {
        status = HRESULT_FROM_WIN32(GetLastError());
        goto failure;
    }

    pQueue->hAdmissionWorker = CreateThread(nullptr, 0, QcdxAdmissionWorker, pQueue, 0, nullptr);
    if (!pQueue->hAdmissionWorker) {
        status = HRESULT_FROM_WIN32(GetLastError());
        goto failure;
    }

    return S_OK;

failure:
    QcdxReleaseQueue(pQueue);
    return status;
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxDestroyQueue(
    _In_ D3D12DDI_HDEVICE       hDevice,
    _In_ D3D12DDI_HCOMMANDQUEUE hQueue
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    QcdxReleaseQueue(static_cast<QcdxQueue *>(hQueue.pDrvPrivate));
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxExecuteCommandLists(
    _In_ D3D12DDI_HCOMMANDQUEUE                    hQueue,
    _In_ UINT                                      count,
    _In_reads_(count) const D3D12DDI_HCOMMANDLIST *pLists
    )
{
    QcdxQueue                                   *pQueue = static_cast<QcdxQueue *>(hQueue.pDrvPrivate);
    std::lock_guard<std::mutex>                  submitLock(pQueue->submitMutex);
    QcdxQueueJob                                *pJob;
    D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2 admission = {};
    D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU completion = {};
    HRESULT                                      status;
    UINT                                         index;
    const CHAR                                  *pStep = "submit-list-allocate";
    ID3D12CommandList                           *pCommands;
    ID3D12CommandList                           *pPresentCommands;
    std::shared_ptr<QcdxPresentTransfer>          transfer;
    BOOL                                         backendSubmitted = FALSE;

    if (InterlockedCompareExchange(&pQueue->failed, 0, 0)) {
        return;
    }
    if (count &&
        !pLists) {
        QcdxReportQueueError(pQueue, E_INVALIDARG, "submit-list-arguments");
        return;
    }

    pJob = new (std::nothrow) QcdxQueueJob{};
    if (!pJob) {
        QcdxReportQueueError(pQueue, E_OUTOFMEMORY, "submit-job-allocate");
        return;
    }

    if (count > MAXUINT32 / 2 ||
        count > pJob->lists.max_size() / 2) {
        status = E_INVALIDARG;
        goto failure;
    }

    try {
        pJob->lists.reserve(SIZE_T(count) * 2);
        pJob->presentTransfers.reserve(count);
    }
    catch (const std::bad_alloc &) {
        status = E_OUTOFMEMORY;
        goto failure;
    }

    for (index = 0; index < count; ++index) {
        pCommands = QcdxGetCommandList(pLists[index]);
        if (!pCommands) {
            status = E_INVALIDARG;
            goto failure;
        }

        status = QcdxPreparePresentTransfer(
            pLists[index],
            pQueue->gpuPublishReady && pQueue->pBlitFence != nullptr,
            &transfer,
            &pPresentCommands);
        if (FAILED(status)) {
            pStep = "submit-present-transfer";
            goto failure;
        }

        pCommands->AddRef();
        pJob->lists.push_back(pCommands);
        if (pPresentCommands) {
            pPresentCommands->AddRef();
            pJob->lists.push_back(pPresentCommands);
            pJob->presentTransfers.push_back(std::move(transfer));
        }
    }

    pStep = "submit-admission-event";
    pJob->hAdmission = QcdxAcquireAdmissionEvent(pQueue);
    if (!pJob->hAdmission) {
        status = HRESULT_FROM_WIN32(GetLastError());
        goto failure;
    }

    /* This event follows every runtime Wait already queued on this context. */
    admission.Flags.SignalAtSubmission = TRUE;
    admission.Flags.EnqueueCpuEvent = TRUE;
    admission.BroadcastContextCount = 1;
    admission.BroadcastContextArray = &pQueue->hContext;
    admission.CpuEventHandle = pJob->hAdmission;
    pStep = "submit-runtime-admission";
    status = pQueue->pDevice->kernelCallbacks.pfnSignalSynchronizationObjectFromGpu2Cb(
        pQueue->pDevice->hRuntimeDevice.handle, &admission);
    if (FAILED(status)) {
        goto failure;
    }

    pJob->value = ++pQueue->submitted;
    pStep = "backend-admission-wait";
    status = pQueue->pQueue->Wait(pQueue->pAdmissionFence, pJob->value);
    if (FAILED(status)) {
        goto failure;
    }

    /* Capture the command buffers before the application can reset its list. */
    pQueue->pQueue->ExecuteCommandLists(static_cast<UINT>(pJob->lists.size()), pJob->lists.data());
    backendSubmitted = TRUE;
    pStep = "backend-completion-signal";
    status = pQueue->pQueue->Signal(pQueue->pFence, pJob->value);
    if (FAILED(status)) {
        pQueue->pAdmissionFence->Signal(pJob->value);
        goto failure;
    }

    completion.hContext = pQueue->hContext;
    completion.ObjectCount = 1;
    completion.ObjectHandleArray = &pQueue->hRuntimeFence;
    completion.MonitoredFenceValueArray = &pJob->value;
    pStep = "submit-runtime-completion-wait";
    status = pQueue->pDevice->kernelCallbacks.pfnWaitForSynchronizationObjectFromGpuCb(
        pQueue->pDevice->hRuntimeDevice.handle, &completion);
    if (FAILED(status)) {
        QcdxReportQueueError(pQueue, status, pStep);
        SetEvent(pJob->hAdmission);
    }

    for (const std::shared_ptr<QcdxPresentTransfer> &presentTransfer : pJob->presentTransfers) {
        if (!QcdxIsGpuPublishTransfer(&presentTransfer)) {
            continue;
        }

        D3DKMT_HANDLE       srcAlloc = 0;
        D3DKMT_HANDLE       dstAlloc = 0;
        UINT32              width = 0;
        UINT32              height = 0;
        qcdx_region_command copyCmd = {};
        D3DDDICB_RENDER     render = {};
        HRESULT             renderStatus = E_FAIL;

        QcdxGetGpuPublishOperands(&presentTransfer, &srcAlloc, &dstAlloc, &width, &height);
        if (pQueue->gpuPublishReady &&
            pQueue->renderBuffers.pNewCommandBuffer &&
            pQueue->renderBuffers.NewCommandBufferSize >= sizeof(copyCmd) &&
            pQueue->renderBuffers.pNewAllocationList &&
            pQueue->renderBuffers.NewAllocationListSize >= 2) {
            copyCmd.header.magic = QCDX_ESC_MAGIC;
            copyCmd.header.operation = QCDX_RENDER_COPY_REGION;
            copyCmd.region = {0, 0, 0, 0, width, height};
            std::memcpy(pQueue->renderBuffers.pNewCommandBuffer, &copyCmd, sizeof(copyCmd));
            pQueue->renderBuffers.pNewAllocationList[0] = {};
            pQueue->renderBuffers.pNewAllocationList[0].hAllocation = srcAlloc;
            pQueue->renderBuffers.pNewAllocationList[1] = {};
            pQueue->renderBuffers.pNewAllocationList[1].hAllocation = dstAlloc;
            pQueue->renderBuffers.pNewAllocationList[1].WriteOperation = TRUE;

            render.hContext = pQueue->hContext;
            render.NumAllocations = 2;
            render.CommandLength = sizeof(copyCmd);
            renderStatus = pQueue->pDevice->kernelCallbacks.pfnRenderCb(
                pQueue->pDevice->hRuntimeDevice.handle, &render);
            if (SUCCEEDED(renderStatus)) {
                D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2 blitSignal = {};
                UINT64                                       blitValue = ++pQueue->blitSubmitted;

                pQueue->renderBuffers = render;
                blitSignal.ObjectCount = 1;
                blitSignal.ObjectHandleArray = &pQueue->pBlitFence->hFence;
                blitSignal.MonitoredFenceValueArray = &blitValue;
                blitSignal.BroadcastContextCount = 1;
                blitSignal.BroadcastContextArray = &pQueue->hContext;
                if (SUCCEEDED(pQueue->pDevice->kernelCallbacks.pfnSignalSynchronizationObjectFromGpu2Cb(
                        pQueue->pDevice->hRuntimeDevice.handle, &blitSignal))) {
                    QcdxAttachGpuPublishFence(&presentTransfer, &pQueue->pBlitFence, blitValue);
                }
            }
        }

        if (FAILED(renderStatus)) {
            QcdxTraceInitialization(pQueue, "gpu-publish-render-fallback", width, height, 0, renderStatus);
            pQueue->gpuPublishReady = FALSE;
            InterlockedExchange(&pQueue->pDevice->gpuPublishEnabled, 0);
            status = QcdxFallbackPresentTransferToCpu(&presentTransfer);
            if (FAILED(status)) {
                QcdxReportQueueError(pQueue, status, "gpu-publish-cpu-fallback");
            }
        }
    }

    AcquireSRWLockExclusive(&pQueue->lock);
    if (pQueue->pAdmissionTail) {
        pQueue->pAdmissionTail->pNext = pJob;
    }
    else {
        pQueue->pAdmissionHead = pJob;
    }
    pQueue->pAdmissionTail = pJob;
    ReleaseSRWLockExclusive(&pQueue->lock);
    SetEvent(pQueue->hAdmissionWake);
    return;

failure:
    if (backendSubmitted) {
        QcdxRetainFailedQueueJob(pQueue, pJob);
    }
    else {
        delete pJob;
    }
    QcdxReportQueueError(pQueue, status, pStep);
}

_IRQL_requires_(PASSIVE_LEVEL)
static SIZE_T APIENTRY
QcdxCalcFenceSize(
    _In_ D3D12DDI_HDEVICE                hDevice,
    _In_ const D3D12DDIARG_CREATE_FENCE *pArgs
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pArgs);
    return sizeof(QcdxFence);
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxCreateFence(
    _In_ D3D12DDI_HDEVICE                hDevice,
    _In_ D3D12DDI_HFENCE                 hFence,
    _In_ const D3D12DDIARG_CREATE_FENCE *pArgs
    )
{
    QcdxFence *pFence;

    if (!hDevice.pDrvPrivate ||
        !hFence.pDrvPrivate ||
        !pArgs ||
        pArgs->FenceCount != 1 ||
        !pArgs->Fences) {
        return E_INVALIDARG;
    }

    pFence = new (hFence.pDrvPrivate) QcdxFence{};
    pFence->placement = pArgs->Fences[0];
    return S_OK;
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxDestroyFence(
    _In_ D3D12DDI_HDEVICE hDevice,
    _In_ D3D12DDI_HFENCE  hFence
    )
{
    QcdxFence *pFence = static_cast<QcdxFence *>(hFence.pDrvPrivate);

    UNREFERENCED_PARAMETER(hDevice);
    pFence->~QcdxFence();
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxUnsupportedNativeFence(
    _In_ D3D12DDI_HCOMMANDQUEUE          hQueue,
    _Inout_ D3D12DDIARG_FENCE_OPERATION *pOperation
    )
{
    QcdxQueue *pQueue = static_cast<QcdxQueue *>(hQueue.pDrvPrivate);

    pOperation->PhysicalAdapterMask = 0;
    QcdxReportQueueError(pQueue, DXGI_ERROR_UNSUPPORTED, "native-fence");
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxUnsupportedUpdateTileMappings(
    _In_ D3D12DDI_HCOMMANDQUEUE                             hQueue,
    _In_ D3D12DDI_HRESOURCE                                 hResource,
    _In_ UINT                                               numTiledResourceRegions,
    _In_reads_(numTiledResourceRegions)
        const D3D12DDI_TILED_RESOURCE_COORDINATE           *pResourceRegionStartCoords,
    _In_reads_opt_(numTiledResourceRegions)
        const D3D12DDI_TILE_REGION_SIZE                    *pResourceRegionSizes,
    _In_ D3D12DDI_HHEAP                                     hHeap,
    _In_ UINT                                               numRanges,
    _In_reads_opt_(numRanges) const D3D12DDI_TILE_RANGE_FLAGS *pRangeFlags,
    _In_reads_opt_(numRanges) const UINT                   *pHeapStartOffsets,
    _In_reads_opt_(numRanges) const UINT                   *pRangeTileCounts,
    _In_ D3D12DDI_TILE_MAPPING_FLAGS                        flags
    )
{
    QcdxQueue *pQueue = static_cast<QcdxQueue *>(hQueue.pDrvPrivate);

    UNREFERENCED_PARAMETER(hResource);
    UNREFERENCED_PARAMETER(numTiledResourceRegions);
    UNREFERENCED_PARAMETER(pResourceRegionStartCoords);
    UNREFERENCED_PARAMETER(pResourceRegionSizes);
    UNREFERENCED_PARAMETER(hHeap);
    UNREFERENCED_PARAMETER(numRanges);
    UNREFERENCED_PARAMETER(pRangeFlags);
    UNREFERENCED_PARAMETER(pHeapStartOffsets);
    UNREFERENCED_PARAMETER(pRangeTileCounts);
    UNREFERENCED_PARAMETER(flags);
    QcdxReportQueueError(pQueue, DXGI_ERROR_UNSUPPORTED, "update-tile-mappings");
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxUnsupportedCopyTileMappings(
    _In_ D3D12DDI_HCOMMANDQUEUE                     hQueue,
    _In_ D3D12DDI_HRESOURCE                         hDstResource,
    _In_ const D3D12DDI_TILED_RESOURCE_COORDINATE  *pDstRegionStartCoord,
    _In_ D3D12DDI_HRESOURCE                         hSrcResource,
    _In_ const D3D12DDI_TILED_RESOURCE_COORDINATE  *pSrcRegionStartCoord,
    _In_ const D3D12DDI_TILE_REGION_SIZE           *pRegionSize,
    _In_ D3D12DDI_TILE_MAPPING_FLAGS                flags
    )
{
    QcdxQueue *pQueue = static_cast<QcdxQueue *>(hQueue.pDrvPrivate);

    UNREFERENCED_PARAMETER(hDstResource);
    UNREFERENCED_PARAMETER(pDstRegionStartCoord);
    UNREFERENCED_PARAMETER(hSrcResource);
    UNREFERENCED_PARAMETER(pSrcRegionStartCoord);
    UNREFERENCED_PARAMETER(pRegionSize);
    UNREFERENCED_PARAMETER(flags);
    QcdxReportQueueError(pQueue, DXGI_ERROR_UNSUPPORTED, "copy-tile-mappings");
}

_Use_decl_annotations_
VOID
QcdxFillQueueCoreTable(
    D3D12DDI_DEVICE_FUNCS_CORE_0040 *pTable
    )
{
    pTable->pfnCalcPrivateCommandQueueSize = QcdxCalcQueueSize;
    pTable->pfnCreateCommandQueue = QcdxCreateQueue;
    pTable->pfnDestroyCommandQueue = QcdxDestroyQueue;
    pTable->pfnCalcPrivateFenceSize = QcdxCalcFenceSize;
    pTable->pfnCreateFence = QcdxCreateFence;
    pTable->pfnDestroyFence = QcdxDestroyFence;
}

_Use_decl_annotations_
VOID
QcdxFillQueueTable(
    D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 *pTable
    )
{
    *pTable = {};
    pTable->pfnExecuteCommandLists = QcdxExecuteCommandLists;
    pTable->pfnUpdateTileMappings = QcdxUnsupportedUpdateTileMappings;
    pTable->pfnCopyTileMappings = QcdxUnsupportedCopyTileMappings;
    pTable->pfnSignalFence = QcdxUnsupportedNativeFence;
    pTable->pfnWaitForFence = QcdxUnsupportedNativeFence;
}

_Use_decl_annotations_
HANDLE
QcdxGetQueueContext(
    D3D12DDI_HCOMMANDQUEUE hQueue
    )
{
    QcdxQueue *pQueue = static_cast<QcdxQueue *>(hQueue.pDrvPrivate);

    return pQueue->hContext;
}
