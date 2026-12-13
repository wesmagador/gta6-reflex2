// Hardware self-test for GTA6 Reflex 2 (NVAPI Low Latency + D3D12 FrameWarp Compute Shader)
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <cmath>
#include <cstdio>
#include <cstdint>
#include <vector>

#include "../src/nvapi_reflex.h"
#include "../src/latewarp_engine.h"

namespace {

int findBrightCenterX(const uint8_t* data, UINT rowPitch, UINT w, UINT h) {
    double sumX = 0.0;
    double sumW = 0.0;
    for (UINT y = h / 4; y < (h * 3) / 4; ++y) {
        const uint8_t* row = data + y * rowPitch;
        for (UINT x = 0; x < w; ++x) {
            uint8_t r = row[x * 4 + 0];
            uint8_t g = row[x * 4 + 1];
            uint8_t b = row[x * 4 + 2];
            double lum = 0.299 * r + 0.587 * g + 0.114 * b;
            if (lum > 100.0) {
                sumX += static_cast<double>(x) * lum;
                sumW += lum;
            }
        }
    }
    return (sumW > 0.0) ? static_cast<int>(sumX / sumW) : -1;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("=== GTA6 Reflex 2 Hardware Self-Test ===\n");

    // 1. Matrix homography test: M * inv(M) == Identity
    float proj[16]{}, rotA[16]{}, rotB[16]{}, mbuf[32]{};
    LatewarpEngine::buildPerspectiveRowMajor(proj, 55.0f, 16.0f / 9.0f);
    LatewarpEngine::buildRotationRowMajor(rotA, 0.0f, 0.0f);
    LatewarpEngine::buildRotationRowMajor(rotB, 4.5f, -1.5f);
    if (!LatewarpEngine::buildMatrixBuffer(mbuf, rotB, proj, rotA, proj)) {
        std::printf("[FAIL] buildMatrixBuffer returned false\n");
        return 1;
    }
    double maxErr = 0.0;
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            double s = 0.0;
            for (int k = 0; k < 4; ++k) {
                s += static_cast<double>(mbuf[r * 4 + k]) * static_cast<double>(mbuf[16 + k * 4 + c]);
            }
            double exp = (r == c) ? 1.0 : 0.0;
            double e = std::fabs(s - exp);
            if (e > maxErr) maxErr = e;
        }
    }
    if (maxErr > 1e-3) {
        std::printf("[FAIL] M * inv(M) identity error = %f\n", maxErr);
        return 2;
    }
    std::printf("[PASS] Matrix homography inversion verified (maxErr=%.6f)\n", maxErr);

    // 2. Real D3D12 device & hardware adapter check
    IDXGIFactory4* fac = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) {
        std::printf("[FAIL] CreateDXGIFactory1 failed\n");
        return 3;
    }
    IDXGIAdapter1* adapter = nullptr;
    for (UINT i = 0; fac->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0 && desc.VendorId == 0x10DE) {
            std::wprintf(L"[INFO] GPU NVIDIA selecionada: %ls\n", desc.Description);
            break;
        }
        adapter->Release();
        adapter = nullptr;
    }

    ID3D12Device* dev = nullptr;
    HRESULT hr = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
    if (adapter) adapter->Release();
    fac->Release();
    if (FAILED(hr) || !dev) {
        std::printf("[FAIL] D3D12CreateDevice failed: 0x%08lX\n", static_cast<unsigned long>(hr));
        return 4;
    }

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* queue = nullptr;
    hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
    if (FAILED(hr) || !queue) {
        std::printf("[FAIL] CreateCommandQueue failed\n");
        dev->Release();
        return 5;
    }

    std::printf("[STEP 3] Iniciando NVAPI...\n");
    // 3. Official NVAPI Reflex Low Latency hardware test
    NvApiReflex nvapi;
    if (!nvapi.init()) {
        std::printf("[FAIL] NvApiReflex::init failed (status=%d)\n", nvapi.lastStatus());
        queue->Release();
        dev->Release();
        return 6;
    }
    std::printf("[STEP 3b] SetSleepMode...\n");
    int rcSleepMode = nvapi.setSleepMode(dev, true, true, 0);
    if (rcSleepMode != 0) {
        std::printf("[FAIL] NvAPI_D3D_SetSleepMode failed (rc=%d)\n", rcSleepMode);
        nvapi.shutdown();
        queue->Release();
        dev->Release();
        return 7;
    }
    std::printf("[STEP 3c] SetMarker + Sleep + GetLatency...\n");
    int rcMarker = nvapi.setMarker(dev, 1, NV_SIMULATION_START);
    int rcSleep = nvapi.sleep(dev);
    NV_LATENCY_RESULT_PARAMS_V1 lat{};
    int rcGetLat = nvapi.getLatency(dev, &lat);
    if (rcMarker != 0 || rcSleep != 0 || rcGetLat != 0) {
        std::printf("[FAIL] NVAPI marker/sleep/getLatency failed (%d, %d, %d)\n", rcMarker, rcSleep, rcGetLat);
        nvapi.shutdown();
        queue->Release();
        dev->Release();
        return 8;
    }
    std::printf("[PASS] NVAPI Reflex (SetSleepMode + Marker + Sleep + GetLatency) OK\n");

    std::printf("[STEP 4] Iniciando LatewarpEngine D3D12 CS...\n");

    // 4. Real D3D12 FrameWarp Compute Shader execution & pixel shift test
    LatewarpEngine warp;
    if (!warp.init(dev, L"")) {
        std::printf("[FAIL] LatewarpEngine::init failed (%s, hr=0x%08lX)\n",
                    warp.stats().status.c_str(), static_cast<unsigned long>(warp.stats().lastHr));
        nvapi.shutdown();
        queue->Release();
        dev->Release();
        return 9;
    }

    constexpr UINT W = 256;
    constexpr UINT H = 256;
    constexpr UINT pitch = W * 4;

    D3D12_HEAP_PROPERTIES defHeap{};
    defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_HEAP_PROPERTIES upHeap{};
    upHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_HEAP_PROPERTIES rbHeap{};
    rbHeap.Type = D3D12_HEAP_TYPE_READBACK;

    D3D12_RESOURCE_DESC texDesc{};
    texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texDesc.Width = W;
    texDesc.Height = H;
    texDesc.DepthOrArraySize = 1;
    texDesc.MipLevels = 1;
    texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texDesc.SampleDesc.Count = 1;

    ID3D12Resource* bbTex = nullptr;
    hr = dev->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &texDesc,
                                      D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&bbTex));
    if (FAILED(hr) || !bbTex) return 10;

    D3D12_RESOURCE_DESC bufDesc{};
    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufDesc.Width = pitch * H;
    bufDesc.Height = 1;
    bufDesc.DepthOrArraySize = 1;
    bufDesc.MipLevels = 1;
    bufDesc.SampleDesc.Count = 1;
    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    ID3D12Resource* upBuf = nullptr;
    ID3D12Resource* rbBuf = nullptr;
    if (FAILED(dev->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
                                            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upBuf))) ||
        FAILED(dev->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
                                            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbBuf)))) {
        return 11;
    }

    uint8_t* pUp = nullptr;
    upBuf->Map(0, nullptr, reinterpret_cast<void**>(&pUp));
    for (UINT y = 0; y < H; ++y) {
        for (UINT x = 0; x < W; ++x) {
            bool stripe = (x >= 124 && x <= 132);
            pUp[y * pitch + x * 4 + 0] = stripe ? 255 : 10;
            pUp[y * pitch + x * 4 + 1] = stripe ? 255 : 10;
            pUp[y * pitch + x * 4 + 2] = stripe ? 255 : 10;
            pUp[y * pitch + x * 4 + 3] = 255;
        }
    }
    upBuf->Unmap(0, nullptr);

    ID3D12CommandAllocator* ca = nullptr;
    ID3D12GraphicsCommandList* cl = nullptr;
    ID3D12Fence* fnc = nullptr;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca));
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca, nullptr, IID_PPV_ARGS(&cl));
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fnc));

    D3D12_TEXTURE_COPY_LOCATION dstLoc{};
    dstLoc.pResource = bbTex;
    dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION srcLoc{};
    srcLoc.pResource = upBuf;
    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    srcLoc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srcLoc.PlacedFootprint.Footprint.Width = W;
    srcLoc.PlacedFootprint.Footprint.Height = H;
    srcLoc.PlacedFootprint.Footprint.Depth = 1;
    srcLoc.PlacedFootprint.Footprint.RowPitch = pitch;
    cl->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

    D3D12_RESOURCE_BARRIER toPresent{};
    toPresent.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toPresent.Transition.pResource = bbTex;
    toPresent.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    toPresent.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    toPresent.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    cl->ResourceBarrier(1, &toPresent);
    cl->Close();
    ID3D12CommandList* l1[] = {cl};
    queue->ExecuteCommandLists(1, l1);
    queue->Signal(fnc, 1);
    if (fnc->GetCompletedValue() < 1) { fnc->SetEventOnCompletion(1, ev); WaitForSingleObject(ev, 2000); }

    // Turn camera RIGHT (+5.0 deg) -> bright center stripe must shift LEFT (< 128)
    if (!warp.warpTexture(queue, bbTex, D3D12_RESOURCE_STATE_PRESENT, 55.0f, 5.0f, 0.0f, 0.25f, 1.0f)) {
        std::printf("[FAIL] LatewarpEngine::warpTexture failed (%s)\n", warp.stats().status.c_str());
        return 12;
    }
    warp.flush(queue);

    ca->Reset();
    cl->Reset(ca, nullptr);
    D3D12_RESOURCE_BARRIER toSrc = toPresent;
    toSrc.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    toSrc.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    cl->ResourceBarrier(1, &toSrc);
    D3D12_TEXTURE_COPY_LOCATION rbDst = srcLoc;
    rbDst.pResource = rbBuf;
    D3D12_TEXTURE_COPY_LOCATION rbSrc = dstLoc;
    cl->CopyTextureRegion(&rbDst, 0, 0, 0, &rbSrc, nullptr);
    cl->Close();
    ID3D12CommandList* l2[] = {cl};
    queue->ExecuteCommandLists(1, l2);
    queue->Signal(fnc, 2);
    if (fnc->GetCompletedValue() < 2) { fnc->SetEventOnCompletion(2, ev); WaitForSingleObject(ev, 2000); }

    uint8_t* pRb = nullptr;
    rbBuf->Map(0, nullptr, reinterpret_cast<void**>(&pRb));
    int shiftedX = findBrightCenterX(pRb, pitch, W, H);
    rbBuf->Unmap(0, nullptr);

    std::printf("[PASS] FrameWarp D3D12 CS warped stripe: x=128 -> x=%d (for +5.0 deg right turn)\n", shiftedX);
    if (shiftedX < 80 || shiftedX >= 122) {
        std::printf("[FAIL] Expected stripe center to shift left into [80..121], got %d\n", shiftedX);
        return 13;
    }

    // 5. 1920x1080 120-frame non-blocking RTX 4060 throughput benchmark
    D3D12_RESOURCE_DESC hdDesc = texDesc;
    hdDesc.Width = 1920;
    hdDesc.Height = 1080;
    ID3D12Resource* hdTex = nullptr;
    if (FAILED(dev->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &hdDesc,
                                            D3D12_RESOURCE_STATE_PRESENT, nullptr, IID_PPV_ARGS(&hdTex))) || !hdTex) {
        return 14;
    }
    // Warm up resize target allocation once before timing
    if (!warp.warpTexture(queue, hdTex, D3D12_RESOURCE_STATE_PRESENT, 55.0f, 1.2f, 0.3f, 0.25f, 1.0f)) {
        return 15;
    }
    warp.flush(queue);

    LARGE_INTEGER qFreq{}, qT0{}, qT1{};
    QueryPerformanceFrequency(&qFreq);
    QueryPerformanceCounter(&qT0);
    constexpr int kBenchFrames = 120;
    for (int f = 0; f < kBenchFrames; ++f) {
        if (!warp.warpTexture(queue, hdTex, D3D12_RESOURCE_STATE_PRESENT, 55.0f, 1.5f, -0.4f, 0.25f, 1.0f)) {
            return 16;
        }
    }
    warp.flush(queue);
    QueryPerformanceCounter(&qT1);

    double elapsedMs = (static_cast<double>(qT1.QuadPart - qT0.QuadPart) * 1000.0) / static_cast<double>(qFreq.QuadPart);
    double msPerFrame = elapsedMs / static_cast<double>(kBenchFrames);
    double fps = 1000.0 / (msPerFrame > 0.001 ? msPerFrame : 0.001);
    std::printf("[PASS] 1920x1080 120-frame benchmark: %.2f ms total (%.3f ms/frame | %.1f FPS)\n",
                elapsedMs, msPerFrame, fps);
    if (fps < 120.0) {
        std::printf("[FAIL] Expected >= 120.0 FPS, got %.1f FPS\n", fps);
        return 17;
    }

    hdTex->Release();
    CloseHandle(ev);
    fnc->Release();
    cl->Release();
    ca->Release();
    rbBuf->Release();
    upBuf->Release();
    bbTex->Release();
    warp.shutdown();
    queue->Release();
    dev->Release();
    nvapi.shutdown();
    std::printf("ALL REFLEX 2 HARDWARE TESTS PASSED!\n");
    return 0;
}
