#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <xinput.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include "../sdk/inc/main.h"
#include "../sdk/inc/types.h"
#include "../sdk/inc/natives.h"

#include "nvapi_reflex.h"
#include "latewarp_engine.h"

namespace {

enum ReflexMode : int {
    REFLEX_OFF = 0,
    REFLEX_ON = 1,
    REFLEX_BOOST = 2,
    REFLEX_COUNT = 3,
};

struct Reflex2Config {
    int reflexMode = REFLEX_BOOST;  // 0=Off, 1=On, 2=On+Boost
    bool frameWarp = true;
    float drawAhead = 0.50f;
    float mouseSens = 0.35f;
    int inputDelayMs = 0;
    float edgeBlur = 0.25f;
    bool useController = true;
    int fpsCap = 0;  // 0=Unlimited
    bool showHud = true;
};

struct DeltaSample {
    ULONGLONG tMs = 0;
    float dx = 0.0f;
    float dy = 0.0f;
};

constexpr size_t kDeltaCap = 128;

HMODULE g_module = nullptr;
std::string g_baseDir;
std::wstring g_baseDirW;
std::string g_iniPath;
std::string g_logPath;
Reflex2Config g_cfg{};

std::atomic<bool> g_shuttingDown{false};
std::atomic<bool> g_menuOpen{false};
std::atomic<bool> g_inGameplay{false};
std::atomic<float> g_liveFovDeg{55.0f};
int g_menuCursor = 0;

// Raw Input Mouse Delta Ring Buffer
std::mutex g_deltaMtx;
DeltaSample g_deltas[kDeltaCap]{};
size_t g_deltaHead = 0;
ULONGLONG g_lastConsumeTimeMs = 0;
HANDLE g_rawThread = nullptr;
HWND g_rawHwnd = nullptr;
std::atomic<DWORD> g_rawThreadId{0};

// Driver & Warp Telemetry (updated in Present, rendered cleanly in ViceHook HUD)
std::atomic<float> g_statFps{0.0f};
std::atomic<float> g_statPcLatMs{0.0f};
std::atomic<float> g_statGpuMs{0.0f};
std::atomic<float> g_statWarpDeg{0.0f};
std::atomic<bool> g_statNvapiOk{false};
std::atomic<bool> g_statWarpActive{false};
std::atomic<bool> g_statNgxFound{false};
std::atomic<int> g_statWarpFailures{0};
std::atomic<uint64_t> g_frameId{1};
std::atomic<bool> g_sleepDirty{true};

// Rendering & Hook State
std::mutex g_gfxMtx;
NvApiReflex g_nvapi{};
LatewarpEngine g_warp{};
ID3D12Device* g_device = nullptr;
constexpr size_t kMaxTrackedQueues = 8;
constexpr size_t kMaxIgnoredQueues = 16;
ID3D12CommandQueue* g_directQueues[kMaxTrackedQueues]{};
std::atomic<size_t> g_directQueueCount{0};
std::atomic<int> g_lastDirectQueueIdx{-1};
void* g_ignoredQueues[kMaxIgnoredQueues]{};
std::atomic<size_t> g_ignoredQueueCount{0};
IDXGISwapChain3* g_swapChain = nullptr;
HANDLE g_hookThread = nullptr;
bool g_hooksInstalled = false;

using PfnExecuteCommandLists = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using PfnPresent = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using PfnResizeBuffers = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using PfnPresent1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);

void** g_queueVtbl = nullptr;
void** g_swapVtbl = nullptr;
PfnExecuteCommandLists g_origExecCmdLists = nullptr;
PfnPresent g_origPresent = nullptr;
PfnResizeBuffers g_origResizeBuffers = nullptr;
PfnPresent1 g_origPresent1 = nullptr;

// ---------------------------------------------------------------------------
// Paths, Logging & Configuration
// ---------------------------------------------------------------------------
void resolvePaths(HMODULE mod) {
    char buf[MAX_PATH]{};
    DWORD n = GetModuleFileNameA(mod, buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        std::string p(buf, n);
        size_t s = p.find_last_of("\\/");
        g_baseDir = (s == std::string::npos) ? "" : p.substr(0, s + 1);
    }
    g_iniPath = g_baseDir + "Reflex2.ini";
    g_logPath = g_baseDir + "Reflex2.log";

    wchar_t wbuf[MAX_PATH]{};
    DWORD wn = GetModuleFileNameW(mod, wbuf, MAX_PATH);
    if (wn > 0 && wn < MAX_PATH) {
        std::wstring wp(wbuf, wn);
        size_t s = wp.find_last_of(L"\\/");
        g_baseDirW = (s == std::wstring::npos) ? L"" : wp.substr(0, s + 1);
    }
}

void writeLog(const char* fmt, ...) {
    char msg[512]{};
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    logLine(msg);

    if (!g_logPath.empty()) {
        FILE* f = std::fopen(g_logPath.c_str(), "a");
        if (f) {
            SYSTEMTIME st{};
            GetLocalTime(&st);
            std::fprintf(f, "[%02u:%02u:%02u.%03u] %s\n",
                         st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, msg);
            std::fclose(f);
        }
    }
}

