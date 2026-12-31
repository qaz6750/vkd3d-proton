/* Publish D3D12 primary textures through the QCDX VidMM display allocation. */
#include "qcdx_d3d12.h"
#include <cstring>
#include <new>
#include <vector>

struct QcdxPresentSlot
{
    QcdxDevice                       *pDevice;
    ID3D12CommandAllocator           *pAllocator;
    ID3D12GraphicsCommandList        *pCommands;
    ID3D12Resource                   *pReadback;
    ID3D12Resource                   *pCachedSource;
    VOID                             *pMappedPixels;
    D3DKMT_HANDLE                     hPublishSource;
    std::shared_ptr<QcdxBlitFence>    pBlitFence;
    UINT64                            blitFenceValue;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
    UINT64                            bytes;
    BOOL                              gpuPublish;

    ~QcdxPresentSlot()
    {
        if (hPublishSource && pDevice && pDevice->pCallbacks && pDevice->pCallbacks->pfnDeallocateCb) {
            D3D12DDICB_DEALLOCATE_0022 deallocate = {};
            HRESULT                    status;

            QcdxEvictAllocation(pDevice, hPublishSource);
            deallocate.NumAllocations = 1;
            deallocate.HandleList = &hPublishSource;
            deallocate.Flags = D3D12DDI_DEALLOCATE_FLAGS_0022_SYNCHRONOUS_DESTROY;
            status = pDevice->pCallbacks->pfnDeallocateCb(pDevice->hRuntimeDevice, &deallocate);
            if (FAILED(status)) {
                QcdxLogFailure(this, "present-publish-source-destroy", status);
            }
            hPublishSource = 0;
        }
        if (pMappedPixels && pReadback) {
            D3D12_RANGE writtenRange = {};
            pReadback->Unmap(0, &writtenRange);
            pMappedPixels = nullptr;
        }
        if (pCommands) {
            pCommands->Release();
        }
        if (pAllocator) {
            pAllocator->Release();
        }
        if (pReadback) {
            pReadback->Release();
        }
    }
};

struct QcdxPresentSurface
{
    QcdxDevice                                    *pDevice;
    HANDLE                                         hResource;
    D3DKMT_HANDLE                                  hAllocation;
    BOOL                                           resident;
    qcdx_alloc                                     layout;
    SRWLOCK                                        slotLock;
    std::vector<std::unique_ptr<QcdxPresentSlot>>  freeSlots;

    ~QcdxPresentSurface()
    {
        D3D12DDICB_DEALLOCATE_0022 deallocate = {};
        HRESULT                   status;

        freeSlots.clear();
        if (resident && hAllocation && pDevice) {
            QcdxEvictAllocation(pDevice, hAllocation);
            resident = FALSE;
        }
        if (hAllocation && hResource) {
            deallocate.hResource = hResource;
            deallocate.Flags = D3D12DDI_DEALLOCATE_FLAGS_0022_NONE;
            status = pDevice->pCallbacks->pfnDeallocateCb(pDevice->hRuntimeDevice, &deallocate);
            if (FAILED(status)) {
                QcdxLogFailure(this, "present-allocation-destroy", status);
            }
        }
    }
};

struct QcdxPresentSource
{
    std::shared_ptr<QcdxPresentSurface> pSurface;
    ID3D12Resource                    *pResource;

    ~QcdxPresentSource()
    {
        if (pResource) {
            pResource->Release();
        }
    }
};

struct QcdxPresentTransfer
{
    std::shared_ptr<QcdxPresentSource> pSource;
    std::unique_ptr<QcdxPresentSlot>   pSlot;
    VOID                              *pDisplayPixels;
    BOOL                               locked;
    BOOL                               gpuPublish;
    BOOL                               reusable;

    ~QcdxPresentTransfer()
    {
        D3DDDICB_UNLOCK2 unlock = {};
        QcdxDevice     *pDevice;
        HRESULT         status;

        if (locked) {
            pDevice = pSource->pSurface->pDevice;
            unlock.hAllocation = pSource->pSurface->hAllocation;
            status = pDevice->kernelCallbacks.pfnUnlock2Cb(pDevice->hRuntimeDevice.handle, &unlock);
            if (FAILED(status)) {
                QcdxLogFailure(this, "present-allocation-unlock", status);
            }
        }
        if (reusable && pSlot && pSource && pSource->pSurface) {
            QcdxPresentSurface *pSurface = pSource->pSurface.get();

            AcquireSRWLockExclusive(&pSurface->slotLock);
            if (pSurface->freeSlots.size() < 4) {
                try {
                    pSurface->freeSlots.push_back(std::move(pSlot));
                }
                catch (const std::bad_alloc &) {
                }
            }
            ReleaseSRWLockExclusive(&pSurface->slotLock);
        }
    }
};

