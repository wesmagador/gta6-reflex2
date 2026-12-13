#include "latewarp_engine.h"

#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kDegToRad = kPi / 180.0f;

using PfnD3DCompile = HRESULT(WINAPI*)(LPCVOID pSrcData,
                                      SIZE_T SrcDataSize,
                                      LPCSTR pSourceName,
                                      const D3D_SHADER_MACRO* pDefines,
                                      ID3DInclude* pInclude,
                                      LPCSTR pEntrypoint,
                                      LPCSTR pTarget,
                                      UINT Flags1,
                                      UINT Flags2,
                                      ID3DBlob** ppCode,
                                      ID3DBlob** ppErrorMsgs);

const char kFrameWarpHlsl[] = R"HLSL(
cbuffer WarpConstants : register(b0)
{
    float4 cMat0;
    float4 cMat1;
    float4 cMat2;
    float4 cMat3;
    uint   cWidth;
    uint   cHeight;
    float  cEdgeBlur;
    float  cStrength;
};

Texture2D<float4>   gSrc : register(t0);
RWTexture2D<float4> gDst : register(u0);

float4 sampleBilinearClamped(float2 uv, float2 dims)
{
    float2 clamped = clamp(uv, float2(0.0, 0.0), float2(1.0, 1.0));
    float2 px = clamped * (dims - 1.0);
    int2 p0 = int2(floor(px));
    int2 p1 = min(p0 + int2(1, 1), int2(dims) - int2(1, 1));
    float2 f = frac(px);

    float4 c00 = gSrc.Load(int3(p0.x, p0.y, 0));
    float4 c10 = gSrc.Load(int3(p1.x, p0.y, 0));
    float4 c01 = gSrc.Load(int3(p0.x, p1.y, 0));
    float4 c11 = gSrc.Load(int3(p1.x, p1.y, 0));
    return lerp(lerp(c00, c10, f.x), lerp(c01, c11, f.x), f.y);
}

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= cWidth || tid.y >= cHeight) return;

    float2 dims = float2((float)cWidth, (float)cHeight);
    float2 dstUv = (float2(tid.xy) + 0.5) / dims;

    float4 clipTarget = float4(dstUv.x * 2.0 - 1.0, 1.0 - dstUv.y * 2.0, 0.5, 1.0);
    // Row-vector multiply: clipRendered = clipTarget * M
    float4 clipRendered =
        clipTarget.x * cMat0 +
        clipTarget.y * cMat1 +
        clipTarget.z * cMat2 +
        clipTarget.w * cMat3;

    float invW = 1.0 / ((abs(clipRendered.w) > 1e-5) ? clipRendered.w : 1e-5);
    float2 ndcSrc = clipRendered.xy * invW;
    float2 srcUv = float2(ndcSrc.x * 0.5 + 0.5, 0.5 - ndcSrc.y * 0.5);
    srcUv = lerp(dstUv, srcUv, clamp(cStrength, 0.0, 1.5));

    float4 col = sampleBilinearClamped(srcUv, dims);

    // Optional soft edge-blur on out-of-bounds clamp border (mirrors Edge Blur setting)
    if (cEdgeBlur > 0.01 && (srcUv.x < 0.0 || srcUv.x > 1.0 || srcUv.y < 0.0 || srcUv.y > 1.0))
    {
        float oob = max(max(-srcUv.x, srcUv.x - 1.0), max(-srcUv.y, srcUv.y - 1.0));
        float rad = saturate(oob * 28.0) * cEdgeBlur * 2.0 / max(dims.x, 1.0);
        float4 b = col * 0.40;
        b += sampleBilinearClamped(srcUv + float2( rad,  0.0), dims) * 0.15;
        b += sampleBilinearClamped(srcUv + float2(-rad,  0.0), dims) * 0.15;
        b += sampleBilinearClamped(srcUv + float2( 0.0,  rad), dims) * 0.15;
        b += sampleBilinearClamped(srcUv + float2( 0.0, -rad), dims) * 0.15;
        col = b;
    }

    gDst[tid.xy] = col;
}
)HLSL";

DXGI_FORMAT stripSrgb(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
        default: return fmt;
    }
}

