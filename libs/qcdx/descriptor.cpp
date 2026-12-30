/* Translate D3D12 DDI descriptor heaps and render-target views. */
#include "qcdx_d3d12.h"
#include <new>
#include <cstring>
#include <vector>

_IRQL_requires_(PASSIVE_LEVEL)
static SIZE_T APIENTRY
QcdxCalcDescriptorHeapSize(
    _In_ D3D12DDI_HDEVICE                               hDevice,
    _In_ const D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 *pArgs
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pArgs);
    return sizeof(QcdxDescriptorHeap);
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxCreateDescriptorHeap(
    _In_ D3D12DDI_HDEVICE                               hDevice,
    _In_ const D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 *pArgs,
    _In_ D3D12DDI_HDESCRIPTORHEAP                       hHeap
    )
{
    QcdxDevice                *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    QcdxDescriptorHeap        *pHeap;
    D3D12_DESCRIPTOR_HEAP_DESC desc = {};
    HRESULT                    status;

    if (!pArgs ||
        !hHeap.pDrvPrivate ||
        pArgs->Type >= D3D12DDI_DESCRIPTOR_HEAP_TYPE_NUM_TYPES) {
        return E_INVALIDARG;
    }

    pHeap = new (hHeap.pDrvPrivate) QcdxDescriptorHeap{};
    desc.Type = static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(pArgs->Type);
    desc.NumDescriptors = pArgs->NumDescriptors;
    desc.NodeMask = pArgs->NodeMask;
    if (pArgs->Flags & D3D12DDI_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) {
        desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    }

    status = pDevice->pDevice->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&pHeap->pHeap));
    if (FAILED(status)) {
        QcdxLogFailure(pHeap, "descriptor-heap-create", status);
        pHeap->~QcdxDescriptorHeap();
    }

    return status;
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxDestroyDescriptorHeap(
    _In_ D3D12DDI_HDEVICE         hDevice,
    _In_ D3D12DDI_HDESCRIPTORHEAP hHeap
    )
{
    QcdxDescriptorHeap *pHeap = static_cast<QcdxDescriptorHeap *>(hHeap.pDrvPrivate);

    UNREFERENCED_PARAMETER(hDevice);
    pHeap->pHeap->Release();
    pHeap->~QcdxDescriptorHeap();
}

_IRQL_requires_(PASSIVE_LEVEL)
static UINT APIENTRY
QcdxGetDescriptorSize(
    _In_ D3D12DDI_HDEVICE              hDevice,
    _In_ D3D12DDI_DESCRIPTOR_HEAP_TYPE type
    )
{
    QcdxDevice *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);

    return pDevice->pDevice->GetDescriptorHandleIncrementSize(static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(type));
}

_IRQL_requires_(PASSIVE_LEVEL)
static D3D12DDI_CPU_DESCRIPTOR_HANDLE APIENTRY
QcdxGetCpuDescriptorStart(
    _In_ D3D12DDI_HDEVICE         hDevice,
    _In_ D3D12DDI_HDESCRIPTORHEAP hHeap
    )
{
    QcdxDescriptorHeap            *pHeap = static_cast<QcdxDescriptorHeap *>(hHeap.pDrvPrivate);
    D3D12DDI_CPU_DESCRIPTOR_HANDLE handle = {};

    UNREFERENCED_PARAMETER(hDevice);
    handle.ptr = pHeap->pHeap->GetCPUDescriptorHandleForHeapStart().ptr;
    return handle;
}

