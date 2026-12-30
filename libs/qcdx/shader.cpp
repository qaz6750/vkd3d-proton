/* Rebuild shader containers from runtime DDI programs and register signatures. */
#include "qcdx_d3d12.h"
#include <cstring>
#include <vector>
#include <new>
#include <limits>
#include <stdexcept>

struct QcdxShader
{
    std::vector<BYTE>                       bytecode;
    std::vector<D3D12_SO_DECLARATION_ENTRY> streamOutput;
    std::vector<UINT>                       strides;
    UINT                                   rasterizedStream;
};

struct QcdxSignature
{
    const D3D12DDIARG_SIGNATURE_ENTRY_0012 *pEntries;
    UINT                                    count;
    UINT32                                  tag;
    BOOL                                    input;
    BOOL                                    pixelOutput;
};

extern "C" VOID Vkd3dComputeDxbcChecksum(_In_reads_bytes_(bytes) const VOID *pData,
                                         _In_ SIZE_T                         bytes,
                                         _Out_writes_(4) UINT32             *pChecksum);

static constexpr UINT32 QCDX_DXBC_TAG = 0x43425844;
static constexpr UINT32 QCDX_DXIL_TAG = 0x4c495844;
static constexpr UINT32 QCDX_SHEX_TAG = 0x58454853;
static constexpr UINT32 QCDX_ISG1_TAG = 0x31475349;
static constexpr UINT32 QCDX_OSG1_TAG = 0x3147534f;
static constexpr UINT32 QCDX_PSG1_TAG = 0x31475350;

