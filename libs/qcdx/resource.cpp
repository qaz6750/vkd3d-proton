/* Translate D3D12 DDI heap and buffer ownership to vkd3d resources. */
#include "qcdx_d3d12.h"
#include <new>
#include <limits>
#include <cstring>
#include <vector>

_IRQL_requires_(PASSIVE_LEVEL)
static D3D12_RESOURCE_DESC
QcdxResourceDescription(
    _In_ const D3D12DDIARG_CREATERESOURCE_0003 *pArgs
    )
{
    D3D12_RESOURCE_DESC desc = {};

    desc.Dimension = static_cast<D3D12_RESOURCE_DIMENSION>(pArgs->ResourceType);
    desc.Width = pArgs->Width;
    desc.Height = pArgs->Height;
    desc.DepthOrArraySize = pArgs->DepthOrArraySize;
    desc.MipLevels = pArgs->MipLevels;
    desc.Format = pArgs->Format;
    desc.SampleDesc = pArgs->SampleDesc;
    desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(pArgs->Layout);
    if (pArgs->Flags & D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET) {
        desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    }
    if (pArgs->Flags & D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL) {
        desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        if (!(pArgs->Flags & D3D12DDI_RESOURCE_FLAG_0003_SHADER_RESOURCE)) {
            desc.Flags |= D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
        }
    }
    if (pArgs->Flags & D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS) {
        desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    }
    if (pArgs->Flags & D3D12DDI_RESOURCE_FLAG_0003_SIMULTANEOUS_ACCESS) {
        desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    }

    return desc;
}

