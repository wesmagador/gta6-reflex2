#pragma once
// Reflex 2 Frame Warp Engine for D3D12:
//  - Built-in D3D12 Compute Shader Frame Warp (camera-rotation homography, works immediately)
//  - Optional NVIDIA NGX Latewarp runtime detection (nvngx_latewarp.dll if user supplies it)

#include <d3d12.h>
#include <cstdint>
#include <string>

struct LatewarpStats {
    bool initialized = false;
    bool shaderReady = false;
    bool ngxDllFound = false;
    uint32_t width = 0;
    uint32_t height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    HRESULT lastHr = S_OK;
    std::string status = "nao inicializado";
};

class LatewarpEngine {
public:
    bool init(ID3D12Device* device, const std::wstring& modDir);
    bool warpTexture(ID3D12CommandQueue* queue,
                     ID3D12Resource* backbuffer,
                     D3D12_RESOURCE_STATES initialState,
                     float fovDeg,
                     float dYawDeg,
                     float dPitchDeg,
                     float edgeBlur,
                     float strength);
    void onResize();
    void flush(ID3D12CommandQueue* queue);
    void shutdown();

    const LatewarpStats& stats() const { return stats_; }
    ID3D12Device* device() const { return device_; }

    // Builds row-major perspective projection, camera rotation, and 32-float MatrixBuffer [M, inv(M)].
    // Convention matches chasmlol/reflex2-framewarp-reshade: clip = worldPos * WorldToView * ViewToClip.
    static void buildPerspectiveRowMajor(float out16[16], float fovYDeg, float aspect, float zn = 0.1f, float zf = 1000.0f);
    static void buildRotationRowMajor(float out16[16], float yawDeg, float pitchDeg);
    static bool buildMatrixBuffer(float out32[32],
                                  const float targetWorldToView[16],
                                  const float targetViewToClip[16],
                                  const float renderedWorldToView[16],
                                  const float renderedViewToClip[16]);

private:
    bool ensurePipeline();
    bool ensureTargets(uint32_t w, uint32_t h, DXGI_FORMAT bbFormat);
    void releaseTargets();
    void waitFence(uint64_t val);

    static constexpr uint32_t kFrameSlots = 3;

    ID3D12Device* device_ = nullptr;
    ID3D12RootSignature* rootSig_ = nullptr;
    ID3D12PipelineState* pso_ = nullptr;
    ID3D12DescriptorHeap* srvUavHeap_ = nullptr;
    UINT descInc_ = 0;

    ID3D12Resource* srcTex_ = nullptr;
    ID3D12Resource* dstTex_ = nullptr;
    ID3D12CommandAllocator* cmdAlloc_[kFrameSlots]{};
    uint64_t slotFence_[kFrameSlots]{};
    uint32_t slotIdx_ = 0;
    ID3D12GraphicsCommandList* cmdList_ = nullptr;
    ID3D12Fence* fence_ = nullptr;
    HANDLE fenceEvent_ = nullptr;
    uint64_t fenceVal_ = 0;

    LatewarpStats stats_{};
};