_IRQL_requires_(PASSIVE_LEVEL)
static BOOL
QcdxFormatSupportsGpuPublish(
    _In_ UINT32 format
    )
{
    return format == 21 || format == 22 || format == 32;
}

_IRQL_requires_(PASSIVE_LEVEL)
static BOOL
QcdxSlotIsReady(
    _In_ const QcdxPresentSlot *pSlot
    )
{
    if (!pSlot->gpuPublish ||
        !pSlot->pBlitFence ||
        !pSlot->pBlitFence->pCpuVa ||
        !pSlot->blitFenceValue) {
        return TRUE;
    }

    return *pSlot->pBlitFence->pCpuVa >= pSlot->blitFenceValue;
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT
QcdxCreatePublishSourceSlot(
    _In_ QcdxPresentSurface                        *pSurface,
    _In_ const D3D12_PLACED_SUBRESOURCE_FOOTPRINT  *pFootprint,
    _In_ UINT64                                     stagingBytes,
    _Out_ std::unique_ptr<QcdxPresentSlot>         *pOutSlot
    )
{
    QcdxDevice                     *pQcdxDevice = pSurface->pDevice;
    ID3D12Device                   *pDevice = pQcdxDevice->pDevice;
    std::unique_ptr<QcdxPresentSlot> slot;
    D3D12_HEAP_PROPERTIES           properties = {};
    D3D12_RESOURCE_DESC             stagingDesc = {};
    D3D12_RANGE                     emptyRange = {};
    qcdx_alloc                      src = {};
    D3D12DDI_ALLOCATION_INFO_0022   allocation = {};
    D3D12DDICB_ALLOCATE_0022        allocate = {};
    VOID                           *pMapped = nullptr;
    UINT64                          address;
    HRESULT                         status;

    pOutSlot->reset();
    try {
        slot = std::make_unique<QcdxPresentSlot>();
    }
    catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
    }

    slot->pDevice = pQcdxDevice;
    slot->footprint = *pFootprint;
    slot->bytes = stagingBytes;
    slot->gpuPublish = TRUE;

    properties.Type = D3D12_HEAP_TYPE_CUSTOM;
    properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE;
    properties.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
    stagingDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    stagingDesc.Width = stagingBytes;
    stagingDesc.Height = 1;
    stagingDesc.DepthOrArraySize = 1;
    stagingDesc.MipLevels = 1;
    stagingDesc.SampleDesc.Count = 1;
    stagingDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    status = pDevice->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &stagingDesc,
                                              D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                              IID_PPV_ARGS(&slot->pReadback));
    if (FAILED(status)) {
        return status;
    }

    status = slot->pReadback->Map(0, &emptyRange, &pMapped);
    if (FAILED(status) || !pMapped) {
        return FAILED(status) ? status : E_FAIL;
    }

    slot->pMappedPixels = pMapped;
    address = static_cast<UINT64>(reinterpret_cast<uintptr_t>(pMapped)) + pFootprint->Offset;
    if (!address || (address & 4095u) != 0) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    src.magic = QCDX_ALLOC_MAGIC;
    src.kind = QCDX_ALLOC_UMD;
    src.flags = QCDX_ALLOC_F_PUBLISH_SOURCE;
    src.width = pSurface->layout.width;
    src.height = pSurface->layout.height;
    src.pitch = pFootprint->Footprint.RowPitch;
    src.format = pSurface->layout.format;
    src.size = static_cast<UINT32>(stagingBytes);
    src.reserved[0] = static_cast<UINT32>(address);
    src.reserved[1] = static_cast<UINT32>(address >> 32);

    allocation.pSystemMem = reinterpret_cast<const VOID *>(static_cast<uintptr_t>(address));
    allocation.pPrivateDriverData = &src;
    allocation.PrivateDriverDataSize = sizeof(src);
    allocate.NumAllocations = 1;
    allocate.pAllocationInfo = &allocation;
    allocate.pPrivateDriverData = &src;
    allocate.PrivateDriverDataSize = sizeof(src);
    status = pQcdxDevice->pCallbacks->pfnAllocateCb(pQcdxDevice->hRuntimeDevice, &allocate);
    if (FAILED(status) || !allocation.hAllocation) {
        return FAILED(status) ? status : DXGI_ERROR_UNSUPPORTED;
    }

    slot->hPublishSource = allocation.hAllocation;
    status = QcdxMakeAllocationResident(pQcdxDevice, slot->hPublishSource);
    if (FAILED(status)) {
        return status;
    }

    status = pDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                             IID_PPV_ARGS(&slot->pAllocator));
    if (FAILED(status)) {
        return status;
    }

    status = pDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot->pAllocator, nullptr,
                                        IID_PPV_ARGS(&slot->pCommands));
    if (FAILED(status)) {
        return status;
    }

    *pOutSlot = std::move(slot);
    return S_OK;
}

