/* Verify installed QCDX UMDs through the system D3D12 runtime and DXGI. */
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dkmthk.h>
#include <qcdx_escape.h>
#include <wrl/client.h>
#include <cstdio>
#include <cwchar>

using Microsoft::WRL::ComPtr;

_IRQL_requires_(PASSIVE_LEVEL)
static BOOL
QcdxInspectAdapter(
    _In_ const LUID *pLuid
    )
{
    D3DKMT_OPENADAPTERFROMLUID open = {};
    D3DKMT_QUERYADAPTERINFO    query = {};
    D3DKMT_CLOSEADAPTER        close = {};
    D3DKMT_UMDFILENAMEINFO     filename = {};
    qcdx_adapter_info_luid     info = {};
    NTSTATUS                  status;
    BOOL                      matched;

    open.AdapterLuid = *pLuid;
    status = D3DKMTOpenAdapterFromLuid(&open);
    if (status < 0) {
        printf("  D3DKMTOpenAdapterFromLuid status=%08lx\n", static_cast<ULONG>(status));
        return FALSE;
    }

    query.hAdapter = open.hAdapter;
    query.Type = KMTQAITYPE_UMDRIVERPRIVATE;
    query.pPrivateDriverData = &info;
    query.PrivateDriverDataSize = sizeof(info);
    status = D3DKMTQueryAdapterInfo(&query);
    matched = status >= 0 && info.base.magic == QCDX_ESC_MAGIC &&
              info.luid_low == pLuid->LowPart && info.luid_high == pLuid->HighPart;
    printf("  QCDX private status=%08lx magic=%08x features=%08x LUID=%08lx:%08lx matched=%u\n",
           static_cast<ULONG>(status), info.base.magic, info.base.features,
           static_cast<ULONG>(info.luid_high), static_cast<ULONG>(info.luid_low), matched);

    filename.Version = KMTUMDVERSION_DX12;
    query.Type = KMTQAITYPE_UMDRIVERNAME;
    query.pPrivateDriverData = &filename;
    query.PrivateDriverDataSize = sizeof(filename);
    status = D3DKMTQueryAdapterInfo(&query);
    filename.UmdFileName[ARRAYSIZE(filename.UmdFileName) - 1] = L'\0';
    if (status >= 0) {
        printf("  Registered D3D12 UMD=%ls\n", filename.UmdFileName);
    }
    else {
        printf("  D3D12 UMD name query status=%08lx\n", static_cast<ULONG>(status));
    }

    close.hAdapter = open.hAdapter;
    status = D3DKMTCloseAdapter(&close);
    if (status < 0) {
        printf("  D3DKMTCloseAdapter status=%08lx\n", static_cast<ULONG>(status));
    }

    return matched;
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT
QcdxWaitForQueue(
    _In_ ID3D12CommandQueue *pQueue,
    _In_ ID3D12Fence        *pFence,
    _In_ HANDLE             hEvent,
    _In_ UINT64             value
    )
{
    HRESULT status;
    DWORD   waitResult;

    status = pQueue->Signal(pFence, value);
    if (FAILED(status)) {
        return status;
    }

    status = pFence->SetEventOnCompletion(value, hEvent);
    if (FAILED(status)) {
        return status;
    }

    waitResult = WaitForSingleObject(hEvent, 10000);
    if (waitResult != WAIT_OBJECT_0) {
        return waitResult == WAIT_TIMEOUT ? DXGI_ERROR_DEVICE_HUNG : HRESULT_FROM_WIN32(GetLastError());
    }

    return S_OK;
}

_IRQL_requires_(PASSIVE_LEVEL)
static HRESULT
QcdxExerciseDevice(
    _In_ ID3D12Device  *pDevice,
    _In_ IDXGIFactory2 *pFactory,
    _In_ HWND          hWindow,
    _In_ HANDLE        hEvent
    )
{
    ComPtr<ID3D12CommandQueue>        pQueue;
    ComPtr<ID3D12CommandAllocator>    pAllocator;
    ComPtr<ID3D12GraphicsCommandList> pCommands;
    ComPtr<ID3D12DescriptorHeap>      pDescriptors;
    ComPtr<ID3D12Resource>            pUpload;
    ComPtr<ID3D12Resource>            pReadback;
    ComPtr<ID3D12Fence>               pFence;
    ComPtr<IDXGISwapChain1>           pSwapChain1;
    ComPtr<IDXGISwapChain3>           pSwapChain;
    ComPtr<ID3D12Resource>            pBackBuffer;
    D3D12_COMMAND_QUEUE_DESC         queueDesc = {};
    D3D12_HEAP_PROPERTIES            properties = {};
    D3D12_RESOURCE_DESC              bufferDesc = {};
    D3D12_DESCRIPTOR_HEAP_DESC       descriptorDesc = {};
    D3D12_RESOURCE_BARRIER           barrier = {};
    D3D12_CPU_DESCRIPTOR_HANDLE      rtv;
    D3D12_RANGE                      range = {0, 4096};
    D3D12_RANGE                      writtenRange = {};
    DXGI_SWAP_CHAIN_DESC1            swapDesc = {};
    ID3D12CommandList               *pLists[1];
    const CHAR                      *pStep = "create-queue";
    VOID                            *pPixels;
    UINT                             index;
    UINT                             frame;
    UINT64                           fenceValue = 1;
    FLOAT                            color[4] = {0.2f, 0.5f, 0.8f, 1.0f};
    HRESULT                          status;
    MSG                              message;

    status = pDevice->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&pQueue));
    if (FAILED(status)) {
        goto failure;
    }

    pStep = "create-allocator";
    status = pDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&pAllocator));
    if (FAILED(status)) {
        goto failure;
    }

    pStep = "create-command-list";
    status = pDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, pAllocator.Get(), nullptr,
                                         IID_PPV_ARGS(&pCommands));
    if (FAILED(status)) {
        goto failure;
    }

    pLists[0] = pCommands.Get();
    properties.Type = D3D12_HEAP_TYPE_UPLOAD;
    bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDesc.Width = 4096;
    bufferDesc.Height = 1;
    bufferDesc.DepthOrArraySize = 1;
    bufferDesc.MipLevels = 1;
    bufferDesc.SampleDesc.Count = 1;
    bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    pStep = "create-upload";
    status = pDevice->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &bufferDesc,
                                               D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                               IID_PPV_ARGS(&pUpload));
    if (FAILED(status)) {
        goto failure;
    }

    properties.Type = D3D12_HEAP_TYPE_READBACK;
    pStep = "create-readback";
    status = pDevice->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &bufferDesc,
                                               D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&pReadback));
    if (FAILED(status)) {
        goto failure;
    }

    pStep = "map-upload";
    status = pUpload->Map(0, &writtenRange, &pPixels);
    if (FAILED(status)) {
        goto failure;
    }

    for (index = 0; index < 1024; ++index) {
        static_cast<UINT32 *>(pPixels)[index] = 0xa6600000u + index;
    }
    pUpload->Unmap(0, &range);
    pCommands->CopyBufferRegion(pReadback.Get(), 0, pUpload.Get(), 0, 4096);
    pStep = "close-copy";
    status = pCommands->Close();
    if (FAILED(status)) {
        goto failure;
    }

    pStep = "create-fence";
    status = pDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&pFence));
    if (FAILED(status)) {
        goto failure;
    }

    pQueue->ExecuteCommandLists(1, pLists);
    pStep = "copy-fence";
    status = QcdxWaitForQueue(pQueue.Get(), pFence.Get(), hEvent, fenceValue++);
    if (FAILED(status)) {
        goto failure;
    }

    pStep = "map-readback";
    status = pReadback->Map(0, &range, &pPixels);
    if (FAILED(status)) {
        goto failure;
    }

    for (index = 0; index < 1024; ++index) {
        if (static_cast<const UINT32 *>(pPixels)[index] != 0xa6600000u + index) {
            pReadback->Unmap(0, &writtenRange);
            status = E_FAIL;
            pStep = "copy-readback-pixels";
            goto failure;
        }
    }
    pReadback->Unmap(0, &writtenRange);

    swapDesc.Width = 257;
    swapDesc.Height = 193;
    swapDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    swapDesc.SampleDesc.Count = 1;
    swapDesc.BufferCount = 2;
    swapDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swapDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    pStep = "create-swapchain";
    status = pFactory->CreateSwapChainForHwnd(pQueue.Get(), hWindow, &swapDesc, nullptr, nullptr,
                                              &pSwapChain1);
    if (FAILED(status)) {
        goto failure;
    }

    pStep = "query-swapchain3";
    status = pSwapChain1.As(&pSwapChain);
    if (FAILED(status)) {
        goto failure;
    }

    descriptorDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    descriptorDesc.NumDescriptors = 1;
    pStep = "create-rtv-heap";
    status = pDevice->CreateDescriptorHeap(&descriptorDesc, IID_PPV_ARGS(&pDescriptors));
    if (FAILED(status)) {
        goto failure;
    }

    rtv = pDescriptors->GetCPUDescriptorHandleForHeapStart();
    for (frame = 0; frame < 120; ++frame) {
        while (PeekMessageW(&message, hWindow, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }


        if (frame == 60) {
            pStep = "resize-swapchain";
            status = pSwapChain->ResizeBuffers(2, 321, 241, DXGI_FORMAT_UNKNOWN, 0);
            if (FAILED(status)) {
                goto failure;
            }
        }

        pStep = "get-backbuffer";
        status = pSwapChain->GetBuffer(pSwapChain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&pBackBuffer));
        if (FAILED(status)) {
            goto failure;
        }

        pStep = "reset-allocator";
        status = pAllocator->Reset();
        if (FAILED(status)) {
            goto failure;
        }

        pStep = "reset-command-list";
        status = pCommands->Reset(pAllocator.Get(), nullptr);
        if (FAILED(status)) {
            goto failure;
        }

        pDevice->CreateRenderTargetView(pBackBuffer.Get(), nullptr, rtv);
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = pBackBuffer.Get();
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        pCommands->ResourceBarrier(1, &barrier);
        color[0] = FLOAT(frame % 60) / 60;
        pCommands->ClearRenderTargetView(rtv, color, 0, nullptr);
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        pCommands->ResourceBarrier(1, &barrier);
        pStep = "close-frame";
        status = pCommands->Close();
        if (FAILED(status)) {
            goto failure;
        }

        pQueue->ExecuteCommandLists(1, pLists);
        pStep = "present";
        status = pSwapChain->Present(1, 0);
        if (FAILED(status)) {
            goto failure;
        }

        pStep = "frame-fence";
        status = QcdxWaitForQueue(pQueue.Get(), pFence.Get(), hEvent, fenceValue++);
        if (FAILED(status)) {
            goto failure;
        }

        pBackBuffer.Reset();
    }

    return pDevice->GetDeviceRemovedReason();