bool isUavSupportedFormat(DXGI_FORMAT fmt) {
    DXGI_FORMAT lin = stripSrgb(fmt);
    return lin == DXGI_FORMAT_R8G8B8A8_UNORM ||
           lin == DXGI_FORMAT_B8G8R8A8_UNORM ||
           lin == DXGI_FORMAT_R10G10B10A2_UNORM ||
           lin == DXGI_FORMAT_R16G16B16A16_FLOAT;
}

void matMul4x4(float out[16], const float a[16], const float b[16]) {
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            out[r * 4 + c] =
                a[r * 4 + 0] * b[0 * 4 + c] +
                a[r * 4 + 1] * b[1 * 4 + c] +
                a[r * 4 + 2] * b[2 * 4 + c] +
                a[r * 4 + 3] * b[3 * 4 + c];
        }
    }
}

bool matInvert4x4(float out[16], const float m[16]) {
    double inv[16]{};
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];

    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];

    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];

    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];

    double det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (std::fabs(det) < 1e-12) return false;
    det = 1.0 / det;
    for (int i = 0; i < 16; ++i) out[i] = static_cast<float>(inv[i] * det);
    return true;
}

bool fileExistsW(const std::wstring& p) {
    if (p.empty()) return false;
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

D3D12_RESOURCE_BARRIER makeTransition(ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

}  // namespace

void LatewarpEngine::buildPerspectiveRowMajor(float out16[16], float fovYDeg, float aspect, float zn, float zf) {
    std::memset(out16, 0, sizeof(float) * 16);
    float fovRad = std::clamp(fovYDeg, 25.0f, 120.0f) * kDegToRad;
    float yScale = 1.0f / std::tan(fovRad * 0.5f);
    float xScale = yScale / std::max(0.1f, aspect);
    float q = zf / (zf - zn);

    out16[0 * 4 + 0] = xScale;
    out16[1 * 4 + 1] = yScale;
    out16[2 * 4 + 2] = q;
    out16[2 * 4 + 3] = 1.0f;
    out16[3 * 4 + 2] = -zn * q;
}

void LatewarpEngine::buildRotationRowMajor(float out16[16], float yawDeg, float pitchDeg) {
    // World-to-View rotation matrix for camera turned right by +yawDeg and pitched up by +pitchDeg (row-vector LH).
    // +Z is forward, +X is right, +Y is up.
    float y = yawDeg * kDegToRad;
    float p = pitchDeg * kDegToRad;

    float cy = std::cos(y), sy = std::sin(y);
    float cp = std::cos(p), sp = std::sin(p);

    // Rotation around Y (turn right by +yaw): world -> view rotates by -yaw around Y
    float ry[16] = {
        cy, 0.0f, sy, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        -sy, 0.0f, cy, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
    };
    // Rotation around X (look up by +pitch): world -> view rotates by +pitch around X
    // Point ahead (0, 0, 1) -> y_view = -sin(pitch) so it moves downward on screen.
    float rx[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, cp, sp, 0.0f,
        0.0f, -sp, cp, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
    };
    matMul4x4(out16, ry, rx);
}

bool LatewarpEngine::buildMatrixBuffer(float out32[32],
                                       const float targetWorldToView[16],
                                       const float targetViewToClip[16],
                                       const float renderedWorldToView[16],
                                       const float renderedViewToClip[16]) {
    float vpTarget[16]{}, vpRendered[16]{}, invVpTarget[16]{};
    matMul4x4(vpTarget, targetWorldToView, targetViewToClip);
    matMul4x4(vpRendered, renderedWorldToView, renderedViewToClip);
    if (!matInvert4x4(invVpTarget, vpTarget)) return false;

    float m[16]{}, invM[16]{};
    matMul4x4(m, invVpTarget, vpRendered);
    if (!matInvert4x4(invM, m)) return false;

    std::memcpy(out32, m, sizeof(float) * 16);
    std::memcpy(out32 + 16, invM, sizeof(float) * 16);
    return true;
}

bool LatewarpEngine::init(ID3D12Device* device, const std::wstring& modDir) {
    if (!device) return false;
    if (stats_.initialized && device_ == device) return true;

    shutdown();
    device_ = device;
    device_->AddRef();

    if (!modDir.empty()) {
        std::wstring p1 = modDir + L"nvngx_latewarp.dll";
        std::wstring p2 = modDir + L"reflex2\\nvngx_latewarp.dll";
        stats_.ngxDllFound = fileExistsW(p1) || fileExistsW(p2);
    }

    if (!ensurePipeline()) {
        stats_.initialized = false;
        return false;
    }

    for (uint32_t i = 0; i < kFrameSlots; ++i) {
        HRESULT hr = device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&cmdAlloc_[i]));
        if (FAILED(hr)) {
            stats_.lastHr = hr;
            stats_.status = "falha CreateCommandAllocator";
            shutdown();
            return false;
        }
        slotFence_[i] = 0;
    }
    slotIdx_ = 0;

    HRESULT hr = device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, cmdAlloc_[0], pso_, IID_PPV_ARGS(&cmdList_));
    if (FAILED(hr)) {
        stats_.lastHr = hr;
        stats_.status = "falha CreateCommandList";
        shutdown();
        return false;
    }
    cmdList_->Close();

    hr = device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
    if (FAILED(hr)) {
        stats_.lastHr = hr;
        stats_.status = "falha CreateFence";
        shutdown();
        return false;
    }
    fenceEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    stats_.initialized = true;
    stats_.shaderReady = true;
    stats_.status = stats_.ngxDllFound ? "FrameWarp (CS + NGX DLL detectada)" : "FrameWarp D3D12 CS ativo";
    return true;
}