_Use_decl_annotations_
HRESULT
QcdxCreatePresentSurface(
    QcdxDevice                           *pDevice,
    D3D12DDI_HRTRESOURCE                  hResource,
    const D3D12_RESOURCE_DESC            *pDescription,
    std::shared_ptr<QcdxPresentSurface>  *pSurface
    )
{
    std::shared_ptr<QcdxPresentSurface> surface;
    D3D12DDI_ALLOCATION_INFO_0022       allocation = {};
    D3D12DDICB_ALLOCATE_0022            allocate = {};
    UINT64                             pitch;
    UINT64                             bytes;
    UINT32                             pixelBytes = 4;
    HRESULT                            status;

    if (!pDevice->pCallbacks->pfnAllocateCb ||
        !pDevice->pCallbacks->pfnDeallocateCb ||
        !pDevice->kernelCallbacks.pfnLock2Cb ||
        !pDevice->kernelCallbacks.pfnUnlock2Cb ||
        !hResource.handle ||
        pDescription->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        pDescription->DepthOrArraySize != 1 ||
        pDescription->MipLevels != 1 ||
        pDescription->SampleDesc.Count != 1 ||
        !pDescription->Width ||
        !pDescription->Height ||
        pDescription->Width > 16384 ||
        pDescription->Height > 16384) {
        return E_INVALIDARG;
    }

    try {
        surface = std::make_shared<QcdxPresentSurface>();
    }
    catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
    }

    switch (pDescription->Format) {
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        surface->layout.flags |= QCDX_ALLOC_F_SRGB;
        [[fallthrough]];
    case DXGI_FORMAT_B8G8R8A8_UNORM:
        surface->layout.format = 21;
        break;
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        surface->layout.flags |= QCDX_ALLOC_F_SRGB;
        [[fallthrough]];
    case DXGI_FORMAT_B8G8R8X8_UNORM:
        surface->layout.format = 22;
        break;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        surface->layout.flags |= QCDX_ALLOC_F_SRGB;
        [[fallthrough]];
    case DXGI_FORMAT_R8G8B8A8_UNORM:
        surface->layout.format = 32;
        break;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        surface->layout.format = 31;
        break;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        surface->layout.format = 113;
        pixelBytes = 8;
        break;
    default:
        return DXGI_ERROR_UNSUPPORTED;
    }

    pitch = (pDescription->Width * pixelBytes + 31) & ~UINT64(31);
    bytes = pitch * pDescription->Height;
    if (bytes > 0x10000000) {
        return E_OUTOFMEMORY;
    }

    surface->pDevice = pDevice;
    surface->hResource = hResource.handle;
    surface->layout.magic = QCDX_ALLOC_MAGIC;
    surface->layout.kind = QCDX_ALLOC_UMD;
    surface->layout.width = static_cast<UINT32>(pDescription->Width);
    surface->layout.height = pDescription->Height;
    surface->layout.pitch = static_cast<UINT32>(pitch);
    surface->layout.size = static_cast<UINT32>(bytes);
    surface->layout.flags |= QCDX_ALLOC_F_PRIMARY;
    allocation.pPrivateDriverData = &surface->layout;
    allocation.PrivateDriverDataSize = sizeof(surface->layout);
    allocation.Flags = D3D12DDI_ALLOCATION_INFO_FLAGS_0022_PRIMARY;
    allocate.hResource = hResource.handle;
    allocate.NumAllocations = 1;
    allocate.pAllocationInfo = &allocation;
    allocate.pPrivateDriverData = &surface->layout;
    allocate.PrivateDriverDataSize = sizeof(surface->layout);
    status = pDevice->pCallbacks->pfnAllocateCb(pDevice->hRuntimeDevice, &allocate);
    surface->hAllocation = allocation.hAllocation;
    if (FAILED(status) || !surface->hAllocation) {
        return FAILED(status) ? status : E_FAIL;
    }

    *pSurface = std::move(surface);
    return S_OK;
}