failure:
    printf("QCDX runtime step=%s status=%08lx removed=%08lx\n", pStep, status,
           pDevice->GetDeviceRemovedReason());
    return status;
}

_IRQL_requires_(PASSIVE_LEVEL)
INT
wmain(VOID)
{
    typedef HRESULT (WINAPI *QcdxCreateFactory)(REFIID, VOID **);
    ComPtr<IDXGIFactory4> pFactory;
    ComPtr<IDXGIAdapter1> pAdapter;
    ComPtr<IDXGIAdapter1> pCandidate;
    ComPtr<ID3D12Device>  pDevice;
    PFN_D3D12_CREATE_DEVICE pCreateDevice;
    QcdxCreateFactory    pCreateFactory;
    DXGI_ADAPTER_DESC1   description = {};
    WNDCLASSW            windowClass = {};
    HMODULE              hD3d12;
    HMODULE              hDxgi;
    HWND                 hWindow;
    HANDLE               hEvent;
    HRESULT              status;
    UINT                 index;
    UINT                 selectedIndex = MAXUINT32;

    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    if (!SetEnvironmentVariableW(L"QCDX_D3D12_DIAGNOSTICS", L"1")) {
        printf("Enable QCDX diagnostics failed error=%lu\n", GetLastError());
        return 1;
    }

    hD3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    hDxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!hD3d12 || !hDxgi) {
        printf("System runtime load failed error=%lu\n", GetLastError());
        return 1;
    }

    pCreateDevice = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(hD3d12, "D3D12CreateDevice"));
    pCreateFactory = reinterpret_cast<QcdxCreateFactory>(GetProcAddress(hDxgi, "CreateDXGIFactory1"));
    if (!pCreateDevice || !pCreateFactory) {
        return 1;
    }

    status = pCreateFactory(IID_PPV_ARGS(&pFactory));
    if (FAILED(status)) {
        printf("CreateDXGIFactory1 status=%08lx\n", status);
        return 1;
    }

    for (index = 0; ; ++index) {
        pCandidate.Reset();
        status = pFactory->EnumAdapters1(index, &pCandidate);
        if (status == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        if (FAILED(status)) {
            printf("EnumAdapters1 index=%u status=%08lx\n", index, status);
            return 1;
        }

        status = pCandidate->GetDesc1(&description);
        if (FAILED(status)) {
            printf("GetDesc1 index=%u status=%08lx\n", index, status);
            return 1;
        }

        printf("Adapter[%u]=%ls VendorId=%08x DeviceId=%08x Flags=%08x LUID=%08lx:%08lx\n",
               index, description.Description, description.VendorId, description.DeviceId,
               description.Flags, static_cast<ULONG>(description.AdapterLuid.HighPart),
               description.AdapterLuid.LowPart);
        if (QcdxInspectAdapter(&description.AdapterLuid) && !pAdapter) {
            pAdapter = pCandidate;
            selectedIndex = index;
        }
    }
    if (!pAdapter) {
        printf("SKIP: QCDX adapter unavailable; enumerated=%u\n", index);
        return 77;
    }

    printf("Selected QCDX adapter index=%u; calling system D3D12CreateDevice\n", selectedIndex);
    status = pCreateDevice(pAdapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&pDevice));
    if (FAILED(status)) {
        printf("D3D12CreateDevice status=%08lx\n", status);
        return 1;
    }

    printf("D3D12CreateDevice succeeded\n");
    if (!GetModuleHandleW(L"qcdx_d3d12_x86.dll") &&
        !GetModuleHandleW(L"qcdx_d3d12_arm64.dll") &&
        !GetModuleHandleW(L"qcdx_d3d12_arm64ec.dll")) {
        printf("QCDX D3D12 UMD was not loaded\n");
        return 1;
    }

    windowClass.lpfnWndProc = DefWindowProcW;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.lpszClassName = L"QcdxRuntimeCheck";
    if (!RegisterClassW(&windowClass)) {
        return 1;
    }

    hWindow = CreateWindowW(windowClass.lpszClassName, L"QCDX system D3D12", WS_OVERLAPPEDWINDOW,
                             CW_USEDEFAULT, CW_USEDEFAULT, 480, 360, nullptr, nullptr,
                             windowClass.hInstance, nullptr);
    if (!hWindow) {
        return 1;
    }

    hEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!hEvent) {
        DestroyWindow(hWindow);
        return 1;
    }

    ShowWindow(hWindow, SW_SHOW);
    status = QcdxExerciseDevice(pDevice.Get(), pFactory.Get(), hWindow, hEvent);
    CloseHandle(hEvent);
    DestroyWindow(hWindow);
    if (FAILED(status)) {
        return 1;
    }

    printf("System QCDX D3D12 copy, queue fence, 120 presents and resize passed\n");
    return 0;
}
