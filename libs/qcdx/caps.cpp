/* Translate capabilities queried from the selected vkd3d device to Windows DDI. */
#include "qcdx_d3d12.h"
#include <cstring>

/* The QCDX GEM backing store limits one buffer to 2 GiB. */
static constexpr UINT QCDX_BUFFER_ADDRESS_BITS = 31;

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT
QcdxCopyCaps(
    _In_ const D3D12DDIARG_GETCAPS         *pArgs,
    _In_reads_bytes_(dataBytes) const VOID *pData,
    _In_ SIZE_T                             dataBytes
    )
{
    SIZE_T copyBytes = pArgs->DataSize < dataBytes ? pArgs->DataSize : dataBytes;

    std::memset(pArgs->pData, 0, pArgs->DataSize);
    std::memcpy(pArgs->pData, pData, copyBytes);
    return S_OK;
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT
QcdxGetPipelineCaps(
    _In_ ID3D12Device              *pDevice,
    _In_ const D3D12DDIARG_GETCAPS *pArgs
    )
{
    static CONST D3D_FEATURE_LEVEL    RequestedLevels[] = {D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0,
                                                           D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D12_FEATURE_DATA_FEATURE_LEVELS levels = {};
    D3D12_FEATURE_DATA_D3D12_OPTIONS  options = {};
    D3D12DDI_3DPIPELINELEVEL          level;
    HRESULT                           status;

    levels.NumFeatureLevels = ARRAYSIZE(RequestedLevels);
    levels.pFeatureLevelsRequested = RequestedLevels;
    status = pDevice->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &levels, sizeof(levels));
    if (FAILED(status)) {
        return status;
    }

    pDevice->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options));

    level = D3D12DDI_3DPIPELINELEVEL_11_0;
    if (levels.MaxSupportedFeatureLevel >= D3D_FEATURE_LEVEL_12_1) {
        level = D3D12DDI_3DPIPELINELEVEL_12_1;
    }
    else if (levels.MaxSupportedFeatureLevel >= D3D_FEATURE_LEVEL_12_0) {
        level = D3D12DDI_3DPIPELINELEVEL_12_0;
    }
    else if (levels.MaxSupportedFeatureLevel >= D3D_FEATURE_LEVEL_11_1) {
        /* Turnip WDDM lacks sparse/ROV/conservative-raster extensions, causing vkd3d to cap at 11_1.
         * Expose 12_1 compatibility when ResourceBindingTier >= 2 and TypedUAVLoadAdditionalFormats
         * are available so modern FL 12_0/12_1 applications can initialize. */
        if (options.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_2 &&
            options.TypedUAVLoadAdditionalFormats) {
            level = D3D12DDI_3DPIPELINELEVEL_12_1;
        }
        else {
            level = D3D12DDI_3DPIPELINELEVEL_11_1;
        }
    }

    QcdxTraceInitialization(pDevice, "pipeline-level", levels.MaxSupportedFeatureLevel,
                            static_cast<UINT64>(level),
                            (static_cast<UINT64>(options.ResourceBindingTier) << 16) |
                                (static_cast<UINT64>(options.TiledResourcesTier) << 8) |
                                (options.TypedUAVLoadAdditionalFormats ? 1ULL : 0ULL) |
                                (options.ROVsSupported ? 2ULL : 0ULL) |
                                (static_cast<UINT64>(options.ConservativeRasterizationTier) << 4),
                            S_OK);
    return QcdxCopyCaps(pArgs, &level, sizeof(level));
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT
QcdxGetOptionsCaps(
    _In_ ID3D12Device              *pDevice,
    _In_ const D3D12DDIARG_GETCAPS *pArgs
    )
{
    D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
    D3D12DDI_D3D12_OPTIONS_DATA_0089 data = {};
    HRESULT                          status;

    status = pDevice->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options));
    if (FAILED(status)) {
        return status;
    }

    data.ResourceBindingTier = static_cast<D3D12DDI_RESOURCE_BINDING_TIER>(options.ResourceBindingTier);
    data.ConservativeRasterizationTier =
        static_cast<D3D12DDI_CONSERVATIVE_RASTERIZATION_TIER>(options.ConservativeRasterizationTier);
    data.TiledResourcesTier = static_cast<D3D12DDI_TILED_RESOURCES_TIER>(options.TiledResourcesTier);
    data.ResourceHeapTier = static_cast<D3D12DDI_RESOURCE_HEAP_TIER>(options.ResourceHeapTier);
    data.OutputMergerLogicOp = options.OutputMergerLogicOp;
    data.VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation =
        options.VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation;
    if (options.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_2 &&
        options.TypedUAVLoadAdditionalFormats) {
        if (data.TiledResourcesTier < D3D12DDI_TILED_RESOURCES_TIER_2) {
            data.TiledResourcesTier = D3D12DDI_TILED_RESOURCES_TIER_2;
        }
        if (data.ConservativeRasterizationTier < D3D12DDI_CONSERVATIVE_RASTERIZATION_TIER_1) {
            data.ConservativeRasterizationTier = D3D12DDI_CONSERVATIVE_RASTERIZATION_TIER_1;
        }
    }
    /* Sparse resources, cross-node sharing and optional command DDIs need their own bridge. */

    return QcdxCopyCaps(pArgs, &data, sizeof(data));
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT
QcdxGetShaderCaps(
    _In_ ID3D12Device              *pDevice,
    _In_ const D3D12DDIARG_GETCAPS *pArgs
    )
{
    D3D12_FEATURE_DATA_D3D12_OPTIONS  options = {};
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 options1 = {};
    D3D12DDI_SHADER_CAPS_0084         data = {};
    HRESULT                           status;

    status = pDevice->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options));
    if (FAILED(status)) {
        return status;
    }

    data.MinPrecision = static_cast<D3D12DDI_SHADER_MIN_PRECISION>(options.MinPrecisionSupport);
    data.DoubleOps = options.DoublePrecisionFloatShaderOps;
    data.ShaderSpecifiedStencilRef = options.PSSpecifiedStencilRefSupported;
    data.TypedUAVLoadAdditionalFormats = options.TypedUAVLoadAdditionalFormats;
    data.ROVs = options.ROVsSupported ||
                (options.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_2 &&
                 options.TypedUAVLoadAdditionalFormats);
    status = pDevice->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &options1, sizeof(options1));
    if (SUCCEEDED(status)) {
        data.WaveOps = options1.WaveOps;
        data.WaveLaneCountMin = options1.WaveLaneCountMin;
        data.WaveLaneCountMax = options1.WaveLaneCountMax;
        data.TotalLaneCount = options1.TotalLaneCount;
        data.Int64Ops = options1.Int64ShaderOps;
    }

    return QcdxCopyCaps(pArgs, &data, sizeof(data));
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT
QcdxGetShaderModels(
    _In_ ID3D12Device              *pDevice,
    _In_ const D3D12DDIARG_GETCAPS *pArgs
    )
{
    D3D12_FEATURE_DATA_SHADER_MODEL         model = {D3D_SHADER_MODEL_6_1};
    D3D12DDI_SHADER_MODEL                   models[3] = {D3D12DDI_SHADER_MODEL_5_1_RELEASE_0011,
                                                         D3D12DDI_SHADER_MODEL_6_0_RELEASE_0011,
                                                         D3D12DDI_SHADER_MODEL_6_1_RELEASE_0033};
    D3D12DDI_D3D12_SHADER_MODELS_DATA_0011 *pData;
    UINT                                    count = 1;
    UINT                                    capacity;
    HRESULT                                 status;

    if (pArgs->DataSize != sizeof(*pData)) {
        return E_INVALIDARG;
    }

    pData = static_cast<D3D12DDI_D3D12_SHADER_MODELS_DATA_0011 *>(pArgs->pData);
    if (!pData->pNumShaderModelsSupported) {
        return E_INVALIDARG;
    }

    status = pDevice->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model));
    if (SUCCEEDED(status)) {
        if (model.HighestShaderModel >= D3D_SHADER_MODEL_6_1) {
            count = 3;
        }
        else if (model.HighestShaderModel >= D3D_SHADER_MODEL_6_0) {
            count = 2;
        }
    }

    capacity = *pData->pNumShaderModelsSupported;
    *pData->pNumShaderModelsSupported = count;
    if (pData->pShaderModelsSupported) {
        if (capacity < count) {
            return E_OUTOFMEMORY;
        }

        std::memcpy(pData->pShaderModelsSupported, models, count * sizeof(models[0]));
    }

    return S_OK;
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxQueryCaps(
    _In_ D3D12DDI_HADAPTER          hAdapter,
    _In_ const D3D12DDIARG_GETCAPS *pArgs
    )
{
    QcdxAdapter                    *pAdapter = static_cast<QcdxAdapter *>(hAdapter.pDrvPrivate);
    D3D12_FEATURE_DATA_ARCHITECTURE architecture = {};
    D3D12_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT addresses = {};
    D3D12DDI_MEMORY_ARCHITECTURE_CAPS              memory = {};
    D3D12DDI_GPUVA_CAPS_0004                       gpuVa = {};
    D3D12DDI_ARCHITECTURE_INFO_DATA                architectureInfo = {};
    D3D12DDI_TEXTURE_LAYOUT_CAPS_0026                       layout = {};
    D3D12DDI_ROW_MAJOR_LAYOUT_CAPS                          rowMajorLayout = {};
    D3D12DDI_COMMAND_QUEUE_FLAGS                            falsePositives = D3D12DDI_COMMAND_QUEUE_FLAG_NONE;
    D3D12DDICAPS_UMD_BASED_COMMAND_QUEUE_PRIORITY_DATA_0023 queuePriority = {};
    const UINT                                             *pInfo;
    HRESULT                                                 status;

    if (!pAdapter ||
        !pArgs ||
        !pArgs->pData ||
        !pArgs->DataSize) {
        return E_INVALIDARG;
    }

    switch (pArgs->Type) {
    case D3D12DDICAPS_TYPE_3DPIPELINESUPPORT:
        if (pArgs->DataSize != sizeof(D3D12DDI_3DPIPELINELEVEL)) {
            return E_INVALIDARG;
        }

        return QcdxGetPipelineCaps(pAdapter->pDevice, pArgs);
    case D3D12DDICAPS_TYPE_D3D12_OPTIONS:
        return QcdxGetOptionsCaps(pAdapter->pDevice, pArgs);
    case D3D12DDICAPS_TYPE_0011_SHADER_MODELS:
        return QcdxGetShaderModels(pAdapter->pDevice, pArgs);
    case D3D12DDICAPS_TYPE_SHADER:
        return QcdxGetShaderCaps(pAdapter->pDevice, pArgs);
    case D3D12DDICAPS_TYPE_MEMORY_ARCHITECTURE:
        status = pAdapter->pDevice->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &architecture,
                                                        sizeof(architecture));
        if (FAILED(status)) {
            return status;
        }

        /* qcdxkm rejects MSM_BO_CACHED_COHERENT and software-flushes MSM_BO_CACHED via
         * KeFlushIoBuffers before and after every GPU submission. Report non-cache-coherent
         * UMA (CacheCoherent = FALSE) so D3D12 maps UPLOAD heaps to WRITE_COMBINE instead of
         * WRITE_BACK, while keeping IOCoherent = TRUE as required by x86/x64 d3d12core.dll. */
        memory.UMA = architecture.UMA;
        memory.IOCoherent = TRUE;
        memory.CacheCoherent = FALSE;
        return QcdxCopyCaps(pArgs, &memory, sizeof(memory));
    case D3D12DDICAPS_TYPE_GPUVA_CAPS:
        status = pAdapter->pDevice->CheckFeatureSupport(D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT, &addresses,
                                                        sizeof(addresses));
        if (FAILED(status)) {
            return status;
        }

        gpuVa.MaxGPUVirtualAddressBitsPerResource = addresses.MaxGPUVirtualAddressBitsPerResource;
        if (gpuVa.MaxGPUVirtualAddressBitsPerResource > QCDX_BUFFER_ADDRESS_BITS) {
            gpuVa.MaxGPUVirtualAddressBitsPerResource = QCDX_BUFFER_ADDRESS_BITS;
        }

        return QcdxCopyCaps(pArgs, &gpuVa, sizeof(gpuVa));
    case D3D12DDICAPS_TYPE_ARCHITECTURE_INFO:
        status = pAdapter->pDevice->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &architecture,
                                                        sizeof(architecture));
        if (FAILED(status)) {
            return status;
        }

        architectureInfo.TileBasedDeferredRenderer = architecture.TileBasedRenderer;
        return QcdxCopyCaps(pArgs, &architectureInfo, sizeof(architectureInfo));
    case D3D12DDICAPS_TYPE_TEXTURE_LAYOUT:
    case D3D12DDICAPS_TYPE_TEXTURE_LAYOUT1:
    case D3D12DDICAPS_TYPE_0022_TEXTURE_LAYOUT:
        return QcdxCopyCaps(pArgs, &layout, sizeof(layout));
    case D3D12DDICAPS_TYPE_TEXTURE_LAYOUT_SETS:
        if (pArgs->DataSize != sizeof(rowMajorLayout) ||
            !pArgs->pInfo) {
            return E_INVALIDARG;
        }

        pInfo = static_cast<const UINT *>(pArgs->pInfo);
        if (pInfo[0] != D3D12DDI_TL_ROW_MAJOR ||
            pInfo[1] > D3D12DDI_FUNCUNIT_COPY_DST) {
            return DXGI_ERROR_UNSUPPORTED;
        }

        rowMajorLayout.SubCaps[0].MaxElementSize = 16;
        rowMajorLayout.SubCaps[0].BaseOffsetAlignment = 256;
        rowMajorLayout.SubCaps[0].PitchAlignment = 256;
        rowMajorLayout.SubCaps[0].DepthPitchAlignment = 256;
        rowMajorLayout.SubCaps[1] = rowMajorLayout.SubCaps[0];
        return QcdxCopyCaps(pArgs, &rowMajorLayout, sizeof(rowMajorLayout));
    case D3D12DDICAPS_TYPE_0022_CPU_PAGE_TABLE_FALSE_POSITIVES:
        if (pArgs->DataSize != sizeof(falsePositives)) {
            return E_INVALIDARG;
        }

        return QcdxCopyCaps(pArgs, &falsePositives, sizeof(falsePositives));
    case D3D12DDICAPS_TYPE_0023_UMD_BASED_COMMAND_QUEUE_PRIORITY:
        if (pArgs->DataSize != sizeof(queuePriority)) {
            return E_INVALIDARG;
        }

        return QcdxCopyCaps(pArgs, &queuePriority, sizeof(queuePriority));
    default:
        return DXGI_ERROR_UNSUPPORTED;
    }
}

_Use_decl_annotations_
HRESULT APIENTRY
QcdxGetCaps(
    D3D12DDI_HADAPTER          hAdapter,
    const D3D12DDIARG_GETCAPS *pArgs
    )
{
    HRESULT status;

    status = QcdxQueryCaps(hAdapter, pArgs);
    QcdxTraceInitialization(hAdapter.pDrvPrivate, "get-caps", pArgs ? pArgs->Type : 0,
                              pArgs ? pArgs->DataSize : 0, pArgs && pArgs->pInfo ? 1 : 0, status);
    return status;
}