_Use_decl_annotations_
HRESULT
QcdxCreatePresentSource(
    QcdxResource                        *pResource,
    std::shared_ptr<QcdxPresentSource>  *pSource
    )
{
    std::shared_ptr<QcdxPresentSource> source;

    if (!pResource || !pResource->pSurface) {
        return E_INVALIDARG;
    }

    try {
        source = std::make_shared<QcdxPresentSource>();
    }
    catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
    }

    source->pSurface = pResource->pSurface;
    source->pResource = pResource->pResource;
    source->pResource->AddRef();
    *pSource = std::move(source);
    return S_OK;
}

_Use_decl_annotations_
VOID
QcdxDescribePresent(
    const std::shared_ptr<QcdxPresentSource> *pSource,
    D3D12DDI_HCOMMANDQUEUE                   hQueue,
    D3D12DDI_PRESENT_0028                   *pPresent
    )
{
    *pPresent = {};
    pPresent->hSrcAllocation = (*pSource)->pSurface->hAllocation;
    pPresent->hContext = QcdxGetQueueContext(hQueue);
    pPresent->AddedGpuWork = TRUE;
    pPresent->BackBufferMultiplicity = 1;
}

_Use_decl_annotations_
HRESULT
QcdxPreparePresentTransfer(
    D3D12DDI_HCOMMANDLIST                  hList,
    BOOL                                   allowGpuPublish,
    std::shared_ptr<QcdxPresentTransfer>  *pTransfer,
    ID3D12CommandList                    **ppCommands
    )
{
    std::shared_ptr<QcdxPresentSource>   source = QcdxGetPresentSource(hList);
    std::shared_ptr<QcdxPresentTransfer> transfer;
    std::unique_ptr<QcdxPresentSlot>     slot;
    QcdxPresentSurface                  *pSurface;
    ID3D12Device                        *pDevice;
    D3D12_RESOURCE_DESC                  sourceDesc;
    D3D12_RESOURCE_DESC                  readbackDesc = {};
    D3D12_HEAP_PROPERTIES                properties = {};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT   footprint = {};
    UINT64                               bytes = 0;
    UINT64                               stagingBytes = 0;
    D3D12_RESOURCE_BARRIER               barrier = {};
    D3D12_TEXTURE_COPY_LOCATION          destination = {};
    D3D12_TEXTURE_COPY_LOCATION          from = {};
    D3DDDICB_LOCK2                       lock = {};
    BOOL                                 needRecord = FALSE;
    BOOL                                 wantGpuPublish = FALSE;
    HRESULT                              status;

    *ppCommands = nullptr;
    pTransfer->reset();
    if (!source) {
        return S_OK;
    }

    try {
        transfer = std::make_shared<QcdxPresentTransfer>();
    }
    catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
    }

    transfer->pSource = source;
    pSurface = source->pSurface.get();
    pDevice = pSurface->pDevice->pDevice;
    sourceDesc = source->pResource->GetDesc();
    pDevice->GetCopyableFootprints(&sourceDesc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
    stagingBytes = UINT64(footprint.Footprint.RowPitch) * pSurface->layout.height;

    wantGpuPublish =
        allowGpuPublish &&
        InterlockedCompareExchange(&pSurface->pDevice->gpuPublishEnabled, 0, 0) != 0 &&
        QcdxFormatSupportsGpuPublish(pSurface->layout.format) &&
        pSurface->layout.width <= 0x4000u &&
        pSurface->layout.height <= 0x4000u &&
        (pSurface->layout.pitch & 31u) == 0 &&
        footprint.Footprint.RowPitch >= pSurface->layout.width * 4u &&
        footprint.Footprint.RowPitch <= 0x7fffu * 64u &&
        (footprint.Footprint.RowPitch & 31u) == 0 &&
        stagingBytes >= bytes &&
        stagingBytes <= 0x10000000ULL;

    AcquireSRWLockExclusive(&pSurface->slotLock);
    for (SIZE_T i = pSurface->freeSlots.size(); i > 0; --i) {
        QcdxPresentSlot *pCandidate = pSurface->freeSlots[i - 1].get();
        UINT64           expectedBytes = wantGpuPublish ? stagingBytes : bytes;

        if (pCandidate->gpuPublish == wantGpuPublish &&
            pCandidate->bytes == expectedBytes &&
            QcdxSlotIsReady(pCandidate)) {
            slot = std::move(pSurface->freeSlots[i - 1]);
            pSurface->freeSlots.erase(pSurface->freeSlots.begin() + (i - 1));
            break;
        }
    }
    ReleaseSRWLockExclusive(&pSurface->slotLock);

    if (!slot && wantGpuPublish) {
        status = QcdxCreatePublishSourceSlot(pSurface, &footprint, stagingBytes, &slot);
        if (SUCCEEDED(status) && slot) {
            needRecord = TRUE;
        }
        else {
            QcdxTraceInitialization(pSurface->pDevice, "gpu-publish-slot-fallback",
                                    pSurface->layout.width, pSurface->layout.height,
                                    footprint.Footprint.RowPitch, status);
            InterlockedExchange(&pSurface->pDevice->gpuPublishEnabled, 0);
            wantGpuPublish = FALSE;
        }
    }

    if (!slot) {
        try {
            slot = std::make_unique<QcdxPresentSlot>();
        }
        catch (const std::bad_alloc &) {
            return E_OUTOFMEMORY;
        }

        slot->pDevice = pSurface->pDevice;
        slot->footprint = footprint;
        slot->bytes = bytes;
        properties.Type = D3D12_HEAP_TYPE_READBACK;
        readbackDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        readbackDesc.Width = bytes;
        readbackDesc.Height = 1;
        readbackDesc.DepthOrArraySize = 1;
        readbackDesc.MipLevels = 1;
        readbackDesc.SampleDesc.Count = 1;
        readbackDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        status = pDevice->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &readbackDesc,
                                                   D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                   IID_PPV_ARGS(&slot->pReadback));
        if (FAILED(status)) {
            return status;
        }

        status = pDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                  IID_PPV_ARGS(&slot->pAllocator));
        if (FAILED(status)) {
            return status;
        }

        status = pDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot->pAllocator, nullptr,
                                             IID_PPV_ARGS(&slot->pCommands));
        if (FAILED(status)) {
            return status;
        }

        needRecord = TRUE;
    }
    else if (!needRecord && slot->pCachedSource != source->pResource) {
        status = slot->pAllocator->Reset();
        if (FAILED(status)) {
            return status;
        }

        status = slot->pCommands->Reset(slot->pAllocator, nullptr);
        if (FAILED(status)) {
            return status;
        }

        slot->footprint = footprint;
        needRecord = TRUE;
    }

    if (needRecord) {
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = source->pResource;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        slot->pCommands->ResourceBarrier(1, &barrier);
        destination.pResource = slot->pReadback;
        destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        destination.PlacedFootprint = slot->footprint;
        from.pResource = source->pResource;
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        slot->pCommands->CopyTextureRegion(&destination, 0, 0, 0, &from, nullptr);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        slot->pCommands->ResourceBarrier(1, &barrier);
        status = slot->pCommands->Close();
        if (FAILED(status)) {
            return status;
        }

        slot->pCachedSource = source->pResource;
    }

    if (slot->gpuPublish) {
        if (!pSurface->resident) {
            status = QcdxMakeAllocationResident(pSurface->pDevice, pSurface->hAllocation);
            if (SUCCEEDED(status)) {
                pSurface->resident = TRUE;
            }
            else {
                QcdxTraceInitialization(pSurface->pDevice, "gpu-publish-dst-resident-fallback",
                                        pSurface->layout.width, pSurface->layout.height, 0, status);
                InterlockedExchange(&pSurface->pDevice->gpuPublishEnabled, 0);
                slot->gpuPublish = FALSE;
            }
        }
    }

    if (slot->gpuPublish) {
        transfer->gpuPublish = TRUE;
    }
    else {
        /* Lock before adding this job's context wait, which also orders the primary. */
        lock.hAllocation = pSurface->hAllocation;
        status = pSurface->pDevice->kernelCallbacks.pfnLock2Cb(
            pSurface->pDevice->hRuntimeDevice.handle, &lock);
        if (FAILED(status)) {
            return status;
        }

        transfer->locked = TRUE;
        transfer->pDisplayPixels = lock.pData;
        if (!transfer->pDisplayPixels) {
            return E_FAIL;
        }
    }

    transfer->pSlot = std::move(slot);
    *ppCommands = transfer->pSlot->pCommands;
    *pTransfer = std::move(transfer);
    return S_OK;
}