void saveConfig() {
    if (g_iniPath.empty()) return;
    char buf[32]{};

    std::snprintf(buf, sizeof(buf), "%d", g_cfg.reflexMode);
    WritePrivateProfileStringA("reflex2", "reflex_mode", buf, g_iniPath.c_str());

    WritePrivateProfileStringA("reflex2", "frame_warp", g_cfg.frameWarp ? "1" : "0", g_iniPath.c_str());

    std::snprintf(buf, sizeof(buf), "%.2f", g_cfg.drawAhead);
    WritePrivateProfileStringA("reflex2", "draw_ahead", buf, g_iniPath.c_str());

    std::snprintf(buf, sizeof(buf), "%.2f", g_cfg.mouseSens);
    WritePrivateProfileStringA("reflex2", "mouse_sens", buf, g_iniPath.c_str());

    std::snprintf(buf, sizeof(buf), "%d", g_cfg.inputDelayMs);
    WritePrivateProfileStringA("reflex2", "input_delay_ms", buf, g_iniPath.c_str());

    std::snprintf(buf, sizeof(buf), "%.2f", g_cfg.edgeBlur);
    WritePrivateProfileStringA("reflex2", "edge_blur", buf, g_iniPath.c_str());

    WritePrivateProfileStringA("reflex2", "use_controller", g_cfg.useController ? "1" : "0", g_iniPath.c_str());

    std::snprintf(buf, sizeof(buf), "%d", g_cfg.fpsCap);
    WritePrivateProfileStringA("reflex2", "fps_cap", buf, g_iniPath.c_str());

    WritePrivateProfileStringA("reflex2", "show_hud", g_cfg.showHud ? "1" : "0", g_iniPath.c_str());
    g_sleepDirty.store(true);
}