_IRQL_requires_(PASSIVE_LEVEL)
static D3D12DDI_GPU_DESCRIPTOR_HANDLE APIENTRY
QcdxGetGpuDescriptorStart(
    _In_ D3D12DDI_HDEVICE         hDevice,
    _In_ D3D12DDI_HDESCRIPTORHEAP hHeap
    )
{
    QcdxDescriptorHeap            *pHeap = static_cast<QcdxDescriptorHeap *>(hHeap.pDrvPrivate);
    D3D12DDI_GPU_DESCRIPTOR_HANDLE handle = {};

    UNREFERENCED_PARAMETER(hDevice);
    handle.ptr = pHeap->pHeap->GetGPUDescriptorHandleForHeapStart().ptr;
    return handle;
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxCreateRenderTargetView(
    _In_ D3D12DDI_HDEVICE                                  hDevice,
    _In_ const D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002 *pArgs,
    _In_ D3D12DDI_CPU_DESCRIPTOR_HANDLE                    destination
    )
{
    QcdxDevice                   *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    QcdxResource                 *pResource = static_cast<QcdxResource *>(pArgs->hDrvResource.pDrvPrivate);
    D3D12_RENDER_TARGET_VIEW_DESC desc = {};
    D3D12_RESOURCE_DESC           resourceDesc = {};

    desc.Format = pArgs->Format;
    if (pResource) {
        resourceDesc = pResource->pResource->GetDesc();
    }

    const BOOL singleSlice = !pResource || resourceDesc.DepthOrArraySize <= 1;

    switch (pArgs->ResourceDimension) {
    case D3D12DDI_RD_BUFFER:
        desc.ViewDimension = D3D12_RTV_DIMENSION_BUFFER;
        desc.Buffer.FirstElement = pArgs->Buffer.FirstElement;
        desc.Buffer.NumElements = pArgs->Buffer.NumElements;
        break;
    case D3D12DDI_RD_TEXTURE1D:
        if (singleSlice && pArgs->Tex1D.FirstArraySlice == 0 &&
            (pArgs->Tex1D.ArraySize <= 1 || pArgs->Tex1D.ArraySize == ~0u)) {
            desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1D;
            desc.Texture1D.MipSlice = pArgs->Tex1D.MipSlice;
        }
        else {
            desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1DARRAY;
            desc.Texture1DArray.MipSlice = pArgs->Tex1D.MipSlice;
            desc.Texture1DArray.FirstArraySlice = pArgs->Tex1D.FirstArraySlice;
            desc.Texture1DArray.ArraySize = pArgs->Tex1D.ArraySize;
        }
        break;
    case D3D12DDI_RD_TEXTURE2D:
        if (resourceDesc.SampleDesc.Count > 1) {
            if (singleSlice && pArgs->Tex2D.FirstArraySlice == 0 &&
                (pArgs->Tex2D.ArraySize <= 1 || pArgs->Tex2D.ArraySize == ~0u)) {
                desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
            }
            else {
                desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
                desc.Texture2DMSArray.FirstArraySlice = pArgs->Tex2D.FirstArraySlice;
                desc.Texture2DMSArray.ArraySize = pArgs->Tex2D.ArraySize;
            }
        }
        else if (singleSlice && pArgs->Tex2D.FirstArraySlice == 0 &&
                 (pArgs->Tex2D.ArraySize <= 1 || pArgs->Tex2D.ArraySize == ~0u)) {
            desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            desc.Texture2D.MipSlice = pArgs->Tex2D.MipSlice;
            desc.Texture2D.PlaneSlice = pArgs->Tex2D.PlaneSlice;
        }
        else {
            desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
            desc.Texture2DArray.MipSlice = pArgs->Tex2D.MipSlice;
            desc.Texture2DArray.FirstArraySlice = pArgs->Tex2D.FirstArraySlice;
            desc.Texture2DArray.ArraySize = pArgs->Tex2D.ArraySize;
            desc.Texture2DArray.PlaneSlice = pArgs->Tex2D.PlaneSlice;
        }
        break;
    case D3D12DDI_RD_TEXTURECUBE:
        desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
        desc.Texture2DArray.MipSlice = pArgs->TexCube.MipSlice;
        desc.Texture2DArray.FirstArraySlice = pArgs->TexCube.FirstArraySlice;
        desc.Texture2DArray.ArraySize = pArgs->TexCube.ArraySize;
        break;
    case D3D12DDI_RD_TEXTURE3D:
        desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
        desc.Texture3D.MipSlice = pArgs->Tex3D.MipSlice;
        desc.Texture3D.FirstWSlice = pArgs->Tex3D.FirstW;
        desc.Texture3D.WSize = pArgs->Tex3D.WSize;
        break;
    default:
        pDevice->pCallbacks->pfnSetErrorCb(pDevice->hRuntimeDevice, E_INVALIDARG);
        return;
    }

    pDevice->pDevice->CreateRenderTargetView(pResource ? pResource->pResource : nullptr, &desc,
                                             {destination.ptr});
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxCopyDescriptorsSimple(
    _In_ D3D12DDI_HDEVICE               hDevice,
    _In_ UINT                           count,
    _In_ D3D12DDI_CPU_DESCRIPTOR_HANDLE destination,
    _In_ D3D12DDI_CPU_DESCRIPTOR_HANDLE source,
    _In_ D3D12DDI_DESCRIPTOR_HEAP_TYPE  type
    )
{
    QcdxDevice *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);

    pDevice->pDevice->CopyDescriptorsSimple(count, {destination.ptr}, {source.ptr},
                                            static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(type));
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxCreateConstantBufferView(
    _In_ D3D12DDI_HDEVICE                          hDevice,
    _In_ const D3D12DDI_CONSTANT_BUFFER_VIEW_DESC *pArgs,
    _In_ D3D12DDI_CPU_DESCRIPTOR_HANDLE            destination
    )
{
    QcdxDevice                     *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    D3D12_CONSTANT_BUFFER_VIEW_DESC desc = {pArgs->BufferLocation, pArgs->SizeInBytes};

    pDevice->pDevice->CreateConstantBufferView(&desc, {destination.ptr});
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxCreateSampler(
    _In_ D3D12DDI_HDEVICE                  hDevice,
    _In_ const D3D12DDIARG_CREATE_SAMPLER *pArgs,
    _In_ D3D12DDI_CPU_DESCRIPTOR_HANDLE    destination
    )
{
    QcdxDevice                  *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    const D3D12DDI_SAMPLER_DESC *pSampler = pArgs->pSamplerDesc;
    D3D12_SAMPLER_DESC           desc = {};

    desc.Filter = static_cast<D3D12_FILTER>(pSampler->Filter);
    desc.AddressU = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(pSampler->AddressU);
    desc.AddressV = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(pSampler->AddressV);
    desc.AddressW = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(pSampler->AddressW);
    desc.MipLODBias = pSampler->MipLODBias;
    desc.MaxAnisotropy = pSampler->MaxAnisotropy;
    desc.ComparisonFunc = static_cast<D3D12_COMPARISON_FUNC>(pSampler->ComparisonFunc);
    std::memcpy(desc.BorderColor, pSampler->BorderColor, sizeof(desc.BorderColor));
    desc.MinLOD = pSampler->MinLOD;
    desc.MaxLOD = pSampler->MaxLOD;
    pDevice->pDevice->CreateSampler(&desc, {destination.ptr});
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxCreateShaderResourceView(
    _In_ D3D12DDI_HDEVICE                                    hDevice,
    _In_ const D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 *pArgs,
    _In_ D3D12DDI_CPU_DESCRIPTOR_HANDLE                      destination
    )
{
    QcdxDevice                     *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    QcdxResource                   *pResource = static_cast<QcdxResource *>(pArgs->hDrvResource.pDrvPrivate);
    D3D12_SHADER_RESOURCE_VIEW_DESC desc = {};
    D3D12_RESOURCE_DESC             resourceDesc = {};
    BOOL                            multisample = FALSE;
    BOOL                            singleSlice = TRUE;
    BOOL                            singleCube = TRUE;

    if (pResource) {
        resourceDesc = pResource->pResource->GetDesc();
        multisample = resourceDesc.SampleDesc.Count > 1;
        singleSlice = resourceDesc.DepthOrArraySize <= 1;
        singleCube = resourceDesc.DepthOrArraySize <= 6;
    }

    desc.Format = pArgs->Format;
    desc.Shader4ComponentMapping = pArgs->Shader4ComponentMapping;
    switch (pArgs->ResourceDimension) {
    case D3D12DDI_RD_BUFFER:
        desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        desc.Buffer = {pArgs->Buffer.FirstElement, pArgs->Buffer.NumElements,
                       pArgs->Buffer.StructureByteStride,
                       static_cast<D3D12_BUFFER_SRV_FLAGS>(pArgs->Buffer.Flags)};
        break;
    case D3D12DDI_RD_TEXTURE1D:
        if (singleSlice && pArgs->Tex1D.FirstArraySlice == 0 &&
            (pArgs->Tex1D.ArraySize <= 1 || pArgs->Tex1D.ArraySize == ~0u)) {
            desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
            desc.Texture1D = {pArgs->Tex1D.MostDetailedMip, pArgs->Tex1D.MipLevels,
                              pArgs->Tex1D.ResourceMinLODClamp};
        }
        else {
            desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
            desc.Texture1DArray = {pArgs->Tex1D.MostDetailedMip, pArgs->Tex1D.MipLevels,
                                   pArgs->Tex1D.FirstArraySlice, pArgs->Tex1D.ArraySize,
                                   pArgs->Tex1D.ResourceMinLODClamp};
        }
        break;
    case D3D12DDI_RD_TEXTURE2D:
        if (multisample) {
            if (singleSlice && pArgs->Tex2D.FirstArraySlice == 0 &&
                (pArgs->Tex2D.ArraySize <= 1 || pArgs->Tex2D.ArraySize == ~0u)) {
                desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
            }
            else {
                desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
                desc.Texture2DMSArray = {pArgs->Tex2D.FirstArraySlice, pArgs->Tex2D.ArraySize};
            }
        }
        else if (singleSlice && pArgs->Tex2D.FirstArraySlice == 0 &&
                 (pArgs->Tex2D.ArraySize <= 1 || pArgs->Tex2D.ArraySize == ~0u)) {
            desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            desc.Texture2D = {pArgs->Tex2D.MostDetailedMip, pArgs->Tex2D.MipLevels,
                              pArgs->Tex2D.PlaneSlice, pArgs->Tex2D.ResourceMinLODClamp};
        }
        else {
            desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            desc.Texture2DArray = {pArgs->Tex2D.MostDetailedMip, pArgs->Tex2D.MipLevels,
                                   pArgs->Tex2D.FirstArraySlice, pArgs->Tex2D.ArraySize,
                                   pArgs->Tex2D.PlaneSlice,      pArgs->Tex2D.ResourceMinLODClamp};
        }
        break;
    case D3D12DDI_RD_TEXTURE3D:
        desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        desc.Texture3D = {pArgs->Tex3D.MostDetailedMip, pArgs->Tex3D.MipLevels,
                          pArgs->Tex3D.ResourceMinLODClamp};
        break;
    case D3D12DDI_RD_TEXTURECUBE:
        if (singleCube && pArgs->TexCube.First2DArrayFace == 0 &&
            (pArgs->TexCube.NumCubes <= 1 || pArgs->TexCube.NumCubes == ~0u)) {
            desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
            desc.TextureCube = {pArgs->TexCube.MostDetailedMip, pArgs->TexCube.MipLevels,
                                pArgs->TexCube.ResourceMinLODClamp};
        }
        else {
            desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
            desc.TextureCubeArray = {pArgs->TexCube.MostDetailedMip, pArgs->TexCube.MipLevels,
                                     pArgs->TexCube.First2DArrayFace, pArgs->TexCube.NumCubes,
                                     pArgs->TexCube.ResourceMinLODClamp};
        }
        break;
    default:
        pDevice->pCallbacks->pfnSetErrorCb(pDevice->hRuntimeDevice, DXGI_ERROR_UNSUPPORTED);
        return;
    }

    pDevice->pDevice->CreateShaderResourceView(pResource ? pResource->pResource : nullptr, &desc,
                                               {destination.ptr});
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxCreateUnorderedAccessView(
    _In_ D3D12DDI_HDEVICE                                     hDevice,
    _In_ const D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 *pArgs,
    _In_ D3D12DDI_CPU_DESCRIPTOR_HANDLE                       destination
    )
{
    QcdxDevice                      *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    QcdxResource                    *pResource = static_cast<QcdxResource *>(pArgs->hDrvResource.pDrvPrivate);
    QcdxResource                    *pCounter = nullptr;
    D3D12_UNORDERED_ACCESS_VIEW_DESC desc = {};
    BOOL                             singleSlice = !pResource || pResource->pResource->GetDesc().DepthOrArraySize <= 1;

    desc.Format = pArgs->Format;
    switch (pArgs->ResourceDimension) {
    case D3D12DDI_RD_BUFFER:
        desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        desc.Buffer = {pArgs->Buffer.FirstElement, pArgs->Buffer.NumElements,
                       pArgs->Buffer.StructureByteStride, pArgs->Buffer.CounterOffsetInBytes,
                       static_cast<D3D12_BUFFER_UAV_FLAGS>(pArgs->Buffer.Flags)};
        pCounter = static_cast<QcdxResource *>(pArgs->Buffer.hDrvCounterResource.pDrvPrivate);
        break;
    case D3D12DDI_RD_TEXTURE1D:
        if (singleSlice && pArgs->Tex1D.FirstArraySlice == 0 &&
            (pArgs->Tex1D.ArraySize <= 1 || pArgs->Tex1D.ArraySize == ~0u)) {
            desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1D;
            desc.Texture1D = {pArgs->Tex1D.MipSlice};
        }
        else {
            desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY;
            desc.Texture1DArray = {pArgs->Tex1D.MipSlice, pArgs->Tex1D.FirstArraySlice, pArgs->Tex1D.ArraySize};
        }
        break;
    case D3D12DDI_RD_TEXTURE2D:
        if (singleSlice && pArgs->Tex2D.FirstArraySlice == 0 &&
            (pArgs->Tex2D.ArraySize <= 1 || pArgs->Tex2D.ArraySize == ~0u)) {
            desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            desc.Texture2D = {pArgs->Tex2D.MipSlice, pArgs->Tex2D.PlaneSlice};
        }
        else {
            desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
            desc.Texture2DArray = {pArgs->Tex2D.MipSlice, pArgs->Tex2D.FirstArraySlice, pArgs->Tex2D.ArraySize,
                                   pArgs->Tex2D.PlaneSlice};
        }
        break;
    case D3D12DDI_RD_TEXTURE3D:
        desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
        desc.Texture3D = {pArgs->Tex3D.MipSlice, pArgs->Tex3D.FirstW, pArgs->Tex3D.WSize};
        break;
    default:
        pDevice->pCallbacks->pfnSetErrorCb(pDevice->hRuntimeDevice, E_INVALIDARG);
        return;
    }

    pDevice->pDevice->CreateUnorderedAccessView(pResource ? pResource->pResource : nullptr,
                                                pCounter ? pCounter->pResource : nullptr, &desc,
                                                {destination.ptr});
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxCreateDepthStencilView(
    _In_ D3D12DDI_HDEVICE                             hDevice,
    _In_ const D3D12DDIARG_CREATE_DEPTH_STENCIL_VIEW *pArgs,
    _In_ D3D12DDI_CPU_DESCRIPTOR_HANDLE               destination
    )
{
    QcdxDevice                   *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    QcdxResource                 *pResource = static_cast<QcdxResource *>(pArgs->hDrvResource.pDrvPrivate);
    D3D12_DEPTH_STENCIL_VIEW_DESC desc = {};
    D3D12_RESOURCE_DESC           resourceDesc = {};
    BOOL                          multisample = FALSE;
    BOOL                          singleSlice = TRUE;

    if (pResource) {
        resourceDesc = pResource->pResource->GetDesc();
        multisample = resourceDesc.SampleDesc.Count > 1;
        singleSlice = resourceDesc.DepthOrArraySize <= 1;
    }

    desc.Format = pArgs->Format;
    desc.Flags = static_cast<D3D12_DSV_FLAGS>(pArgs->Flags);
    switch (pArgs->ResourceDimension) {
    case D3D12DDI_RD_TEXTURE1D:
        if (singleSlice && pArgs->Tex1D.FirstArraySlice == 0 &&
            (pArgs->Tex1D.ArraySize <= 1 || pArgs->Tex1D.ArraySize == ~0u)) {
            desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1D;
            desc.Texture1D = {pArgs->Tex1D.MipSlice};
        }
        else {
            desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1DARRAY;
            desc.Texture1DArray = {pArgs->Tex1D.MipSlice, pArgs->Tex1D.FirstArraySlice, pArgs->Tex1D.ArraySize};
        }
        break;
    case D3D12DDI_RD_TEXTURE2D:
        if (multisample) {
            if (singleSlice && pArgs->Tex2D.FirstArraySlice == 0 &&
                (pArgs->Tex2D.ArraySize <= 1 || pArgs->Tex2D.ArraySize == ~0u)) {
                desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
            }
            else {
                desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
                desc.Texture2DMSArray = {pArgs->Tex2D.FirstArraySlice, pArgs->Tex2D.ArraySize};
            }
        }
        else if (singleSlice && pArgs->Tex2D.FirstArraySlice == 0 &&
                 (pArgs->Tex2D.ArraySize <= 1 || pArgs->Tex2D.ArraySize == ~0u)) {
            desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
            desc.Texture2D = {pArgs->Tex2D.MipSlice};
        }
        else {
            desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
            desc.Texture2DArray = {pArgs->Tex2D.MipSlice, pArgs->Tex2D.FirstArraySlice,
                                   pArgs->Tex2D.ArraySize};
        }
        break;
    case D3D12DDI_RD_TEXTURECUBE:
        desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
        desc.Texture2DArray = {pArgs->TexCube.MipSlice, pArgs->TexCube.FirstArraySlice,
                               pArgs->TexCube.ArraySize};
        break;
    default:
        pDevice->pCallbacks->pfnSetErrorCb(pDevice->hRuntimeDevice, E_INVALIDARG);
        return;
    }

    pDevice->pDevice->CreateDepthStencilView(pResource ? pResource->pResource : nullptr, &desc,
                                             {destination.ptr});
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxCopyDescriptors(
    _In_ D3D12DDI_HDEVICE                                              hDevice,
    _In_ UINT                                                          destinationCount,
    _In_reads_(destinationCount) const D3D12DDI_CPU_DESCRIPTOR_HANDLE *pDestinations,
    _In_reads_opt_(destinationCount) const UINT                       *pDestinationSizes,
    _In_ UINT                                                          sourceCount,
    _In_reads_(sourceCount) const D3D12DDI_CPU_DESCRIPTOR_HANDLE      *pSources,
    _In_reads_opt_(sourceCount) const UINT                            *pSourceSizes,
    _In_ D3D12DDI_DESCRIPTOR_HEAP_TYPE                                 type
    )
{
    QcdxDevice                              *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    D3D12_CPU_DESCRIPTOR_HANDLE              destinationStack[32];
    D3D12_CPU_DESCRIPTOR_HANDLE              sourceStack[32];
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> destinations;
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> sources;
    D3D12_CPU_DESCRIPTOR_HANDLE             *pDstHandles = destinationStack;
    D3D12_CPU_DESCRIPTOR_HANDLE             *pSrcHandles = sourceStack;
    UINT                                     index;

    if ((destinationCount && !pDestinations) ||
        (sourceCount && !pSources)) {
        pDevice->pCallbacks->pfnSetErrorCb(pDevice->hRuntimeDevice, E_INVALIDARG);
        return;
    }

    try {
        if (destinationCount > ARRAYSIZE(destinationStack)) {
            destinations.resize(destinationCount);
            pDstHandles = destinations.data();
        }
        if (sourceCount > ARRAYSIZE(sourceStack)) {
            sources.resize(sourceCount);
            pSrcHandles = sources.data();
        }
    }
    catch (const std::bad_alloc &) {
        pDevice->pCallbacks->pfnSetErrorCb(pDevice->hRuntimeDevice, E_OUTOFMEMORY);
        return;
    }

    for (index = 0; index < destinationCount; ++index) {
        pDstHandles[index].ptr = pDestinations[index].ptr;
    }
    for (index = 0; index < sourceCount; ++index) {
        pSrcHandles[index].ptr = pSources[index].ptr;
    }

    pDevice->pDevice->CopyDescriptors(destinationCount, pDstHandles, pDestinationSizes, sourceCount,
                                      pSrcHandles, pSourceSizes,
                                      static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(type));
}

_Use_decl_annotations_
VOID
QcdxFillDescriptorTable(
    D3D12DDI_DEVICE_FUNCS_CORE_0040 *pTable
    )
{
    pTable->pfnCalcPrivateDescriptorHeapSize = QcdxCalcDescriptorHeapSize;
    pTable->pfnCreateDescriptorHeap = QcdxCreateDescriptorHeap;
    pTable->pfnDestroyDescriptorHeap = QcdxDestroyDescriptorHeap;
    pTable->pfnGetDescriptorSizeInBytes = QcdxGetDescriptorSize;
    pTable->pfnGetCPUDescriptorHandleForHeapStart = QcdxGetCpuDescriptorStart;
    pTable->pfnGetGPUDescriptorHandleForHeapStart = QcdxGetGpuDescriptorStart;
    pTable->pfnCreateRenderTargetView = QcdxCreateRenderTargetView;
    pTable->pfnCopyDescriptorsSimple = QcdxCopyDescriptorsSimple;
    pTable->pfnCopyDescriptors = QcdxCopyDescriptors;
    pTable->pfnCreateConstantBufferView = QcdxCreateConstantBufferView;
    pTable->pfnCreateSampler = QcdxCreateSampler;
    pTable->pfnCreateShaderResourceView = QcdxCreateShaderResourceView;
    pTable->pfnCreateUnorderedAccessView = QcdxCreateUnorderedAccessView;
    pTable->pfnCreateDepthStencilView = QcdxCreateDepthStencilView;
}
