/* Assemble vkd3d graphics and compute pipelines from D3D12 DDI subobjects. */
#include "qcdx_d3d12.h"
#include <new>
#include <vector>
#include <cstring>
#include <cwchar>

struct QcdxBlendState
{
    D3D12DDI_BLEND_DESC_0010 desc;
};

struct QcdxRasterizerState
{
    D3D12DDI_RASTERIZER_DESC_0010 desc;
};

struct QcdxDepthState
{
    D3D12DDI_DEPTH_STENCIL_DESC_0025 desc;
};

struct QcdxInputLayout
{
    std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
};

template <typename State,
          typename Description>
_IRQL_requires_(PASSIVE_LEVEL)
static SIZE_T APIENTRY
QcdxCalcStateSize(
    _In_ D3D12DDI_HDEVICE   hDevice,
    _In_ const Description *pDescription
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pDescription);
    return sizeof(State);
}

template <typename State,
          typename Description,
          typename Handle>
_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxCreateState(
    _In_ D3D12DDI_HDEVICE   hDevice,
    _In_ const Description *pDescription,
    _In_ Handle             handle
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    new (handle.pDrvPrivate) State{*pDescription};
}

template <typename State,
          typename Handle>
_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxDestroyState(
    _In_ D3D12DDI_HDEVICE hDevice,
    _In_ Handle           handle
    )
{
    State *pState = static_cast<State *>(handle.pDrvPrivate);

    UNREFERENCED_PARAMETER(hDevice);
    pState->~State();
}