_Use_decl_annotations_
BOOL
QcdxIsGpuPublishTransfer(
    const std::shared_ptr<QcdxPresentTransfer> *pTransfer
    )
{
    return pTransfer && *pTransfer && (*pTransfer)->gpuPublish;
}

_Use_decl_annotations_
VOID
QcdxGetGpuPublishOperands(
    const std::shared_ptr<QcdxPresentTransfer> *pTransfer,
    D3DKMT_HANDLE                              *pSourceAllocation,
    D3DKMT_HANDLE                              *pDestinationAllocation,
    UINT32                                     *pWidth,
    UINT32                                     *pHeight
    )
{
    QcdxPresentTransfer *pTransferData = pTransfer->get();
    QcdxPresentSurface  *pSurface = pTransferData->pSource->pSurface.get();

    *pSourceAllocation = pTransferData->pSlot->hPublishSource;
    *pDestinationAllocation = pSurface->hAllocation;
    *pWidth = pSurface->layout.width;
    *pHeight = pSurface->layout.height;
}

_Use_decl_annotations_
VOID
QcdxAttachGpuPublishFence(
    const std::shared_ptr<QcdxPresentTransfer> *pTransfer,
    const std::shared_ptr<QcdxBlitFence>       *pBlitFence,
    UINT64                                      fenceValue
    )
{
    QcdxPresentSlot *pSlot = (*pTransfer)->pSlot.get();

    pSlot->pBlitFence = *pBlitFence;
    pSlot->blitFenceValue = fenceValue;
}