void loadConfig() {
    g_cfg = Reflex2Config{};
    if (g_iniPath.empty()) return;

    if (GetFileAttributesA(g_iniPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        saveConfig();
        return;
    }

    auto readFloat = [&](const char* key, float defVal, float lo, float hi) {
        char buf[32]{};
        char defStr[32]{};
        std::snprintf(defStr, sizeof(defStr), "%.2f", defVal);
        GetPrivateProfileStringA("reflex2", key, defStr, buf, sizeof(buf), g_iniPath.c_str());
        float v = static_cast<float>(std::atof(buf));
        return std::clamp(v, lo, hi);
    };

    g_cfg.reflexMode = std::clamp<int>(
        GetPrivateProfileIntA("reflex2", "reflex_mode", 2, g_iniPath.c_str()), 0, REFLEX_COUNT - 1);
    g_cfg.frameWarp = GetPrivateProfileIntA("reflex2", "frame_warp", 1, g_iniPath.c_str()) != 0;
    g_cfg.drawAhead = readFloat("draw_ahead", 0.50f, 0.0f, 2.0f);
    g_cfg.mouseSens = readFloat("mouse_sens", 0.35f, 0.05f, 2.0f);
    g_cfg.inputDelayMs = std::clamp<int>(
        GetPrivateProfileIntA("reflex2", "input_delay_ms", 0, g_iniPath.c_str()), 0, 30);
    g_cfg.edgeBlur = readFloat("edge_blur", 0.25f, 0.0f, 3.0f);
    g_cfg.useController = GetPrivateProfileIntA("reflex2", "use_controller", 1, g_iniPath.c_str()) != 0;
    g_cfg.fpsCap = std::clamp<int>(
        GetPrivateProfileIntA("reflex2", "fps_cap", 0, g_iniPath.c_str()), 0, 500);
    g_cfg.showHud = GetPrivateProfileIntA("reflex2", "show_hud", 1, g_iniPath.c_str()) != 0;
}

bool gameHasFocus() {
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    if (fg) GetWindowThreadProcessId(fg, &pid);
    return fg != nullptr && pid == GetCurrentProcessId();
}

// ---------------------------------------------------------------------------
// High-Frequency Raw Input & XInput Right-Stick Collector
// ---------------------------------------------------------------------------
void pushMouseDelta(float dx, float dy) {
    if (std::fabs(dx) < 0.001f && std::fabs(dy) < 0.001f) return;
    std::lock_guard<std::mutex> lk(g_deltaMtx);
    g_deltas[g_deltaHead] = DeltaSample{GetTickCount64(), dx, dy};
    g_deltaHead = (g_deltaHead + 1) % kDeltaCap;
}

LRESULT CALLBACK rawWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_INPUT) {
        UINT sz = sizeof(RAWINPUT);
        RAWINPUT ri{};
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &ri, &sz, sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1)) {
            if (ri.header.dwType == RIM_TYPEMOUSE && !(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
                pushMouseDelta(static_cast<float>(ri.data.mouse.lLastX),
                               static_cast<float>(ri.data.mouse.lLastY));
            }
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

DWORD WINAPI rawInputWorker(LPVOID) {
    g_rawThreadId.store(GetCurrentThreadId());

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = rawWndProc;
    wc.hInstance = g_module;
    wc.lpszClassName = L"GTA6Reflex2RawInput";
    RegisterClassExW(&wc);

    g_rawHwnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, g_module, nullptr);
    if (g_rawHwnd) {
        RAWINPUTDEVICE rid{};
        rid.usUsagePage = 0x01;
        rid.usUsage = 0x02;
        rid.dwFlags = RIDEV_INPUTSINK;
        rid.hwndTarget = g_rawHwnd;
        RegisterRawInputDevices(&rid, 1, sizeof(rid));
    }

    MSG msg{};
    while (!g_shuttingDown.load() && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (g_rawHwnd) {
        DestroyWindow(g_rawHwnd);
        g_rawHwnd = nullptr;
    }
    UnregisterClassW(wc.lpszClassName, g_module);
    return 0;
}

using PfnXInputGetState = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);

void computePendingWarpAngles(float* outYawDeg, float* outPitchDeg) {
    float sumX = 0.0f;
    float sumY = 0.0f;

    ULONGLONG now = GetTickCount64();
    ULONGLONG endCut = (now > static_cast<ULONGLONG>(g_cfg.inputDelayMs))
                           ? (now - static_cast<ULONGLONG>(g_cfg.inputDelayMs))
                           : 0ULL;
    ULONGLONG floorCut = (endCut > 16ULL) ? (endCut - 16ULL) : 0ULL;
    ULONGLONG startCut = (g_lastConsumeTimeMs > floorCut) ? g_lastConsumeTimeMs : floorCut;

    {
        std::lock_guard<std::mutex> lk(g_deltaMtx);
        for (size_t i = 0; i < kDeltaCap; ++i) {
            const DeltaSample& s = g_deltas[i];
            if (s.tMs > startCut && s.tMs <= endCut) {
                sumX += s.dx;
                sumY += s.dy;
            }
        }
    }
    if (endCut > g_lastConsumeTimeMs) {
        g_lastConsumeTimeMs = endCut;
    }

    // Raw mouse counts -> small camera turn angles scaled by Draw Ahead
    float yaw = sumX * 0.022f * g_cfg.mouseSens * g_cfg.drawAhead;
    float pitch = -sumY * 0.022f * g_cfg.mouseSens * g_cfg.drawAhead;

    // Optional controller right stick prediction
    if (g_cfg.useController) {
        static PfnXInputGetState fnPad = nullptr;
        static bool triedPad = false;
        if (!triedPad) {
            triedPad = true;
            HMODULE m = GetModuleHandleA("xinput1_4.dll");
            if (!m) m = LoadLibraryA("xinput1_4.dll");
            if (!m) m = LoadLibraryA("xinput9_1_0.dll");
            if (m) fnPad = reinterpret_cast<PfnXInputGetState>(GetProcAddress(m, "XInputGetState"));
        }
        XINPUT_STATE st{};
        if (fnPad && fnPad(0, &st) == ERROR_SUCCESS) {
            auto normStick = [](SHORT raw) -> float {
                float f = static_cast<float>(raw) / 32767.0f;
                return (std::fabs(f) < 0.22f) ? 0.0f : f;
            };
            float rx = normStick(st.Gamepad.sThumbRX);
            float ry = normStick(st.Gamepad.sThumbRY);
            yaw += rx * 1.45f * g_cfg.drawAhead;
            pitch += ry * 1.05f * g_cfg.drawAhead;
        }
    }

    *outYawDeg = std::clamp(yaw, -3.5f, 3.5f);
    *outPitchDeg = std::clamp(pitch, -2.5f, 2.5f);
}

thread_local bool t_inOwnExec = false;

void resetTrackedQueuesLocked() {
    size_t n = g_directQueueCount.exchange(0, std::memory_order_acq_rel);
    g_lastDirectQueueIdx.store(-1, std::memory_order_release);
    g_ignoredQueueCount.store(0, std::memory_order_release);

    for (size_t i = 0; i < kMaxTrackedQueues; ++i) {
        if (i < n && g_directQueues[i]) {
            g_directQueues[i]->Release();
        } else if (g_directQueues[i]) {
            g_directQueues[i]->Release();
        }
        g_directQueues[i] = nullptr;
    }
    for (size_t i = 0; i < kMaxIgnoredQueues; ++i) {
        g_ignoredQueues[i] = nullptr;
    }
}

ID3D12CommandQueue* getActiveQueueLocked() {
    size_t n = g_directQueueCount.load(std::memory_order_acquire);
    int idx = g_lastDirectQueueIdx.load(std::memory_order_acquire);
    if (idx >= 0 && static_cast<size_t>(idx) < n && g_directQueues[idx]) {
        return g_directQueues[idx];
    }
    return (n > 0) ? g_directQueues[0] : nullptr;
}

// ---------------------------------------------------------------------------
// D3D12 Hook Callbacks
// ---------------------------------------------------------------------------
void STDMETHODCALLTYPE hookExecuteCommandLists(ID3D12CommandQueue* queue,
                                              UINT numLists,
                                              ID3D12CommandList* const* lists) {
    if (queue && !t_inOwnExec && !g_shuttingDown.load(std::memory_order_relaxed)) {
        ID3D12Device* devSnap = g_device;
        if (devSnap) {
            bool known = false;
            size_t nDirect = g_directQueueCount.load(std::memory_order_acquire);
            for (size_t i = 0; i < nDirect && i < kMaxTrackedQueues; ++i) {
                if (g_directQueues[i] == queue) {
                    g_lastDirectQueueIdx.store(static_cast<int>(i), std::memory_order_relaxed);
                    known = true;
                    break;
                }
            }
            if (!known) {
                size_t nIgnored = g_ignoredQueueCount.load(std::memory_order_acquire);
                for (size_t i = 0; i < nIgnored && i < kMaxIgnoredQueues; ++i) {
                    if (g_ignoredQueues[i] == queue) {
                        known = true;
                        break;
                    }
                }
            }

            if (!known) {
                D3D12_COMMAND_QUEUE_DESC desc = queue->GetDesc();
                bool matchDirect = false;
                if (desc.Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
                    ID3D12Device* qDev = nullptr;
                    if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&qDev))) && qDev) {
                        matchDirect = (qDev == devSnap);
                        qDev->Release();
                    }
                }

                std::lock_guard<std::mutex> lk(g_gfxMtx);
                if (g_device == devSnap) {
                    if (matchDirect) {
                        size_t cur = g_directQueueCount.load(std::memory_order_relaxed);
                        bool exists = false;
                        for (size_t i = 0; i < cur && i < kMaxTrackedQueues; ++i) {
                            if (g_directQueues[i] == queue) {
                                g_lastDirectQueueIdx.store(static_cast<int>(i), std::memory_order_relaxed);
                                exists = true;
                                break;
                            }
                        }
                        if (!exists && cur < kMaxTrackedQueues) {
                            queue->AddRef();
                            g_directQueues[cur] = queue;
                            g_directQueueCount.store(cur + 1, std::memory_order_release);
                            g_lastDirectQueueIdx.store(static_cast<int>(cur), std::memory_order_relaxed);
                            writeLog("Reflex2: DIRECT CommandQueue #%zu registrada (%p, device=%p)",
                                     cur, queue, devSnap);
                        }
                    } else {
                        size_t curIgn = g_ignoredQueueCount.load(std::memory_order_relaxed);
                        bool exists = false;
                        for (size_t i = 0; i < curIgn && i < kMaxIgnoredQueues; ++i) {
                            if (g_ignoredQueues[i] == queue) {
                                exists = true;
                                break;
                            }
                        }
                        if (!exists && curIgn < kMaxIgnoredQueues) {
                            g_ignoredQueues[curIgn] = queue;
                            g_ignoredQueueCount.store(curIgn + 1, std::memory_order_release);
                        }
                    }
                }
            }
        }
    }
    g_origExecCmdLists(queue, numLists, lists);
}