_IRQL_requires_(PASSIVE_LEVEL)
static SIZE_T APIENTRY
QcdxCalcInputLayoutSize(
    _In_ D3D12DDI_HDEVICE                            hDevice,
    _In_ const D3D12DDIARG_CREATEELEMENTLAYOUT_0010 *pArgs
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pArgs);
    return sizeof(QcdxInputLayout);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxCreateInputLayout(
    _In_ D3D12DDI_HDEVICE                            hDevice,
    _In_ const D3D12DDIARG_CREATEELEMENTLAYOUT_0010 *pArgs,
    _In_ D3D12DDI_HELEMENTLAYOUT                     hLayout
    )
{
    QcdxDevice                           *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    QcdxInputLayout                      *pLayout = new (hLayout.pDrvPrivate) QcdxInputLayout{};
    const D3D12DDIARG_INPUT_ELEMENT_DESC *pElement;
    UINT                                  index;

    if (!pArgs ||
        pArgs->NumElements > D3D12_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT ||
        (pArgs->NumElements && !pArgs->pVertexElements)) {
        pDevice->pCallbacks->pfnSetErrorCb(pDevice->hRuntimeDevice, E_INVALIDARG);
        return;
    }

    try {
        pLayout->elements.resize(pArgs->NumElements);
    }
    catch (const std::bad_alloc &) {
        pDevice->pCallbacks->pfnSetErrorCb(pDevice->hRuntimeDevice, E_OUTOFMEMORY);
        return;
    }

    for (index = 0; index < pArgs->NumElements; ++index) {
        pElement = &pArgs->pVertexElements[index];
        pLayout->elements[index] = {"TEXCOORD",
                                    pElement->InputRegister,
                                    pElement->Format,
                                    pElement->InputSlot,
                                    pElement->AlignedByteOffset,
                                    static_cast<D3D12_INPUT_CLASSIFICATION>(pElement->InputSlotClass),
                                    pElement->InstanceDataStepRate};
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxDestroyInputLayout(
    _In_ D3D12DDI_HDEVICE        hDevice,
    _In_ D3D12DDI_HELEMENTLAYOUT hLayout
    )
{
    QcdxInputLayout *pLayout = static_cast<QcdxInputLayout *>(hLayout.pDrvPrivate);

    UNREFERENCED_PARAMETER(hDevice);
    pLayout->~QcdxInputLayout();
}

_IRQL_requires_(PASSIVE_LEVEL)
static SIZE_T APIENTRY
QcdxCalcPipelineSize(
    _In_ D3D12DDI_HDEVICE                              hDevice,
    _In_ const D3D12DDIARG_CREATE_PIPELINE_STATE_0033 *pArgs
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pArgs);
    return sizeof(QcdxPipeline);
}

_IRQL_requires_(PASSIVE_LEVEL)
static D3D12_DEPTH_STENCILOP_DESC
QcdxStencilOperation(
    _In_ const D3D12DDI_DEPTH_STENCILOP_DESC *pDesc
    )
{
    D3D12_DEPTH_STENCILOP_DESC desc = {};

    desc.StencilFailOp = static_cast<D3D12_STENCIL_OP>(pDesc->StencilFailOp);
    desc.StencilDepthFailOp = static_cast<D3D12_STENCIL_OP>(pDesc->StencilDepthFailOp);
    desc.StencilPassOp = static_cast<D3D12_STENCIL_OP>(pDesc->StencilPassOp);
    desc.StencilFunc = static_cast<D3D12_COMPARISON_FUNC>(pDesc->StencilFunc);
    return desc;
}

struct QcdxPipelineLibrary
{
    ID3D12PipelineLibrary *pLibrary;
    std::vector<BYTE>      initialData;
};

_IRQL_requires_(PASSIVE_LEVEL)
static SIZE_T APIENTRY
QcdxCalcPipelineLibrarySize(
    _In_ D3D12DDI_HDEVICE                               hDevice,
    _In_ const D3D12DDIARG_CREATE_PIPELINE_LIBRARY_0010 *pArgs
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pArgs);
    return sizeof(QcdxPipelineLibrary);
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxCreatePipelineLibrary(
    _In_ D3D12DDI_HDEVICE                               hDevice,
    _In_ const D3D12DDIARG_CREATE_PIPELINE_LIBRARY_0010 *pArgs,
    _In_ D3D12DDI_HPIPELINELIBRARY                      hLibrary
    )
{
    QcdxDevice          *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    QcdxPipelineLibrary *pLibrary;
    ID3D12Device1       *pDevice1 = nullptr;
    HRESULT              status;

    if (!pDevice ||
        !pArgs ||
        !hLibrary.pDrvPrivate ||
        (pArgs->InitialDataSize && !pArgs->pInitialData)) {
        return E_INVALIDARG;
    }

    pLibrary = new (hLibrary.pDrvPrivate) QcdxPipelineLibrary{};
    try {
        pLibrary->initialData.resize(pArgs->InitialDataSize);
    }
    catch (const std::bad_alloc &) {
        pLibrary->~QcdxPipelineLibrary();
        return E_OUTOFMEMORY;
    }

    /* The backend keeps references into the serialized data for the library lifetime. */
    if (pArgs->InitialDataSize) {
        std::memcpy(pLibrary->initialData.data(), pArgs->pInitialData, pArgs->InitialDataSize);
    }

    status = pDevice->pDevice->QueryInterface(IID_PPV_ARGS(&pDevice1));
    if (FAILED(status)) {
        pLibrary->~QcdxPipelineLibrary();
        return status;
    }

    status = pDevice1->CreatePipelineLibrary(
        pLibrary->initialData.data(), pLibrary->initialData.size(), IID_PPV_ARGS(&pLibrary->pLibrary));
    pDevice1->Release();
    if (FAILED(status)) {
        QcdxLogFailure(pDevice, "pipeline-library-create", status);
        pLibrary->~QcdxPipelineLibrary();
        return status;
    }

    return S_OK;
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxDestroyPipelineLibrary(
    _In_ D3D12DDI_HDEVICE          hDevice,
    _In_ D3D12DDI_HPIPELINELIBRARY hLibrary
    )
{
    QcdxPipelineLibrary *pLibrary = static_cast<QcdxPipelineLibrary *>(hLibrary.pDrvPrivate);

    UNREFERENCED_PARAMETER(hDevice);
    pLibrary->pLibrary->Release();
    pLibrary->~QcdxPipelineLibrary();
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxAddPipelineToLibrary(
    _In_ D3D12DDI_HDEVICE          hDevice,
    _In_ D3D12DDI_HPIPELINELIBRARY hLibrary,
    _In_ D3D12DDI_HPIPELINESTATE   hPipeline,
    _In_ UINT                      index
    )
{
    QcdxPipelineLibrary *pLibrary = static_cast<QcdxPipelineLibrary *>(hLibrary.pDrvPrivate);
    QcdxPipeline        *pPipeline = static_cast<QcdxPipeline *>(hPipeline.pDrvPrivate);
    WCHAR                name[16];

    UNREFERENCED_PARAMETER(hDevice);
    if (!pLibrary ||
        !pPipeline) {
        return E_INVALIDARG;
    }

    swprintf_s(name, ARRAYSIZE(name), L"Qcdx%08x", index);
    return pLibrary->pLibrary->StorePipeline(name, pPipeline->pState);
}

_IRQL_requires_(PASSIVE_LEVEL)
static SIZE_T APIENTRY
QcdxCalcSerializedLibrarySize(
    _In_ D3D12DDI_HDEVICE          hDevice,
    _In_ D3D12DDI_HPIPELINELIBRARY hLibrary
    )
{
    QcdxPipelineLibrary *pLibrary = static_cast<QcdxPipelineLibrary *>(hLibrary.pDrvPrivate);

    UNREFERENCED_PARAMETER(hDevice);
    return pLibrary->pLibrary->GetSerializedSize();
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxSerializeLibrary(
    _In_ D3D12DDI_HDEVICE          hDevice,
    _In_ D3D12DDI_HPIPELINELIBRARY hLibrary,
    _Out_ VOID                     *pData
    )
{
    QcdxPipelineLibrary *pLibrary = static_cast<QcdxPipelineLibrary *>(hLibrary.pDrvPrivate);

    UNREFERENCED_PARAMETER(hDevice);
    if (!pLibrary ||
        !pData) {
        return E_INVALIDARG;
    }

    return pLibrary->pLibrary->Serialize(pData, pLibrary->pLibrary->GetSerializedSize());
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT
QcdxCreateGraphicsPipeline(
    _In_ QcdxDevice                                   *pDevice,
    _In_ const D3D12DDIARG_CREATE_PIPELINE_STATE_0033 *pArgs,
    _Outptr_ ID3D12PipelineState                     **ppState
    )
{
    QcdxRootSignature   *pRoot = static_cast<QcdxRootSignature *>(pArgs->hRootSignature.pDrvPrivate);
    QcdxBlendState      *pBlend = static_cast<QcdxBlendState *>(pArgs->hBlendState.pDrvPrivate);
    QcdxRasterizerState *pRasterizer =
        static_cast<QcdxRasterizerState *>(pArgs->hRasterizerState.pDrvPrivate);
    QcdxDepthState  *pDepth = static_cast<QcdxDepthState *>(pArgs->hDepthStencilState.pDrvPrivate);
    QcdxInputLayout *pInput = static_cast<QcdxInputLayout *>(pArgs->hElementLayout.pDrvPrivate);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC       desc = {};
    const D3D12DDI_RENDER_TARGET_BLEND_DESC *pTarget;
    UINT                                     index;
    QcdxPipelineLibrary                    *pLibrary;
    WCHAR                                    name[16];

    if (!pRoot ||
        pArgs->NumRenderTargets > ARRAYSIZE(desc.RTVFormats) ||
        pArgs->ViewInstancingDesc.ViewInstanceCount) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    desc.pRootSignature = pRoot->pSignature;
    desc.VS = QcdxGetShaderBytecode(pArgs->hVertexShader);
    desc.PS = QcdxGetShaderBytecode(pArgs->hPixelShader);
    desc.GS = QcdxGetShaderBytecode(pArgs->hGeometryShader);
    desc.StreamOutput = QcdxGetStreamOutput(pArgs->hGeometryShader);
    desc.HS = QcdxGetShaderBytecode(pArgs->hHullShader);
    desc.DS = QcdxGetShaderBytecode(pArgs->hDomainShader);
    desc.SampleMask = pArgs->SampleMask;
    desc.NumRenderTargets = pArgs->NumRenderTargets;
    std::memcpy(desc.RTVFormats, pArgs->RTVFormats, sizeof(desc.RTVFormats));
    desc.DSVFormat = pArgs->DSVFormat;
    desc.SampleDesc = pArgs->SampleDesc;
    desc.NodeMask = pArgs->NodeMask;
    desc.IBStripCutValue = static_cast<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE>(pArgs->IBStripCutValue);
    desc.PrimitiveTopologyType = static_cast<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(pArgs->PrimitiveTopologyType);
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    desc.DepthStencilState.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
    desc.DepthStencilState.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
    desc.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                        D3D12_COMPARISON_FUNC_ALWAYS};
    desc.DepthStencilState.BackFace = desc.DepthStencilState.FrontFace;
    for (index = 0; index < ARRAYSIZE(desc.BlendState.RenderTarget); ++index) {
        desc.BlendState.RenderTarget[index] = {FALSE,
                                               FALSE,
                                               D3D12_BLEND_ONE,
                                               D3D12_BLEND_ZERO,
                                               D3D12_BLEND_OP_ADD,
                                               D3D12_BLEND_ONE,
                                               D3D12_BLEND_ZERO,
                                               D3D12_BLEND_OP_ADD,
                                               D3D12_LOGIC_OP_NOOP,
                                               D3D12_COLOR_WRITE_ENABLE_ALL};
        if (pBlend) {
            pTarget = &pBlend->desc.RenderTarget[index];
            desc.BlendState.RenderTarget[index] = {pTarget->BlendEnable,
                                                   pTarget->LogicOpEnable,
                                                   static_cast<D3D12_BLEND>(pTarget->SrcBlend),
                                                   static_cast<D3D12_BLEND>(pTarget->DestBlend),
                                                   static_cast<D3D12_BLEND_OP>(pTarget->BlendOp),
                                                   static_cast<D3D12_BLEND>(pTarget->SrcBlendAlpha),
                                                   static_cast<D3D12_BLEND>(pTarget->DestBlendAlpha),
                                                   static_cast<D3D12_BLEND_OP>(pTarget->BlendOpAlpha),
                                                   static_cast<D3D12_LOGIC_OP>(pTarget->LogicOp),
                                                   pTarget->RenderTargetWriteMask};
        }
    }
    if (pBlend) {
        desc.BlendState.AlphaToCoverageEnable = pBlend->desc.AlphaToCoverageEnable;
        desc.BlendState.IndependentBlendEnable = pBlend->desc.IndependentBlendEnable;
    }
    if (pRasterizer) {
        desc.RasterizerState.FillMode = static_cast<D3D12_FILL_MODE>(pRasterizer->desc.FillMode);
        desc.RasterizerState.CullMode = static_cast<D3D12_CULL_MODE>(pRasterizer->desc.CullMode);
        desc.RasterizerState.FrontCounterClockwise = pRasterizer->desc.FrontCounterClockwise;
        desc.RasterizerState.DepthBias = pRasterizer->desc.DepthBias;
        desc.RasterizerState.DepthBiasClamp = pRasterizer->desc.DepthBiasClamp;
        desc.RasterizerState.SlopeScaledDepthBias = pRasterizer->desc.SlopeScaledDepthBias;
        desc.RasterizerState.DepthClipEnable = pRasterizer->desc.DepthClipEnable;
        desc.RasterizerState.MultisampleEnable = pRasterizer->desc.MultisampleEnable;
        desc.RasterizerState.AntialiasedLineEnable = pRasterizer->desc.AntialiasedLineEnable;
        desc.RasterizerState.ForcedSampleCount = pRasterizer->desc.ForcedSampleCount;
        desc.RasterizerState.ConservativeRaster = static_cast<D3D12_CONSERVATIVE_RASTERIZATION_MODE>(
            pRasterizer->desc.ConservativeRasterizationMode);
    }
    if (pDepth) {
        if (pDepth->desc.DepthBoundsTestEnable) {
            return DXGI_ERROR_UNSUPPORTED;
        }

        desc.DepthStencilState.DepthEnable = pDepth->desc.DepthEnable;
        desc.DepthStencilState.DepthWriteMask =
            static_cast<D3D12_DEPTH_WRITE_MASK>(pDepth->desc.DepthWriteMask);
        desc.DepthStencilState.DepthFunc = static_cast<D3D12_COMPARISON_FUNC>(pDepth->desc.DepthFunc);
        desc.DepthStencilState.StencilEnable = pDepth->desc.StencilEnable;
        desc.DepthStencilState.StencilReadMask = pDepth->desc.StencilReadMask;
        desc.DepthStencilState.StencilWriteMask = pDepth->desc.StencilWriteMask;
        if (pDepth->desc.FrontEnable) {
            desc.DepthStencilState.FrontFace = QcdxStencilOperation(&pDepth->desc.FrontFace);
        }
        if (pDepth->desc.BackEnable) {
            desc.DepthStencilState.BackFace = QcdxStencilOperation(&pDepth->desc.BackFace);
        }
    }
    if (pInput) {
        desc.InputLayout.NumElements = static_cast<UINT>(pInput->elements.size());
        desc.InputLayout.pInputElementDescs = pInput->elements.data();
    }

    pLibrary = static_cast<QcdxPipelineLibrary *>(pArgs->LibraryReference.hLibrary.pDrvPrivate);
    if (pLibrary) {
        swprintf_s(name, ARRAYSIZE(name), L"Qcdx%08x", pArgs->LibraryReference.PipelineIndex);
        return pLibrary->pLibrary->LoadGraphicsPipeline(name, &desc, IID_PPV_ARGS(ppState));
    }

    return pDevice->pDevice->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(ppState));
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxCreatePipeline(
    _In_ D3D12DDI_HDEVICE                              hDevice,
    _In_ const D3D12DDIARG_CREATE_PIPELINE_STATE_0033 *pArgs,
    _In_ D3D12DDI_HPIPELINESTATE                       hPipeline,
    _In_ D3D12DDI_HRTPIPELINESTATE                     hRuntimePipeline
    )
{
    QcdxDevice                       *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    QcdxPipeline                     *pPipeline;
    QcdxRootSignature                *pRoot;
    D3D12_COMPUTE_PIPELINE_STATE_DESC compute = {};
    QcdxPipelineLibrary             *pLibrary;
    WCHAR                             name[16];
    HRESULT                           status;

    UNREFERENCED_PARAMETER(hRuntimePipeline);
    if (!pArgs ||
        !hPipeline.pDrvPrivate ||
        !pArgs->hRootSignature.pDrvPrivate) {
        return E_INVALIDARG;
    }

    pPipeline = new (hPipeline.pDrvPrivate) QcdxPipeline{};
    if (pArgs->hComputeShader.pDrvPrivate) {
        pRoot = static_cast<QcdxRootSignature *>(pArgs->hRootSignature.pDrvPrivate);
        compute.pRootSignature = pRoot->pSignature;
        compute.CS = QcdxGetShaderBytecode(pArgs->hComputeShader);
        compute.NodeMask = pArgs->NodeMask;
        pLibrary = static_cast<QcdxPipelineLibrary *>(pArgs->LibraryReference.hLibrary.pDrvPrivate);
        if (pLibrary) {
            swprintf_s(name, ARRAYSIZE(name), L"Qcdx%08x", pArgs->LibraryReference.PipelineIndex);
            status = pLibrary->pLibrary->LoadComputePipeline(name, &compute,
                                                             IID_PPV_ARGS(&pPipeline->pState));
        }
        else {
            status = pDevice->pDevice->CreateComputePipelineState(&compute,
                                                                  IID_PPV_ARGS(&pPipeline->pState));
        }
    }
    else {
        status = QcdxCreateGraphicsPipeline(pDevice, pArgs, &pPipeline->pState);
    }
    if (FAILED(status)) {
        QcdxLogFailure(pPipeline, "pipeline-create", status);
        pPipeline->~QcdxPipeline();
    }

    return status;
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxDestroyPipeline(
    _In_ D3D12DDI_HDEVICE        hDevice,
    _In_ D3D12DDI_HPIPELINESTATE hPipeline
    )
{
    QcdxPipeline *pPipeline = static_cast<QcdxPipeline *>(hPipeline.pDrvPrivate);

    UNREFERENCED_PARAMETER(hDevice);
    pPipeline->pState->Release();
    pPipeline->~QcdxPipeline();
}

_Use_decl_annotations_
VOID
QcdxFillPipelineTable(
    D3D12DDI_DEVICE_FUNCS_CORE_0040 *pTable
    )
{
    pTable->pfnCalcPrivatePipelineLibrarySize = QcdxCalcPipelineLibrarySize;
    pTable->pfnCreatePipelineLibrary = QcdxCreatePipelineLibrary;
    pTable->pfnDestroyPipelineLibrary = QcdxDestroyPipelineLibrary;
    pTable->pfnAddPipelineStateToLibrary = QcdxAddPipelineToLibrary;
    pTable->pfnCalcSerializedLibrarySize = QcdxCalcSerializedLibrarySize;
    pTable->pfnSerializeLibrary = QcdxSerializeLibrary;
    pTable->pfnCalcPrivateBlendStateSize = QcdxCalcStateSize<QcdxBlendState, D3D12DDI_BLEND_DESC_0010>;
    pTable->pfnCreateBlendState =
        QcdxCreateState<QcdxBlendState, D3D12DDI_BLEND_DESC_0010, D3D12DDI_HBLENDSTATE>;
    pTable->pfnDestroyBlendState = QcdxDestroyState<QcdxBlendState, D3D12DDI_HBLENDSTATE>;
    pTable->pfnCalcPrivateRasterizerStateSize =
        QcdxCalcStateSize<QcdxRasterizerState, D3D12DDI_RASTERIZER_DESC_0010>;
    pTable->pfnCreateRasterizerState =
        QcdxCreateState<QcdxRasterizerState, D3D12DDI_RASTERIZER_DESC_0010, D3D12DDI_HRASTERIZERSTATE>;
    pTable->pfnDestroyRasterizerState = QcdxDestroyState<QcdxRasterizerState, D3D12DDI_HRASTERIZERSTATE>;
    pTable->pfnCalcPrivateDepthStencilStateSize =
        QcdxCalcStateSize<QcdxDepthState, D3D12DDI_DEPTH_STENCIL_DESC_0025>;
    pTable->pfnCreateDepthStencilState =
        QcdxCreateState<QcdxDepthState, D3D12DDI_DEPTH_STENCIL_DESC_0025, D3D12DDI_HDEPTHSTENCILSTATE>;
    pTable->pfnDestroyDepthStencilState = QcdxDestroyState<QcdxDepthState, D3D12DDI_HDEPTHSTENCILSTATE>;
    pTable->pfnCalcPrivateElementLayoutSize = QcdxCalcInputLayoutSize;
    pTable->pfnCreateElementLayout = QcdxCreateInputLayout;
    pTable->pfnDestroyElementLayout = QcdxDestroyInputLayout;
    pTable->pfnCalcPrivatePipelineStateSize = QcdxCalcPipelineSize;
    pTable->pfnCreatePipelineState = QcdxCreatePipeline;
    pTable->pfnDestroyPipelineState = QcdxDestroyPipeline;
}