_Use_decl_annotations_
HRESULT
QcdxFallbackPresentTransferToCpu(
    const std::shared_ptr<QcdxPresentTransfer> *pTransfer
    )
{
    QcdxPresentTransfer *pTransferData = pTransfer->get();
    QcdxPresentSurface  *pSurface = pTransferData->pSource->pSurface.get();
    D3DDDICB_LOCK2       lock = {};
    HRESULT              status;

    pTransferData->gpuPublish = FALSE;
    lock.hAllocation = pSurface->hAllocation;
    status = pSurface->pDevice->kernelCallbacks.pfnLock2Cb(
        pSurface->pDevice->hRuntimeDevice.handle, &lock);
    if (FAILED(status)) {
        return status;
    }

    pTransferData->locked = TRUE;
    pTransferData->pDisplayPixels = lock.pData;
    return pTransferData->pDisplayPixels ? S_OK : E_FAIL;
}

_Use_decl_annotations_
HRESULT
QcdxPublishPresentTransfer(
    const std::shared_ptr<QcdxPresentTransfer> *pTransfer
    )
{
    QcdxPresentTransfer *pTransferData = pTransfer->get();
    QcdxPresentSlot     *pSlot = pTransferData->pSlot.get();
    QcdxPresentSurface  *pSurface = pTransferData->pSource->pSurface.get();
    QcdxDevice          *pDevice = pSurface->pDevice;
    D3DDDICB_UNLOCK2     unlock = {};
    D3D12_RANGE          readRange = {0, static_cast<SIZE_T>(pSlot->bytes)};
    D3D12_RANGE          writtenRange = {};
    VOID                *pPixels = pSlot->pMappedPixels;
    BOOL                 mappedLocally = FALSE;
    UINT32               row;
    UINT32               rowBytes;
    SIZE_T               totalBytes;
    HRESULT              status;

    if (pTransferData->gpuPublish) {
        pTransferData->reusable = TRUE;
        return S_OK;
    }

    if (!pPixels) {
        status = pSlot->pReadback->Map(0, &readRange, &pPixels);
        if (FAILED(status)) {
            return status;
        }
        mappedLocally = TRUE;
    }

    rowBytes = pSurface->layout.width * (pSurface->layout.format == 113 ? 8 : 4);
    totalBytes = SIZE_T(pSurface->layout.pitch) * pSurface->layout.height;
    if (pSurface->layout.pitch == pSlot->footprint.Footprint.RowPitch &&
        totalBytes <= pSurface->layout.size &&
        pSlot->footprint.Offset + totalBytes <= pSlot->bytes) {
        std::memcpy(pTransferData->pDisplayPixels,
                    static_cast<const BYTE *>(pPixels) + pSlot->footprint.Offset,
                    totalBytes);
    }
    else {
        for (row = 0; row < pSurface->layout.height; ++row) {
            std::memcpy(static_cast<BYTE *>(pTransferData->pDisplayPixels) + SIZE_T(row) * pSurface->layout.pitch,
                        static_cast<const BYTE *>(pPixels) + pSlot->footprint.Offset +
                            SIZE_T(row) * pSlot->footprint.Footprint.RowPitch,
                        rowBytes);
        }
    }

    MemoryBarrier();
    if (mappedLocally) {
        pSlot->pReadback->Unmap(0, &writtenRange);
    }
    unlock.hAllocation = pSurface->hAllocation;
    status = pDevice->kernelCallbacks.pfnUnlock2Cb(pDevice->hRuntimeDevice.handle, &unlock);
    if (SUCCEEDED(status)) {
        pTransferData->locked = FALSE;
        pTransferData->pDisplayPixels = nullptr;
        pTransferData->reusable = !pSlot->gpuPublish;
    }

    return status;
}