_IRQL_requires_(PASSIVE_LEVEL)
static D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY
QcdxCalcHeapAndResourceSizes(
    _In_ D3D12DDI_HDEVICE                           hDevice,
    _In_opt_ const D3D12DDIARG_CREATEHEAP_0001     *pHeapArgs,
    _In_opt_ const D3D12DDIARG_CREATERESOURCE_0003 *pResourceArgs,
    _In_ D3D12DDI_HPROTECTEDRESOURCESESSION_0030    hSession
    )
{
    D3D12DDI_HEAP_AND_RESOURCE_SIZES sizes = {};

    UNREFERENCED_PARAMETER(hDevice);
    if (hSession.pDrvPrivate) {
        return sizes;
    }

    sizes.Heap = pHeapArgs ? sizeof(QcdxHeap) : 0;
    sizes.Resource = pResourceArgs ? sizeof(QcdxResource) : 0;
    return sizes;
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxCreateHeapAndResource(
    _In_ D3D12DDI_HDEVICE                           hDevice,
    _In_opt_ const D3D12DDIARG_CREATEHEAP_0001     *pHeapArgs,
    _In_ D3D12DDI_HHEAP                             hHeap,
    _In_ D3D12DDI_HRTRESOURCE                       hRuntimeResource,
    _In_opt_ const D3D12DDIARG_CREATERESOURCE_0003 *pResourceArgs,
    _In_opt_ const D3D12DDI_CLEAR_VALUES           *pClearValues,
    _In_ D3D12DDI_HPROTECTEDRESOURCESESSION_0030    hSession,
    _In_ D3D12DDI_HRESOURCE                         hResource
    )
{
    QcdxDevice                    *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    QcdxHeap                      *pHeap = nullptr;
    QcdxResource                  *pResource = nullptr;
    QcdxResource                  *pParent;
    D3D12_HEAP_DESC                heapDesc = {};
    D3D12_RESOURCE_DESC            resourceDesc = {};
    D3D12_RESOURCE_ALLOCATION_INFO allocationInfo = {};
    D3D12_CLEAR_VALUE              clearValue = {};
    const D3D12_CLEAR_VALUE       *pClearValue = nullptr;
    D3D12_RESOURCE_STATES          initialState = D3D12_RESOURCE_STATE_COMMON;
    UINT64                         heapOffset = 0;
    HRESULT                        status;

    UNREFERENCED_PARAMETER(hRuntimeResource);
    if (!pDevice ||
        hSession.pDrvPrivate ||
        (!pHeapArgs && !pResourceArgs) ||
        (pHeapArgs && !hHeap.pDrvPrivate) ||
        (pResourceArgs && !hResource.pDrvPrivate)) {
        return E_INVALIDARG;
    }
    if (pResourceArgs &&
        (pResourceArgs->Flags & (D3D12DDI_RESOURCE_FLAG_0003_CROSS_ADAPTER |
                                                  D3D12DDI_RESOURCE_FLAG_0020_CONTENT_PROTECTION |
                                                  D3D12DDI_RESOURCE_FLAG_0020_VIDEO_DECODE_REFERENCE_ONLY))) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (pHeapArgs &&
        (pHeapArgs->Flags & D3D12DDI_HEAP_FLAG_PRIMARY) &&
        (!pResourceArgs || pResourceArgs->ResourceType != D3D12DDI_RT_TEXTURE2D)) {
        return E_INVALIDARG;
    }

    if (pResourceArgs) {
        pResource = new (hResource.pDrvPrivate) QcdxResource{};
        resourceDesc = QcdxResourceDescription(pResourceArgs);
        if (pClearValues &&
            (resourceDesc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                                   D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))) {
            static_assert(sizeof(clearValue) == sizeof(*pClearValues));
            std::memcpy(&clearValue, pClearValues, sizeof(clearValue));
            pClearValue = &clearValue;
        }

        initialState = static_cast<D3D12_RESOURCE_STATES>(pResourceArgs->InitialResourceState);
    }

    if (pHeapArgs) {
        const BOOL allowBuffers = (pHeapArgs->Flags & D3D12DDI_HEAP_FLAG_BUFFERS) != 0;
        const BOOL allowRtDs = (pHeapArgs->Flags & D3D12DDI_HEAP_FLAG_RT_DS_TEXTURES) != 0;
        const BOOL allowNonRtDs = (pHeapArgs->Flags & D3D12DDI_HEAP_FLAG_NON_RT_DS_TEXTURES) != 0;

        pHeap = new (hHeap.pDrvPrivate) QcdxHeap{};
        heapDesc.SizeInBytes = pHeapArgs->ByteSize;
        heapDesc.Alignment = pHeapArgs->Alignment;
        heapDesc.Properties.Type = D3D12_HEAP_TYPE_CUSTOM;
        heapDesc.Properties.CPUPageProperty =
            static_cast<D3D12_CPU_PAGE_PROPERTY>(pHeapArgs->CPUPageProperty + 1);
        heapDesc.Properties.MemoryPoolPreference = static_cast<D3D12_MEMORY_POOL>(pHeapArgs->MemoryPool + 1);
        heapDesc.Properties.CreationNodeMask = pHeapArgs->CreationNodeMask;
        heapDesc.Properties.VisibleNodeMask = pHeapArgs->VisibleNodeMask;
        if (allowBuffers && !allowRtDs && !allowNonRtDs) {
            heapDesc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
        }
        else if (!allowBuffers && allowRtDs && !allowNonRtDs) {
            heapDesc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES;
        }
        else if (!allowBuffers && !allowRtDs && allowNonRtDs) {
            heapDesc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
        }
        else if (allowBuffers || allowRtDs || allowNonRtDs) {
            if (!allowBuffers) {
                heapDesc.Flags |= D3D12_HEAP_FLAG_DENY_BUFFERS;
            }
            if (!allowRtDs) {
                heapDesc.Flags |= D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES;
            }
            if (!allowNonRtDs) {
                heapDesc.Flags |= D3D12_HEAP_FLAG_DENY_NON_RT_DS_TEXTURES;
            }
        }

        if (pResource &&
            resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            status = pDevice->pDevice->CreateCommittedResource(&heapDesc.Properties, D3D12_HEAP_FLAG_NONE,
                                                               &resourceDesc, initialState, pClearValue,
                                                               IID_PPV_ARGS(&pResource->pResource));
            if (FAILED(status)) {
                goto failure;
            }

            if (pHeapArgs->Flags & D3D12DDI_HEAP_FLAG_PRIMARY) {
                status = QcdxCreatePresentSurface(pDevice, hRuntimeResource, &resourceDesc,
                                                   &pResource->pSurface);
                if (FAILED(status)) {
                    goto failure;
                }
            }
            /* Flip swapchain backbuffers and shared RT textures omit D3D12DDI_HEAP_FLAG_PRIMARY. */
            else if (hRuntimeResource.handle &&
                     resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                     resourceDesc.DepthOrArraySize == 1 &&
                     resourceDesc.MipLevels == 1 &&
                     resourceDesc.SampleDesc.Count == 1 &&
                     (resourceDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
                status = QcdxCreatePresentSurface(pDevice, hRuntimeResource, &resourceDesc,
                                                   &pResource->pSurface);
                if (FAILED(status) && status != DXGI_ERROR_UNSUPPORTED && status != E_OUTOFMEMORY) {
                    goto failure;
                }
            }

            pResource->pHeap = pHeap;
            pHeap->pMappedResource = pResource->pResource;
            pHeap->pMappedResource->AddRef();
            return S_OK;
        }

        if (heapDesc.SizeInBytes == (std::numeric_limits<UINT64>::max)() &&
            pResource) {
            allocationInfo = pDevice->pDevice->GetResourceAllocationInfo(0, 1, &resourceDesc);
            heapDesc.SizeInBytes = allocationInfo.SizeInBytes;
            heapDesc.Alignment = allocationInfo.Alignment;
        }

        status = pDevice->pDevice->CreateHeap(&heapDesc, IID_PPV_ARGS(&pHeap->pHeap));
        if (FAILED(status)) {
            goto failure;
        }

        pHeap->sizeInBytes = heapDesc.SizeInBytes;
        pHeap->cpuAccessible = heapDesc.Properties.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
        pHeap->allowBuffers = allowBuffers || (!allowRtDs && !allowNonRtDs);
    }
    else {
        pParent = static_cast<QcdxResource *>(
            pResourceArgs->ReuseBufferGPUVA.BaseAddress.UMD.hResource.pDrvPrivate);
        if (pParent) {
            if (!pParent->pHeap ||
                pResourceArgs->ReuseBufferGPUVA.BaseAddress.UMD.Offset >
                    (std::numeric_limits<UINT64>::max)() - pParent->heapOffset) {
                status = E_INVALIDARG;
                goto failure;
            }

            pHeap = pParent->pHeap;
            heapOffset = pParent->heapOffset + pResourceArgs->ReuseBufferGPUVA.BaseAddress.UMD.Offset;
        }
        else {
            pHeap = static_cast<QcdxHeap *>(hHeap.pDrvPrivate);
            if (!pHeap ||
                !pHeap->pHeap) {
                status = E_INVALIDARG;
                goto failure;
            }

            heapOffset = pResourceArgs->ReuseBufferGPUVA.BaseAddress.UMD.Offset;
        }
    }

    if (pResource) {
        status = pDevice->pDevice->CreatePlacedResource(pHeap->pHeap, heapOffset, &resourceDesc, initialState,
                                                        pClearValue, IID_PPV_ARGS(&pResource->pResource));
        if (FAILED(status)) {
            goto failure;
        }

        pResource->pHeap = pHeap;
        pResource->heapOffset = heapOffset;
        if (pHeapArgs) {
            pHeap->pMappedResource = pResource->pResource;
            pHeap->pMappedResource->AddRef();
        }
    }

    return S_OK;

failure:
    QcdxLogFailure(pDevice, "heap-resource-create", status);
    if (pHeapArgs &&
        pHeap) {
        if (pHeap->pHeap) {
            pHeap->pHeap->Release();
        }

        pHeap->~QcdxHeap();
    }
    if (pResource) {
        if (pResource->pResource) {
            pResource->pResource->Release();
        }

        pResource->~QcdxResource();
    }

    return status;
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxDestroyHeapAndResource(
    _In_ D3D12DDI_HDEVICE   hDevice,
    _In_ D3D12DDI_HHEAP     hHeap,
    _In_ D3D12DDI_HRESOURCE hResource
    )
{
    QcdxResource *pResource = static_cast<QcdxResource *>(hResource.pDrvPrivate);
    QcdxHeap     *pHeap = static_cast<QcdxHeap *>(hHeap.pDrvPrivate);

    UNREFERENCED_PARAMETER(hDevice);
    if (pResource) {
        pResource->pResource->Release();
        pResource->~QcdxResource();
    }
    if (pHeap) {
        if (pHeap->pMappedResource) {
            pHeap->pMappedResource->Release();
        }

        if (pHeap->pHeap) {
            pHeap->pHeap->Release();
        }

        pHeap->~QcdxHeap();
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxMapHeap(
    _In_ D3D12DDI_HDEVICE hDevice,
    _In_ D3D12DDI_HHEAP   hHeap,
    _Outptr_ VOID       **ppData
    )
{
    QcdxDevice         *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    QcdxHeap           *pHeap = static_cast<QcdxHeap *>(hHeap.pDrvPrivate);
    D3D12_RESOURCE_DESC bufferDesc = {};
    HRESULT             status;

    if (!ppData) {
        return E_INVALIDARG;
    }

    *ppData = nullptr;
    if (!pDevice ||
        !pHeap) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    if (!pHeap->pMappedResource &&
        pHeap->pHeap &&
        pHeap->cpuAccessible &&
        pHeap->allowBuffers &&
        pHeap->sizeInBytes) {
        bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bufferDesc.Width = pHeap->sizeInBytes;
        bufferDesc.Height = 1;
        bufferDesc.DepthOrArraySize = 1;
        bufferDesc.MipLevels = 1;
        bufferDesc.Format = DXGI_FORMAT_UNKNOWN;
        bufferDesc.SampleDesc.Count = 1;
        bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        status = pDevice->pDevice->CreatePlacedResource(pHeap->pHeap, 0, &bufferDesc,
                                                        D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                        IID_PPV_ARGS(&pHeap->pMappedResource));
        if (FAILED(status)) {
            return status;
        }
    }

    if (!pHeap->pMappedResource ||
        pHeap->pMappedResource->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    return pHeap->pMappedResource->Map(0, nullptr, ppData);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxUnmapHeap(
    _In_ D3D12DDI_HDEVICE hDevice,
    _In_ D3D12DDI_HHEAP   hHeap
    )
{
    QcdxHeap *pHeap = static_cast<QcdxHeap *>(hHeap.pDrvPrivate);

    UNREFERENCED_PARAMETER(hDevice);
    if (pHeap &&
        pHeap->pMappedResource) {
        pHeap->pMappedResource->Unmap(0, nullptr);
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static D3D12DDI_GPU_VIRTUAL_ADDRESS APIENTRY
QcdxGetResourceAddress(
    _In_ D3D12DDI_HDEVICE   hDevice,
    _In_ D3D12DDI_HRESOURCE hResource
    )
{
    QcdxResource *pResource = static_cast<QcdxResource *>(hResource.pDrvPrivate);

    UNREFERENCED_PARAMETER(hDevice);
    return pResource->pResource->GetGPUVirtualAddress();
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxCheckAllocationInfo(
    _In_ D3D12DDI_HDEVICE                         hDevice,
    _In_ const D3D12DDIARG_CREATERESOURCE_0003   *pArgs,
    _In_ D3D12DDI_RESOURCE_OPTIMIZATION_FLAGS     flags,
    _In_ UINT32                                   alignment,
    _In_ UINT                                     nodeMask,
    _Out_ D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *pInfo
    )
{
    QcdxDevice *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);

    D3D12_RESOURCE_DESC            desc = {};
    D3D12_RESOURCE_ALLOCATION_INFO info = {};

    UNREFERENCED_PARAMETER(flags);
    *pInfo = {};
    pInfo->AdditionalDataHeaderAlignment = 1;
    pInfo->AdditionalDataAlignment = 1;
    if (!pArgs) {
        pDevice->pCallbacks->pfnSetErrorCb(pDevice->hRuntimeDevice, E_INVALIDARG);
        return;
    }

    desc = QcdxResourceDescription(pArgs);
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        pInfo->ResourceDataSize = desc.Width;
        pInfo->ResourceDataAlignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        pInfo->Layout = D3D12DDI_TL_ROW_MAJOR;
        return;
    }

    desc.Alignment = alignment;
    info = pDevice->pDevice->GetResourceAllocationInfo(nodeMask, 1, &desc);
    pInfo->ResourceDataSize = info.SizeInBytes;
    pInfo->ResourceDataAlignment = static_cast<UINT32>(info.Alignment);
    pInfo->Layout = pArgs->Layout;
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxCheckExistingAllocationInfo(
    _In_ D3D12DDI_HDEVICE                         hDevice,
    _In_ D3D12DDI_HRESOURCE                       hResource,
    _Out_ D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *pInfo
    )
{
    QcdxResource                   *pResource = static_cast<QcdxResource *>(hResource.pDrvPrivate);
    D3D12_RESOURCE_DESC             desc = pResource->pResource->GetDesc();
    D3D12DDIARG_CREATERESOURCE_0003 args = {};

    args.ResourceType = static_cast<D3D12DDI_RESOURCE_TYPE>(desc.Dimension);
    args.Width = desc.Width;
    args.Height = desc.Height;
    args.DepthOrArraySize = desc.DepthOrArraySize;
    args.MipLevels = desc.MipLevels;
    args.Format = desc.Format;
    args.SampleDesc = desc.SampleDesc;
    args.Layout = static_cast<D3D12DDI_TEXTURE_LAYOUT>(desc.Layout);
    if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) {
        args.Flags |= D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET;
    }
    if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
        args.Flags |= D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL;
    }
    if (!(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) {
        args.Flags |= D3D12DDI_RESOURCE_FLAG_0003_SHADER_RESOURCE;
    }
    if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) {
        args.Flags |= D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS;
    }
    if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) {
        args.Flags |= D3D12DDI_RESOURCE_FLAG_0003_SIMULTANEOUS_ACCESS;
    }
    QcdxCheckAllocationInfo(hDevice, &args, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 0, pInfo);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxCheckSubresourceInfo(
    _In_ D3D12DDI_HDEVICE            hDevice,
    _In_ D3D12DDI_HRESOURCE          hResource,
    _In_ UINT                        subresource,
    _Out_ D3D12DDI_SUBRESOURCE_INFO *pInfo
    )
{
    QcdxDevice         *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    QcdxResource       *pResource = static_cast<QcdxResource *>(hResource.pDrvPrivate);
    D3D12_RESOURCE_DESC desc = pResource->pResource->GetDesc();

    *pInfo = {};
    if (subresource ||
        desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        pDevice->pCallbacks->pfnSetErrorCb(pDevice->hRuntimeDevice, DXGI_ERROR_UNSUPPORTED);
        return;
    }

    pInfo->Offset = pResource->heapOffset;
    pInfo->RowStride = desc.Width;
    pInfo->DepthStride = desc.Width;
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxGetMipPacking(
    _In_ D3D12DDI_HDEVICE   hDevice,
    _In_ D3D12DDI_HRESOURCE hResource,
    _Out_ UINT             *pPackedMips,
    _Out_ UINT             *pPackedTiles
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(hResource);
    *pPackedMips = 0;
    *pPackedTiles = 0;
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT
QcdxGetPageableObjects(
    _In_ UINT                                        count,
    _In_reads_(count) const D3D12DDI_HANDLE_AND_TYPE *pObjects,
    _Out_ std::vector<ID3D12Pageable *>              *pPageables
    )
{
    UINT index;

    if (count && !pObjects) {
        return E_INVALIDARG;
    }

    try {
        pPageables->resize(count);
    }
    catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
    }

    for (index = 0; index < count; ++index) {
        if (!pObjects[index].Handle) {
            return E_INVALIDARG;
        }

        switch (pObjects[index].Type) {
        case D3D12DDI_HT_HEAP: {
            QcdxHeap *pHeap = static_cast<QcdxHeap *>(pObjects[index].Handle);

            (*pPageables)[index] = pHeap->pHeap ? static_cast<ID3D12Pageable *>(pHeap->pHeap)
                                                : static_cast<ID3D12Pageable *>(pHeap->pMappedResource);
            break;
        }
        case D3D12DDI_HT_0012_RESOURCE:
            (*pPageables)[index] = static_cast<QcdxResource *>(pObjects[index].Handle)->pResource;
            break;
        case D3D12DDI_HT_DESCRIPTOR_HEAP:
            (*pPageables)[index] = static_cast<QcdxDescriptorHeap *>(pObjects[index].Handle)->pHeap;
            break;
        case D3D12DDI_HT_QUERY_HEAP:
            (*pPageables)[index] = static_cast<QcdxQueryHeap *>(pObjects[index].Handle)->pHeap;
            break;
        case D3D12DDI_HT_COMMAND_SIGNATURE:
            (*pPageables)[index] = static_cast<QcdxCommandSignature *>(pObjects[index].Handle)->pSignature;
            break;
        case D3D12DDI_HT_PIPELINE_STATE:
            (*pPageables)[index] = static_cast<QcdxPipeline *>(pObjects[index].Handle)->pState;
            break;
        default:
            return E_INVALIDARG;
        }
        if (!(*pPageables)[index]) {
            return E_INVALIDARG;
        }
    }

    return S_OK;
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxMakeResident(
    _In_ D3D12DDI_HDEVICE                  hDevice,
    _Inout_ D3D12DDIARG_MAKERESIDENT_0001 *pArgs
    )
{
    QcdxDevice                   *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    std::vector<ID3D12Pageable *> objects;
    UINT                          index;
    HRESULT                       status;

    if (!pDevice ||
        !pArgs ||
        pArgs->NumAdapters != 1 ||
        !pArgs->pPagingFenceValue) {
        return E_INVALIDARG;
    }

    pArgs->WaitMask = 0;
    for (index = 0; index < pArgs->NumAdapters; ++index) {
        pArgs->pPagingFenceValue[index] = 0;
    }

    status = QcdxGetPageableObjects(pArgs->NumObjects, pArgs->pObjects, &objects);
    if (FAILED(status)) {
        return status;
    }

    return pDevice->pDevice->MakeResident(pArgs->NumObjects, objects.data());
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxEvict(
    _In_ D3D12DDI_HDEVICE        hDevice,
    _In_ const D3D12DDIARG_EVICT *pArgs
    )
{
    QcdxDevice                   *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    std::vector<ID3D12Pageable *> objects;
    HRESULT                       status;

    if (!pDevice ||
        !pArgs) {
        return E_INVALIDARG;
    }

    status = QcdxGetPageableObjects(pArgs->NumObjects, pArgs->pObjects, &objects);
    if (FAILED(status)) {
        return status;
    }

    return pDevice->pDevice->Evict(pArgs->NumObjects, objects.data());
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxOfferResources(
    _In_ D3D12DDI_HDEVICE                 hDevice,
    _In_ const D3D12DDIARG_OFFERRESOURCES *pArgs
    )
{
    std::vector<ID3D12Pageable *> objects;

    if (!hDevice.pDrvPrivate ||
        !pArgs) {
        return E_INVALIDARG;
    }

    /* Retain offered allocations until the backend can discard individual resources. */
    return QcdxGetPageableObjects(pArgs->NumObjects, pArgs->pObjects, &objects);
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxReclaimResources(
    _In_ D3D12DDI_HDEVICE                      hDevice,
    _Inout_ D3D12DDIARG_RECLAIMRESOURCES_0001 *pArgs
    )
{
    QcdxDevice                   *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    std::vector<ID3D12Pageable *> objects;
    UINT                          index;
    HRESULT                       status;

    if (!pDevice ||
        !pArgs ||
        pArgs->NumAdapters != 1 ||
        !pArgs->pPagingFenceValue ||
        (pArgs->NumObjects && !pArgs->pDiscarded)) {
        return E_INVALIDARG;
    }

    pArgs->WaitMask = 0;
    pArgs->pPagingFenceValue[0] = 0;
    status = QcdxGetPageableObjects(pArgs->NumObjects, pArgs->pObjects, &objects);
    if (FAILED(status)) {
        return status;
    }

    status = pDevice->pDevice->MakeResident(pArgs->NumObjects, objects.data());
    if (FAILED(status)) {
        return status;
    }

    for (index = 0; index < pArgs->NumObjects; ++index) {
        pArgs->pDiscarded[index] = FALSE;
    }

    return S_OK;
}

_Use_decl_annotations_
VOID
QcdxFillResourceTable(
    D3D12DDI_DEVICE_FUNCS_CORE_0040 *pTable
    )
{
    pTable->pfnMakeResident = QcdxMakeResident;
    pTable->pfnEvict = QcdxEvict;
    pTable->pfnOfferResources = QcdxOfferResources;
    pTable->pfnReclaimResources = QcdxReclaimResources;
    pTable->pfnCalcPrivateHeapAndResourceSizes = QcdxCalcHeapAndResourceSizes;
    pTable->pfnCreateHeapAndResource = QcdxCreateHeapAndResource;
    pTable->pfnDestroyHeapAndResource = QcdxDestroyHeapAndResource;
    pTable->pfnMapHeap = QcdxMapHeap;
    pTable->pfnUnmapHeap = QcdxUnmapHeap;
    pTable->pfnCheckResourceVirtualAddress = QcdxGetResourceAddress;
    pTable->pfnCheckResourceAllocationInfo = QcdxCheckAllocationInfo;
    pTable->pfnCheckExistingResourceAllocationInfo = QcdxCheckExistingAllocationInfo;
    pTable->pfnCheckSubresourceInfo = QcdxCheckSubresourceInfo;
    pTable->pfnGetMipPacking = QcdxGetMipPacking;
}