void updateFpsCounter() {
    static ULONGLONG winStart = 0;
    static int frames = 0;
    ULONGLONG now = GetTickCount64();
    if (winStart == 0) winStart = now;
    ++frames;
    ULONGLONG elapsed = now - winStart;
    if (elapsed >= 500) {
        g_statFps.store(static_cast<float>(frames) * 1000.0f / static_cast<float>(elapsed));
        frames = 0;
        winStart = now;
    }
}

void runReflexAndFrameWarpBeforePresent(IDXGISwapChain* sc) {
    if (!sc || g_shuttingDown.load()) return;

    IDXGISwapChain3* sc3 = nullptr;
    if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3))) || !sc3) return;

    ID3D12Device* dev = nullptr;
    if (FAILED(sc3->GetDevice(IID_PPV_ARGS(&dev))) || !dev) {
        sc3->Release();
        return;
    }

    {
        std::lock_guard<std::mutex> lk(g_gfxMtx);
        if (g_device != dev) {
            resetTrackedQueuesLocked();
            if (g_device) g_device->Release();
            g_device = dev;
            g_device->AddRef();
            g_sleepDirty.store(true);
            writeLog("Reflex2: ID3D12Device capturado (%p)", dev);
        }
        if (g_swapChain != sc3) {
            if (g_swapChain) g_swapChain->Release();
            g_swapChain = sc3;
            g_swapChain->AddRef();
        }
    }

    // 1. NVIDIA Reflex Low Latency via NVAPI
    if (g_cfg.reflexMode > REFLEX_OFF) {
        if (!g_nvapi.ready() && g_nvapi.init()) {
            g_statNvapiOk.store(true);
            g_sleepDirty.store(true);
            writeLog("Reflex2: NVAPI inicializado com sucesso");
        }
        if (g_nvapi.ready()) {
            if (g_sleepDirty.exchange(false)) {
                int rc = g_nvapi.setSleepMode(dev, true, g_cfg.reflexMode == REFLEX_BOOST,
                                              static_cast<uint32_t>(g_cfg.fpsCap));
                writeLog("Reflex2: SetSleepMode(mode=%d, cap=%d) -> %d",
                         g_cfg.reflexMode, g_cfg.fpsCap, rc);
            }
            uint64_t fid = g_frameId.load();
            g_nvapi.setMarker(dev, fid, NV_RENDERSUBMIT_END);
            g_nvapi.setMarker(dev, fid, NV_PRESENT_START);
        }
    } else if (g_nvapi.ready() && g_sleepDirty.exchange(false)) {
        g_nvapi.setSleepMode(dev, false, false, 0);
        writeLog("Reflex2: NVAPI Reflex desligado");
    }

    // 2. Reflex 2 Frame Warp Pass right before Present
    bool warpAttempted = false;
    if (g_cfg.frameWarp && g_cfg.drawAhead > 0.005f && g_inGameplay.load() &&
        !g_menuOpen.load() && gameHasFocus() && g_directQueueCount.load(std::memory_order_acquire) > 0) {
        if (!g_warp.stats().initialized || g_warp.device() != dev) {
            std::lock_guard<std::mutex> lk(g_gfxMtx);
            if (g_warp.init(dev, g_baseDirW)) {
                g_statNgxFound.store(g_warp.stats().ngxDllFound);
                writeLog("Reflex2: LatewarpEngine pronto (%s)", g_warp.stats().status.c_str());
            } else {
                writeLog("Reflex2: falha inicializando LatewarpEngine (%s, hr=0x%08lX)",
                         g_warp.stats().status.c_str(), static_cast<unsigned long>(g_warp.stats().lastHr));
            }
        }

        float dYaw = 0.0f, dPitch = 0.0f;
        computePendingWarpAngles(&dYaw, &dPitch);
        g_statWarpDeg.store(std::sqrt(dYaw * dYaw + dPitch * dPitch));

        if (g_warp.stats().initialized && (std::fabs(dYaw) > 0.015f || std::fabs(dPitch) > 0.015f)) {
            UINT idx = sc3->GetCurrentBackBufferIndex();
            ID3D12Resource* bb = nullptr;
            if (SUCCEEDED(sc3->GetBuffer(idx, IID_PPV_ARGS(&bb))) && bb) {
                bool ok = false;
                bool attempted = false;
                {
                    std::lock_guard<std::mutex> lk(g_gfxMtx);
                    ID3D12CommandQueue* activeQueue = getActiveQueueLocked();
                    if (activeQueue) {
                        attempted = true;
                        t_inOwnExec = true;
                        ok = g_warp.warpTexture(
                            activeQueue, bb, D3D12_RESOURCE_STATE_PRESENT,
                            g_liveFovDeg.load(), dYaw, dPitch, g_cfg.edgeBlur, 1.0f);
                        t_inOwnExec = false;
                    }
                }
                bb->Release();
                if (attempted && ok) {
                    warpAttempted = true;
                    g_statWarpFailures.store(0);
                } else if (attempted) {
                    int fails = g_statWarpFailures.fetch_add(1) + 1;
                    if (fails == 1 || fails >= 5) {
                        writeLog("Reflex2: FrameWarp erro #%d (%s, hr=0x%08lX)",
                                 fails, g_warp.stats().status.c_str(),
                                 static_cast<unsigned long>(g_warp.stats().lastHr));
                    }
                    if (fails >= 5) {
                        g_cfg.frameWarp = false;
                        writeLog("Reflex2: FrameWarp desativado automaticamente apos erros seguidos; mantendo NVAPI Reflex ativo.");
                    }
                }
            }
        }
    } else {
        g_statWarpDeg.store(0.0f);
    }

    g_statWarpActive.store(warpAttempted || (g_cfg.frameWarp && g_warp.stats().initialized));
    dev->Release();
    sc3->Release();
}