bool LatewarpEngine::ensurePipeline() {
    HMODULE d3dc = GetModuleHandleW(L"d3dcompiler_47.dll");
    if (!d3dc) d3dc = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!d3dc) {
        stats_.status = "d3dcompiler_47.dll ausente";
        return false;
    }
    auto fnCompile = reinterpret_cast<PfnD3DCompile>(GetProcAddress(d3dc, "D3DCompile"));
    if (!fnCompile) {
        stats_.status = "D3DCompile ausente";
        return false;
    }

    ID3DBlob* csBlob = nullptr;
    ID3DBlob* errBlob = nullptr;
    HRESULT hr = fnCompile(kFrameWarpHlsl, sizeof(kFrameWarpHlsl) - 1, "FrameWarpCS",
                           nullptr, nullptr, "main", "cs_5_0", 0, 0, &csBlob, &errBlob);
    if (errBlob) errBlob->Release();
    if (FAILED(hr) || !csBlob) {
        if (csBlob) csBlob->Release();
        stats_.lastHr = hr;
        stats_.status = "falha compilando FrameWarpCS";
        return false;
    }

    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 1;
    ranges[0].BaseShaderRegister = 0;
    ranges[0].RegisterSpace = 0;
    ranges[0].OffsetInDescriptorsFromTableStart = 0;

    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1;
    ranges[1].BaseShaderRegister = 0;
    ranges[1].RegisterSpace = 0;
    ranges[1].OffsetInDescriptorsFromTableStart = 1;

    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.RegisterSpace = 0;
    params[0].Constants.Num32BitValues = 20;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 2;
    params[1].DescriptorTable.pDescriptorRanges = ranges;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = 2;
    rsDesc.pParameters = params;
    rsDesc.NumStaticSamplers = 0;
    rsDesc.pStaticSamplers = nullptr;
    rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ID3DBlob* sigBlob = nullptr;
    ID3DBlob* sigErr = nullptr;
    hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &sigErr);
    if (sigErr) sigErr->Release();
    if (FAILED(hr) || !sigBlob) {
        if (sigBlob) sigBlob->Release();
        csBlob->Release();
        stats_.lastHr = hr;
        stats_.status = "falha SerializeRootSignature";
        return false;
    }

    hr = device_->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&rootSig_));
    sigBlob->Release();
    if (FAILED(hr)) {
        csBlob->Release();
        stats_.lastHr = hr;
        stats_.status = "falha CreateRootSignature";
        return false;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = rootSig_;
    psoDesc.CS.pShaderBytecode = csBlob->GetBufferPointer();
    psoDesc.CS.BytecodeLength = csBlob->GetBufferSize();
    hr = device_->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso_));
    csBlob->Release();
    if (FAILED(hr)) {
        stats_.lastHr = hr;
        stats_.status = "falha CreateComputePipelineState";
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.NumDescriptors = 2;
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = device_->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&srvUavHeap_));
    if (FAILED(hr)) {
        stats_.lastHr = hr;
        stats_.status = "falha CreateDescriptorHeap";
        return false;
    }
    descInc_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return true;
}

