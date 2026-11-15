// quest_osc_bridge.cpp - OpenXR Virtual Desktop Mirror + OSC head-tracking bridge for Quest 3 (VDXR).
// Reads live Quest 3 pose via the active Windows OpenXR runtime (no external openxr_loader.dll required),
// streams big-endian "/ypr ,fff" UDP OSC packets to 16ch IR Renderer, and renders the Windows desktop on a
// spatial virtual screen (XrCompositionLayerQuad) so Virtual Desktop users keep seeing their screen cleanly.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <unknwn.h>
#include <conio.h>
#include <d3d11.h>
#include <dxgi1_2.h>

#define XR_USE_PLATFORM_WIN32 1
#define XR_USE_GRAPHICS_API_D3D11 1
#include "openxr/openxr.h"
#include "openxr/openxr_platform.h"
#include "openxr/openxr_loader_negotiation.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr double kPi = 3.14159265358979323846;

std::atomic<bool> g_stopRequested{false};

BOOL WINAPI consoleCtrlHandler(DWORD ctrlType) {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT || ctrlType == CTRL_CLOSE_EVENT) {
        g_stopRequested.store(true);
        return TRUE;
    }
    return FALSE;
}

template <typename T>
void safeRelease(T*& ptr) {
    if (ptr) {
        ptr->Release();
        ptr = nullptr;
    }
}

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::string readActiveOpenXRRuntimeJsonPath() {
    wchar_t envBuf[2048] = {};
    const DWORD envLen = GetEnvironmentVariableW(L"XR_RUNTIME_JSON", envBuf, 2048);
    if (envLen > 0 && envLen < 2048) {
        return wideToUtf8(envBuf);
    }

    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1", 0, KEY_READ | KEY_WOW64_64KEY, &hKey) ==
        ERROR_SUCCESS) {
        wchar_t val[2048] = {};
        DWORD size = sizeof(val);
        DWORD type = 0;
        const LSTATUS rc = RegQueryValueExW(hKey, L"ActiveRuntime", nullptr, &type, reinterpret_cast<LPBYTE>(val), &size);
        RegCloseKey(hKey);
        if (rc == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ)) {
            return wideToUtf8(val);
        }
    }
    return {};
}

std::string extractJsonStringField(const std::string& json, const std::string& key) {
    const std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return {};
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return {};
    pos = json.find('"', pos + 1);
    if (pos == std::string::npos) return {};
    std::string out;
    for (size_t i = pos + 1; i < json.size(); ++i) {
        char c = json[i];
        if (c == '\\' && i + 1 < json.size()) {
            char nxt = json[++i];
            if (nxt == '\\' || nxt == '"' || nxt == '/') out.push_back(nxt);
            else if (nxt == 'n') out.push_back('\n');
            else if (nxt == 't') out.push_back('\t');
            else out.push_back(nxt);
        } else if (c == '"') {
            return out;
        } else {
            out.push_back(c);
        }
    }
    return {};
}

std::wstring resolveRuntimeDllPath(const std::string& jsonPathUtf8) {
    std::ifstream ifs(utf8ToWide(jsonPathUtf8), std::ios::binary);
    if (!ifs) return {};
    std::ostringstream ss;
    ss << ifs.rdbuf();
    const std::string libUtf8 = extractJsonStringField(ss.str(), "library_path");
    if (libUtf8.empty()) return {};

    std::wstring libW = utf8ToWide(libUtf8);
    const bool isAbs = (libW.size() >= 2 && libW[1] == L':') ||
                       (libW.size() >= 2 && libW[0] == L'\\' && libW[1] == L'\\');
    if (isAbs) return libW;

    std::wstring jsonW = utf8ToWide(jsonPathUtf8);
    const size_t slash = jsonW.find_last_of(L"\\/");
    std::wstring dir = (slash != std::wstring::npos) ? jsonW.substr(0, slash + 1) : L"";
    return dir + libW;
}

void writePaddedString(std::vector<uint8_t>& buf, const std::string& s) {
    buf.insert(buf.end(), s.begin(), s.end());
    buf.push_back(0);
    while (buf.size() % 4 != 0) buf.push_back(0);
}

void writeFloat32BE(std::vector<uint8_t>& buf, float val) {
    uint32_t bits = 0;
    std::memcpy(&bits, &val, sizeof(bits));
    buf.push_back(static_cast<uint8_t>((bits >> 24) & 0xFF));
    buf.push_back(static_cast<uint8_t>((bits >> 16) & 0xFF));
    buf.push_back(static_cast<uint8_t>((bits >> 8) & 0xFF));
    buf.push_back(static_cast<uint8_t>(bits & 0xFF));
}

std::vector<uint8_t> buildOscYprPacket(float yawDeg, float pitchDeg, float rollDeg) {
    std::vector<uint8_t> pkt;
    pkt.reserve(32);
    writePaddedString(pkt, "/ypr");
    writePaddedString(pkt, ",fff");
    writeFloat32BE(pkt, yawDeg);
    writeFloat32BE(pkt, pitchDeg);
    writeFloat32BE(pkt, rollDeg);
    return pkt;
}

struct Quat {
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;
    double w = 1.0;
};

Quat normalizeQuat(Quat q) {
    const double n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (n < 1e-12) return {};
    return {q.x / n, q.y / n, q.z / n, q.w / n};
}

Quat conjQuat(Quat q) {
    return {-q.x, -q.y, -q.z, q.w};
}

Quat mulQuat(Quat a, Quat b) {
    return {
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
    };
}

Quat yawOnlyQuat(double yawRad) {
    const double half = yawRad * 0.5;
    return {0.0, std::sin(half), 0.0, std::cos(half)};
}

// Rotates vector v by unit quaternion q (OpenXR +X right, +Y up, -Z forward).
void rotateVec(Quat q, double vx, double vy, double vz, double& ox, double& oy, double& oz) {
    const Quat v{vx, vy, vz, 0.0};
    const Quat r = mulQuat(mulQuat(q, v), conjQuat(q));
    ox = r.x;
    oy = r.y;
    oz = r.z;
}

void quatToYawPitchRollDeg(Quat q, double& outYawDeg, double& outPitchDeg, double& outRollDeg) {
    q = normalizeQuat(q);
    double fx = 0.0, fy = 0.0, fz = 0.0;
    double ux = 0.0, uy = 0.0, uz = 0.0;
    double rx = 0.0, ry = 0.0, rz = 0.0;
    rotateVec(q, 0.0, 0.0, -1.0, fx, fy, fz);
    rotateVec(q, 0.0, 1.0, 0.0, ux, uy, uz);
    rotateVec(q, 1.0, 0.0, 0.0, rx, ry, rz);

    // +yaw = turned right (matches 16ch IR Renderer azimuth convention L=-30, R=+30).
    const double yawRad = std::atan2(fx, -fz);
    const double pitchRad = std::asin(std::clamp(fy, -1.0, 1.0));
    const double rollRad = std::atan2(ry, uy);

    outYawDeg = yawRad * 180.0 / kPi;
    outPitchDeg = pitchRad * 180.0 / kPi;
    outRollDeg = rollRad * 180.0 / kPi;
}

struct Options {
    std::string targetIp = "127.0.0.1";
    int port = 8000;
    int hz = 90;
    int monitorIndex = 0;
    float screenWidthM = 2.6f;
    float screenDistM = 2.2f;
    bool probeOnly = false;
    bool headless = false;
    bool invertYaw = false;
    bool invertPitch = false;
    bool invertRoll = false;
};

