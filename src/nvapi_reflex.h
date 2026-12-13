#pragma once
// Official NVIDIA NVAPI Low-Latency (Reflex) dynamic bindings without bundling nvapi64.dll.
// QueryInterface IDs & struct layouts verified against NVIDIA/nvapi nvapi.h.

#include <windows.h>
#include <cstdint>
#include <cstring>

#pragma pack(push, 8)

enum NvLatencyMarkerType : uint32_t {
    NV_SIMULATION_START = 0,
    NV_SIMULATION_END = 1,
    NV_RENDERSUBMIT_START = 2,
    NV_RENDERSUBMIT_END = 3,
    NV_PRESENT_START = 4,
    NV_PRESENT_END = 5,
    NV_INPUT_SAMPLE = 6,
    NV_TRIGGER_FLASH = 7,
    NV_PC_LATENCY_PING = 8,
    NV_OUT_OF_BAND_RENDERSUBMIT_START = 9,
    NV_OUT_OF_BAND_RENDERSUBMIT_END = 10,
    NV_OUT_OF_BAND_PRESENT_START = 11,
    NV_OUT_OF_BAND_PRESENT_END = 12,
};

struct NV_SET_SLEEP_MODE_PARAMS_V1 {
    uint32_t version;
    uint8_t bLowLatencyMode;
    uint8_t bLowLatencyBoost;
    uint32_t minimumIntervalUs;
    uint8_t bUseMarkersToOptimize;
    uint8_t bUseMinQueueTime;
    uint8_t rsvd[30];
};

struct NV_LATENCY_MARKER_PARAMS_V1 {
    uint32_t version;
    uint64_t frameID;
    uint32_t markerType;
    uint64_t rsvd0;
    uint8_t rsvd[56];
};

struct NV_LATENCY_FRAME_REPORT_V1 {
    uint64_t frameID;
    uint64_t inputSampleTime;
    uint64_t simStartTime;
    uint64_t simEndTime;
    uint64_t renderSubmitStartTime;
    uint64_t renderSubmitEndTime;
    uint64_t presentStartTime;
    uint64_t presentEndTime;
    uint64_t driverStartTime;
    uint64_t driverEndTime;
    uint64_t osRenderQueueStartTime;
    uint64_t osRenderQueueEndTime;
    uint64_t gpuRenderStartTime;
    uint64_t gpuRenderEndTime;
    uint32_t gpuActiveRenderTimeUs;
    uint32_t gpuFrameTimeUs;
    uint64_t cameraConstructedTime;
    uint32_t crossAdapterCopyTimeUs;
    uint32_t aiFrameTimeUs;
    uint8_t rsvd[104];
};

struct NV_LATENCY_RESULT_PARAMS_V1 {
    uint32_t version;
    NV_LATENCY_FRAME_REPORT_V1 frameReport[64];
    uint8_t rsvd[32];
};

#pragma pack(pop)

template <typename T>
constexpr uint32_t makeNvApiVersion(uint32_t ver) {
    return static_cast<uint32_t>(sizeof(T) | (ver << 16));
}

class NvApiReflex {
public:
    using PfnQueryInterface = void*(__cdecl*)(uint32_t id);
    using PfnInitialize = int(__cdecl*)();
    using PfnUnload = int(__cdecl*)();
    using PfnSetSleepMode = int(__cdecl*)(IUnknown* pDev, NV_SET_SLEEP_MODE_PARAMS_V1* pSetSleepModeParams);
    using PfnSleep = int(__cdecl*)(IUnknown* pDev);
    using PfnSetLatencyMarker = int(__cdecl*)(IUnknown* pDev, NV_LATENCY_MARKER_PARAMS_V1* pSetLatencyMarkerParams);
    using PfnGetLatency = int(__cdecl*)(IUnknown* pDev, NV_LATENCY_RESULT_PARAMS_V1* pGetLatencyParams);