bool LatewarpEngine::ensureTargets(uint32_t w, uint32_t h, DXGI_FORMAT bbFormat) {
    DXGI_FORMAT linFmt = stripSrgb(bbFormat);
    if (!isUavSupportedFormat(linFmt)) {
        stats_.status = "formato backbuffer nao suportado";
        return false;
    }

    if (srcTex_ && dstTex_ && stats_.width == w && stats_.height == h && stats_.format == linFmt) {
        return true;
    }

    releaseTargets();

    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC srcDesc{};
    srcDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    srcDesc.Width = w;
    srcDesc.Height = h;
    srcDesc.DepthOrArraySize = 1;
    srcDesc.MipLevels = 1;
    srcDesc.Format = linFmt;
    srcDesc.SampleDesc.Count = 1;
    srcDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    srcDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

    HRESULT hr = device_->CreateCommittedResource(
        &hp, D3D12_HEAP_FLAG_NONE, &srcDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&srcTex_));
    if (FAILED(hr)) {
        stats_.lastHr = hr;
        stats_.status = "falha criando srcTex";
        return false;
    }

    D3D12_RESOURCE_DESC dstDesc = srcDesc;
    dstDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    hr = device_->CreateCommittedResource(
        &hp, D3D12_HEAP_FLAG_NONE, &dstDesc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&dstTex_));
    if (FAILED(hr)) {
        releaseTargets();
        stats_.lastHr = hr;
        stats_.status = "falha criando dstTex";
        return false;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE cpu0 = srvUavHeap_->GetCPUDescriptorHandleForHeapStart();
    D3D12_CPU_DESCRIPTOR_HANDLE cpu1{cpu0.ptr + descInc_};

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = linFmt;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    device_->CreateShaderResourceView(srcTex_, &srv, cpu0);

    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = linFmt;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device_->CreateUnorderedAccessView(dstTex_, nullptr, &uav, cpu1);

    stats_.width = w;
    stats_.height = h;
    stats_.format = linFmt;
    return true;
}