void printUsage() {
    std::cout << "用法:\n"
              << "  quest-osc-bridge.exe [选项]\n\n"
              << "选项:\n"
              << "  --ip <地址>          OSC 目标 IP，默认 127.0.0.1\n"
              << "  --port <端口>        OSC UDP 端口，默认 8000\n"
              << "  --hz <频率>          发送频率 (10..240 Hz)，默认 90\n"
              << "  --monitor <序号>     虚拟桌面显示的显示器序号，默认 0（主屏）\n"
              << "  --screen-width <米>  虚拟屏幕宽度（米），默认 2.6\n"
              << "  --screen-dist <米>   虚拟屏幕距离（米），默认 2.2\n"
              << "  --headless           仅采集头追、不显示桌面画面（无屏幕模式）\n"
              << "  --probe              仅探测当前 OpenXR 运行时与扩展支持情况\n"
              << "  --invert-yaw         反转 Yaw 方向\n"
              << "  --invert-pitch       反转 Pitch 方向\n"
              << "  --invert-roll        反转 Roll 方向\n\n"
              << "运行中按键:\n"
              << "  Z / 空格             将当前头显朝向归零，并把虚拟屏幕拉到正前方\n"
              << "  M                    切换显示器（多屏时）\n"
              << "  + / -                放大 / 缩小虚拟屏幕\n"
              << "  Y / P / R            切换反转 Yaw / Pitch / Roll 方向\n"
              << "  Q / Ctrl+C           退出\n";
}

bool parseArgs(int argc, char** argv, Options& opt) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto needVal = [&](const char* flag) -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "缺少参数值: " << flag << "\n";
                return {};
            }
            return argv[++i];
        };
        if (a == "--help" || a == "-h") {
            printUsage();
            return false;
        } else if (a == "--ip") {
            opt.targetIp = needVal("--ip");
            if (opt.targetIp.empty()) return false;
        } else if (a == "--port") {
            const std::string v = needVal("--port");
            if (v.empty()) return false;
            opt.port = std::clamp(std::atoi(v.c_str()), 1, 65535);
        } else if (a == "--hz") {
            const std::string v = needVal("--hz");
            if (v.empty()) return false;
            opt.hz = std::clamp(std::atoi(v.c_str()), 10, 240);
        } else if (a == "--monitor") {
            const std::string v = needVal("--monitor");
            if (v.empty()) return false;
            opt.monitorIndex = std::max(0, std::atoi(v.c_str()));
        } else if (a == "--screen-width") {
            const std::string v = needVal("--screen-width");
            if (v.empty()) return false;
            opt.screenWidthM = std::clamp(static_cast<float>(std::atof(v.c_str())), 0.8f, 8.0f);
        } else if (a == "--screen-dist") {
            const std::string v = needVal("--screen-dist");
            if (v.empty()) return false;
            opt.screenDistM = std::clamp(static_cast<float>(std::atof(v.c_str())), 0.8f, 6.0f);
        } else if (a == "--headless" || a == "--no-screen") {
            opt.headless = true;
        } else if (a == "--probe") {
            opt.probeOnly = true;
        } else if (a == "--invert-yaw") {
            opt.invertYaw = true;
        } else if (a == "--invert-pitch") {
            opt.invertPitch = true;
        } else if (a == "--invert-roll") {
            opt.invertRoll = true;
        } else {
            std::cerr << "未知参数: " << a << "\n";
            printUsage();
            return false;
        }
    }
    return true;
}

struct XrApi {
    HMODULE runtimeDll = nullptr;
    PFN_xrGetInstanceProcAddr getProc = nullptr;
    PFN_xrEnumerateInstanceExtensionProperties enumExts = nullptr;
    PFN_xrCreateInstance createInstance = nullptr;
    PFN_xrDestroyInstance destroyInstance = nullptr;
    PFN_xrGetInstanceProperties getInstanceProps = nullptr;
    PFN_xrGetSystem getSystem = nullptr;
    PFN_xrCreateSession createSession = nullptr;
    PFN_xrDestroySession destroySession = nullptr;
    PFN_xrPollEvent pollEvent = nullptr;
    PFN_xrBeginSession beginSession = nullptr;
    PFN_xrEndSession endSession = nullptr;
    PFN_xrCreateReferenceSpace createRefSpace = nullptr;
    PFN_xrDestroySpace destroySpace = nullptr;
    PFN_xrLocateSpace locateSpace = nullptr;
    PFN_xrEnumerateSwapchainFormats enumSwapchainFormats = nullptr;
    PFN_xrCreateSwapchain createSwapchain = nullptr;
    PFN_xrDestroySwapchain destroySwapchain = nullptr;
    PFN_xrEnumerateSwapchainImages enumSwapchainImages = nullptr;
    PFN_xrAcquireSwapchainImage acquireSwapchainImage = nullptr;
    PFN_xrWaitSwapchainImage waitSwapchainImage = nullptr;
    PFN_xrReleaseSwapchainImage releaseSwapchainImage = nullptr;
    PFN_xrWaitFrame waitFrame = nullptr;
    PFN_xrBeginFrame beginFrame = nullptr;
    PFN_xrEndFrame endFrame = nullptr;
    PFN_xrConvertWin32PerformanceCounterToTimeKHR qpcToTime = nullptr;
    PFN_xrGetD3D11GraphicsRequirementsKHR getD3d11Reqs = nullptr;
};

template <typename Fn>
bool loadXrFn(PFN_xrGetInstanceProcAddr gipa, XrInstance inst, const char* name, Fn& out) {
    PFN_xrVoidFunction raw = nullptr;
    const XrResult r = gipa(inst, name, &raw);
    if (XR_SUCCEEDED(r) && raw) {
        out = reinterpret_cast<Fn>(raw);
        return true;
    }
    out = nullptr;
    return false;
}

bool createMatchingD3D11Device(LUID adapterLuid, ID3D11Device** outDev, ID3D11DeviceContext** outCtx) {
    *outDev = nullptr;
    *outCtx = nullptr;
    IDXGIFactory1* factory = nullptr;
    IDXGIAdapter* chosen = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) && factory) {
        for (UINT idx = 0;; ++idx) {
            IDXGIAdapter* cand = nullptr;
            if (factory->EnumAdapters(idx, &cand) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_ADAPTER_DESC desc{};
            if (SUCCEEDED(cand->GetDesc(&desc)) && desc.AdapterLuid.LowPart == adapterLuid.LowPart &&
                desc.AdapterLuid.HighPart == adapterLuid.HighPart) {
                chosen = cand;
                break;
            }
            cand->Release();
        }
        factory->Release();
    }

    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    const D3D_DRIVER_TYPE drvType = chosen ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;
    const HRESULT hr =
        D3D11CreateDevice(chosen, drvType, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2,
                          D3D11_SDK_VERSION, outDev, nullptr, outCtx);
    if (chosen) chosen->Release();
    return SUCCEEDED(hr) && *outDev != nullptr;
}

struct MonitorTarget {
    std::wstring name;
    RECT rect{0, 0, 1920, 1080};
    bool isPrimary = false;
    LUID adapterLuid{};
    bool hasDxgiOutput = false;
    UINT adapterIndex = 0;
    UINT outputIndex = 0;
};

