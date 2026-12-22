/* Serialize DDI root-signature descriptions for the paired vkd3d device. */
#include "qcdx_d3d12.h"
#include <new>
#include <cstddef>

extern "C" HRESULT Vkd3dSerializeVersionedRootSignature(_In_ const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *pDesc,
                                                        _Outptr_ ID3DBlob     **ppBlob,
                                                        _Outptr_opt_ ID3DBlob **ppErrors);

static_assert(sizeof(D3D12DDI_ROOT_SIGNATURE_0013) == sizeof(D3D12_ROOT_SIGNATURE_DESC1));
static_assert(sizeof(D3D12DDI_ROOT_PARAMETER_0013) == sizeof(D3D12_ROOT_PARAMETER1));
static_assert(sizeof(D3D12DDI_DESCRIPTOR_RANGE_0013) == sizeof(D3D12_DESCRIPTOR_RANGE1));
static_assert(sizeof(D3D12DDI_STATIC_SAMPLER) == sizeof(D3D12_STATIC_SAMPLER_DESC));
static_assert(offsetof(D3D12DDI_ROOT_PARAMETER_0013,
                       ShaderVisibility) == offsetof(D3D12_ROOT_PARAMETER1,
                                                     ShaderVisibility));
static_assert(offsetof(D3D12DDI_DESCRIPTOR_RANGE_0013,
                       Flags) == offsetof(D3D12_DESCRIPTOR_RANGE1,
                                          Flags));

_IRQL_requires_(PASSIVE_LEVEL)
static SIZE_T APIENTRY
QcdxCalcRootSignatureSize(
    _In_ D3D12DDI_HDEVICE                              hDevice,
    _In_ const D3D12DDIARG_CREATE_ROOT_SIGNATURE_0013 *pArgs
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(pArgs);
    return sizeof(QcdxRootSignature);
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT APIENTRY
QcdxCreateRootSignature(
    _In_ D3D12DDI_HDEVICE                              hDevice,
    _In_ const D3D12DDIARG_CREATE_ROOT_SIGNATURE_0013 *pArgs,
    _In_ D3D12DDI_HROOTSIGNATURE                       hSignature
    )
{
    QcdxDevice                         *pDevice = static_cast<QcdxDevice *>(hDevice.pDrvPrivate);
    QcdxRootSignature                  *pSignature;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc = {};
    ID3DBlob                           *pBlob = nullptr;
    ID3DBlob                           *pErrors = nullptr;
    HRESULT                             status;
    UINT32                              index;

    if (!pArgs ||
        !pArgs->pRootSignature_1_1 ||
        !hSignature.pDrvPrivate ||
        pArgs->Version != D3D12DDI_ROOT_SIGNATURE_VERSION_1_1 ||
        pArgs->pRootSignature_1_1->NumParameters > 64 ||
        (pArgs->pRootSignature_1_1->NumParameters && !pArgs->pRootSignature_1_1->pRootParameters)) {
        return E_INVALIDARG;
    }

    desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    desc.Desc_1_1 = *reinterpret_cast<const D3D12_ROOT_SIGNATURE_DESC1 *>(pArgs->pRootSignature_1_1);
    status = Vkd3dSerializeVersionedRootSignature(&desc, &pBlob, &pErrors);
    if (pErrors) {
        pErrors->Release();
    }
    if (FAILED(status)) {
        QcdxLogFailure(pDevice, "root-signature-serialize", status);
        return status;
    }

    pSignature = new (hSignature.pDrvPrivate) QcdxRootSignature{};
    pSignature->parameterCount = pArgs->pRootSignature_1_1->NumParameters;
    for (index = 0; index < pSignature->parameterCount; ++index) {
        pSignature->parameters[index].ParameterType =
            pArgs->pRootSignature_1_1->pRootParameters[index].ParameterType;
        if (pSignature->parameters[index].ParameterType == D3D12DDI_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
            pSignature->parameters[index].Constants =
                pArgs->pRootSignature_1_1->pRootParameters[index].Constants;
        }
    }

    status =
        pDevice->pDevice->CreateRootSignature(pArgs->NodeMask, pBlob->GetBufferPointer(),
                                              pBlob->GetBufferSize(), IID_PPV_ARGS(&pSignature->pSignature));
    pBlob->Release();
    if (FAILED(status)) {
        QcdxLogFailure(pSignature, "root-signature-create", status);
        pSignature->~QcdxRootSignature();
    }

    return status;
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID APIENTRY
QcdxDestroyRootSignature(
    _In_ D3D12DDI_HDEVICE        hDevice,
    _In_ D3D12DDI_HROOTSIGNATURE hSignature
    )
{
    QcdxRootSignature *pSignature = static_cast<QcdxRootSignature *>(hSignature.pDrvPrivate);

    UNREFERENCED_PARAMETER(hDevice);
    pSignature->pSignature->Release();
    pSignature->~QcdxRootSignature();
}

_Use_decl_annotations_
VOID
QcdxFillRootSignatureTable(
    D3D12DDI_DEVICE_FUNCS_CORE_0040 *pTable
    )
{
    pTable->pfnCalcPrivateRootSignatureSize = QcdxCalcRootSignatureSize;
    pTable->pfnCreateRootSignature = QcdxCreateRootSignature;
    pTable->pfnDestroyRootSignature = QcdxDestroyRootSignature;
}
