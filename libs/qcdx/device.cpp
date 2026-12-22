/* Answer runtime format and node queries from the selected vkd3d device. */
#include "qcdx_d3d12.h"
#include <cstring>

struct QcdxFormatBit
{
    UINT api;
    UINT ddi;
};

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxCheckFormatSupport(
    _In_ D3D12DDI_HDEVICE hDevice,
    _In_ DXGI_FORMAT      format,
    _Out_ UINT           *pSupport
    )
{
    static CONST QcdxFormatBit FormatBits[] = {
        {D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE, D3D12DDI_FORMAT_SUPPORT_SHADER_SAMPLE},
        {D3D12_FORMAT_SUPPORT1_RENDER_TARGET, D3D12DDI_FORMAT_SUPPORT_RENDERTARGET},
        {D3D12_FORMAT_SUPPORT1_BLENDABLE, D3D12DDI_FORMAT_SUPPORT_BLENDABLE},
        {D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RENDERTARGET, D3D12DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET},
        {D3D12_FORMAT_SUPPORT1_MULTISAMPLE_LOAD, D3D12DDI_FORMAT_SUPPORT_MULTISAMPLE_LOAD},
        {D3D12_FORMAT_SUPPORT1_IA_VERTEX_BUFFER, D3D12DDI_FORMAT_SUPPORT_VERTEX_BUFFER},
        {D3D12_FORMAT_SUPPORT1_BUFFER, D3D12DDI_FORMAT_SUPPORT_BUFFER},
        {D3D12_FORMAT_SUPPORT1_SHADER_GATHER, D3D12DDI_FORMAT_SUPPORT_SHADER_GATHER},
        {D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW, D3D12DDI_FORMAT_SUPPORT_UAV_WRITES},
        {0, 0}};
    QcdxDevice                       *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support = {};
    HRESULT                           status;

    *pSupport = 0;
    support.Format = format;
    status = pDevice->pDevice->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support));
    if (FAILED(status)) {
        if (format == DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM) {
            *pSupport = D3D12DDI_FORMAT_SUPPORT_NOT_SUPPORTED;
        }

        return;
    }

    for (const QcdxFormatBit *pBit = FormatBits; pBit->api; ++pBit) {
        if (support.Support1 & pBit->api) {
            *pSupport |= pBit->ddi;
        }
    }
    if (support.Support2 & D3D12_FORMAT_SUPPORT2_OUTPUT_MERGER_LOGIC_OP) {
        *pSupport |= D3D12DDI_FORMAT_SUPPORT_OUTPUT_MERGER_LOGIC_OP;
    }
    if (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) {
        *pSupport |= D3D12DDI_FORMAT_SUPPORT_UAV_READS;
    }
    if (support.Support1 & D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL) {
        *pSupport &= ~(D3D12DDI_FORMAT_SUPPORT_RENDERTARGET | D3D12DDI_FORMAT_SUPPORT_BLENDABLE);
    }
    switch (format) {
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        *pSupport &= D3D12DDI_FORMAT_SUPPORT_SHADER_SAMPLE | D3D12DDI_FORMAT_SUPPORT_MULTISAMPLE_LOAD |
                     D3D12DDI_FORMAT_SUPPORT_SHADER_GATHER;
        break;
    default:
        break;
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxCheckMultisampleQuality(
    _In_ D3D12DDI_HDEVICE                         hDevice,
    _In_ DXGI_FORMAT                              format,
    _In_ UINT                                     sampleCount,
    _In_ D3D12DDI_MULTISAMPLE_QUALITY_LEVEL_FLAGS flags,
    _Out_ UINT                                   *pLevels
    )
{
    QcdxDevice                                   *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS levels = {};
    HRESULT                                       status;

    levels.Format = format;
    levels.SampleCount = sampleCount;
    levels.Flags = static_cast<D3D12_MULTISAMPLE_QUALITY_LEVEL_FLAGS>(flags);
    status = pDevice->pDevice->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &levels,
                                                   sizeof(levels));
    *pLevels = SUCCEEDED(status) ? levels.NumQualityLevels : 0;
    switch (format) {
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        *pLevels = 0;
        break;
    default:
        break;
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static UINT APIENTRY
QcdxGetPhysicalAdapterMask(
    _In_ D3D12DDI_HDEVICE hDevice
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    return 1;
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxQueryNodeMap(
    _In_ D3D12DDI_HDEVICE     hDevice,
    _In_ UINT                 count,
    _Out_writes_(count) UINT *pMap
    )
{
    UINT index;

    UNREFERENCED_PARAMETER(hDevice);
    for (index = 0; index < count; ++index) {
        pMap[index] = index == 0 ? 0 : D3D12DDI_NODE_MAP_HIDE_NODE;
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static UINT APIENTRY
QcdxGetPresentPrivateDataSize(
    _In_ D3D12DDI_HDEVICE                hDevice,
    _In_ const D3D12DDIARG_PRESENT_0001 *pArgs
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pArgs);
    return 0;
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxRetrieveShaderComment(
    _In_ D3D12DDI_HDEVICE                hDevice,
    _In_ D3D12DDI_HPIPELINESTATE         hPipeline,
    _Out_writes_z_(*pCharacters) WCHAR *pBuffer,
    _Inout_ SIZE_T                     *pCharacters
    )
{
    static CONST WCHAR Comment[] = L"QCDX vkd3d D3D12 pipeline";
    SIZE_T capacity;

    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(hPipeline);
    if (!pCharacters) {
        return E_INVALIDARG;
    }

    capacity = *pCharacters;
    *pCharacters = ARRAYSIZE(Comment);
    if (!pBuffer) {
        return S_OK;
    }
    if (capacity < ARRAYSIZE(Comment)) {
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    }

    std::memcpy(pBuffer, Comment, sizeof(Comment));
    return S_OK;
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxGetDebugAllocationInfo(
    _In_ D3D12DDI_HDEVICE                        hDevice,
    _In_ D3D12DDI_HANDLE_AND_TYPE                object,
    _Inout_ UINT                               *pVirtualCount,
    _Out_writes_opt_(*pVirtualCount)
        D3D12DDI_DEBUG_VIRTUAL_ADDRESS_ALLOCATION_INFO_0012 *pVirtualInfos,
    _Inout_ UINT                               *pKernelCount,
    _Out_writes_opt_(*pKernelCount) D3D12DDI_DEBUG_KMT_ALLOCATION_INFO_0014 *pKernelInfos
    )
{
    QcdxResource *pResource = nullptr;
    UINT64        address = 0;
    UINT          virtualCapacity = *pVirtualCount;
    UINT          kernelCapacity = *pKernelCount;
    D3DKMT_HANDLE allocation = 0;
    D3D10DDI_HRESOURCE hResource = {};

    if (object.Type == D3D12DDI_HT_0012_RESOURCE && object.Handle) {
        pResource = static_cast<QcdxResource *>(object.Handle);
        address = pResource->pResource->GetGPUVirtualAddress();
        hResource.pDrvPrivate = object.Handle;
        allocation = QcdxGetPresentAllocation(hResource);
    }

    *pVirtualCount = address ? 1 : 0;
    if (address && pVirtualInfos && virtualCapacity) {
        pVirtualInfos[0] = {};
        pVirtualInfos[0].StartAddress = address;
        pVirtualInfos[0].EndAddress = address + pResource->pResource->GetDesc().Width - 1;
    }

    *pKernelCount = allocation ? 1 : 0;
    if (allocation && pKernelInfos && kernelCapacity) {
        pKernelInfos[0] = {};
        pKernelInfos[0].hAllocation = allocation;
        pKernelInfos[0].Size = QcdxGetPresentAllocationSize(hResource);
    }

    UNREFERENCED_PARAMETER(hDevice);
}

_Use_decl_annotations_
VOID
QcdxFillDeviceTable(
    D3D12DDI_DEVICE_FUNCS_CORE_0040 *pTable
    )
{
    pTable->pfnRetrieveShaderComment = QcdxRetrieveShaderComment;
    pTable->pfnGetDebugAllocationInfo = QcdxGetDebugAllocationInfo;
    pTable->pfnCheckFormatSupport = QcdxCheckFormatSupport;
    pTable->pfnCheckMultisampleQualityLevels = QcdxCheckMultisampleQuality;
    pTable->pfnGetImplicitPhysicalAdapterMask = QcdxGetPhysicalAdapterMask;
    pTable->pfnQueryNodeMap = QcdxQueryNodeMap;
    pTable->pfnGetPresentPrivateDriverDataSize = QcdxGetPresentPrivateDataSize;
}