std::vector<MonitorTarget> enumerateMonitors() {
    std::vector<MonitorTarget> mons;
    IDXGIFactory1* fac = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&fac))) && fac) {
        for (UINT a = 0;; ++a) {
            IDXGIAdapter1* ad = nullptr;
            if (fac->EnumAdapters1(a, &ad) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_ADAPTER_DESC1 adDesc{};
            ad->GetDesc1(&adDesc);
            for (UINT o = 0;; ++o) {
                IDXGIOutput* out = nullptr;
                if (ad->EnumOutputs(o, &out) == DXGI_ERROR_NOT_FOUND) break;
                DXGI_OUTPUT_DESC od{};
                if (SUCCEEDED(out->GetDesc(&od)) && od.AttachedToDesktop) {
                    MonitorTarget mt;
                    mt.name = od.DeviceName;
                    mt.rect = od.DesktopCoordinates;
                    mt.isPrimary = (mt.rect.left == 0 && mt.rect.top == 0);
                    mt.adapterLuid = adDesc.AdapterLuid;
                    mt.hasDxgiOutput = true;
                    mt.adapterIndex = a;
                    mt.outputIndex = o;
                    mons.push_back(mt);
                }
                out->Release();
            }
            ad->Release();
        }
        fac->Release();
    }

    if (mons.empty()) {
        MonitorTarget fallback;
        fallback.name = L"Primary";
        fallback.rect = {0, 0, std::max(640, GetSystemMetrics(SM_CXSCREEN)),
                         std::max(480, GetSystemMetrics(SM_CYSCREEN))};
        fallback.isPrimary = true;
        mons.push_back(fallback);
    }

    std::stable_sort(mons.begin(), mons.end(), [](const MonitorTarget& a, const MonitorTarget& b) {
        return a.isPrimary && !b.isPrimary;
    });
    return mons;
}

class DesktopCapture {
public:
    ~DesktopCapture() { shutdown(); }

    bool init(ID3D11Device* xrDev, ID3D11DeviceContext* xrCtx, LUID xrLuid, const MonitorTarget& mon) {
        shutdown();
        xrDev_ = xrDev;
        xrCtx_ = xrCtx;
        xrLuid_ = xrLuid;
        mon_ = mon;
        width_ = std::max<int>(1, mon.rect.right - mon.rect.left);
        height_ = std::max<int>(1, mon.rect.bottom - mon.rect.top);

        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(width_);
        td.Height = static_cast<UINT>(height_);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(xrDev_->CreateTexture2D(&td, nullptr, &cachedTex_))) {
            return false;
        }
        // Seed initial texture dark gray so quad is never uninitialized garbage.
        std::vector<uint32_t> initPx(static_cast<size_t>(width_) * static_cast<size_t>(height_), 0xFF181818u);
        xrCtx_->UpdateSubresource(cachedTex_, 0, nullptr, initPx.data(), static_cast<UINT>(width_ * 4), 0);

        tryInitDxgi();
        initGdi();
        return true;
    }

    void shutdown() {
        safeRelease(dup_);
        safeRelease(crossStaging_);
        safeRelease(capCtx_);
        safeRelease(capDev_);
        safeRelease(cachedTex_);
        if (gdiBmp_) {
            DeleteObject(gdiBmp_);
            gdiBmp_ = nullptr;
            gdiBits_ = nullptr;
        }
        if (gdiMemDc_) {
            DeleteDC(gdiMemDc_);
            gdiMemDc_ = nullptr;
        }
        usingDxgi_ = false;
        crossAdapter_ = false;
    }

    void updateFrame() {
        if (usingDxgi_ && dup_) {
            IDXGIResource* res = nullptr;
            DXGI_OUTDUPL_FRAME_INFO info{};
            const HRESULT hr = dup_->AcquireNextFrame(0, &info, &res);
            if (SUCCEEDED(hr)) {
                ID3D11Texture2D* srcTex = nullptr;
                if (res && SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&srcTex))) &&
                    srcTex) {
                    if (!crossAdapter_) {
                        xrCtx_->CopyResource(cachedTex_, srcTex);
                    } else if (ensureCrossStaging(srcTex)) {
                        capCtx_->CopyResource(crossStaging_, srcTex);
                        D3D11_MAPPED_SUBRESOURCE mapped{};
                        if (SUCCEEDED(capCtx_->Map(crossStaging_, 0, D3D11_MAP_READ, 0, &mapped))) {
                            xrCtx_->UpdateSubresource(cachedTex_, 0, nullptr, mapped.pData, mapped.RowPitch, 0);
                            capCtx_->Unmap(crossStaging_, 0);
                        }
                    }
                    srcTex->Release();
                }
                if (res) res->Release();
                dup_->ReleaseFrame();
                return;
            }
            if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
                return;  // Keep cachedTex_ up to date.
            }
            // Access lost or unsupported -> fall back to GDI BitBlt cleanly.
            safeRelease(dup_);
            usingDxgi_ = false;
            std::cout << "\n[提示] DXGI 桌面采集不可用，已切换为 GDI 兼容采集模式。\n";
        }

        captureGdi();
    }

    void copyToSwapchain(ID3D11Texture2D* dstTex) {
        if (cachedTex_ && dstTex) {
            xrCtx_->CopyResource(dstTex, cachedTex_);
        }
    }

    int width() const { return width_; }
    int height() const { return height_; }
    bool isUsingDxgi() const { return usingDxgi_; }
    const MonitorTarget& monitor() const { return mon_; }

private:
    bool tryInitDxgi() {
        if (!mon_.hasDxgiOutput) return false;
        IDXGIFactory1* fac = nullptr;
        if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&fac))) || !fac) return false;

        IDXGIAdapter1* ad = nullptr;
        IDXGIOutput* out = nullptr;
        IDXGIOutput1* out1 = nullptr;
        bool ok = false;

        if (SUCCEEDED(fac->EnumAdapters1(mon_.adapterIndex, &ad)) && ad) {
            crossAdapter_ = (mon_.adapterLuid.LowPart != xrLuid_.LowPart ||
                             mon_.adapterLuid.HighPart != xrLuid_.HighPart);
            ID3D11Device* dupDev = xrDev_;
            if (crossAdapter_) {
                const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
                if (SUCCEEDED(D3D11CreateDevice(ad, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                                levels, 2, D3D11_SDK_VERSION, &capDev_, nullptr, &capCtx_))) {
                    dupDev = capDev_;
                } else {
                    dupDev = nullptr;
                }
            }
            if (dupDev && SUCCEEDED(ad->EnumOutputs(mon_.outputIndex, &out)) && out) {
                if (SUCCEEDED(out->QueryInterface(__uuidof(IDXGIOutput1), reinterpret_cast<void**>(&out1))) && out1) {
                    if (SUCCEEDED(out1->DuplicateOutput(dupDev, &dup_)) && dup_) {
                        usingDxgi_ = true;
                        ok = true;
                    }
                    out1->Release();
                }
                out->Release();
            }
            ad->Release();
        }
        fac->Release();
        if (!ok) {
            safeRelease(capCtx_);
            safeRelease(capDev_);
            crossAdapter_ = false;
        }
        return ok;
    }

    bool ensureCrossStaging(ID3D11Texture2D* srcTex) {
        if (crossStaging_) return true;
        D3D11_TEXTURE2D_DESC sd{};
        srcTex->GetDesc(&sd);
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags = 0;
        return SUCCEEDED(capDev_->CreateTexture2D(&sd, nullptr, &crossStaging_)) && crossStaging_ != nullptr;
    }

    void initGdi() {
        HDC screenDc = GetDC(nullptr);
        gdiMemDc_ = CreateCompatibleDC(screenDc);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = width_;
        bmi.bmiHeader.biHeight = -height_;  // top-down
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        gdiBmp_ = CreateDIBSection(gdiMemDc_, &bmi, DIB_RGB_COLORS, &gdiBits_, nullptr, 0);
        if (gdiBmp_) SelectObject(gdiMemDc_, gdiBmp_);
        ReleaseDC(nullptr, screenDc);
    }

    void captureGdi() {
        if (!gdiMemDc_ || !gdiBits_) return;
        HDC screenDc = GetDC(nullptr);
        if (!screenDc) return;
        if (BitBlt(gdiMemDc_, 0, 0, width_, height_, screenDc, mon_.rect.left, mon_.rect.top,
                   SRCCOPY | CAPTUREBLT)) {
            CURSORINFO ci{};
            ci.cbSize = sizeof(ci);
            if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) != 0 && ci.hCursor) {
                ICONINFO ii{};
                int hotX = 0, hotY = 0;
                if (GetIconInfo(ci.hCursor, &ii)) {
                    hotX = static_cast<int>(ii.xHotspot);
                    hotY = static_cast<int>(ii.yHotspot);
                    if (ii.hbmMask) DeleteObject(ii.hbmMask);
                    if (ii.hbmColor) DeleteObject(ii.hbmColor);
                }
                const int cx = ci.ptScreenPos.x - mon_.rect.left - hotX;
                const int cy = ci.ptScreenPos.y - mon_.rect.top - hotY;
                DrawIconEx(gdiMemDc_, cx, cy, ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
            }
            GdiFlush();
            xrCtx_->UpdateSubresource(cachedTex_, 0, nullptr, gdiBits_, static_cast<UINT>(width_ * 4), 0);
        }
        ReleaseDC(nullptr, screenDc);
    }

    ID3D11Device* xrDev_ = nullptr;
    ID3D11DeviceContext* xrCtx_ = nullptr;
    LUID xrLuid_{};
    MonitorTarget mon_{};
    int width_ = 1920;
    int height_ = 1080;
    bool usingDxgi_ = false;
    bool crossAdapter_ = false;
    ID3D11Texture2D* cachedTex_ = nullptr;
    ID3D11Device* capDev_ = nullptr;
    ID3D11DeviceContext* capCtx_ = nullptr;
    IDXGIOutputDuplication* dup_ = nullptr;
    ID3D11Texture2D* crossStaging_ = nullptr;
    HDC gdiMemDc_ = nullptr;
    HBITMAP gdiBmp_ = nullptr;
    void* gdiBits_ = nullptr;
};