void runReflexAfterPresent() {
    updateFpsCounter();

    ID3D12Device* dev = g_device;
    if (!dev || g_cfg.reflexMode <= REFLEX_OFF || !g_nvapi.ready() || g_shuttingDown.load()) return;

    uint64_t fid = g_frameId.fetch_add(1);
    g_nvapi.setMarker(dev, fid, NV_PRESENT_END);

    // Poll driver latency report every 12 frames
    if ((fid % 12ULL) == 0ULL) {
        NV_LATENCY_RESULT_PARAMS_V1 rep{};
        if (g_nvapi.getLatency(dev, &rep) == 0) {
            const auto& r = rep.frameReport[63];
            uint64_t tStart = (r.inputSampleTime > 0) ? r.inputSampleTime : r.simStartTime;
            if (r.presentEndTime > tStart && tStart > 0) {
                float pcMs = static_cast<float>(r.presentEndTime - tStart) / 1000.0f;
                if (pcMs > 0.1f && pcMs < 500.0f) g_statPcLatMs.store(pcMs);
            }
            if (r.gpuActiveRenderTimeUs > 0 && r.gpuActiveRenderTimeUs < 500000u) {
                g_statGpuMs.store(static_cast<float>(r.gpuActiveRenderTimeUs) / 1000.0f);
            }
        }
    }

    uint64_t nextFid = g_frameId.load();
    g_nvapi.setMarker(dev, nextFid, NV_SIMULATION_START);
    g_nvapi.setMarker(dev, nextFid, NV_INPUT_SAMPLE);
    g_nvapi.setMarker(dev, nextFid, NV_SIMULATION_END);
    g_nvapi.setMarker(dev, nextFid, NV_RENDERSUBMIT_START);
}

thread_local bool t_inPresent = false;

HRESULT STDMETHODCALLTYPE hookPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    if (t_inPresent || g_shuttingDown.load()) {
        return g_origPresent(sc, sync, flags);
    }
    t_inPresent = true;
    runReflexAndFrameWarpBeforePresent(sc);
    HRESULT hr = g_origPresent(sc, sync, flags);
    runReflexAfterPresent();
    t_inPresent = false;
    return hr;
}

HRESULT STDMETHODCALLTYPE hookPresent1(IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* pp) {
    if (t_inPresent || g_shuttingDown.load()) {
        return g_origPresent1(sc, sync, flags, pp);
    }
    t_inPresent = true;
    runReflexAndFrameWarpBeforePresent(sc);
    HRESULT hr = g_origPresent1(sc, sync, flags, pp);
    runReflexAfterPresent();
    t_inPresent = false;
    return hr;
}

HRESULT STDMETHODCALLTYPE hookResizeBuffers(IDXGISwapChain* sc,
                                            UINT count,
                                            UINT w,
                                            UINT h,
                                            DXGI_FORMAT fmt,
                                            UINT flags) {
    {
        std::lock_guard<std::mutex> lk(g_gfxMtx);
        ID3D12CommandQueue* activeQueue = getActiveQueueLocked();
        g_warp.flush(activeQueue);
        g_warp.onResize();
    }
    writeLog("Reflex2: ResizeBuffers(%ux%u, fmt=%u)", w, h, static_cast<unsigned>(fmt));
    return g_origResizeBuffers(sc, count, w, h, fmt, flags);
}