_IRQL_requires_(PASSIVE_LEVEL)
static D3DKMT_HANDLE APIENTRY
QcdxCheckResourceAllocationHandle(
    _In_ D3D12DDI_HDEVICE  hDevice,
    _In_ D3D10DDI_HRESOURCE hResource
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    return QcdxGetPresentAllocation(hResource);
}

_IRQL_requires_(PASSIVE_LEVEL)
static D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY
QcdxCalcOpenedHeapAndResourceSizes(
    _In_ D3D12DDI_HDEVICE                        hDevice,
    _In_ const D3D12DDIARG_OPENHEAP_0003        *pArgs
    )
{
    D3D12DDI_HEAP_AND_RESOURCE_SIZES sizes = {};

    UNREFERENCED_PARAMETER(hDevice);
    if (pArgs && pArgs->NumAllocations == 1) {
        sizes.Heap = sizeof(QcdxHeap);
        sizes.Resource = sizeof(QcdxResource);
    }

    return sizes;
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxOpenHeapAndResource(
    _In_ D3D12DDI_HDEVICE                        hDevice,
    _In_ const D3D12DDIARG_OPENHEAP_0003        *pArgs,
    _In_ D3D12DDI_HHEAP                          hHeap,
    _In_ D3D12DDI_HRTRESOURCE                    hRuntimeResource,
    _In_ D3D12DDI_HRESOURCE                      hResource
    )
{
    QcdxDevice                         *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    const D3DDDI_OPENALLOCATIONINFO    *pAllocation;
    std::shared_ptr<QcdxPresentSurface> surface;
    qcdx_alloc                         layout = {};
    QcdxHeap                           *pHeap;
    QcdxResource                       *pResource;
    D3D12_RESOURCE_DESC                description = {};
    D3D12_HEAP_PROPERTIES              properties = {};
    UINT32                             pixelBytes = 4;
    HRESULT                            status;

    UNREFERENCED_PARAMETER(hRuntimeResource);
    if (!pDevice ||
        !pArgs ||
        pArgs->NumAllocations != 1 ||
        !pArgs->pOpenAllocationInfo ||
        !hHeap.pDrvPrivate ||
        !hResource.pDrvPrivate ||
        !pDevice->kernelCallbacks.pfnLock2Cb ||
        !pDevice->kernelCallbacks.pfnUnlock2Cb) {
        return E_INVALIDARG;
    }

    pAllocation = pArgs->pOpenAllocationInfo;
    if (!pAllocation->hAllocation ||
        !pAllocation->pPrivateDriverData ||
        pAllocation->PrivateDriverDataSize != sizeof(layout)) {
        return E_INVALIDARG;
    }

    std::memcpy(&layout, pAllocation->pPrivateDriverData, sizeof(layout));
    if (layout.magic != QCDX_ALLOC_MAGIC ||
        layout.kind > QCDX_ALLOC_GDI ||
        !(layout.kind == QCDX_ALLOC_SHAREDPRIMARY || (layout.flags & QCDX_ALLOC_F_PRIMARY)) ||
        (layout.flags & ~(QCDX_ALLOC_F_PRIMARY | QCDX_ALLOC_F_SRGB)) ||
        layout.bo ||
        layout.bo_offset ||
        !layout.width ||
        !layout.height ||
        layout.width > 16384 ||
        layout.height > 16384 ||
        (layout.pitch & 31) ||
        layout.size > 0x10000000) {
        return E_INVALIDARG;
    }

    switch (layout.format) {
    case 21:
        description.Format = layout.flags & QCDX_ALLOC_F_SRGB ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB :
                                                               DXGI_FORMAT_B8G8R8A8_UNORM;
        break;
    case 22:
        description.Format = layout.flags & QCDX_ALLOC_F_SRGB ? DXGI_FORMAT_B8G8R8X8_UNORM_SRGB :
                                                               DXGI_FORMAT_B8G8R8X8_UNORM;
        break;
    case 32:
        description.Format = layout.flags & QCDX_ALLOC_F_SRGB ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB :
                                                               DXGI_FORMAT_R8G8B8A8_UNORM;
        break;
    case 31:
        description.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        break;
    case 113:
        description.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        pixelBytes = 8;
        break;
    default:
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (layout.pitch < UINT64(layout.width) * pixelBytes ||
        UINT64(layout.pitch) * layout.height > layout.size) {
        return E_INVALIDARG;
    }

    try {
        surface = std::make_shared<QcdxPresentSurface>();
    }
    catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
    }

    description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    description.Width = layout.width;
    description.Height = layout.height;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.SampleDesc.Count = 1;
    description.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    pHeap = new (hHeap.pDrvPrivate) QcdxHeap{};
    pResource = new (hResource.pDrvPrivate) QcdxResource{};
    status = pDevice->pDevice->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &description,
                                                       static_cast<D3D12_RESOURCE_STATES>(
                                                           pArgs->InitialResourceState),
                                                       nullptr, IID_PPV_ARGS(&pResource->pResource));
    if (FAILED(status)) {
        pResource->~QcdxResource();
        pHeap->~QcdxHeap();
        return status;
    }

    /* The runtime owns the opened allocation and retires its handle. */
    surface->pDevice = pDevice;
    surface->layout = layout;
    surface->hAllocation = pAllocation->hAllocation;
    pResource->pSurface = std::move(surface);
    pResource->pHeap = pHeap;
    pHeap->pMappedResource = pResource->pResource;
    pHeap->pMappedResource->AddRef();
    return S_OK;
}

_Use_decl_annotations_
VOID
QcdxFillPresentTable(
    D3D12DDI_DEVICE_FUNCS_CORE_0040 *pTable
    )
{
    pTable->pfnCalcPrivateOpenedHeapAndResourceSizes = QcdxCalcOpenedHeapAndResourceSizes;
    pTable->pfnOpenHeapAndResource = QcdxOpenHeapAndResource;
    pTable->pfnCheckResourceAllocationHandle = QcdxCheckResourceAllocationHandle;
}

_Use_decl_annotations_
D3DKMT_HANDLE
QcdxGetPresentAllocation(
    D3D10DDI_HRESOURCE hResource
    )
{
    QcdxResource *pResource = static_cast<QcdxResource *>(hResource.pDrvPrivate);

    return pResource && pResource->pSurface ? pResource->pSurface->hAllocation : 0;
}

_Use_decl_annotations_
UINT64
QcdxGetPresentAllocationSize(
    D3D10DDI_HRESOURCE hResource
    )
{
    QcdxResource *pResource = static_cast<QcdxResource *>(hResource.pDrvPrivate);

    return pResource && pResource->pSurface ? pResource->pSurface->layout.size : 0;
}