bool LatewarpEngine::warpTexture(ID3D12CommandQueue* queue,
                                 ID3D12Resource* backbuffer,
                                 D3D12_RESOURCE_STATES initialState,
                                 float fovDeg,
                                 float dYawDeg,
                                 float dPitchDeg,
                                 float edgeBlur,
                                 float strength) {
    if (!stats_.initialized || !queue || !backbuffer || !cmdList_ || !pso_ || !fence_) return false;

    D3D12_RESOURCE_DESC bbDesc = backbuffer->GetDesc();
    if (bbDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || bbDesc.SampleDesc.Count != 1) {
        return false;
    }
    uint32_t w = static_cast<uint32_t>(bbDesc.Width);
    uint32_t h = static_cast<uint32_t>(bbDesc.Height);
    if (w == 0 || h == 0) return false;

    if (!ensureTargets(w, h, bbDesc.Format)) return false;

    uint32_t s = slotIdx_ % kFrameSlots;
    if (!cmdAlloc_[s]) return false;
    if (slotFence_[s] != 0) {
        waitFence(slotFence_[s]);
    }

    float aspect = static_cast<float>(w) / static_cast<float>(h);
    float proj[16]{}, rotRendered[16]{}, rotTarget[16]{}, matBuf[32]{};
    buildPerspectiveRowMajor(proj, fovDeg, aspect);
    buildRotationRowMajor(rotRendered, 0.0f, 0.0f);
    buildRotationRowMajor(rotTarget, dYawDeg, dPitchDeg);
    if (!buildMatrixBuffer(matBuf, rotTarget, proj, rotRendered, proj)) return false;

    HRESULT hr = cmdAlloc_[s]->Reset();
    if (FAILED(hr)) {
        stats_.lastHr = hr;
        return false;
    }
    hr = cmdList_->Reset(cmdAlloc_[s], pso_);
    if (FAILED(hr)) {
        stats_.lastHr = hr;
        return false;
    }

    if (initialState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        D3D12_RESOURCE_BARRIER b = makeTransition(backbuffer, initialState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmdList_->ResourceBarrier(1, &b);
    }

    cmdList_->CopyResource(srcTex_, backbuffer);

    D3D12_RESOURCE_BARRIER preBars[2] = {
        makeTransition(srcTex_, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
        makeTransition(backbuffer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
    };
    cmdList_->ResourceBarrier(2, preBars);

    ID3D12DescriptorHeap* heaps[] = {srvUavHeap_};
    cmdList_->SetDescriptorHeaps(1, heaps);
    cmdList_->SetComputeRootSignature(rootSig_);

    uint32_t rootConsts[20]{};
    std::memcpy(rootConsts, matBuf, sizeof(float) * 16);
    rootConsts[16] = w;
    rootConsts[17] = h;
    float eb = std::clamp(edgeBlur, 0.0f, 3.0f);
    float st = std::clamp(strength, 0.0f, 1.5f);
    std::memcpy(&rootConsts[18], &eb, sizeof(float));
    std::memcpy(&rootConsts[19], &st, sizeof(float));
    cmdList_->SetComputeRoot32BitConstants(0, 20, rootConsts, 0);
    cmdList_->SetComputeRootDescriptorTable(1, srvUavHeap_->GetGPUDescriptorHandleForHeapStart());

    cmdList_->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);

    D3D12_RESOURCE_BARRIER postDispatch =
        makeTransition(dstTex_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cmdList_->ResourceBarrier(1, &postDispatch);

    cmdList_->CopyResource(backbuffer, dstTex_);

    D3D12_RESOURCE_BARRIER restoreBars[3] = {
        makeTransition(srcTex_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
        makeTransition(dstTex_, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        makeTransition(backbuffer, D3D12_RESOURCE_STATE_COPY_DEST, initialState),
    };
    UINT nRestore = (initialState == D3D12_RESOURCE_STATE_COPY_DEST) ? 2u : 3u;
    cmdList_->ResourceBarrier(nRestore, restoreBars);

    hr = cmdList_->Close();
    if (FAILED(hr)) {
        stats_.lastHr = hr;
        return false;
    }

    ID3D12CommandList* lists[] = {cmdList_};
    queue->ExecuteCommandLists(1, lists);
    uint64_t val = ++fenceVal_;
    if (SUCCEEDED(queue->Signal(fence_, val))) {
        slotFence_[s] = val;
    }
    slotIdx_ = (slotIdx_ + 1) % kFrameSlots;

    stats_.status = stats_.ngxDllFound ? "FrameWarp (CS + NGX DLL)" : "FrameWarp D3D12 CS ativo";
    return true;
}

void LatewarpEngine::waitFence(uint64_t val) {
    if (!fence_ || !fenceEvent_ || val == 0) return;
    if (fence_->GetCompletedValue() < val) {
        fence_->SetEventOnCompletion(val, fenceEvent_);
        WaitForSingleObject(fenceEvent_, 500);
    }
}

void LatewarpEngine::flush(ID3D12CommandQueue* queue) {
    if (!fence_ || !fenceEvent_) return;
    if (queue) {
        uint64_t val = ++fenceVal_;
        if (SUCCEEDED(queue->Signal(fence_, val))) {
            waitFence(val);
            return;
        }
    }
    waitFence(fenceVal_);
}

void LatewarpEngine::releaseTargets() {
    if (srcTex_) {
        srcTex_->Release();
        srcTex_ = nullptr;
    }
    if (dstTex_) {
        dstTex_->Release();
        dstTex_ = nullptr;
    }
    stats_.width = 0;
    stats_.height = 0;
    stats_.format = DXGI_FORMAT_UNKNOWN;
}

void LatewarpEngine::onResize() {
    releaseTargets();
}

void LatewarpEngine::shutdown() {
    releaseTargets();
    if (cmdList_) {
        cmdList_->Release();
        cmdList_ = nullptr;
    }
    for (uint32_t i = 0; i < kFrameSlots; ++i) {
        if (cmdAlloc_[i]) {
            cmdAlloc_[i]->Release();
            cmdAlloc_[i] = nullptr;
        }
        slotFence_[i] = 0;
    }
    if (fence_) {
        fence_->Release();
        fence_ = nullptr;
    }
    if (fenceEvent_) {
        CloseHandle(fenceEvent_);
        fenceEvent_ = nullptr;
    }
    if (srvUavHeap_) {
        srvUavHeap_->Release();
        srvUavHeap_ = nullptr;
    }
    if (pso_) {
        pso_->Release();
        pso_ = nullptr;
    }
    if (rootSig_) {
        rootSig_->Release();
        rootSig_ = nullptr;
    }
    if (device_) {
        device_->Release();
        device_ = nullptr;
    }
    stats_.initialized = false;
    stats_.shaderReady = false;
}