bool patchVtableSlot(void** vtbl, size_t idx, void* hookFn, void** origOut) {
    if (!vtbl || !hookFn) return false;
    DWORD oldProt = 0;
    if (!VirtualProtect(&vtbl[idx], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) {
        return false;
    }
    if (origOut && !*origOut) *origOut = vtbl[idx];
    vtbl[idx] = hookFn;
    DWORD tmp = 0;
    VirtualProtect(&vtbl[idx], sizeof(void*), oldProt, &tmp);
    return true;
}

void removeD3D12Hooks() {
    if (!g_hooksInstalled) return;
    if (g_queueVtbl && g_origExecCmdLists) {
        patchVtableSlot(g_queueVtbl, 10, reinterpret_cast<void*>(g_origExecCmdLists), nullptr);
    }
    if (g_swapVtbl) {
        if (g_origPresent) patchVtableSlot(g_swapVtbl, 8, reinterpret_cast<void*>(g_origPresent), nullptr);
        if (g_origResizeBuffers) patchVtableSlot(g_swapVtbl, 13, reinterpret_cast<void*>(g_origResizeBuffers), nullptr);
        if (g_origPresent1) patchVtableSlot(g_swapVtbl, 22, reinterpret_cast<void*>(g_origPresent1), nullptr);
    }
    g_hooksInstalled = false;
}

DWORD WINAPI installD3D12HooksWorker(LPVOID) {
    // Wait briefly so game/runner DX12 & swapchain runtime are initialized
    for (int i = 0; i < 40 && !g_shuttingDown.load(); ++i) {
        if (GetModuleHandleW(L"d3d12.dll") && GetModuleHandleW(L"dxgi.dll")) break;
        Sleep(150);
    }
    if (g_shuttingDown.load()) return 0;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = g_module;
    wc.lpszClassName = L"GTA6Reflex2Dummy";
    RegisterClassExW(&wc);

    HWND dummyWnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW,
                                    0, 0, 64, 64, nullptr, nullptr, g_module, nullptr);
    if (!dummyWnd) {
        UnregisterClassW(wc.lpszClassName, g_module);
        return 0;
    }

    IDXGIFactory4* fac = nullptr;
    ID3D12Device* dev = nullptr;
    ID3D12CommandQueue* q = nullptr;
    IDXGISwapChain1* sc1 = nullptr;

    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&fac))) &&
        SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) {
            DXGI_SWAP_CHAIN_DESC1 sd{};
            sd.Width = 64;
            sd.Height = 64;
            sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            sd.SampleDesc.Count = 1;
            sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            sd.BufferCount = 2;
            sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

            if (SUCCEEDED(fac->CreateSwapChainForHwnd(q, dummyWnd, &sd, nullptr, nullptr, &sc1)) && sc1) {
                g_queueVtbl = *reinterpret_cast<void***>(q);
                g_swapVtbl = *reinterpret_cast<void***>(sc1);

                bool okQ = patchVtableSlot(g_queueVtbl, 10, reinterpret_cast<void*>(&hookExecuteCommandLists),
                                           reinterpret_cast<void**>(&g_origExecCmdLists));
                bool okP = patchVtableSlot(g_swapVtbl, 8, reinterpret_cast<void*>(&hookPresent),
                                           reinterpret_cast<void**>(&g_origPresent));
                bool okR = patchVtableSlot(g_swapVtbl, 13, reinterpret_cast<void*>(&hookResizeBuffers),
                                           reinterpret_cast<void**>(&g_origResizeBuffers));
                bool okP1 = patchVtableSlot(g_swapVtbl, 22, reinterpret_cast<void*>(&hookPresent1),
                                            reinterpret_cast<void**>(&g_origPresent1));
                g_hooksInstalled = (okQ && okP && okR && okP1);
                writeLog("Reflex2: Hooks DX12 instalados (queue=%d, present=%d, resize=%d, present1=%d)",
                         okQ ? 1 : 0, okP ? 1 : 0, okR ? 1 : 0, okP1 ? 1 : 0);
            }
        }
    }

    if (sc1) sc1->Release();
    if (q) q->Release();
    if (dev) dev->Release();
    if (fac) fac->Release();
    DestroyWindow(dummyWnd);
    UnregisterClassW(wc.lpszClassName, g_module);
    return 0;
}

// ---------------------------------------------------------------------------
// ViceHook HUD & F1 Configuration Menu
// ---------------------------------------------------------------------------
const char* reflexModeName(int m) {
    switch (m) {
        case REFLEX_OFF: return "DESLIGADO";
        case REFLEX_ON: return "LIGADO";
        default: return "LIGADO + BOOST";
    }
}

void drawTelemetryHud() {
    if (!g_cfg.showHud) return;

    float x = 0.785f;
    float y = 0.022f;
    float w = 0.200f;
    float h = 0.118f;

    drawRect(x, y, w, h, 0x0B0F1CE0u);
    drawRect(x, y, 0.004f, h, g_cfg.reflexMode > 0 ? 0x22C55EFFu : 0xF43F5EFFu);

    drawText("NVIDIA REFLEX 2", x + 0.010f, y + 0.005f, 0.017f, 0x76B900FFu, 0);

    char fpsTxt[32]{};
    std::snprintf(fpsTxt, sizeof(fpsTxt), "%.0f FPS", g_statFps.load());
    drawText(fpsTxt, x + w - 0.008f, y + 0.006f, 0.0155f, 0x38BDF8FFu, 2);

    char line1[64]{};
    std::snprintf(line1, sizeof(line1), "Modo: %s", reflexModeName(g_cfg.reflexMode));
    drawText(line1, x + 0.010f, y + 0.028f, 0.0145f, 0xE2E8F0FFu, 0);

    char line2[64]{};
    float pc = g_statPcLatMs.load();
    float gpu = g_statGpuMs.load();
    if (pc > 0.05f) {
        std::snprintf(line2, sizeof(line2), "Latencia PC: %.1f ms | GPU: %.1f ms", pc, gpu);
    } else {
        std::snprintf(line2, sizeof(line2), g_statNvapiOk.load() ? "NVAPI: Ativo (aguardando quadros)" : "NVAPI: Indisponivel");
    }
    drawText(line2, x + 0.010f, y + 0.049f, 0.0140f, 0xCBD5E1FFu, 0);

    char line3[64]{};
    const char* warpLabel = g_cfg.frameWarp ? (g_statNgxFound.load() ? "CS + NGX" : "D3D12 CS") : "OFF";
    std::snprintf(line3, sizeof(line3), "Frame Warp: %s | Ahead: %.2f", warpLabel, g_cfg.drawAhead);
    drawText(line3, x + 0.010f, y + 0.070f, 0.0140f, g_cfg.frameWarp ? 0x22C55EFFu : 0x94A3B8FFu, 0);

    char line4[64]{};
    std::snprintf(line4, sizeof(line4), "Angulo Warp: %.2f deg  [F1 Menu]", g_statWarpDeg.load());
    drawText(line4, x + 0.010f, y + 0.091f, 0.0135f, 0x94A3B8FFu, 0);
}