_IRQL_requires_(PASSIVE_LEVEL)
static const CHAR *
QcdxGetSemanticName(
    _In_ UINT32 systemValue,
    _In_ UINT32 mask
    )
{
    static CONST CHAR *CONST PackedTexcoordNames[] = {"TEXCOORD", "TEXCOORD_Y", "TEXCOORD_Z", "TEXCOORD_W"};
    static CONST CHAR *CONST SystemNames[] = {"TEXCOORD",
                                              "SV_Position",
                                              "SV_ClipDistance",
                                              "SV_CullDistance",
                                              "SV_RenderTargetArrayIndex",
                                              "SV_ViewportArrayIndex",
                                              "SV_VertexID",
                                              "SV_PrimitiveID",
                                              "SV_InstanceID",
                                              "SV_IsFrontFace",
                                              "SV_SampleIndex"};
    UINT32 firstComponent = 0;

    if (systemValue == D3D_NAME_UNDEFINED) {
        if (mask & 0xf) {
            while (firstComponent < 3 && !(mask & (1u << firstComponent))) {
                ++firstComponent;
            }
        }

        return PackedTexcoordNames[firstComponent];
    }

    if (systemValue < ARRAYSIZE(SystemNames)) {
        return SystemNames[systemValue];
    }

    switch (systemValue) {
    case D3D_NAME_FINAL_QUAD_EDGE_TESSFACTOR:
    case D3D_NAME_FINAL_TRI_EDGE_TESSFACTOR:
    case D3D_NAME_FINAL_LINE_DETAIL_TESSFACTOR:
    case D3D_NAME_FINAL_LINE_DENSITY_TESSFACTOR:
        return "SV_TessFactor";
    case D3D_NAME_FINAL_QUAD_INSIDE_TESSFACTOR:
    case D3D_NAME_FINAL_TRI_INSIDE_TESSFACTOR:
        return "SV_InsideTessFactor";
    case D3D_NAME_TARGET:
        return "SV_Target";
    case D3D_NAME_DEPTH:
        return "SV_Depth";
    case D3D_NAME_COVERAGE:
        return "SV_Coverage";
    case D3D_NAME_DEPTH_GREATER_EQUAL:
        return "SV_DepthGreaterEqual";
    case D3D_NAME_DEPTH_LESS_EQUAL:
        return "SV_DepthLessEqual";
    case D3D_NAME_STENCIL_REF:
        return "SV_StencilRef";
    case D3D_NAME_INNER_COVERAGE:
        return "SV_InnerCoverage";
    default:
        if (mask & 0xf) {
            while (firstComponent < 3 && !(mask & (1u << firstComponent))) {
                ++firstComponent;
            }
        }

        return PackedTexcoordNames[firstComponent];
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT
QcdxAppendChunk(
    _Inout_ std::vector<BYTE>          *pContainer,
    _In_ UINT32                         tag,
    _In_reads_bytes_(bytes) const VOID *pPayload,
    _In_ SIZE_T                         bytes,
    _Out_ UINT32                       *pOffset
    )
{
    SIZE_T  offset = pContainer->size();
    SIZE_T  paddedBytes;
    UINT32 *pHeader;

    if (offset > MAXUINT32 - 11 ||
        bytes > MAXUINT32 - offset - 11) {
        return E_OUTOFMEMORY;
    }

    paddedBytes = (bytes + 3) & ~SIZE_T(3);
    pContainer->resize(offset + sizeof(UINT32) * 2 + paddedBytes, 0);
    pHeader = reinterpret_cast<UINT32 *>(pContainer->data() + offset);
    pHeader[0] = tag;
    pHeader[1] = static_cast<UINT32>(bytes);
    if (bytes) {
        std::memcpy(pHeader + 2, pPayload, bytes);
    }

    *pOffset = static_cast<UINT32>(offset);
    return S_OK;
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT
QcdxAppendSignature(
    _Inout_ std::vector<BYTE> *pContainer,
    _In_ const QcdxSignature  *pSignature,
    _Out_ UINT32              *pOffset
    )
{
    std::vector<BYTE>                       payload;
    SIZE_T                                  entryBytes;
    SIZE_T                                  nameOffset;
    const D3D12DDIARG_SIGNATURE_ENTRY_0012 *pEntry;
    const CHAR                             *pName;
    UINT32                                  systemValue;
    UINT32                                 *pWords;
    UINT                                    index;
    SIZE_T                                  nameBytes;

    UINT32                                  clipIndex = 0;
    UINT32                                  cullIndex = 0;
    UINT32                                  semanticIndex;

    if (pSignature->count &&
        !pSignature->pEntries) {
        return E_INVALIDARG;
    }
    if (pSignature->count > (MAXUINT32 - 8) / 32) {
        return E_OUTOFMEMORY;
    }

    entryBytes = SIZE_T(pSignature->count) * 32 + 8;
    payload.resize(entryBytes, 0);
    reinterpret_cast<UINT32 *>(payload.data())[0] = pSignature->count;
    reinterpret_cast<UINT32 *>(payload.data())[1] = 8;
    for (index = 0; index < pSignature->count; ++index) {
        pEntry = &pSignature->pEntries[index];
        systemValue = pEntry->SystemValue;
        if (pSignature->pixelOutput &&
            systemValue == D3D_NAME_UNDEFINED) {
            systemValue = D3D_NAME_TARGET;
        }

        pName = QcdxGetSemanticName(systemValue, pEntry->Mask);
        if (systemValue == D3D_NAME_UNDEFINED || systemValue == D3D_NAME_TARGET) {
            semanticIndex = pEntry->Register;
        }
        else if (systemValue == D3D_NAME_CLIP_DISTANCE) {
            semanticIndex = clipIndex++;
        }
        else if (systemValue == D3D_NAME_CULL_DISTANCE) {
            semanticIndex = cullIndex++;
        }
        else {
            semanticIndex = 0;
        }

        nameBytes = std::strlen(pName) + 1;
        nameOffset = payload.size();
        if (nameOffset > MAXUINT32 - nameBytes) {
            return E_OUTOFMEMORY;
        }

        payload.resize(nameOffset + nameBytes);
        std::memcpy(payload.data() + nameOffset, pName, nameBytes);
        pWords = reinterpret_cast<UINT32 *>(payload.data() + 8 + SIZE_T(index) * 32);
        pWords[0] = pEntry->Stream;
        pWords[1] = static_cast<UINT32>(nameOffset);
        pWords[2] = semanticIndex;
        pWords[3] = systemValue;
        pWords[4] = pEntry->RegisterComponentType;
        pWords[5] = pEntry->Register;
        pWords[6] = pEntry->Mask;
        if (pSignature->input) {
            pWords[6] |= UINT32(pEntry->Mask) << 8;
        }

        pWords[7] = pEntry->MinPrecision;
    }

    return QcdxAppendChunk(pContainer, pSignature->tag, payload.data(), payload.size(), pOffset);
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT
QcdxBuildShader(
    _In_ const D3D12DDIARG_CREATE_SHADER_0026 *pArgs,
    _Inout_ QcdxShader                        *pShader
    )
{
    QcdxSignature                                 signatures[3] = {};
    const D3D12DDIARG_STAGE_IO_SIGNATURES        *pStandard;
    const D3D12DDIARG_TESSELLATION_IO_SIGNATURES *pTessellation;
    UINT32                                        offsets[4] = {};
    UINT32                                        stage;
    UINT32                                        chunkCount;
    UINT32                                        signatureCount = 2;
    UINT32                                        codeTag;
    UINT32                                       *pHeader;
    SIZE_T                                        codeBytes;
    HRESULT                                       status;
    UINT                                          index;

    if (!pArgs ||
        !pArgs->pShaderCode ||
        pArgs->pShaderCode[1] < 2) {
        return E_INVALIDARG;
    }

    stage = pArgs->pShaderCode[0] >> 16;
    if (stage > 5) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    signatures[0].tag = QCDX_ISG1_TAG;
    signatures[0].input = TRUE;
    signatures[1].tag = QCDX_OSG1_TAG;
    signatures[1].pixelOutput = stage == 0;
    if (stage == 3 ||
        stage == 4) {
        pTessellation = pArgs->IOSignatures.Tessellation;
        if (!pTessellation) {
            return E_INVALIDARG;
        }

        signatures[0].pEntries = pTessellation->pInputSignature;
        signatures[0].count = pTessellation->NumInputSignatureEntries;
        signatures[1].pEntries = pTessellation->pOutputSignature;
        signatures[1].count = pTessellation->NumOutputSignatureEntries;
        signatures[2].tag = QCDX_PSG1_TAG;
        signatures[2].input = stage == 4;
        signatures[2].pEntries = pTessellation->pPatchConstantSignature;
        signatures[2].count = pTessellation->NumPatchConstantSignatureEntries;
        signatureCount = 3;
    }
    else {
        pStandard = pArgs->IOSignatures.Standard;
        if (pStandard) {
            signatures[0].pEntries = pStandard->pInputSignature;
            signatures[0].count = pStandard->NumInputSignatureEntries;
            signatures[1].pEntries = pStandard->pOutputSignature;
            signatures[1].count = pStandard->NumOutputSignatureEntries;
        }
    }

    chunkCount = signatureCount + 1;
    pShader->bytecode.resize(32 + chunkCount * sizeof(UINT32), 0);
    for (index = 0; index < signatureCount; ++index) {
        status = QcdxAppendSignature(&pShader->bytecode, &signatures[index], &offsets[index]);
        if (FAILED(status)) {
            return status;
        }
    }

    codeBytes = SIZE_T(pArgs->pShaderCode[1]) * sizeof(UINT32);
    if (codeBytes / sizeof(UINT32) != pArgs->pShaderCode[1]) {
        return E_OUTOFMEMORY;
    }

    codeTag = QCDX_SHEX_TAG;
    if (pArgs->pShaderCode[1] >= 6 &&
        pArgs->pShaderCode[2] == QCDX_DXIL_TAG) {
        codeTag = QCDX_DXIL_TAG;
    }

    status =
        QcdxAppendChunk(&pShader->bytecode, codeTag, pArgs->pShaderCode, codeBytes, &offsets[signatureCount]);
    if (FAILED(status)) {
        return status;
    }

    pHeader = reinterpret_cast<UINT32 *>(pShader->bytecode.data());
    pHeader[0] = QCDX_DXBC_TAG;
    pHeader[5] = 1;
    pHeader[6] = static_cast<UINT32>(pShader->bytecode.size());
    pHeader[7] = chunkCount;
    std::memcpy(pHeader + 8, offsets, chunkCount * sizeof(UINT32));
    Vkd3dComputeDxbcChecksum(pShader->bytecode.data(), pShader->bytecode.size(), pHeader + 1);
    return S_OK;
}

_IRQL_requires_(PASSIVE_LEVEL)
static SIZE_T APIENTRY
QcdxCalcShaderSize(
    _In_ D3D12DDI_HDEVICE                      hDevice,
    _In_ const D3D12DDIARG_CREATE_SHADER_0026 *pArgs
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pArgs);
    return sizeof(QcdxShader);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxCreateShader(
    _In_ D3D12DDI_HDEVICE                      hDevice,
    _In_ const D3D12DDIARG_CREATE_SHADER_0026 *pArgs,
    _In_ D3D12DDI_HSHADER                      hShader
    )
{
    QcdxDevice *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    QcdxShader *pShader = new (hShader.pDrvPrivate) QcdxShader{};
    HRESULT     status;

    try {
        status = QcdxBuildShader(pArgs, pShader);
    }
    catch (const std::bad_alloc &) {
        status = E_OUTOFMEMORY;
    }
    catch (const std::length_error &) {
        status = E_OUTOFMEMORY;
    }
    if (FAILED(status)) {
        pShader->bytecode.clear();
        QcdxLogFailure(pShader, "shader-container", status);
        pDevice->pCallbacks->pfnSetErrorCb(pDevice->hRuntimeDevice, status);
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static SIZE_T APIENTRY
QcdxCalcGeometryShaderWithStreamOutputSize(
    _In_ D3D12DDI_HDEVICE                                                     hDevice,
    _In_ const D3D12DDIARG_CREATE_GEOMETRY_SHADER_WITH_STREAM_OUTPUT_0026     *pArgs
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pArgs);
    return sizeof(QcdxShader);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxCreateGeometryShaderWithStreamOutput(
    _In_ D3D12DDI_HDEVICE                                                     hDevice,
    _In_ const D3D12DDIARG_CREATE_GEOMETRY_SHADER_WITH_STREAM_OUTPUT_0026     *pArgs,
    _In_ D3D12DDI_HSHADER                                                     hShader
    )
{
    QcdxDevice                                      *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    QcdxShader                                      *pShader;
    const D3D12DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY *pEntry;
    const D3D12DDIARG_SIGNATURE_ENTRY_0012            *pSignature;
    const D3D12DDIARG_STAGE_IO_SIGNATURES            *pSignatures;
    D3D12_SO_DECLARATION_ENTRY                       *pDeclaration;
    UINT                                             index;
    UINT                                             signatureIndex;
    UINT                                             firstComponent;
    UINT                                             components;
    HRESULT                                          status = S_OK;

    if (!pArgs ||
        !hShader.pDrvPrivate) {
        pDevice->pCallbacks->pfnSetErrorCb(pDevice->hRuntimeDevice, E_INVALIDARG);
        return;
    }

    QcdxCreateShader(hDevice, &pArgs->CreateShader, hShader);
    pShader = static_cast<QcdxShader *>(hShader.pDrvPrivate);
    if (pShader->bytecode.empty()) {
        return;
    }
    if (pArgs->NumStrides > D3D12_SO_BUFFER_SLOT_COUNT ||
        (pArgs->NumEntries && !pArgs->pOutputStreamDecl) ||
        (pArgs->NumStrides && !pArgs->BufferStridesInBytes)) {
        pDevice->pCallbacks->pfnSetErrorCb(pDevice->hRuntimeDevice, E_INVALIDARG);
        return;
    }

    try {
        pShader->streamOutput.resize(pArgs->NumEntries);
        pShader->strides.resize(pArgs->NumStrides);
    }
    catch (const std::bad_alloc &) {
        pDevice->pCallbacks->pfnSetErrorCb(pDevice->hRuntimeDevice, E_OUTOFMEMORY);
        return;
    }

    for (index = 0; index < pArgs->NumStrides; ++index) {
        pShader->strides[index] = pArgs->BufferStridesInBytes[index];
    }
    pShader->rasterizedStream = pArgs->RasterizedStream;
    pSignatures = pArgs->CreateShader.IOSignatures.Standard;
    for (index = 0; index < pArgs->NumEntries; ++index) {
        pEntry = &pArgs->pOutputStreamDecl[index];
        pDeclaration = &pShader->streamOutput[index];
        if (!pEntry->RegisterMask ||
            (pEntry->RegisterMask & ~15u) ||
            pEntry->Stream >= D3D12_SO_STREAM_COUNT ||
            pEntry->OutputSlot >= D3D12_SO_BUFFER_SLOT_COUNT) {
            status = E_INVALIDARG;
            break;
        }

        firstComponent = 0;
        while (!(pEntry->RegisterMask & (1u << firstComponent))) {
            ++firstComponent;
        }
        components = 0;
        while (firstComponent + components < 4 &&
               (pEntry->RegisterMask & (1u << (firstComponent + components)))) {
            ++components;
        }
        if ((((1u << components) - 1) << firstComponent) != pEntry->RegisterMask) {
            status = E_INVALIDARG;
            break;
        }

        pDeclaration->Stream = pEntry->Stream;
        pDeclaration->OutputSlot = static_cast<BYTE>(pEntry->OutputSlot);
        pDeclaration->StartComponent = static_cast<BYTE>(firstComponent);
        pDeclaration->ComponentCount = static_cast<BYTE>(components);
        if (pEntry->RegisterIndex == D3D12_SO_DDI_REGISTER_INDEX_DENOTING_GAP) {
            continue;
        }
        if (!pSignatures ||
            !pSignatures->pOutputSignature) {
            status = E_INVALIDARG;
            break;
        }

        for (signatureIndex = 0; signatureIndex < pSignatures->NumOutputSignatureEntries; ++signatureIndex) {
            pSignature = &pSignatures->pOutputSignature[signatureIndex];
            if (pSignature->Register == pEntry->RegisterIndex &&
                pSignature->Stream == pEntry->Stream &&
                (pSignature->Mask & pEntry->RegisterMask) == pEntry->RegisterMask) {
                pDeclaration->SemanticName = QcdxGetSemanticName(pSignature->SystemValue, pSignature->Mask);
                pDeclaration->SemanticIndex = pSignature->SystemValue == D3D10_SB_NAME_UNDEFINED ?
                                                  pSignature->Register : 0;
                break;
            }
        }
        if (!pDeclaration->SemanticName) {
            status = E_INVALIDARG;
            break;
        }
    }
    if (FAILED(status)) {
        pShader->streamOutput.clear();
        QcdxLogFailure(pShader, "stream-output-declaration", status);
        pDevice->pCallbacks->pfnSetErrorCb(pDevice->hRuntimeDevice, status);
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxDestroyShader(
    _In_ D3D12DDI_HDEVICE hDevice,
    _In_ D3D12DDI_HSHADER hShader
    )
{
    QcdxShader *pShader = static_cast<QcdxShader *>(hShader.pDrvPrivate);

    UNREFERENCED_PARAMETER(hDevice);
    pShader->~QcdxShader();
}

_Use_decl_annotations_
D3D12_SHADER_BYTECODE
QcdxGetShaderBytecode(
    D3D12DDI_HSHADER hShader
    )
{
    QcdxShader           *pShader = static_cast<QcdxShader *>(hShader.pDrvPrivate);
    D3D12_SHADER_BYTECODE code = {};

    if (pShader) {
        code.pShaderBytecode = pShader->bytecode.data();
        code.BytecodeLength = pShader->bytecode.size();
    }

    return code;
}

_Use_decl_annotations_
D3D12_STREAM_OUTPUT_DESC
QcdxGetStreamOutput(
    D3D12DDI_HSHADER hShader
    )
{
    QcdxShader              *pShader = static_cast<QcdxShader *>(hShader.pDrvPrivate);
    D3D12_STREAM_OUTPUT_DESC description = {};

    if (pShader) {
        description.pSODeclaration = pShader->streamOutput.data();
        description.NumEntries = static_cast<UINT>(pShader->streamOutput.size());
        description.pBufferStrides = pShader->strides.data();
        description.NumStrides = static_cast<UINT>(pShader->strides.size());
        description.RasterizedStream = pShader->rasterizedStream;
    }

    return description;
}

_Use_decl_annotations_
VOID
QcdxFillShaderTable(
    D3D12DDI_DEVICE_FUNCS_CORE_0040 *pTable
    )
{
    pTable->pfnCalcPrivateGeometryShaderWithStreamOutput = QcdxCalcGeometryShaderWithStreamOutputSize;
    pTable->pfnCreateGeometryShaderWithStreamOutput = QcdxCreateGeometryShaderWithStreamOutput;
    pTable->pfnCalcPrivateShaderSize = QcdxCalcShaderSize;
    pTable->pfnCalcPrivateTessellationShaderSize = QcdxCalcShaderSize;
    pTable->pfnCreateVertexShader = QcdxCreateShader;
    pTable->pfnCreatePixelShader = QcdxCreateShader;
    pTable->pfnCreateGeometryShader = QcdxCreateShader;
    pTable->pfnCreateHullShader = QcdxCreateShader;
    pTable->pfnCreateDomainShader = QcdxCreateShader;
    pTable->pfnCreateComputeShader = QcdxCreateShader;
    pTable->pfnDestroyShader = QcdxDestroyShader;
}