// Renders the active Windows cursor with clean alpha via two-pass DrawIconEx on black vs white.
class CursorOverlay {
public:
    static constexpr int kSize = 32;

    ~CursorOverlay() { shutdown(); }

    bool init(const XrApi& xr, XrSession session, ID3D11Device* dev, ID3D11DeviceContext* ctx) {
        shutdown();
        dev_ = dev;
        ctx_ = ctx;

        XrSwapchainCreateInfo swci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        swci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
                          XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        swci.format = DXGI_FORMAT_B8G8R8A8_UNORM;
        swci.sampleCount = 1;
        swci.width = kSize;
        swci.height = kSize;
        swci.faceCount = 1;
        swci.arraySize = 1;
        swci.mipCount = 1;
        if (XR_FAILED(xr.createSwapchain(session, &swci, &swapchain_)) || swapchain_ == XR_NULL_HANDLE) {
            return false;
        }
        uint32_t cnt = 0;
        xr.enumSwapchainImages(swapchain_, 0, &cnt, nullptr);
        imgs_.assign(cnt, XrSwapchainImageD3D11KHR{XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        xr.enumSwapchainImages(swapchain_, cnt, &cnt, reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs_.data()));

        D3D11_TEXTURE2D_DESC td{};
        td.Width = kSize;
        td.Height = kSize;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        if (FAILED(dev_->CreateTexture2D(&td, nullptr, &cachedTex_))) {
            return false;
        }
        std::vector<uint32_t> empty(kSize * kSize, 0);
        ctx_->UpdateSubresource(cachedTex_, 0, nullptr, empty.data(), kSize * 4, 0);
        return true;
    }

    void shutdown() {
        safeRelease(cachedTex_);
        imgs_.clear();
        swapchain_ = XR_NULL_HANDLE;
        lastCursor_ = nullptr;
    }

    void destroyXr(const XrApi& xr) {
        if (swapchain_ != XR_NULL_HANDLE && xr.destroySwapchain) {
            xr.destroySwapchain(swapchain_);
            swapchain_ = XR_NULL_HANDLE;
        }
        shutdown();
    }

    bool updateAndBuildLayer(const XrApi& xr, const MonitorTarget& mon, XrSpace space, const XrPosef& screenPose,
                             float screenW, float screenH, XrCompositionLayerQuad& outLayer) {
        if (swapchain_ == XR_NULL_HANDLE) return false;
        CURSORINFO ci{};
        ci.cbSize = sizeof(ci);
        if (!GetCursorInfo(&ci) || (ci.flags & CURSOR_SHOWING) == 0 || !ci.hCursor) return false;

        if (ci.ptScreenPos.x < mon.rect.left || ci.ptScreenPos.x >= mon.rect.right ||
            ci.ptScreenPos.y < mon.rect.top || ci.ptScreenPos.y >= mon.rect.bottom) {
            return false;
        }

        if (ci.hCursor != lastCursor_) {
            ICONINFO ii{};
            if (GetIconInfo(ci.hCursor, &ii)) {
                hotX_ = static_cast<int>(ii.xHotspot);
                hotY_ = static_cast<int>(ii.yHotspot);
                if (ii.hbmMask) DeleteObject(ii.hbmMask);
                if (ii.hbmColor) DeleteObject(ii.hbmColor);
            } else {
                hotX_ = 0;
                hotY_ = 0;
            }
            uploadCursorBitmap(ci.hCursor);
            lastCursor_ = ci.hCursor;
        }

        uint32_t idx = 0;
        XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        if (XR_FAILED(xr.acquireSwapchainImage(swapchain_, &ai, &idx))) return false;
        XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
        if (XR_SUCCEEDED(xr.waitSwapchainImage(swapchain_, &wi)) && idx < imgs_.size()) {
            ctx_->CopyResource(imgs_[idx].texture, cachedTex_);
        }
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xr.releaseSwapchainImage(swapchain_, &ri);

        const int monW = std::max<int>(1, mon.rect.right - mon.rect.left);
        const int monH = std::max<int>(1, mon.rect.bottom - mon.rect.top);
        const float cursorScaleM = screenW * (static_cast<float>(kSize) / static_cast<float>(monW));
        const float centerPxX = static_cast<float>(ci.ptScreenPos.x - mon.rect.left - hotX_) + kSize * 0.5f;
        const float centerPxY = static_cast<float>(ci.ptScreenPos.y - mon.rect.top - hotY_) + kSize * 0.5f;
        const float localX = (centerPxX / static_cast<float>(monW) - 0.5f) * screenW;
        const float localY = (0.5f - centerPxY / static_cast<float>(monH)) * screenH;

        const Quat sq{screenPose.orientation.x, screenPose.orientation.y, screenPose.orientation.z,
                     screenPose.orientation.w};
        double ox = 0.0, oy = 0.0, oz = 0.0;
        rotateVec(sq, localX, localY, 0.004, ox, oy, oz);  // 4mm in front of screen quad

        outLayer = XrCompositionLayerQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
        outLayer.layerFlags =
            XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
        outLayer.space = space;
        outLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        outLayer.subImage.swapchain = swapchain_;
        outLayer.subImage.imageRect = {{0, 0}, {kSize, kSize}};
        outLayer.subImage.imageArrayIndex = 0;
        outLayer.pose.orientation = screenPose.orientation;
        outLayer.pose.position = {screenPose.position.x + static_cast<float>(ox),
                                  screenPose.position.y + static_cast<float>(oy),
                                  screenPose.position.z + static_cast<float>(oz)};
        outLayer.size = {cursorScaleM, cursorScaleM};
        return true;
    }

private:
    void uploadCursorBitmap(HCURSOR hCur) {
        HDC hdc = GetDC(nullptr);
        HDC mem = CreateCompatibleDC(hdc);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = kSize;
        bmi.bmiHeader.biHeight = -kSize;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP bmp = CreateDIBSection(mem, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (bmp && bits) {
            SelectObject(mem, bmp);
            auto* px = static_cast<uint32_t*>(bits);
            std::fill(px, px + kSize * kSize, 0x00000000u);
            DrawIconEx(mem, 0, 0, hCur, kSize, kSize, 0, nullptr, DI_NORMAL);
            GdiFlush();
            std::vector<uint32_t> blackPass(px, px + kSize * kSize);

            std::fill(px, px + kSize * kSize, 0x00FFFFFFu);
            DrawIconEx(mem, 0, 0, hCur, kSize, kSize, 0, nullptr, DI_NORMAL);
            GdiFlush();

            std::vector<uint32_t> out(kSize * kSize, 0);
            for (int i = 0; i < kSize * kSize; ++i) {
                const uint32_t b = blackPass[static_cast<size_t>(i)];
                const uint32_t w = px[static_cast<size_t>(i)];
                const int br = static_cast<int>((b >> 16) & 0xFF);
                const int bg = static_cast<int>((b >> 8) & 0xFF);
                const int bb = static_cast<int>(b & 0xFF);
                const int wr = static_cast<int>((w >> 16) & 0xFF);
                const int diff = wr - br;
                if (diff < 0) {
                    // Inverted/XOR cursor pixel -> render visible mid-gray opaque.
                    out[static_cast<size_t>(i)] = 0xFF888888u;
                } else {
                    const int alpha = std::clamp(255 - diff, 0, 255);
                    out[static_cast<size_t>(i)] = (static_cast<uint32_t>(alpha) << 24) |
                                                  (static_cast<uint32_t>(br) << 16) |
                                                  (static_cast<uint32_t>(bg) << 8) |
                                                  static_cast<uint32_t>(bb);
                }
            }
            ctx_->UpdateSubresource(cachedTex_, 0, nullptr, out.data(), kSize * 4, 0);
        }
        if (bmp) DeleteObject(bmp);
        DeleteDC(mem);
        ReleaseDC(nullptr, hdc);
    }

    ID3D11Device* dev_ = nullptr;
    ID3D11DeviceContext* ctx_ = nullptr;
    XrSwapchain swapchain_ = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageD3D11KHR> imgs_;
    ID3D11Texture2D* cachedTex_ = nullptr;
    HCURSOR lastCursor_ = nullptr;
    int hotX_ = 0;
    int hotY_ = 0;
};

struct ScreenSwapchain {
    XrSwapchain swapchain = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageD3D11KHR> images;

    bool create(const XrApi& xr, XrSession session, int w, int h) {
        destroy(xr);
        XrSwapchainCreateInfo swci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        swci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
                          XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        swci.format = DXGI_FORMAT_B8G8R8A8_UNORM;
        swci.sampleCount = 1;
        swci.width = static_cast<uint32_t>(w);
        swci.height = static_cast<uint32_t>(h);
        swci.faceCount = 1;
        swci.arraySize = 1;
        swci.mipCount = 1;
        if (XR_FAILED(xr.createSwapchain(session, &swci, &swapchain)) || swapchain == XR_NULL_HANDLE) {
            return false;
        }
        uint32_t cnt = 0;
        xr.enumSwapchainImages(swapchain, 0, &cnt, nullptr);
        images.assign(cnt, XrSwapchainImageD3D11KHR{XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        xr.enumSwapchainImages(swapchain, cnt, &cnt, reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));
        return !images.empty();
    }

    void destroy(const XrApi& xr) {
        if (swapchain != XR_NULL_HANDLE && xr.destroySwapchain) {
            xr.destroySwapchain(swapchain);
        }
        swapchain = XR_NULL_HANDLE;
        images.clear();
    }
};

XrPosef computeScreenPose(const XrPosef& headPose, float distM) {
    Quat q{headPose.orientation.x, headPose.orientation.y, headPose.orientation.z, headPose.orientation.w};
    q = normalizeQuat(q);
    double fx = 0.0, fy = 0.0, fz = 0.0;
    rotateVec(q, 0.0, 0.0, -1.0, fx, fy, fz);
    double horizLen = std::sqrt(fx * fx + fz * fz);
    double hx = 0.0, hz = -1.0;
    if (horizLen > 1e-4) {
        hx = fx / horizLen;
        hz = fz / horizLen;
    }
    const double yawRightRad = std::atan2(hx, -hz);
    const Quat screenQ = yawOnlyQuat(-yawRightRad);

    XrPosef out{};
    out.orientation = {static_cast<float>(screenQ.x), static_cast<float>(screenQ.y),
                       static_cast<float>(screenQ.z), static_cast<float>(screenQ.w)};
    out.position = {headPose.position.x + static_cast<float>(hx * distM),
                    headPose.position.y,
                    headPose.position.z + static_cast<float>(hz * distM)};
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCtrlHandler(consoleCtrlHandler, TRUE);

    Options opt;
    if (!parseArgs(argc, argv, opt)) {
        return 1;
    }

    struct NetGuard {
        bool started = false;
        SOCKET udp = INVALID_SOCKET;
        ~NetGuard() {
            if (udp != INVALID_SOCKET) ::closesocket(udp);
            if (started) WSACleanup();
        }
    } net;

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::cerr << "[错误] Winsock 初始化失败。\n";
        return 1;
    }
    net.started = true;
    net.udp = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(static_cast<u_short>(opt.port));
    if (net.udp == INVALID_SOCKET || inet_pton(AF_INET, opt.targetIp.c_str(), &dst.sin_addr) != 1) {
        std::cerr << "[错误] 无效的目标 IP 或无法创建 UDP Socket: " << opt.targetIp << "\n";
        return 1;
    }

    const std::string jsonPath = readActiveOpenXRRuntimeJsonPath();
    if (jsonPath.empty()) {
        std::cerr << "[错误] 未找到系统激活的 OpenXR Runtime（HKLM\\SOFTWARE\\Khronos\\OpenXR\\1\\ActiveRuntime）。\n";
        return 1;
    }
    std::wcout << L"[OpenXR] Runtime Manifest: " << utf8ToWide(jsonPath) << L"\n";

    const std::wstring dllPath = resolveRuntimeDllPath(jsonPath);
    if (dllPath.empty()) {
        std::cerr << "[错误] 无法从 Runtime Manifest 解析 library_path。\n";
        return 1;
    }
    std::wcout << L"[OpenXR] Runtime DLL: " << dllPath << L"\n";

    XrApi xr;
    xr.runtimeDll = LoadLibraryExW(dllPath.c_str(), nullptr,
                                   LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!xr.runtimeDll) {
        xr.runtimeDll = LoadLibraryW(dllPath.c_str());
    }
    if (!xr.runtimeDll) {
        std::cerr << "[错误] 加载 OpenXR Runtime DLL 失败 (GetLastError=" << GetLastError() << ")。\n";
        return 1;
    }

    auto negotiate = reinterpret_cast<PFN_xrNegotiateLoaderRuntimeInterface>(
        GetProcAddress(xr.runtimeDll, "xrNegotiateLoaderRuntimeInterface"));
    if (!negotiate) {
        std::cerr << "[错误] DLL 未导出 xrNegotiateLoaderRuntimeInterface。\n";
        FreeLibrary(xr.runtimeDll);
        return 1;
    }

    XrNegotiateLoaderInfo loaderInfo{};
    loaderInfo.structType = XR_LOADER_INTERFACE_STRUCT_LOADER_INFO;
    loaderInfo.structVersion = XR_LOADER_INFO_STRUCT_VERSION;
    loaderInfo.structSize = sizeof(XrNegotiateLoaderInfo);
    loaderInfo.minInterfaceVersion = 1;
    loaderInfo.maxInterfaceVersion = XR_CURRENT_LOADER_RUNTIME_VERSION;
    loaderInfo.minApiVersion = XR_MAKE_VERSION(1, 0, 0);
    loaderInfo.maxApiVersion = XR_MAKE_VERSION(1, 0x3ff, 0xfff);

    XrNegotiateRuntimeRequest runtimeReq{};
    runtimeReq.structType = XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST;
    runtimeReq.structVersion = XR_RUNTIME_INFO_STRUCT_VERSION;
    runtimeReq.structSize = sizeof(XrNegotiateRuntimeRequest);

    const XrResult negRes = negotiate(&loaderInfo, &runtimeReq);
    if (XR_FAILED(negRes) || !runtimeReq.getInstanceProcAddr) {
        std::cerr << "[错误] OpenXR 运行时协商失败 (XrResult=" << negRes << ")。\n";
        FreeLibrary(xr.runtimeDll);
        return 1;
    }
    xr.getProc = runtimeReq.getInstanceProcAddr;

    loadXrFn(xr.getProc, XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", xr.enumExts);
    loadXrFn(xr.getProc, XR_NULL_HANDLE, "xrCreateInstance", xr.createInstance);
    if (!xr.enumExts || !xr.createInstance) {
        std::cerr << "[错误] 无法获取 xrEnumerateInstanceExtensionProperties / xrCreateInstance。\n";
        FreeLibrary(xr.runtimeDll);
        return 1;
    }

    uint32_t extCount = 0;
    xr.enumExts(nullptr, 0, &extCount, nullptr);
    std::vector<XrExtensionProperties> exts(extCount, XrExtensionProperties{XR_TYPE_EXTENSION_PROPERTIES, nullptr, "", 0});
    if (extCount > 0) {
        xr.enumExts(nullptr, extCount, &extCount, exts.data());
    }

    auto hasExt = [&](const char* name) -> bool {
        for (const auto& e : exts) {
            if (std::strcmp(e.extensionName, name) == 0) return true;
        }
        return false;
    };

    const bool hasHeadless = hasExt(XR_MND_HEADLESS_EXTENSION_NAME);
    const bool hasWin32Time = hasExt(XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME);
    const bool hasD3D11 = hasExt(XR_KHR_D3D11_ENABLE_EXTENSION_NAME);

    if (opt.probeOnly) {
        std::cout << "[Probe] 支持的扩展 (" << exts.size() << "):\n";
        for (const auto& e : exts) {
            std::cout << "  - " << e.extensionName << " (v" << e.extensionVersion << ")\n";
        }
        std::cout << "[Probe] XR_MND_headless=" << (hasHeadless ? "YES" : "NO")
                  << ", XR_KHR_win32_convert_performance_counter_time=" << (hasWin32Time ? "YES" : "NO")
                  << ", XR_KHR_D3D11_enable=" << (hasD3D11 ? "YES" : "NO") << "\n";
        FreeLibrary(xr.runtimeDll);
        return 0;
    }

    if (!hasWin32Time) {
        std::cerr << "[错误] 当前 OpenXR 运行时不支持 XR_KHR_win32_convert_performance_counter_time。\n";
        FreeLibrary(xr.runtimeDll);
        return 1;
    }

    const bool useHeadless = opt.headless;
    if (useHeadless && !hasHeadless) {
        std::cerr << "[错误] 运行时不支持 XR_MND_headless。\n";
        FreeLibrary(xr.runtimeDll);
        return 1;
    }
    if (!useHeadless && !hasD3D11) {
        std::cerr << "[错误] 运行时不支持 XR_KHR_D3D11_enable，无法启用虚拟桌面画面模式（可用 --headless）。\n";
        FreeLibrary(xr.runtimeDll);
        return 1;
    }

    std::vector<const char*> enabledExts;
    enabledExts.push_back(XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME);
    enabledExts.push_back(useHeadless ? XR_MND_HEADLESS_EXTENSION_NAME : XR_KHR_D3D11_ENABLE_EXTENSION_NAME);

    XrInstanceCreateInfo ici{};
    ici.type = XR_TYPE_INSTANCE_CREATE_INFO;
    std::snprintf(ici.applicationInfo.applicationName, XR_MAX_APPLICATION_NAME_SIZE, "%s", "16ch IR Renderer OSC Bridge");
    ici.applicationInfo.applicationVersion = 1;
    std::snprintf(ici.applicationInfo.engineName, XR_MAX_ENGINE_NAME_SIZE, "%s", "IR16");
    ici.applicationInfo.engineVersion = 1;
    ici.applicationInfo.apiVersion = XR_CURRENT_API_VERSION;
    ici.enabledExtensionCount = static_cast<uint32_t>(enabledExts.size());
    ici.enabledExtensionNames = enabledExts.data();

    XrInstance instance = XR_NULL_HANDLE;
    XrResult r = xr.createInstance(&ici, &instance);
    if (XR_FAILED(r) || instance == XR_NULL_HANDLE) {
        std::cerr << "[错误] xrCreateInstance 失败 (XrResult=" << r << ")。\n";
        FreeLibrary(xr.runtimeDll);
        return 1;
    }

    loadXrFn(xr.getProc, instance, "xrDestroyInstance", xr.destroyInstance);
    loadXrFn(xr.getProc, instance, "xrGetInstanceProperties", xr.getInstanceProps);
    loadXrFn(xr.getProc, instance, "xrGetSystem", xr.getSystem);
    loadXrFn(xr.getProc, instance, "xrCreateSession", xr.createSession);
    loadXrFn(xr.getProc, instance, "xrDestroySession", xr.destroySession);
    loadXrFn(xr.getProc, instance, "xrPollEvent", xr.pollEvent);
    loadXrFn(xr.getProc, instance, "xrBeginSession", xr.beginSession);
    loadXrFn(xr.getProc, instance, "xrEndSession", xr.endSession);
    loadXrFn(xr.getProc, instance, "xrCreateReferenceSpace", xr.createRefSpace);
    loadXrFn(xr.getProc, instance, "xrDestroySpace", xr.destroySpace);
    loadXrFn(xr.getProc, instance, "xrLocateSpace", xr.locateSpace);
    loadXrFn(xr.getProc, instance, "xrEnumerateSwapchainFormats", xr.enumSwapchainFormats);
    loadXrFn(xr.getProc, instance, "xrCreateSwapchain", xr.createSwapchain);
    loadXrFn(xr.getProc, instance, "xrDestroySwapchain", xr.destroySwapchain);
    loadXrFn(xr.getProc, instance, "xrEnumerateSwapchainImages", xr.enumSwapchainImages);
    loadXrFn(xr.getProc, instance, "xrAcquireSwapchainImage", xr.acquireSwapchainImage);
    loadXrFn(xr.getProc, instance, "xrWaitSwapchainImage", xr.waitSwapchainImage);
    loadXrFn(xr.getProc, instance, "xrReleaseSwapchainImage", xr.releaseSwapchainImage);
    loadXrFn(xr.getProc, instance, "xrWaitFrame", xr.waitFrame);
    loadXrFn(xr.getProc, instance, "xrBeginFrame", xr.beginFrame);
    loadXrFn(xr.getProc, instance, "xrEndFrame", xr.endFrame);
    loadXrFn(xr.getProc, instance, "xrConvertWin32PerformanceCounterToTimeKHR", xr.qpcToTime);
    loadXrFn(xr.getProc, instance, "xrGetD3D11GraphicsRequirementsKHR", xr.getD3d11Reqs);

    XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
    if (xr.getInstanceProps && XR_SUCCEEDED(xr.getInstanceProps(instance, &ip))) {
        std::cout << "[OpenXR] 已初始化运行时: " << ip.runtimeName << " ("
                  << (useHeadless ? "Headless 无画面模式" : "D3D11 虚拟桌面影院模式") << ")\n";
    }

    XrSystemId systemId = XR_NULL_SYSTEM_ID;
    XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO, nullptr, XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY};
    bool loggedWaitingHmd = false;
    while (!g_stopRequested.load()) {
        r = xr.getSystem(instance, &sgi, &systemId);
        if (XR_SUCCEEDED(r) && systemId != XR_NULL_SYSTEM_ID) break;
        if (!loggedWaitingHmd) {
            std::cout << "[等待] 尚未检测到头显会话，请确保 Quest 3 已通过 Virtual Desktop 连接（XrResult=" << r
                      << "）...\n";
            loggedWaitingHmd = true;
        }
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    if (g_stopRequested.load()) {
        xr.destroyInstance(instance);
        FreeLibrary(xr.runtimeDll);
        return 0;
    }

    ID3D11Device* d3dDev = nullptr;
    ID3D11DeviceContext* d3dCtx = nullptr;
    LUID xrLuid{};
    XrGraphicsBindingD3D11KHR d3dBind{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR, nullptr, nullptr};

    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO, nullptr, 0, systemId};
    if (!useHeadless) {
        XrGraphicsRequirementsD3D11KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR};
        if (xr.getD3d11Reqs) {
            xr.getD3d11Reqs(instance, systemId, &req);
        }
        xrLuid = req.adapterLuid;
        if (!createMatchingD3D11Device(xrLuid, &d3dDev, &d3dCtx)) {
            std::cerr << "[错误] 创建 D3D11 设备失败。\n";
            xr.destroyInstance(instance);
            FreeLibrary(xr.runtimeDll);
            return 1;
        }
        d3dBind.device = d3dDev;
        sci.next = &d3dBind;
    }

    XrSession session = XR_NULL_HANDLE;
    r = xr.createSession(instance, &sci, &session);
    if (XR_FAILED(r) || session == XR_NULL_HANDLE) {
        std::cerr << "[错误] xrCreateSession 失败 (XrResult=" << r << ")。\n";
        safeRelease(d3dCtx);
        safeRelease(d3dDev);
        xr.destroyInstance(instance);
        FreeLibrary(xr.runtimeDll);
        return 1;
    }

    auto makeSpace = [&](XrReferenceSpaceType type) -> XrSpace {
        XrReferenceSpaceCreateInfo rsci{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        rsci.referenceSpaceType = type;
        rsci.poseInReferenceSpace.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
        rsci.poseInReferenceSpace.position = {0.0f, 0.0f, 0.0f};
        XrSpace sp = XR_NULL_HANDLE;
        xr.createRefSpace(session, &rsci, &sp);
        return sp;
    };

    XrSpace localSpace = makeSpace(XR_REFERENCE_SPACE_TYPE_LOCAL);
    XrSpace viewSpace = makeSpace(XR_REFERENCE_SPACE_TYPE_VIEW);
    if (localSpace == XR_NULL_HANDLE || viewSpace == XR_NULL_HANDLE) {
        std::cerr << "[错误] 创建 OpenXR 参考空间失败。\n";
        if (localSpace) xr.destroySpace(localSpace);
        if (viewSpace) xr.destroySpace(viewSpace);
        xr.destroySession(session);
        safeRelease(d3dCtx);
        safeRelease(d3dDev);
        xr.destroyInstance(instance);
        FreeLibrary(xr.runtimeDll);
        return 1;
    }

    std::vector<MonitorTarget> monitors;
    int activeMonitorIdx = 0;
    DesktopCapture capture;
    ScreenSwapchain screenSc;
    CursorOverlay cursorOverlay;

    auto bindMonitor = [&](int idx) -> bool {
        if (monitors.empty()) return false;
        activeMonitorIdx = ((idx % static_cast<int>(monitors.size())) + static_cast<int>(monitors.size())) %
                           static_cast<int>(monitors.size());
        const auto& mon = monitors[static_cast<size_t>(activeMonitorIdx)];
        if (!capture.init(d3dDev, d3dCtx, xrLuid, mon)) return false;
        if (!screenSc.create(xr, session, capture.width(), capture.height())) return false;
        std::wcout << L"[屏幕] 显示器 #" << activeMonitorIdx << L": " << mon.name
                   << L" (" << capture.width() << L"x" << capture.height() << L", "
                   << (capture.isUsingDxgi() ? L"DXGI 零拷贝" : L"GDI 兼容采集") << L")\n";
        return true;
    };

    if (!useHeadless) {
        monitors = enumerateMonitors();
        if (!bindMonitor(opt.monitorIndex)) {
            std::cerr << "[警告] 初始化虚拟桌面采集失败，将无法显示桌面画面。\n";
        } else {
            cursorOverlay.init(xr, session, d3dDev, d3dCtx);
        }
    }

    std::cout << "[OSC] 发送目标: udp://" << opt.targetIp << ":" << opt.port << " @ " << opt.hz
              << " Hz (/ypr ,fff)\n";
    if (useHeadless) {
        std::cout << "[提示] 按 Z/空格 归零；按 Y/P/R 反转轴向；按 Q 或 Ctrl+C 退出。\n";
    } else {
        std::cout << "[提示] 按 Z/空格 归零并重定位虚拟屏幕；M 切换显示器；+/- 缩放屏幕；Y/P/R 反转轴；Q 退出。\n";
    }

    bool sessionRunning = false;
    bool exitRequested = false;
    bool hasYawZero = false;
    bool hasScreenAnchor = false;
    double yawZeroRad = 0.0;
    XrPosef screenPose{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, -opt.screenDistM}};
    uint64_t packetCount = 0;
    auto lastPrint = std::chrono::steady_clock::now();
    const auto frameInterval = std::chrono::microseconds(1000000 / opt.hz);

    while (!g_stopRequested.load() && !exitRequested) {
        const auto loopStart = std::chrono::steady_clock::now();

        if (_kbhit()) {
            const int ch = _getch();
            if (ch == 'q' || ch == 'Q') {
                exitRequested = true;
                break;
            } else if (ch == 'z' || ch == 'Z' || ch == ' ') {
                hasYawZero = false;
                hasScreenAnchor = false;
                std::cout << "\n[归零] 已将当前朝向设为正前方零点（并同步重定位虚拟屏幕）。\n";
            } else if (ch == 'm' || ch == 'M') {
                if (!useHeadless && monitors.size() > 1) {
                    std::cout << "\n";
                    bindMonitor(activeMonitorIdx + 1);
                }
            } else if (ch == '+' || ch == '=') {
                opt.screenWidthM = std::min(8.0f, opt.screenWidthM + 0.2f);
                std::cout << "\n[屏幕] 宽度 -> " << opt.screenWidthM << " m\n";
            } else if (ch == '-' || ch == '_') {
                opt.screenWidthM = std::max(0.8f, opt.screenWidthM - 0.2f);
                std::cout << "\n[屏幕] 宽度 -> " << opt.screenWidthM << " m\n";
            } else if (ch == 'y' || ch == 'Y') {
                opt.invertYaw = !opt.invertYaw;
                std::cout << "\n[轴向] invert-yaw = " << (opt.invertYaw ? "ON" : "OFF") << "\n";
            } else if (ch == 'p' || ch == 'P') {
                opt.invertPitch = !opt.invertPitch;
                std::cout << "\n[轴向] invert-pitch = " << (opt.invertPitch ? "ON" : "OFF") << "\n";
            } else if (ch == 'r' || ch == 'R') {
                opt.invertRoll = !opt.invertRoll;
                std::cout << "\n[轴向] invert-roll = " << (opt.invertRoll ? "ON" : "OFF") << "\n";
            }
        }

        XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
        while (xr.pollEvent(instance, &ev) == XR_SUCCESS) {
            if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                const auto* ssc = reinterpret_cast<const XrEventDataSessionStateChanged*>(&ev);
                if (ssc->state == XR_SESSION_STATE_READY && !sessionRunning) {
                    XrSessionBeginInfo sbi{XR_TYPE_SESSION_BEGIN_INFO, nullptr, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO};
                    if (XR_SUCCEEDED(xr.beginSession(session, &sbi))) {
                        sessionRunning = true;
                        std::cout << "[OpenXR] 会话已就绪并开始采集姿态...\n";
                    }
                } else if (ssc->state == XR_SESSION_STATE_STOPPING && sessionRunning) {
                    xr.endSession(session);
                    sessionRunning = false;
                } else if (ssc->state == XR_SESSION_STATE_EXITING || ssc->state == XR_SESSION_STATE_LOSS_PENDING) {
                    exitRequested = true;
                }
            }
            ev = XrEventDataBuffer{XR_TYPE_EVENT_DATA_BUFFER};
        }

        if (sessionRunning) {
            XrTime sampleTime = 0;
            bool frameActive = false;
            bool shouldRender = true;
            if (xr.waitFrame && xr.beginFrame && xr.endFrame) {
                XrFrameWaitInfo fwi{XR_TYPE_FRAME_WAIT_INFO};
                XrFrameState fs{XR_TYPE_FRAME_STATE};
                if (XR_SUCCEEDED(xr.waitFrame(session, &fwi, &fs))) {
                    sampleTime = fs.predictedDisplayTime;
                    shouldRender = (fs.shouldRender == XR_TRUE);
                    XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
                    frameActive = XR_SUCCEEDED(xr.beginFrame(session, &fbi));
                }
            }
            if (sampleTime <= 0) {
                LARGE_INTEGER qpc{};
                QueryPerformanceCounter(&qpc);
                xr.qpcToTime(instance, &qpc, &sampleTime);
            }

            if (sampleTime > 0) {
                XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
                if (XR_SUCCEEDED(xr.locateSpace(viewSpace, localSpace, sampleTime, &loc)) &&
                    (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) != 0) {
                    const bool tracked =
                        (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT) != 0;
                    Quat q{loc.pose.orientation.x, loc.pose.orientation.y, loc.pose.orientation.z,
                           loc.pose.orientation.w};
                    q = normalizeQuat(q);

                    if (!hasYawZero && tracked) {
                        double fx = 0.0, fy = 0.0, fz = 0.0;
                        rotateVec(q, 0.0, 0.0, -1.0, fx, fy, fz);
                        yawZeroRad = std::atan2(fx, -fz);
                        hasYawZero = true;
                    }
                    if (!hasScreenAnchor && tracked) {
                        screenPose = computeScreenPose(loc.pose, opt.screenDistM);
                        hasScreenAnchor = true;
                    }

                    const Quat qRel = hasYawZero ? mulQuat(yawOnlyQuat(yawZeroRad), q) : q;
                    double yawDeg = 0.0, pitchDeg = 0.0, rollDeg = 0.0;
                    quatToYawPitchRollDeg(qRel, yawDeg, pitchDeg, rollDeg);

                    if (opt.invertYaw) yawDeg = -yawDeg;
                    if (opt.invertPitch) pitchDeg = -pitchDeg;
                    if (opt.invertRoll) rollDeg = -rollDeg;

                    const auto pkt = buildOscYprPacket(static_cast<float>(yawDeg), static_cast<float>(pitchDeg),
                                                       static_cast<float>(rollDeg));
                    ::sendto(net.udp, reinterpret_cast<const char*>(pkt.data()), static_cast<int>(pkt.size()), 0,
                             reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
                    ++packetCount;

                    const auto now = std::chrono::steady_clock::now();
                    if (now - lastPrint >= std::chrono::milliseconds(200)) {
                        std::printf("\r[YPR] %s Yaw=%+7.2f°  Pitch=%+7.2f°  Roll=%+7.2f°  (已发送 %llu 包)   ",
                                    tracked ? "[追踪中]" : "[待机]", yawDeg, pitchDeg, rollDeg,
                                    static_cast<unsigned long long>(packetCount));
                        std::fflush(stdout);
                        lastPrint = now;
                    }
                }
            }

            if (frameActive) {
                std::vector<const XrCompositionLayerBaseHeader*> layers;
                XrCompositionLayerQuad screenLayer{XR_TYPE_COMPOSITION_LAYER_QUAD};
                XrCompositionLayerQuad cursorLayer{XR_TYPE_COMPOSITION_LAYER_QUAD};

                if (!useHeadless && shouldRender && screenSc.swapchain != XR_NULL_HANDLE) {
                    capture.updateFrame();
                    uint32_t imgIdx = 0;
                    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
                    if (XR_SUCCEEDED(xr.acquireSwapchainImage(screenSc.swapchain, &ai, &imgIdx))) {
                        XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
                        if (XR_SUCCEEDED(xr.waitSwapchainImage(screenSc.swapchain, &wi)) &&
                            imgIdx < screenSc.images.size()) {
                            capture.copyToSwapchain(screenSc.images[imgIdx].texture);
                        }
                        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
                        xr.releaseSwapchainImage(screenSc.swapchain, &ri);

                        const float aspect =
                            static_cast<float>(capture.height()) / static_cast<float>(std::max(1, capture.width()));
                        const float screenH = opt.screenWidthM * aspect;
                        screenLayer.layerFlags = 0;
                        screenLayer.space = localSpace;
                        screenLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                        screenLayer.subImage.swapchain = screenSc.swapchain;
                        screenLayer.subImage.imageRect = {{0, 0}, {capture.width(), capture.height()}};
                        screenLayer.subImage.imageArrayIndex = 0;
                        screenLayer.pose = screenPose;
                        screenLayer.size = {opt.screenWidthM, screenH};
                        layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&screenLayer));

                        if (capture.isUsingDxgi() &&
                            cursorOverlay.updateAndBuildLayer(xr, capture.monitor(), localSpace, screenPose,
                                                              opt.screenWidthM, screenH, cursorLayer)) {
                            layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&cursorLayer));
                        }
                    }
                }

                XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO,
                                   nullptr,
                                   sampleTime,
                                   XR_ENVIRONMENT_BLEND_MODE_OPAQUE,
                                   static_cast<uint32_t>(layers.size()),
                                   layers.empty() ? nullptr : layers.data()};
                xr.endFrame(session, &fei);
            }
        }

        const auto elapsed = std::chrono::steady_clock::now() - loopStart;
        if (!sessionRunning && elapsed < frameInterval) {
            std::this_thread::sleep_for(frameInterval - elapsed);
        }
    }

    std::cout << "\n[退出] 正在关闭 OpenXR 会话...\n";
    cursorOverlay.destroyXr(xr);
    screenSc.destroy(xr);
    capture.shutdown();
    if (sessionRunning) xr.endSession(session);
    xr.destroySpace(localSpace);
    xr.destroySpace(viewSpace);
    xr.destroySession(session);
    safeRelease(d3dCtx);
    safeRelease(d3dDev);
    xr.destroyInstance(instance);
    FreeLibrary(xr.runtimeDll);
    return 0;
}