constexpr int kReflexMenuItems = 9;

void adjustMenuItem(int idx, int dir) {
    switch (idx) {
        case 0:
            g_cfg.reflexMode = (g_cfg.reflexMode + (dir < 0 ? REFLEX_COUNT - 1 : 1)) % REFLEX_COUNT;
            break;
        case 1:
            g_cfg.frameWarp = !g_cfg.frameWarp;
            break;
        case 2:
            g_cfg.drawAhead = std::clamp(g_cfg.drawAhead + dir * 0.10f, 0.0f, 2.0f);
            break;
        case 3:
            g_cfg.mouseSens = std::clamp(g_cfg.mouseSens + dir * 0.05f, 0.05f, 2.0f);
            break;
        case 4:
            g_cfg.inputDelayMs = std::clamp(g_cfg.inputDelayMs + dir * 1, 0, 30);
            break;
        case 5:
            g_cfg.edgeBlur = std::clamp(g_cfg.edgeBlur + dir * 0.25f, 0.0f, 3.0f);
            break;
        case 6:
            g_cfg.useController = !g_cfg.useController;
            break;
        case 7:
            g_cfg.fpsCap = std::clamp(g_cfg.fpsCap + dir * 10, 0, 500);
            break;
        case 8:
            g_cfg.showHud = !g_cfg.showHud;
            break;
    }
    saveConfig();
}

void drawMenu() {
    if (!g_menuOpen.load()) return;
    blockGameInput(VH_BLOCK_KEYBOARD | VH_BLOCK_PAD_NAV);

    float x = 0.025f;
    float y = 0.050f;
    float w = 0.340f;
    float hdrH = 0.044f;
    float itemH = 0.029f;
    float totalH = hdrH + kReflexMenuItems * itemH + 0.040f;

    drawRect(x, y, w, totalH, 0x0B0F1CEEu);
    drawRect(x, y, w, hdrH, 0x161D35FFu);
    drawRect(x, y + hdrH - 0.003f, w, 0.003f, 0x76B900FFu);

    drawText("NVIDIA REFLEX 2  |  FRAME WARP", x + 0.012f, y + 0.007f, 0.0185f, 0xF8FAFCFFu, 0);
    drawText("v1.0", x + w - 0.012f, y + 0.009f, 0.0155f, 0x76B900FFu, 2);

    float iy = y + hdrH + 0.007f;
    for (int i = 0; i < kReflexMenuItems; ++i) {
        bool sel = (i == g_menuCursor);
        if (sel) {
            drawRect(x + 0.006f, iy, w - 0.012f, itemH - 0.002f, 0x2B4C14D8u);
            drawRect(x + 0.006f, iy, 0.004f, itemH - 0.002f, 0x76B900FFu);
        }

        char left[64]{};
        char right[48]{};
        uint32_t rcol = 0x38BDF8FFu;

        switch (i) {
            case 0:
                std::snprintf(left, sizeof(left), "Modo NVIDIA Reflex");
                std::snprintf(right, sizeof(right), "< %s >", reflexModeName(g_cfg.reflexMode));
                rcol = g_cfg.reflexMode > 0 ? 0x76B900FFu : 0xF43F5EFFu;
                break;
            case 1:
                std::snprintf(left, sizeof(left), "Frame Warp (Reflex 2)");
                std::snprintf(right, sizeof(right), g_cfg.frameWarp ? "ATIVADO" : "DESLIGADO");
                rcol = g_cfg.frameWarp ? 0x22C55EFFu : 0x94A3B8FFu;
                break;
            case 2:
                std::snprintf(left, sizeof(left), "Draw Ahead (PgUp/PgDn)");
                std::snprintf(right, sizeof(right), "< %.2f >", g_cfg.drawAhead);
                break;
            case 3:
                std::snprintf(left, sizeof(left), "Sensibilidade Warp Mouse");
                std::snprintf(right, sizeof(right), "< %.2f >", g_cfg.mouseSens);
                break;
            case 4:
                std::snprintf(left, sizeof(left), "Input Delay (suavizacao)");
                std::snprintf(right, sizeof(right), "< %d ms >", g_cfg.inputDelayMs);
                break;
            case 5:
                std::snprintf(left, sizeof(left), "Desfoque de Borda (Edge Blur)");
                std::snprintf(right, sizeof(right), "< %.2f >", g_cfg.edgeBlur);
                break;
            case 6:
                std::snprintf(left, sizeof(left), "Controle (Analogico Direito)");
                std::snprintf(right, sizeof(right), g_cfg.useController ? "ATIVADO" : "DESLIGADO");
                break;
            case 7:
                std::snprintf(left, sizeof(left), "Limite FPS (Reflex Sleep)");
                if (g_cfg.fpsCap <= 0) std::snprintf(right, sizeof(right), "< Ilimitado >");
                else std::snprintf(right, sizeof(right), "< %d FPS >", g_cfg.fpsCap);
                break;
            case 8:
                std::snprintf(left, sizeof(left), "Mostrar HUD de Latencia");
                std::snprintf(right, sizeof(right), g_cfg.showHud ? "SIM" : "NAO");
                break;
        }

        drawText(left, x + 0.015f, iy + 0.005f, 0.0155f, sel ? 0xFFFFFFFFu : 0xE2E8F0FFu, 0);
        drawText(right, x + w - 0.014f, iy + 0.005f, 0.0150f, rcol, 2);
        iy += itemH;
    }

    drawText("F1: Fechar  |  Setas: Ajustar  |  PgUp/PgDn: Draw Ahead",
             x + 0.012f, y + totalH - 0.025f, 0.0135f, 0x94A3B8FFu, 0);
}