    bool init() {
        if (ready_) return true;
        if (tried_) return false;
        tried_ = true;

        mod_ = GetModuleHandleW(L"nvapi64.dll");
        if (!mod_) {
            mod_ = LoadLibraryW(L"nvapi64.dll");
            if (mod_) ownsModule_ = true;
        }
        if (!mod_) {
            lastStatus_ = -1;
            return false;
        }

        auto qi = reinterpret_cast<PfnQueryInterface>(GetProcAddress(mod_, "nvapi_QueryInterface"));
        if (!qi) {
            lastStatus_ = -2;
            return false;
        }

        fnInit_ = reinterpret_cast<PfnInitialize>(qi(0x0150E828u));
        fnUnload_ = reinterpret_cast<PfnUnload>(qi(0xD22BDD7Eu));
        fnSetSleepMode_ = reinterpret_cast<PfnSetSleepMode>(qi(0xAC1CA9E0u));
        fnSleep_ = reinterpret_cast<PfnSleep>(qi(0x852CD1D2u));
        fnSetMarker_ = reinterpret_cast<PfnSetLatencyMarker>(qi(0xD9984C05u));
        fnGetLatency_ = reinterpret_cast<PfnGetLatency>(qi(0x1A587F9Cu));

        if (!fnInit_ || !fnSetSleepMode_ || !fnSleep_ || !fnSetMarker_ || !fnGetLatency_) {
            lastStatus_ = -3;
            return false;
        }

        int rc = fnInit_();
        lastStatus_ = rc;
        if (rc != 0) return false;

        ready_ = true;
        return true;
    }

    void shutdown() {
        ready_ = false;
        if (ownsModule_ && fnUnload_) {
            fnUnload_();
        }
        ownsModule_ = false;
    }

    bool ready() const { return ready_; }
    int lastStatus() const { return lastStatus_; }

    int setSleepMode(IUnknown* dev, bool lowLatency, bool boost, uint32_t fpsCap) {
        if (!ready_ || !dev || !fnSetSleepMode_) return -1;
        NV_SET_SLEEP_MODE_PARAMS_V1 p{};
        p.version = makeNvApiVersion<NV_SET_SLEEP_MODE_PARAMS_V1>(1);
        p.bLowLatencyMode = lowLatency ? 1 : 0;
        p.bLowLatencyBoost = (lowLatency && boost) ? 1 : 0;
        p.minimumIntervalUs = (fpsCap > 0) ? (1000000u / fpsCap) : 0u;
        p.bUseMarkersToOptimize = 1;
        p.bUseMinQueueTime = 0;
        lastStatus_ = fnSetSleepMode_(dev, &p);
        return lastStatus_;
    }

    int sleep(IUnknown* dev) {
        if (!ready_ || !dev || !fnSleep_) return -1;
        lastStatus_ = fnSleep_(dev);
        return lastStatus_;
    }

    int setMarker(IUnknown* dev, uint64_t frameId, NvLatencyMarkerType marker) {
        if (!ready_ || !dev || !fnSetMarker_) return -1;
        NV_LATENCY_MARKER_PARAMS_V1 p{};
        p.version = makeNvApiVersion<NV_LATENCY_MARKER_PARAMS_V1>(1);
        p.frameID = frameId;
        p.markerType = static_cast<uint32_t>(marker);
        lastStatus_ = fnSetMarker_(dev, &p);
        return lastStatus_;
    }

    int getLatency(IUnknown* dev, NV_LATENCY_RESULT_PARAMS_V1* out) {
        if (!ready_ || !dev || !out || !fnGetLatency_) return -1;
        std::memset(out, 0, sizeof(*out));
        out->version = makeNvApiVersion<NV_LATENCY_RESULT_PARAMS_V1>(1);
        lastStatus_ = fnGetLatency_(dev, out);
        return lastStatus_;
    }

private:
    HMODULE mod_ = nullptr;
    bool ownsModule_ = false;
    bool tried_ = false;
    bool ready_ = false;
    int lastStatus_ = 0;

    PfnInitialize fnInit_ = nullptr;
    PfnUnload fnUnload_ = nullptr;
    PfnSetSleepMode fnSetSleepMode_ = nullptr;
    PfnSleep fnSleep_ = nullptr;
    PfnSetLatencyMarker fnSetMarker_ = nullptr;
    PfnGetLatency fnGetLatency_ = nullptr;
};