void onKeyboard(DWORD key, WORD, BYTE, BOOL, BOOL, BOOL, BOOL isUpNow) {
    if (isUpNow) return;

    if (key == VK_F1) {
        g_menuOpen.store(!g_menuOpen.load());
        return;
    }
    if (key == VK_PRIOR) {  // Page Up
        g_cfg.drawAhead = std::clamp(g_cfg.drawAhead + 0.10f, 0.0f, 2.0f);
        saveConfig();
        char msg[48]{};
        std::snprintf(msg, sizeof(msg), "Reflex 2 Draw Ahead: %.2f", g_cfg.drawAhead);
        showNotification(msg);
        return;
    }
    if (key == VK_NEXT) {  // Page Down
        g_cfg.drawAhead = std::clamp(g_cfg.drawAhead - 0.10f, 0.0f, 2.0f);
        saveConfig();
        char msg[48]{};
        std::snprintf(msg, sizeof(msg), "Reflex 2 Draw Ahead: %.2f", g_cfg.drawAhead);
        showNotification(msg);
        return;
    }

    if (!g_menuOpen.load()) return;

    if (key == VK_UP) {
        g_menuCursor = (g_menuCursor - 1 + kReflexMenuItems) % kReflexMenuItems;
    } else if (key == VK_DOWN) {
        g_menuCursor = (g_menuCursor + 1) % kReflexMenuItems;
    } else if (key == VK_LEFT) {
        adjustMenuItem(g_menuCursor, -1);
    } else if (key == VK_RIGHT || key == VK_RETURN) {
        adjustMenuItem(g_menuCursor, 1);
    } else if (key == VK_BACK || key == VK_ESCAPE) {
        g_menuOpen.store(false);
    }
}

void scriptMain() {
    showNotification("NVIDIA Reflex 2 + Frame Warp carregado! [F1]");

    while (!g_shuttingDown.load()) {
        Ped me = PLAYER::PLAYER_PED_ID();
        bool inMap = (me.valid() && ENTITY::DOES_ENTITY_EXIST(me)) || (PLAYER::IS_PLAYER_PLAYING(0) != 0);
        g_inGameplay.store(inMap);

        if (inMap) {
            float fov = CAM::GET_GAMEPLAY_CAM_FOV();
            if (fov >= 30.0f && fov <= 110.0f) {
                g_liveFovDeg.store(fov);
            }
        }

        drawTelemetryHud();
        drawMenu();
        WAIT(0);
    }
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE hMod, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = hMod;
        DisableThreadLibraryCalls(hMod);
        resolvePaths(hMod);
        loadConfig();
        if (!g_logPath.empty()) {
            FILE* f = std::fopen(g_logPath.c_str(), "w");
            if (f) std::fclose(f);
        }
        writeLog("Reflex2: DLL carregada (modo=%s, frameWarp=%d, drawAhead=%.2f)",
                 reflexModeName(g_cfg.reflexMode), g_cfg.frameWarp ? 1 : 0, g_cfg.drawAhead);

        scriptRegister(hMod, scriptMain);
        keyboardHandlerRegister(onKeyboard);
        g_rawThread = CreateThread(nullptr, 0, rawInputWorker, nullptr, 0, nullptr);
        g_hookThread = CreateThread(nullptr, 0, installD3D12HooksWorker, nullptr, 0, nullptr);
    } else if (reason == DLL_PROCESS_DETACH) {
        g_shuttingDown.store(true);
        if (g_rawThreadId.load() != 0) {
            PostThreadMessageW(g_rawThreadId.load(), WM_QUIT, 0, 0);
        }
        if (g_rawThread) {
            WaitForSingleObject(g_rawThread, 1000);
            CloseHandle(g_rawThread);
            g_rawThread = nullptr;
        }
        if (g_hookThread) {
            WaitForSingleObject(g_hookThread, 1000);
            CloseHandle(g_hookThread);
            g_hookThread = nullptr;
        }

        {
            std::lock_guard<std::mutex> lk(g_gfxMtx);
            removeD3D12Hooks();
            g_warp.shutdown();
            if (g_swapChain) {
                g_swapChain->Release();
                g_swapChain = nullptr;
            }
            resetTrackedQueuesLocked();
            if (g_device) {
                g_device->Release();
                g_device = nullptr;
            }
        }
        g_nvapi.shutdown();

        keyboardHandlerUnregister(onKeyboard);
        scriptUnregister(hMod);
    }
    return TRUE;
}
