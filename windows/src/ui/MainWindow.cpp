// MainWindow.cpp - Restrained, studio-grade Win32 + Direct2D/DirectWrite GUI for 16ch IR Renderer.
// Single-screen primary monitor workspace with top menu/routing bar, subtle signal telemetry badge,
// 9.1.6 spatial meter matrix with peak-hold ballistics, 3D head-tracking viewport, and unified
// dark secondary tool windows (Measurement, Offline Render, Solo Groups, Engine Settings, Log).

#include "MainWindow.h"
#include "WaveFileIo.h"

#include <commdlg.h>
#include <d2d1.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace ir16 {

namespace {

constexpr UINT WM_APP_STATE_CHANGED = WM_APP + 101;
constexpr UINT_PTR kUiRefreshTimerId = 1;
constexpr float kPi = 3.14159265358979323846f;

// ---------------------------------------------------------------------------
// High-Contrast Dolby Renderer Inspired Palette (True Black / White / Gray + Blue Accent)
// ---------------------------------------------------------------------------
constexpr uint32_t kColCanvas        = 0x0A0A0A;
constexpr uint32_t kColHeader        = 0x101010;
constexpr uint32_t kColPanel         = 0x151515;
constexpr uint32_t kColPanelSubtle   = 0x1B1B1B;
constexpr uint32_t kColWell          = 0x070707;
constexpr uint32_t kColControl       = 0x242424;
constexpr uint32_t kColControlHover  = 0x333333;
constexpr uint32_t kColBorderSubtle  = 0x262626;
constexpr uint32_t kColBorderControl = 0x3E3E3E;

constexpr uint32_t kColTextPrimary   = 0xFFFFFF;
constexpr uint32_t kColTextSecondary = 0xB8B8B8;
constexpr uint32_t kColTextMuted     = 0x737373;

constexpr uint32_t kColAccent        = 0x008CFF;  // Dolby bright blue accent (active tabs, primary buttons, focus)
constexpr uint32_t kColAccentIdle    = 0x006FD1;  // Crisp primary CTA idle fill
constexpr uint32_t kColGreen         = 0x1CC96B;  // safe meter / live audio indicator
constexpr uint32_t kColAmber         = 0xF5A623;  // Solo / Dim / caution meter
constexpr uint32_t kColRed           = 0xE53935;  // Mute / Clip / Stop

template <typename T>
struct ComPtr {
    T* ptr = nullptr;
    ComPtr() = default;
    ~ComPtr() { reset(); }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    ComPtr(ComPtr&& o) noexcept : ptr(o.ptr) { o.ptr = nullptr; }
    ComPtr& operator=(ComPtr&& o) noexcept {
        if (this != &o) {
            reset();
            ptr = o.ptr;
            o.ptr = nullptr;
        }
        return *this;
    }
    void reset(T* p = nullptr) {
        if (ptr) ptr->Release();
        ptr = p;
    }
    T** put() {
        reset();
        return &ptr;
    }
    T* operator->() const { return ptr; }
    explicit operator bool() const { return ptr != nullptr; }
};

void enableDarkTitleBar(HWND hwnd) {
    BOOL useDark = TRUE;
    constexpr DWORD DWMWA_USE_IMMERSIVE_DARK_MODE_ATTR = 20;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE_ATTR, &useDark, sizeof(useDark));
}

UINT dpiForWindow(HWND hwnd) {
    if (!hwnd) return 96;
    const UINT dpi = GetDpiForWindow(hwnd);
    return dpi > 0 ? dpi : 96;
}

float dpiScaleForWindow(HWND hwnd) {
    return static_cast<float>(dpiForWindow(hwnd)) / 96.0f;
}

float dpiScaleForTargetOrWindow(HWND hwnd, ID2D1RenderTarget* rt) {
    if (rt) {
        FLOAT dx = 0.0f, dy = 0.0f;
        rt->GetDpi(&dx, &dy);
        if (dx > 0.0f) return dx / 96.0f;
    }
    return dpiScaleForWindow(hwnd);
}

D2D1_POINT_2F clientLParamToDip(HWND hwnd, ID2D1RenderTarget* rt, LPARAM lParam) {
    const float scale = dpiScaleForTargetOrWindow(hwnd, rt);
    return {static_cast<float>(GET_X_LPARAM(lParam)) / scale,
            static_cast<float>(GET_Y_LPARAM(lParam)) / scale};
}

HFONT createScaledEditFont(UINT dpi) {
    const int pxHeight = -MulDiv(13, static_cast<int>(dpi > 0 ? dpi : 96), 96);
    return CreateFontW(pxHeight, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                       L"Microsoft YaHei UI");
}

void applyEditFontForDpi(HFONT& fontSlot, UINT dpi, const std::vector<HWND>& edits) {
    HFONT nextFont = createScaledEditFont(dpi);
    if (!nextFont) return;
    HFONT prevFont = fontSlot;
    fontSlot = nextFont;
    for (HWND edit : edits) {
        if (edit && IsWindow(edit)) {
            SendMessageW(edit, WM_SETFONT, reinterpret_cast<WPARAM>(fontSlot), TRUE);
        }
    }
    if (prevFont) {
        DeleteObject(prevFont);
    }
}

SIZE outerSizeForClientDip(float clientDipW, float clientDipH, DWORD style, DWORD exStyle, UINT dpi) {
    const float scale = static_cast<float>(dpi > 0 ? dpi : 96) / 96.0f;
    RECT rc{0, 0, static_cast<LONG>(std::lround(clientDipW * scale)),
            static_cast<LONG>(std::lround(clientDipH * scale))};
    if (!AdjustWindowRectExForDpi(&rc, style, FALSE, exStyle, dpi > 0 ? dpi : 96)) {
        AdjustWindowRectEx(&rc, style, FALSE, exStyle);
    }
    return {rc.right - rc.left, rc.bottom - rc.top};
}

RECT workAreaForWindow(HWND refHwnd) {
    HMONITOR mon = MonitorFromWindow(refHwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi)) {
        return mi.rcWork;
    }
    RECT rc{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    return rc;
}

RECT centeredWindowRectForPopup(HWND owner, float clientDipW, float clientDipH, DWORD style, DWORD exStyle) {
    const UINT dpi = dpiForWindow(owner);
    SIZE sz = outerSizeForClientDip(clientDipW, clientDipH, style, exStyle, dpi);
    const RECT work = workAreaForWindow(owner);
    const LONG workW = work.right - work.left;
    const LONG workH = work.bottom - work.top;
    if (sz.cx > workW) sz.cx = workW;
    if (sz.cy > workH) sz.cy = workH;

    RECT ownerRc{};
    LONG x = work.left + (workW - sz.cx) / 2;
    LONG y = work.top + (workH - sz.cy) / 2;
    if (owner && GetWindowRect(owner, &ownerRc)) {
        x = ownerRc.left + ((ownerRc.right - ownerRc.left) - sz.cx) / 2;
        y = ownerRc.top + ((ownerRc.bottom - ownerRc.top) - sz.cy) / 2;
    }
    x = std::clamp(x, work.left, std::max(work.left, work.right - sz.cx));
    y = std::clamp(y, work.top, std::max(work.top, work.bottom - sz.cy));
    return {x, y, x + sz.cx, y + sz.cy};
}

D2D1_COLOR_F rgba(uint32_t hex, float alpha = 1.0f) {
    const float r = static_cast<float>((hex >> 16) & 0xFF) / 255.0f;
    const float g = static_cast<float>((hex >> 8) & 0xFF) / 255.0f;
    const float b = static_cast<float>(hex & 0xFF) / 255.0f;
    return D2D1::ColorF(r, g, b, alpha);
}

std::string getWindowTextUtf8(HWND hwnd) {
    if (!hwnd) return "";
    const int len = GetWindowTextLengthW(hwnd);
    if (len <= 0) return "";
    std::wstring buf(static_cast<size_t>(len) + 1, L'\0');
    GetWindowTextW(hwnd, buf.data(), len + 1);
    buf.resize(static_cast<size_t>(len));
    return wideToUtf8(buf);
}

void setWindowTextUtf8IfDifferent(HWND hwnd, const std::string& utf8) {
    if (!hwnd) return;
    if (GetFocus() == hwnd) return;
    const std::string cur = getWindowTextUtf8(hwnd);
    if (cur == utf8) return;
    const std::wstring w = utf8ToWide(utf8);
    SetWindowTextW(hwnd, w.c_str());
}

std::string browseForFolder(HWND owner, const std::wstring& title) {
    ComPtr<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dialog.put()))) ||
        !dialog) {
        return "";
    }
    DWORD opts = 0;
    dialog->GetOptions(&opts);
    dialog->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dialog->SetTitle(title.c_str());
    if (SUCCEEDED(dialog->Show(owner))) {
        ComPtr<IShellItem> item;
        if (SUCCEEDED(dialog->GetResult(item.put())) && item) {
            PWSTR pszPath = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &pszPath)) && pszPath) {
                std::string result = wideToUtf8(pszPath);
                CoTaskMemFree(pszPath);
                return result;
            }
        }
    }
    return "";
}

std::string browseForWavFile(HWND owner) {
    std::wstring fileBuf(32768, L'\0');
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"WAV Audio (*.wav)\0*.wav\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = fileBuf.data();
    ofn.nMaxFile = static_cast<DWORD>(fileBuf.size());
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) {
        return wideToUtf8(fileBuf.c_str());
    }
    return "";
}

std::string formatDbText(float peak) {
    if (peak <= 0.00001f) return "-inf";
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%.1f", 20.0f * std::log10(peak));
    return buf;
}

float peakToDb(float peak) {
    return peak > 0.000001f ? (20.0f * std::log10(peak)) : -120.0f;
}

float dbToNorm(float db) {
    const float clamped = std::clamp(db, -60.0f, 3.0f);
    return (clamped + 60.0f) / 63.0f;
}

D2D1_COLOR_F meterColorForDb(float db) {
    if (db > -3.0f) return rgba(kColRed);
    if (db > -12.0f) return rgba(kColAmber);
    return rgba(kColGreen);
}

std::string compactDeviceLabel(const std::string& fullName, size_t maxChars = 20) {
    if (fullName.empty()) return "未选择";
    std::string out = fullName;
    const size_t paren = out.find(" (");
    if (paren != std::string::npos && paren >= 6) {
        out = out.substr(0, paren);
    }
    if (out.size() > maxChars) {
        out = out.substr(0, maxChars - 3) + "...";
    }
    return out;
}

// ---------------------------------------------------------------------------
// Meter Ballistics (smooth decay + 1.5s peak hold)
// ---------------------------------------------------------------------------
struct MeterChannelState {
    float displayPeak = 0.0f;
    float holdPeak = 0.0f;
    float holdTimerSec = 0.0f;
    float clipTimerSec = 0.0f;

    void update(float instantPeak, float dtSec) {
        const float safeInst = std::clamp(instantPeak, 0.0f, 4.0f);
        if (safeInst >= displayPeak) {
            displayPeak = safeInst;
        } else {
            // Smooth studio meter release (~18 dB/s)
            const float decayFactor = std::pow(0.125f, dtSec);
            displayPeak *= decayFactor;
            if (displayPeak < 0.0005f) displayPeak = 0.0f;
        }

        if (safeInst >= holdPeak) {
            holdPeak = safeInst;
            holdTimerSec = 1.4f;
        } else if (holdTimerSec > 0.0f) {
            holdTimerSec -= dtSec;
        } else {
            holdPeak *= std::pow(0.18f, dtSec);
            if (holdPeak < 0.0005f) holdPeak = 0.0f;
        }

        if (safeInst >= 0.99f) {
            clipTimerSec = 2.0f;
        } else if (clipTimerSec > 0.0f) {
            clipTimerSec = std::max(0.0f, clipTimerSec - dtSec);
        }
    }
};

// ---------------------------------------------------------------------------
// 3D Software Projection + Direct2D Renderer for HeadPoseAvatarView
// ---------------------------------------------------------------------------
struct Vec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 operator*(Vec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }

float dot3(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

Vec3 cross3(Vec3 a, Vec3 b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

Vec3 normalize3(Vec3 v) {
    const float len = std::sqrt(dot3(v, v));
    return len > 1e-6f ? (v * (1.0f / len)) : Vec3{0.0f, 0.0f, 1.0f};
}

Vec3 rotX(Vec3 v, float rad) {
    const float c = std::cos(rad);
    const float s = std::sin(rad);
    return {v.x, v.y * c - v.z * s, v.y * s + v.z * c};
}

Vec3 rotY(Vec3 v, float rad) {
    const float c = std::cos(rad);
    const float s = std::sin(rad);
    return {v.x * c + v.z * s, v.y, -v.x * s + v.z * c};
}

Vec3 rotZ(Vec3 v, float rad) {
    const float c = std::cos(rad);
    const float s = std::sin(rad);
    return {v.x * c - v.y * s, v.x * s + v.y * c, v.z};
}

Vec3 applyEulerXYZ(Vec3 v, float rx, float ry, float rz) {
    v = rotX(v, rx);
    v = rotY(v, ry);
    v = rotZ(v, rz);
    return v;
}

struct Tri3D {
    Vec3 a, b, c;
    D2D1_COLOR_F baseColor;
    bool unlit = false;
    bool doubleSided = false;
};

struct SpeakerVisualState {
    float peak = 0.0f;
    bool muted = false;
    bool soloed = false;
};

const char* kSpeakerNames[16] = {"L",  "R",  "C",   "LFE", "Ls",  "Rs",  "Lrs", "Rrs",
                                 "Lw", "Rw", "Ltf", "Rtf", "Ltm", "Rtm", "Ltr", "Rtr"};

D2D1_COLOR_F lerpColor(D2D1_COLOR_F a, D2D1_COLOR_F b, float t) {
    const float u = std::clamp(t, 0.0f, 1.0f);
    return D2D1::ColorF(a.r + (b.r - a.r) * u, a.g + (b.g - a.g) * u, a.b + (b.b - a.b) * u,
                        a.a + (b.a - a.a) * u);
}

class Head3DMesh {
public:
    Head3DMesh() { build(); }

    void render(ID2D1Factory* factory, ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush, IDWriteTextFormat* labelFmt,
                const D2D1_RECT_F& rect, double yawDeg, double pitchDeg, double rollDeg, bool active,
                float orbitYaw, float orbitPitch, const std::array<SpeakerVisualState, 16>& speakers) const {
        brush->SetColor(rgba(kColWell));
        rt->FillRectangle(rect, brush);

        // Aerospace YXZ pose: roll(+Z) -> pitch(-X lifts nose UP) -> yaw(+Y turns nose RIGHT toward R).
        const float pitchRad = static_cast<float>(-pitchDeg * kPi / 180.0);
        const float yawRad = static_cast<float>(yawDeg * kPi / 180.0);
        const float rollRad = static_cast<float>(rollDeg * kPi / 180.0);
        auto applyHeadPose = [&](Vec3 v) -> Vec3 {
            v = rotZ(v, rollRad);
            v = rotX(v, pitchRad);
            v = rotY(v, yawRad);
            return v;
        };

        const Vec3 headCenter{0.0f, 0.34f, 0.0f};
        const Vec3 target{0.0f, 0.44f, 0.08f};
        Vec3 camOffset = rotX({0.0f, 0.0f, -4.85f}, orbitPitch);
        camOffset = rotY(camOffset, orbitYaw);
        const Vec3 camPos = target + camOffset;
        const Vec3 camForward = normalize3(target - camPos);
        const Vec3 worldUp{0.0f, 1.0f, 0.0f};
        Vec3 camRight = cross3(worldUp, camForward);
        if (dot3(camRight, camRight) < 1e-5f) camRight = {1.0f, 0.0f, 0.0f};
        camRight = normalize3(camRight);
        const Vec3 camUp = normalize3(cross3(camForward, camRight));

        auto toCam = [&](Vec3 w) -> Vec3 {
            const Vec3 d = w - camPos;
            return {dot3(d, camRight), dot3(d, camUp), dot3(d, camForward)};
        };

        const float h = std::max(1.0f, rect.bottom - rect.top);
        const float w = std::max(1.0f, rect.right - rect.left);
        const float cx = rect.left + w * 0.5f;
        const float cy = rect.top + h * 0.52f;
        const float pixelsPerUnit = std::min(h, w * 0.92f) / 3.55f;

        auto perspScale = [&](float cz) -> float {
            return 4.85f / std::max(1.4f, cz);
        };
        auto project = [&](Vec3 c) -> D2D1_POINT_2F {
            const float p = perspScale(c.z);
            return {cx + c.x * pixelsPerUnit * p, cy - c.y * pixelsPerUnit * p};
        };

        rt->PushAxisAlignedClip(rect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

        // 1. Subtle Dolby Atmos studio wireframe room, floor grid, and listening horizon ring
        const float hx = 1.62f;
        const float yFloor = -0.32f;
        const float yEar = 0.34f;
        const float yCeil = 1.28f;
        const float zBack = -1.45f;
        const float zFront = 1.55f;

        // Faint floor plane fill
        {
            ComPtr<ID2D1PathGeometry> geo;
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(factory->CreatePathGeometry(geo.put())) && geo && SUCCEEDED(geo->Open(sink.put())) && sink) {
                sink->BeginFigure(project(toCam({-hx, yFloor, zBack})), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(project(toCam({hx, yFloor, zBack})));
                sink->AddLine(project(toCam({hx, yFloor, zFront})));
                sink->AddLine(project(toCam({-hx, yFloor, zFront})));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                brush->SetColor(rgba(0x141414, 0.90f));
                rt->FillGeometry(geo.ptr, brush);
            }
        }

        // Studio floor grid lines
        brush->SetColor(rgba(0x232323));
        for (int g = -2; g <= 2; ++g) {
            const float gx = hx * static_cast<float>(g) / 2.5f;
            rt->DrawLine(project(toCam({gx, yFloor, zBack})), project(toCam({gx, yFloor, zFront})), brush, 0.8f);
            const float gz = zBack + (zFront - zBack) * (static_cast<float>(g + 2) / 4.0f);
            rt->DrawLine(project(toCam({-hx, yFloor, gz})), project(toCam({hx, yFloor, gz})), brush, 0.8f);
        }

        // Outer room wireframe cage (ear-level + ceiling + corners)
        auto drawSeg = [&](Vec3 a, Vec3 b, D2D1_COLOR_F col, float width = 1.0f) {
            const Vec3 ca = toCam(a);
            const Vec3 cb = toCam(b);
            if (ca.z <= 0.3f || cb.z <= 0.3f) return;
            brush->SetColor(col);
            rt->DrawLine(project(ca), project(cb), brush, width);
        };

        const D2D1_COLOR_F cageCol = rgba(0x2C2C2C);
        const D2D1_COLOR_F frontWallCol = rgba(0x3D3D3D);
        // Floor rectangle
        drawSeg({-hx, yFloor, zBack}, {hx, yFloor, zBack}, cageCol);
        drawSeg({hx, yFloor, zBack}, {hx, yFloor, zFront}, cageCol);
        drawSeg({hx, yFloor, zFront}, {-hx, yFloor, zFront}, frontWallCol);
        drawSeg({-hx, yFloor, zFront}, {-hx, yFloor, zBack}, cageCol);
        // Ceiling rectangle
        drawSeg({-hx, yCeil, zBack}, {hx, yCeil, zBack}, cageCol);
        drawSeg({hx, yCeil, zBack}, {hx, yCeil, zFront}, cageCol);
        drawSeg({hx, yCeil, zFront}, {-hx, yCeil, zFront}, frontWallCol);
        drawSeg({-hx, yCeil, zFront}, {-hx, yCeil, zBack}, cageCol);
        // Corner pillars
        drawSeg({-hx, yFloor, zBack}, {-hx, yCeil, zBack}, cageCol);
        drawSeg({hx, yFloor, zBack}, {hx, yCeil, zBack}, cageCol);
        drawSeg({-hx, yFloor, zFront}, {-hx, yCeil, zFront}, frontWallCol);
        drawSeg({hx, yFloor, zFront}, {hx, yCeil, zFront}, frontWallCol);
        // Subtle front screen outline
        drawSeg({-1.10f, 0.04f, zFront}, {1.10f, 0.04f, zFront}, rgba(0x303030), 0.9f);
        drawSeg({-1.10f, 0.92f, zFront}, {1.10f, 0.92f, zFront}, rgba(0x303030), 0.9f);
        drawSeg({-1.10f, 0.04f, zFront}, {-1.10f, 0.92f, zFront}, rgba(0x303030), 0.9f);
        drawSeg({1.10f, 0.04f, zFront}, {1.10f, 0.92f, zFront}, rgba(0x303030), 0.9f);

        // Ear-level circular sweet-spot horizon ring + 0 deg front tick
        constexpr int kRingSegs = 36;
        const float ringR = 0.88f;
        for (int s = 0; s < kRingSegs; ++s) {
            const float a0 = 2.0f * kPi * static_cast<float>(s) / static_cast<float>(kRingSegs);
            const float a1 = 2.0f * kPi * static_cast<float>(s + 1) / static_cast<float>(kRingSegs);
            drawSeg({std::sin(a0) * ringR, yEar, std::cos(a0) * ringR},
                    {std::sin(a1) * ringR, yEar, std::cos(a1) * ringR}, rgba(0x282828), 0.9f);
        }
        drawSeg({0.0f, yEar, ringR * 0.88f}, {0.0f, yEar, zFront}, rgba(0x383838), 0.9f);

        // 2. Prepare 16 9.1.6 speakers with live meter intensity & depth
        struct SpeakerDraw {
            int index = 0;
            Vec3 worldPos{};
            Vec3 camPos{};
            float glow = 0.0f;
            bool muted = false;
            bool soloed = false;
            bool isHeight = false;
            D2D1_COLOR_F fillCol{};
            D2D1_COLOR_F edgeCol{};
            D2D1_COLOR_F glowCol{};
        };

        std::array<SpeakerDraw, 16> spkList{};
        for (int i = 0; i < 16; ++i) {
            spkList[i].index = i;
            spkList[i].worldPos = speakerWorldPositions_[static_cast<size_t>(i)];
            spkList[i].camPos = toCam(spkList[i].worldPos);
            spkList[i].isHeight = (i >= 10 && i <= 15);
            const SpeakerVisualState& vs = speakers[static_cast<size_t>(i)];
            spkList[i].muted = vs.muted;
            spkList[i].soloed = vs.soloed;

            const float db = peakToDb(vs.peak);
            const float norm = std::clamp((db + 54.0f) / 54.0f, 0.0f, 1.0f);
            const float glow = vs.muted ? 0.0f : std::pow(norm, 0.72f);
            spkList[i].glow = glow;

            if (vs.muted) {
                spkList[i].fillCol = rgba(0x101010);
                spkList[i].edgeCol = rgba(0x4E2222);
                spkList[i].glowCol = rgba(0x000000, 0.0f);
            } else if (glow > 0.02f) {
                D2D1_COLOR_F activeCore = rgba(kColAccent);
                if (db > -3.0f) {
                    activeCore = lerpColor(rgba(kColAmber), rgba(kColRed), std::clamp((db + 3.0f) / 3.0f, 0.0f, 1.0f));
                } else if (db > -12.0f) {
                    activeCore = lerpColor(rgba(0x00A8FF), rgba(kColGreen), std::clamp((db + 12.0f) / 9.0f, 0.0f, 1.0f));
                } else {
                    activeCore = lerpColor(rgba(0x005BB8), rgba(0x2EB8FF), std::clamp((db + 48.0f) / 36.0f, 0.0f, 1.0f));
                }
                spkList[i].fillCol = lerpColor(rgba(0x1B1B1B), activeCore, 0.35f + 0.65f * glow);
                spkList[i].edgeCol = vs.soloed ? rgba(kColAmber) : lerpColor(rgba(0x666666), rgba(0xFFFFFF), 0.35f + 0.55f * glow);
                spkList[i].glowCol = activeCore;
                spkList[i].glowCol.a = 0.14f + 0.34f * glow;
            } else {
                spkList[i].fillCol = rgba(0x161616);
                spkList[i].edgeCol = vs.soloed ? rgba(kColAmber) : rgba(0x424242);
                spkList[i].glowCol = rgba(0x000000, 0.0f);
            }

            // Height drop-anchor stem down to floor (classic Dolby height position cue)
            if (spkList[i].isHeight) {
                const D2D1_COLOR_F stemCol =
                    (glow > 0.05f && !vs.muted)
                        ? D2D1::ColorF(spkList[i].glowCol.r, spkList[i].glowCol.g, spkList[i].glowCol.b,
                                       0.18f + 0.25f * glow)
                        : rgba(0x262626);
                drawSeg(spkList[i].worldPos, {spkList[i].worldPos.x, yFloor, spkList[i].worldPos.z}, stemCol, 0.85f);
            }
        }

        // Depth sort speakers back-to-front relative to camera
        std::sort(spkList.begin(), spkList.end(),
                  [](const SpeakerDraw& a, const SpeakerDraw& b) { return a.camPos.z > b.camPos.z; });

        const float headDepth = toCam(headCenter).z;
        auto drawSpeakerItem = [&](const SpeakerDraw& sp) {
            if (sp.camPos.z <= 0.4f) return;
            const D2D1_POINT_2F p = project(sp.camPos);
            const float scaleP = perspScale(sp.camPos.z);
            const float boxHalf = (sp.index == 3 ? 6.2f : 5.4f) * std::clamp(scaleP, 0.72f, 1.35f);

            if (sp.glow > 0.03f && !sp.muted) {
                const float haloR = boxHalf * (1.7f + 0.9f * sp.glow);
                brush->SetColor(sp.glowCol);
                rt->FillEllipse(D2D1::Ellipse(p, haloR, haloR), brush);
            }

            const D2D1_RECT_F box = {p.x - boxHalf, p.y - boxHalf, p.x + boxHalf, p.y + boxHalf};
            brush->SetColor(sp.fillCol);
            rt->FillRectangle(box, brush);
            brush->SetColor(sp.edgeCol);
            rt->DrawRectangle(box, brush, sp.soloed ? 1.5f : 1.0f);

            if (labelFmt) {
                const D2D1_COLOR_F txtCol = sp.muted
                                                ? rgba(0x555555)
                                                : (sp.glow > 0.08f ? rgba(0xFFFFFF) : rgba(0x888888));
                brush->SetColor(txtCol);
                labelFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                labelFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                labelFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                const std::wstring wName = utf8ToWide(kSpeakerNames[sp.index]);
                const D2D1_RECT_F lblRc = {p.x - 22.0f, box.bottom + 1.0f, p.x + 22.0f, box.bottom + 13.0f};
                rt->DrawTextW(wName.c_str(), static_cast<UINT32>(wName.size()), labelFmt, lblRc, brush);
            }
        };

        // Render speakers farther than the listener head first
        for (const auto& sp : spkList) {
            if (sp.camPos.z > headDepth) drawSpeakerItem(sp);
        }

        // 3. Render listener head mesh + directional aim ray at sweet spot
        struct DrawTri {
            D2D1_POINT_2F p0, p1, p2;
            float depth;
            D2D1_COLOR_F color;
        };
        std::vector<DrawTri> drawList;
        drawList.reserve(headTris_.size());

        const Vec3 keyDir = normalize3({-1.6f, 2.4f, -1.8f});
        const Vec3 fillDir = normalize3({1.8f, 1.0f, 1.5f});

        for (const auto& t : headTris_) {
            const Vec3 wa = applyHeadPose(t.a) + headCenter;
            const Vec3 wb = applyHeadPose(t.b) + headCenter;
            const Vec3 wc = applyHeadPose(t.c) + headCenter;
            const Vec3 ca = toCam(wa);
            const Vec3 cb = toCam(wb);
            const Vec3 cc = toCam(wc);

            const Vec3 normalCam = cross3(cb - ca, cc - ca);
            if (!t.doubleSided && normalCam.z > 0.0f) {
                continue;
            }

            const Vec3 normalW = normalize3(cross3(wb - wa, wc - wa));
            float shade = 1.0f;
            if (!t.unlit) {
                const float k = std::max(0.0f, dot3(normalW, keyDir));
                const float f = std::max(0.0f, dot3(normalW, fillDir));
                // Subtle rim lift along camera view so dark-graphite silhouette reads clearly against black
                const float rim = std::pow(1.0f - std::clamp(-normalize3(normalCam).z, 0.0f, 1.0f), 2.0f);
                shade = std::min(1.12f, 0.36f + 0.56f * k + 0.18f * f + 0.16f * rim);
            }
            const float headTint = active ? 1.0f : 0.78f;
            D2D1_COLOR_F col{t.baseColor.r * shade * headTint, t.baseColor.g * shade * headTint,
                             t.baseColor.b * shade * headTint, t.baseColor.a};
            drawList.push_back({project(ca), project(cb), project(cc), (ca.z + cb.z + cc.z) / 3.0f, col});
        }

        std::sort(drawList.begin(), drawList.end(),
                  [](const DrawTri& x, const DrawTri& y) { return x.depth > y.depth; });

        for (const auto& dt : drawList) {
            ComPtr<ID2D1PathGeometry> geo;
            if (FAILED(factory->CreatePathGeometry(geo.put())) || !geo) continue;
            ComPtr<ID2D1GeometrySink> sink;
            if (FAILED(geo->Open(sink.put())) || !sink) continue;
            sink->BeginFigure(dt.p0, D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(dt.p1);
            sink->AddLine(dt.p2);
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            rt->FillGeometry(geo.ptr, brushWithColor(brush, dt.color));
        }

        // Forward gaze sightline beam from brow visor toward front center
        const D2D1_COLOR_F beamCol = active ? rgba(kColAccent, 0.88f) : rgba(0x6E6E6E, 0.52f);
        const Vec3 rayStart = applyHeadPose({0.0f, 0.055f, 0.225f}) + headCenter;
        const Vec3 rayEnd = applyHeadPose({0.0f, 0.055f, 1.24f}) + headCenter;
        drawSeg(rayStart, rayEnd, beamCol, active ? 1.5f : 1.0f);
        // Subtle horizon forward crosshair ticks at beam tip
        const Vec3 tipLeft = applyHeadPose({-0.06f, 0.055f, 1.15f}) + headCenter;
        const Vec3 tipRight = applyHeadPose({0.06f, 0.055f, 1.15f}) + headCenter;
        drawSeg(tipLeft, rayEnd, beamCol, 1.1f);
        drawSeg(tipRight, rayEnd, beamCol, 1.1f);
        const Vec3 rayEndCam = toCam(rayEnd);
        if (rayEndCam.z > 0.4f) {
            const D2D1_POINT_2F tipPt = project(rayEndCam);
            brush->SetColor(active ? rgba(kColAccent) : rgba(0x888888));
            rt->FillRectangle({tipPt.x - 2.0f, tipPt.y - 2.0f, tipPt.x + 2.0f, tipPt.y + 2.0f}, brush);
        }

        // Render speakers closer than the listener head on top
        for (const auto& sp : spkList) {
            if (sp.camPos.z <= headDepth) drawSpeakerItem(sp);
        }

        rt->PopAxisAlignedClip();
    }

private:
    static ID2D1SolidColorBrush* brushWithColor(ID2D1SolidColorBrush* brush, D2D1_COLOR_F c) {
        brush->SetColor(c);
        return brush;
    }

    void addQuad(std::vector<Tri3D>& out, Vec3 p0, Vec3 p1, Vec3 p2, Vec3 p3, D2D1_COLOR_F col, bool unlit = false,
                 bool doubleSided = false) {
        out.push_back({p0, p1, p2, col, unlit, doubleSided});
        out.push_back({p0, p2, p3, col, unlit, doubleSided});
    }

    void addEllipsoid(std::vector<Tri3D>& out, Vec3 center, Vec3 radii, D2D1_COLOR_F col, int stacks = 10,
                      int slices = 16) {
        auto pt = [&](int i, int j) -> Vec3 {
            const float phi = kPi * static_cast<float>(i) / static_cast<float>(stacks);
            const float theta = 2.0f * kPi * static_cast<float>(j) / static_cast<float>(slices);
            return {center.x + radii.x * std::sin(phi) * std::cos(theta), center.y + radii.y * std::cos(phi),
                    center.z + radii.z * std::sin(phi) * std::sin(theta)};
        };
        for (int i = 0; i < stacks; ++i) {
            for (int j = 0; j < slices; ++j) {
                const Vec3 p0 = pt(i, j);
                const Vec3 p1 = pt(i + 1, j);
                const Vec3 p2 = pt(i + 1, j + 1);
                const Vec3 p3 = pt(i, j + 1);
                if (i != 0) out.push_back({p0, p3, p2, col, false, false});
                if (i + 1 != stacks) out.push_back({p0, p2, p1, col, false, false});
            }
        }
    }

    void addBox(std::vector<Tri3D>& out, Vec3 center, Vec3 halfSize, D2D1_COLOR_F col) {
        const float x0 = center.x - halfSize.x, x1 = center.x + halfSize.x;
        const float y0 = center.y - halfSize.y, y1 = center.y + halfSize.y;
        const float z0 = center.z - halfSize.z, z1 = center.z + halfSize.z;
        addQuad(out, {x0, y0, z1}, {x1, y0, z1}, {x1, y1, z1}, {x0, y1, z1}, col);
        addQuad(out, {x1, y0, z0}, {x0, y0, z0}, {x0, y1, z0}, {x1, y1, z0}, col);
        addQuad(out, {x0, y0, z0}, {x0, y0, z1}, {x0, y1, z1}, {x0, y1, z0}, col);
        addQuad(out, {x1, y0, z1}, {x1, y0, z0}, {x1, y1, z0}, {x1, y1, z1}, col);
        addQuad(out, {x0, y1, z1}, {x1, y1, z1}, {x1, y1, z0}, {x0, y1, z0}, col);
        addQuad(out, {x0, y0, z0}, {x1, y0, z0}, {x1, y0, z1}, {x0, y0, z1}, col);
    }

    void addCylinder(std::vector<Tri3D>& out, Vec3 center, float radius, float height, D2D1_COLOR_F col,
                     int slices = 14) {
        const float y0 = center.y - height * 0.5f;
        const float y1 = center.y + height * 0.5f;
        for (int i = 0; i < slices; ++i) {
            const float a0 = 2.0f * kPi * static_cast<float>(i) / static_cast<float>(slices);
            const float a1 = 2.0f * kPi * static_cast<float>(i + 1) / static_cast<float>(slices);
            const Vec3 b0{center.x + radius * std::cos(a0), y0, center.z + radius * std::sin(a0)};
            const Vec3 b1{center.x + radius * std::cos(a1), y0, center.z + radius * std::sin(a1)};
            const Vec3 t0{b0.x, y1, b0.z};
            const Vec3 t1{b1.x, y1, b1.z};
            addQuad(out, b0, t0, t1, b1, col);
        }
    }

    void addSculptedHead(std::vector<Tri3D>& out, Vec3 center, D2D1_COLOR_F col, int stacks = 18, int slices = 26) {
        auto pt = [&](int i, int j) -> Vec3 {
            const float phi = kPi * static_cast<float>(i) / static_cast<float>(stacks);
            const float theta = 2.0f * kPi * static_cast<float>(j) / static_cast<float>(slices);
            const float nx = std::sin(phi) * std::cos(theta);
            const float ny = std::cos(phi);
            const float nz = std::sin(phi) * std::sin(theta);

            float rx = 0.172f;
            float ry = 0.222f;
            float rz = 0.204f;
            // Smooth binaural mannequin proportions: jaw taper + cranial fullness at back
            if (ny < 0.0f) {
                const float t = -ny;
                rx *= (1.0f - 0.34f * t * t);
                rz *= (nz < 0.0f) ? (1.0f - 0.26f * t) : (1.0f - 0.14f * t * t);
            } else if (nz < -0.1f) {
                rz *= (1.0f + 0.06f * std::sin(phi));
            }
            // Subtle facial mask flattening in front (+Z) so front orientation reads cleanly
            float zOff = 0.0f;
            if (nz > 0.45f && ny > -0.35f && ny < 0.50f) {
                zOff = -0.012f * (nz - 0.45f);
            }
            return {center.x + rx * nx, center.y + ry * ny, center.z + rz * nz + zOff};
        };
        for (int i = 0; i < stacks; ++i) {
            for (int j = 0; j < slices; ++j) {
                const Vec3 p0 = pt(i, j);
                const Vec3 p1 = pt(i + 1, j);
                const Vec3 p2 = pt(i + 1, j + 1);
                const Vec3 p3 = pt(i, j + 1);
                if (i != 0) out.push_back({p0, p3, p2, col, false, false});
                if (i + 1 != stacks) out.push_back({p0, p2, p1, col, false, false});
            }
        }
    }

    void addHeadbandArc(std::vector<Tri3D>& out, Vec3 center, float archRx, float archRy, float halfThick,
                        float halfDepth, D2D1_COLOR_F col, int segs = 20) {
        const float aStart = -0.47f * kPi;
        const float aEnd = 0.47f * kPi;
        struct Ring {
            Vec3 ob, of, ib, inf;
        };
        std::vector<Ring> rings;
        rings.reserve(segs + 1);
        for (int s = 0; s <= segs; ++s) {
            const float a = aStart + (aEnd - aStart) * static_cast<float>(s) / static_cast<float>(segs);
            const Vec3 c{center.x + archRx * std::sin(a), center.y + archRy * std::cos(a), center.z};
            const Vec3 tang = normalize3({archRx * std::cos(a), -archRy * std::sin(a), 0.0f});
            const Vec3 rOut{-tang.y, tang.x, 0.0f};
            const Vec3 cOut = c + rOut * halfThick;
            const Vec3 cIn = c - rOut * halfThick;
            rings.push_back({
                {cOut.x, cOut.y, cOut.z - halfDepth},
                {cOut.x, cOut.y, cOut.z + halfDepth},
                {cIn.x, cIn.y, cIn.z - halfDepth},
                {cIn.x, cIn.y, cIn.z + halfDepth},
            });
        }
        for (int s = 0; s < segs; ++s) {
            const auto& r0 = rings[s];
            const auto& r1 = rings[s + 1];
            addQuad(out, r0.ob, r0.of, r1.of, r1.ob, col);   // outer
            addQuad(out, r0.inf, r0.ib, r1.ib, r1.inf, col); // inner
            addQuad(out, r0.inf, r1.inf, r1.of, r0.of, col); // front (+Z)
            addQuad(out, r0.ob, r1.ob, r1.ib, r0.ib, col);   // back (-Z)
        }
    }

    void addBrowVisor(std::vector<Tri3D>& out, Vec3 center, float rx, float rz, float halfH, float maxAngleRad,
                      D2D1_COLOR_F col, int segs = 14) {
        struct Col {
            Vec3 bot, top, backBot, backTop;
        };
        std::vector<Col> cols;
        cols.reserve(segs + 1);
        for (int s = 0; s <= segs; ++s) {
            const float u = static_cast<float>(s) / static_cast<float>(segs);
            const float b = -maxAngleRad + 2.0f * maxAngleRad * u;
            // Taper visor height slightly at temples for a sharp angular goggle profile
            const float taper = 1.0f - 0.30f * std::pow(2.0f * u - 1.0f, 2.0f);
            const float hh = halfH * taper;
            const float xF = center.x + rx * std::sin(b);
            const float zF = center.z + rz * std::cos(b);
            const float xB = center.x + (rx - 0.022f) * std::sin(b);
            const float zB = center.z + (rz - 0.022f) * std::cos(b);
            cols.push_back({{xF, center.y - hh, zF}, {xF, center.y + hh, zF}, {xB, center.y - hh, zB},
                            {xB, center.y + hh, zB}});
        }
        for (int s = 0; s < segs; ++s) {
            const auto& c0 = cols[s];
            const auto& c1 = cols[s + 1];
            addQuad(out, c0.bot, c1.bot, c1.top, c0.top, col, true);         // front glowing brow
            addQuad(out, c0.top, c1.top, c1.backTop, c0.backTop, col, true); // top bevel
            addQuad(out, c0.backBot, c1.backBot, c1.bot, c0.bot, col, true); // bottom bevel
        }
        // Left & right end caps
        addQuad(out, cols.front().backBot, cols.front().bot, cols.front().top, cols.front().backTop, col, true);
        addQuad(out, cols.back().bot, cols.back().backBot, cols.back().backTop, cols.back().top, col, true);
    }

    void build() {
        const float yEar = 0.34f;
        const float yCeil = 1.28f;
        speakerWorldPositions_ = {{
            {-0.88f, yEar, 1.50f},   // 0 L (-30)
            {0.88f, yEar, 1.50f},    // 1 R (+30)
            {0.00f, yEar, 1.50f},    // 2 C (0)
            {-0.42f, -0.18f, 1.46f}, // 3 LFE
            {-1.58f, yEar, -0.46f},  // 4 Ls (-110)
            {1.58f, yEar, -0.46f},   // 5 Rs (+110)
            {-0.84f, yEar, -1.40f},  // 6 Lrs (-150)
            {0.84f, yEar, -1.40f},   // 7 Rrs (+150)
            {-1.58f, yEar, 0.86f},   // 8 Lw (-60)
            {1.58f, yEar, 0.86f},    // 9 Rw (+60)
            {-1.08f, yCeil, 0.96f},  // 10 Ltf (-45, +45)
            {1.08f, yCeil, 0.96f},   // 11 Rtf (+45, +45)
            {-1.08f, yCeil, 0.04f},  // 12 Ltm (-90, +45)
            {1.08f, yCeil, 0.04f},   // 13 Rtm (+90, +45)
            {-1.08f, yCeil, -0.92f}, // 14 Ltr (-135, +45)
            {1.08f, yCeil, -0.92f},  // 15 Rtr (+135, +45)
        }};

        // Sculpted binaural mannequin listener rig centered at local origin (0, 0, 0), facing +Z
        const D2D1_COLOR_F headGraphite = D2D1::ColorF(0.46f, 0.48f, 0.51f, 1.0f);
        const D2D1_COLOR_F bustSlate = D2D1::ColorF(0.24f, 0.25f, 0.27f, 1.0f);
        const D2D1_COLOR_F cupDark = D2D1::ColorF(0.18f, 0.19f, 0.21f, 1.0f);
        const D2D1_COLOR_F bandSteel = D2D1::ColorF(0.32f, 0.34f, 0.36f, 1.0f);
        const D2D1_COLOR_F accentBlue = D2D1::ColorF(0.02f, 0.55f, 1.00f, 1.0f);

        // 1. Contoured anatomical binaural head + neck + subtle shoulder plinth
        addSculptedHead(headTris_, {0.0f, 0.06f, 0.0f}, headGraphite, 18, 26);
        addCylinder(headTris_, {0.0f, -0.18f, -0.02f}, 0.072f, 0.18f, bustSlate, 16);
        addEllipsoid(headTris_, {0.0f, -0.29f, -0.02f}, {0.22f, 0.068f, 0.135f}, bustSlate, 10, 18);

        // 2. Subtle sculpted nose-bridge wedge (no cartoon cone)
        addBox(headTris_, {0.0f, 0.005f, 0.185f}, {0.016f, 0.032f, 0.022f}, headGraphite);

        // 3. Sleek glowing front spatial-tracking brow visor (+Z forward indicator)
        addBrowVisor(headTris_, {0.0f, 0.062f, 0.025f}, 0.170f, 0.188f, 0.021f, 0.68f, accentBlue, 14);

        // 4. Studio over-ear headphones (arch + cushioned earcups + bright-blue outer badges)
        addHeadbandArc(headTris_, {0.0f, 0.06f, -0.01f}, 0.200f, 0.238f, 0.012f, 0.022f, bandSteel, 20);
        addEllipsoid(headTris_, {-0.185f, 0.03f, -0.005f}, {0.036f, 0.082f, 0.068f}, cupDark, 10, 14);
        addEllipsoid(headTris_, {0.185f, 0.03f, -0.005f}, {0.036f, 0.082f, 0.068f}, cupDark, 10, 14);
        addEllipsoid(headTris_, {-0.214f, 0.03f, -0.005f}, {0.010f, 0.044f, 0.038f}, accentBlue, 8, 12);
        addEllipsoid(headTris_, {0.214f, 0.03f, -0.005f}, {0.010f, 0.044f, 0.038f}, accentBlue, 8, 12);
    }

    std::array<Vec3, 16> speakerWorldPositions_{};
    std::vector<Tri3D> headTris_;
};

// ---------------------------------------------------------------------------
// Immediate-mode UI helpers
// ---------------------------------------------------------------------------
struct ClickTarget {
    D2D1_RECT_F rect{};
    std::function<void()> onClick;
};

bool pointInRect(float x, float y, const D2D1_RECT_F& r) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

enum EditId {
    // Main window seamless edits
    EDIT_HT_OSC_PORT = 1001,
    EDIT_HT_YAW,
    EDIT_HT_PITCH,
    EDIT_HT_ROLL,

    // Measurement window edits
    EDIT_MEAS_NAME = 2001,
    EDIT_MEAS_SR,
    EDIT_MEAS_CH,
    EDIT_MEAS_SWEEP,
    EDIT_MEAS_LEAD,
    EDIT_MEAS_TAIL,
    EDIT_MEAS_FSTART,
    EDIT_MEAS_FEND,
    EDIT_MEAS_IRLEN,
    EDIT_MEAS_PREPEAK,
    EDIT_MEAS_SWEEPDB,

    // Engine & global settings edits
    EDIT_SET_LIBDIR = 3001,
    EDIT_SET_BLOCK,
    EDIT_SET_TRIM,
    EDIT_SET_PREFILL,
    EDIT_SET_SWEEPDB,
    EDIT_SET_IRLEN,
    EDIT_SET_PREPEAK,

    // Offline render edits
    EDIT_OFF_SOURCE = 4001,
    EDIT_OFF_OUT,
};

struct D2DResources {
    ComPtr<ID2D1Factory> factory;
    ComPtr<IDWriteFactory> dwrite;
    ComPtr<IDWriteTextFormat> fontBrand;
    ComPtr<IDWriteTextFormat> fontHeading;
    ComPtr<IDWriteTextFormat> fontBody;
    ComPtr<IDWriteTextFormat> fontSmall;
    ComPtr<IDWriteTextFormat> fontMicro;
    ComPtr<IDWriteTextFormat> fontMono;
    ComPtr<IDWriteTextFormat> fontMonoCenter;
    ComPtr<IDWriteTextFormat> fontCenterSmall;
};

bool initD2DResources(D2DResources& res) {
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, res.factory.put())) || !res.factory) {
        return false;
    }
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(res.dwrite.put()))) ||
        !res.dwrite) {
        return false;
    }
    auto makeFont = [&](const wchar_t* family, float size, DWRITE_FONT_WEIGHT weight, IDWriteTextFormat** out,
                        DWRITE_PARAGRAPH_ALIGNMENT vAlign = DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                        DWRITE_TEXT_ALIGNMENT hAlign = DWRITE_TEXT_ALIGNMENT_LEADING) {
        res.dwrite->CreateTextFormat(family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                     size, L"zh-cn", out);
        if (*out) {
            (*out)->SetParagraphAlignment(vAlign);
            (*out)->SetTextAlignment(hAlign);
        }
    };
    makeFont(L"Microsoft YaHei UI", 14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, res.fontBrand.put());
    makeFont(L"Microsoft YaHei UI", 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, res.fontHeading.put());
    makeFont(L"Microsoft YaHei UI", 12.0f, DWRITE_FONT_WEIGHT_NORMAL, res.fontBody.put());
    makeFont(L"Microsoft YaHei UI", 11.0f, DWRITE_FONT_WEIGHT_NORMAL, res.fontSmall.put());
    makeFont(L"Microsoft YaHei UI", 9.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, res.fontMicro.put());
    makeFont(L"Consolas", 11.0f, DWRITE_FONT_WEIGHT_NORMAL, res.fontMono.put());
    makeFont(L"Consolas", 11.0f, DWRITE_FONT_WEIGHT_NORMAL, res.fontMonoCenter.put(),
             DWRITE_PARAGRAPH_ALIGNMENT_CENTER, DWRITE_TEXT_ALIGNMENT_CENTER);
    makeFont(L"Microsoft YaHei UI", 10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, res.fontCenterSmall.put(),
             DWRITE_PARAGRAPH_ALIGNMENT_CENTER, DWRITE_TEXT_ALIGNMENT_CENTER);
    return true;
}

void drawText(ID2D1RenderTarget* rt, IDWriteTextFormat* fmt, ID2D1SolidColorBrush* brush, const std::string& utf8,
              const D2D1_RECT_F& rect, D2D1_COLOR_F color,
              DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING,
              DWRITE_WORD_WRAPPING wrap = DWRITE_WORD_WRAPPING_NO_WRAP,
              DWRITE_PARAGRAPH_ALIGNMENT vAlign = DWRITE_PARAGRAPH_ALIGNMENT_CENTER) {
    if (!fmt || !brush) return;
    const std::wstring w = utf8ToWide(utf8);
    fmt->SetTextAlignment(align);
    fmt->SetWordWrapping(wrap);
    fmt->SetParagraphAlignment(vAlign);
    brush->SetColor(color);
    rt->DrawTextW(w.c_str(), static_cast<UINT32>(w.size()), fmt, rect, brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void drawButton(ID2D1RenderTarget* rt, IDWriteTextFormat* fmt, ID2D1SolidColorBrush* brush, const D2D1_RECT_F& r,
                const std::string& label, bool enabled, bool active, D2D1_COLOR_F activeFill,
                std::vector<ClickTarget>& clicks, std::function<void()> onClick, D2D1_POINT_2F hoverPt,
                float radius = 1.0f, D2D1_COLOR_F customIdleBg = rgba(kColControl)) {
    const bool hovered = enabled && pointInRect(hoverPt.x, hoverPt.y, r);
    const bool isBlueIdle = enabled && !active && (customIdleBg.b > customIdleBg.r + 0.25f);
    D2D1_COLOR_F bg = customIdleBg;
    D2D1_COLOR_F border = isBlueIdle ? rgba(0x3DA6FF) : rgba(kColBorderControl, enabled ? 0.95f : 0.45f);
    D2D1_COLOR_F textCol = enabled ? rgba(kColTextPrimary) : rgba(kColTextMuted);

    if (active) {
        bg = activeFill;
        border = activeFill;
        const float lum = 0.299f * activeFill.r + 0.587f * activeFill.g + 0.114f * activeFill.b;
        textCol = (lum > 0.62f) ? rgba(0x0A0A0A) : rgba(0xFFFFFF);
    } else if (hovered) {
        bg = isBlueIdle ? rgba(kColAccent) : rgba(kColControlHover);
        border = isBlueIdle ? rgba(0x66B8FF) : rgba(0x707070);
    } else if (!enabled) {
        bg = rgba(kColPanelSubtle);
    }

    brush->SetColor(bg);
    if (radius <= 0.5f) {
        rt->FillRectangle(r, brush);
        brush->SetColor(border);
        rt->DrawRectangle(r, brush, 1.0f);
    } else {
        rt->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), brush);
        brush->SetColor(border);
        rt->DrawRoundedRectangle(D2D1::RoundedRect(r, radius, radius), brush, 1.0f);
    }
    drawText(rt, fmt, brush, label, r, textCol, DWRITE_TEXT_ALIGNMENT_CENTER);
    if (enabled && onClick) {
        clicks.push_back({r, std::move(onClick)});
    }
}

void drawMenuItemButton(ID2D1RenderTarget* rt, IDWriteTextFormat* fmt, ID2D1SolidColorBrush* brush,
                        const D2D1_RECT_F& r, const std::string& label, std::vector<ClickTarget>& clicks,
                        std::function<void()> onClick, D2D1_POINT_2F hoverPt) {
    const bool hovered = pointInRect(hoverPt.x, hoverPt.y, r);
    if (hovered) {
        brush->SetColor(rgba(kColControl));
        rt->FillRectangle(r, brush);
        brush->SetColor(rgba(kColBorderControl));
        rt->DrawRectangle(r, brush, 1.0f);
    }
    drawText(rt, fmt, brush, label, r, hovered ? rgba(kColTextPrimary) : rgba(kColTextSecondary),
             DWRITE_TEXT_ALIGNMENT_CENTER);
    clicks.push_back({r, std::move(onClick)});
}

void drawDropdownButton(ID2D1RenderTarget* rt, IDWriteTextFormat* fmt, ID2D1SolidColorBrush* brush,
                        const D2D1_RECT_F& r, const std::string& text, bool enabled,
                        std::vector<ClickTarget>& clicks, std::function<void()> onClick, D2D1_POINT_2F hoverPt) {
    const bool hovered = enabled && pointInRect(hoverPt.x, hoverPt.y, r);
    brush->SetColor(enabled ? (hovered ? rgba(0x141414) : rgba(kColWell)) : rgba(kColPanelSubtle));
    rt->FillRectangle(r, brush);
    brush->SetColor(hovered ? rgba(0x707070) : rgba(kColBorderControl, enabled ? 0.95f : 0.45f));
    rt->DrawRectangle(r, brush, 1.0f);

    const D2D1_RECT_F textRect = {r.left + 8.0f, r.top, r.right - 22.0f, r.bottom};
    drawText(rt, fmt, brush, text.empty() ? "(无)" : text, textRect,
             enabled ? rgba(kColTextPrimary) : rgba(kColTextMuted));

    const D2D1_RECT_F arrowRect = {r.right - 20.0f, r.top, r.right - 4.0f, r.bottom};
    drawText(rt, fmt, brush, "▾", arrowRect, enabled ? rgba(kColTextSecondary) : rgba(kColTextMuted),
             DWRITE_TEXT_ALIGNMENT_CENTER);
    if (enabled && onClick) {
        clicks.push_back({r, std::move(onClick)});
    }
}

void drawToggleSwitch(ID2D1RenderTarget* rt, IDWriteTextFormat* fmt, ID2D1SolidColorBrush* brush, const D2D1_RECT_F& r,
                      const std::string& label, bool on, D2D1_COLOR_F onColor, std::vector<ClickTarget>& clicks,
                      std::function<void()> onClick) {
    // Pro-audio rectangular console rocker switch instead of a bubbly SaaS pill toggle
    const float trackW = 28.0f;
    const float trackH = 14.0f;
    const float ty = r.top + ((r.bottom - r.top) - trackH) * 0.5f;
    const D2D1_RECT_F track = {r.left, ty, r.left + trackW, ty + trackH};
    brush->SetColor(on ? D2D1::ColorF(onColor.r * 0.35f, onColor.g * 0.35f, onColor.b * 0.35f, 1.0f) : rgba(kColWell));
    rt->FillRectangle(track, brush);
    brush->SetColor(on ? onColor : rgba(kColBorderControl));
    rt->DrawRectangle(track, brush, 1.0f);

    const float knobW = 11.0f;
    const float kx = on ? (track.right - knobW - 2.0f) : (track.left + 2.0f);
    const D2D1_RECT_F knob = {kx, ty + 2.0f, kx + knobW, ty + trackH - 2.0f};
    brush->SetColor(on ? onColor : rgba(0x5A5A5A));
    rt->FillRectangle(knob, brush);

    if (!label.empty()) {
        drawText(rt, fmt, brush, label, {track.right + 7.0f, r.top, r.right, r.bottom}, rgba(kColTextPrimary));
    }
    if (onClick) {
        clicks.push_back({r, std::move(onClick)});
    }
}

void drawCheckbox(ID2D1RenderTarget* rt, IDWriteTextFormat* fmt, ID2D1SolidColorBrush* brush, const D2D1_RECT_F& r,
                  const std::string& label, bool checked, std::vector<ClickTarget>& clicks,
                  std::function<void()> onClick) {
    const float boxSize = 13.0f;
    const float by = r.top + ((r.bottom - r.top) - boxSize) * 0.5f;
    const D2D1_RECT_F box = {r.left, by, r.left + boxSize, by + boxSize};
    brush->SetColor(checked ? rgba(kColAccent) : rgba(kColWell));
    rt->FillRectangle(box, brush);
    brush->SetColor(checked ? rgba(kColAccent) : rgba(kColBorderControl));
    rt->DrawRectangle(box, brush, 1.0f);
    if (checked) {
        drawText(rt, fmt, brush, "✓", box, rgba(0xFFFFFF), DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    if (!label.empty()) {
        drawText(rt, fmt, brush, label, {box.right + 6.0f, r.top, r.right, r.bottom}, rgba(kColTextPrimary));
    }
    if (onClick) {
        clicks.push_back({r, std::move(onClick)});
    }
}

// Draws a crisp studio-grade vertical peak meter with smooth ballistics and peak-hold line.
void drawPrecisionMeter(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush, const D2D1_RECT_F& r,
                        const MeterChannelState& m, bool drawScaleTicks = false) {
    brush->SetColor(rgba(kColWell));
    rt->FillRectangle(r, brush);

    const float h = std::max(1.0f, r.bottom - r.top);
    const float db = peakToDb(m.displayPeak);
    const float norm = dbToNorm(db);

    if (m.displayPeak > 0.0001f && norm > 0.0f) {
        const float fillTop = r.bottom - h * norm;
        const D2D1_RECT_F fill = {r.left + 1.0f, std::max(r.top + 1.0f, fillTop), r.right - 1.0f, r.bottom - 1.0f};
        if (fill.bottom > fill.top) {
            brush->SetColor(meterColorForDb(db));
            rt->FillRectangle(fill, brush);
        }
    }

    // Subtle -12 dB and -3 dB threshold hairlines
    if (drawScaleTicks) {
        for (float tickDb : {-3.0f, -12.0f, -24.0f, -48.0f}) {
            const float ty = r.bottom - h * dbToNorm(tickDb);
            brush->SetColor(rgba(kColBorderControl, 0.55f));
            rt->DrawLine({r.left + 1.0f, ty}, {r.right - 1.0f, ty}, brush, 0.75f);
        }
    }

    // Peak-hold hairline
    if (m.holdPeak > 0.001f) {
        const float holdDb = peakToDb(m.holdPeak);
        const float hy = std::clamp(r.bottom - h * dbToNorm(holdDb), r.top + 1.5f, r.bottom - 1.5f);
        brush->SetColor(holdDb > -3.0f ? rgba(kColRed) : rgba(0xFFFFFF, 0.90f));
        rt->DrawLine({r.left + 1.0f, hy}, {r.right - 1.0f, hy}, brush, 1.5f);
    }

    // Top clip indicator dot
    if (m.clipTimerSec > 0.0f) {
        brush->SetColor(rgba(kColRed));
        rt->FillRectangle({r.left + 1.0f, r.top + 1.0f, r.right - 1.0f, r.top + 3.5f}, brush);
    }

    brush->SetColor(rgba(kColBorderSubtle));
    rt->DrawRectangle(r, brush, 1.0f);
}

void drawSeamlessEditWell(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush, HWND edit, float l, float t, float w,
                          float h) {
    const bool focused = (edit && GetFocus() == edit);
    const D2D1_RECT_F r = {l, t, l + w, t + h};
    brush->SetColor(rgba(kColWell));
    rt->FillRectangle(r, brush);
    brush->SetColor(focused ? rgba(kColAccent) : rgba(kColBorderControl));
    rt->DrawRectangle(r, brush, focused ? 1.25f : 1.0f);
}

void showSelectionMenu(HWND owner, ID2D1RenderTarget* rt, float dipX, float dipY,
                       const std::vector<std::string>& items, int selectedIdx, std::function<void(int)> onSelect) {
    if (items.empty()) return;
    HMENU menu = CreatePopupMenu();
    for (int i = 0; i < static_cast<int>(items.size()); ++i) {
        UINT flags = MF_STRING | (i == selectedIdx ? MF_CHECKED : 0);
        const std::wstring w = utf8ToWide(items[static_cast<size_t>(i)]);
        AppendMenuW(menu, flags, static_cast<UINT_PTR>(i + 1), w.c_str());
    }
    const float scale = dpiScaleForTargetOrWindow(owner, rt);
    POINT pt{static_cast<LONG>(std::lround(dipX * scale)), static_cast<LONG>(std::lround(dipY * scale))};
    ClientToScreen(owner, &pt);
    const UINT cmd =
        TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, pt.x, pt.y, 0, owner, nullptr);
    DestroyMenu(menu);
    if (cmd > 0) {
        onSelect(static_cast<int>(cmd) - 1);
    }
}

HWND createSeamlessEdit(HWND parent, int id, HFONT font, DWORD extraStyle = 0) {
    HWND h = CreateWindowExW(0, L"EDIT", L"",
                             WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_CLIPSIBLINGS | ES_AUTOHSCROLL | extraStyle,
                             0, 0, 100, 18, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                             GetModuleHandleW(nullptr), nullptr);
    if (h && font) {
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    }
    return h;
}

void positionEditInsideWell(HWND edit, float scale, float wellL, float wellT, float wellW, float wellH, bool visible) {
    if (!edit) return;
    if (!visible) {
        if (IsWindowVisible(edit)) {
            ShowWindow(edit, SW_HIDE);
        }
        return;
    }
    // Inset slightly inside D2D well so native edit text aligns cleanly inside the rounded border.
    const float insetX = 6.0f;
    const float insetY = std::max(2.0f, (wellH - 16.0f) * 0.5f);
    const int px = static_cast<int>(std::lround((wellL + insetX) * scale));
    const int py = static_cast<int>(std::lround((wellT + insetY) * scale));
    const int pw = std::max(8, static_cast<int>(std::lround((wellW - insetX * 2.0f) * scale)));
    const int ph = std::max(12, static_cast<int>(std::lround((wellH - insetY * 2.0f) * scale)));

    HWND parent = GetParent(edit);
    RECT cur{};
    bool samePos = false;
    if (parent && GetWindowRect(edit, &cur)) {
        MapWindowPoints(nullptr, parent, reinterpret_cast<POINT*>(&cur), 2);
        samePos = (cur.left == px && cur.top == py && (cur.right - cur.left) == pw && (cur.bottom - cur.top) == ph);
    }
    if (!samePos) {
        MoveWindow(edit, px, py, pw, ph, TRUE);
    }
    if (!IsWindowVisible(edit)) {
        ShowWindow(edit, SW_SHOW);
    }
}

bool isHeightChannel(int idx) {
    return idx >= 10 && idx <= 15;
}

// Offscreen 32bpp DIB + ID2D1DCRenderTarget presented via BitBlt inside BeginPaint/EndPaint.
// When combined with WS_CLIPCHILDREN on parent HWNDs, child EDIT controls never get overdrawn
// and stay 100% flicker-free during 30Hz meter/3D repaints and mouse hover.
struct WindowSurface {
    ComPtr<ID2D1DCRenderTarget> rt;
    ComPtr<ID2D1SolidColorBrush> brush;
    HDC memDC = nullptr;
    HBITMAP memBmp = nullptr;
    HBITMAP oldBmp = nullptr;
    int bmpW = 0;
    int bmpH = 0;
    int curPxW = 0;
    int curPxH = 0;

    ~WindowSurface() { resetAll(); }

    void resetTarget() {
        brush.reset();
        rt.reset();
    }

    void resetAll() {
        resetTarget();
        if (memDC) {
            if (oldBmp) {
                SelectObject(memDC, oldBmp);
                oldBmp = nullptr;
            }
            if (memBmp) {
                DeleteObject(memBmp);
                memBmp = nullptr;
            }
            DeleteDC(memDC);
            memDC = nullptr;
        }
        bmpW = 0;
        bmpH = 0;
    }

    bool beginFrame(HWND hwnd, ID2D1Factory* factory, const PAINTSTRUCT& ps, float& outScale, float& outDipW,
                    float& outDipH) {
        if (!hwnd || !factory || !ps.hdc) return false;
        RECT rc{};
        if (!GetClientRect(hwnd, &rc)) return false;
        const int pxW = std::max<int>(1, rc.right - rc.left);
        const int pxH = std::max<int>(1, rc.bottom - rc.top);

        if (!memDC || !memBmp || bmpW != pxW || bmpH != pxH) {
            if (memDC && oldBmp) {
                SelectObject(memDC, oldBmp);
                oldBmp = nullptr;
            }
            if (memBmp) {
                DeleteObject(memBmp);
                memBmp = nullptr;
            }
            if (!memDC) {
                memDC = CreateCompatibleDC(ps.hdc);
                if (!memDC) return false;
            }
            BITMAPINFO bmi{};
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = pxW;
            bmi.bmiHeader.biHeight = -pxH;
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;
            void* bits = nullptr;
            memBmp = CreateDIBSection(memDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
            if (!memBmp) return false;
            oldBmp = static_cast<HBITMAP>(SelectObject(memDC, memBmp));
            bmpW = pxW;
            bmpH = pxH;
        }

        const UINT dpi = dpiForWindow(hwnd);
        const float fDpi = static_cast<float>(dpi);
        if (!rt) {
            const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), fDpi, fDpi);
            if (FAILED(factory->CreateDCRenderTarget(&props, rt.put())) || !rt) {
                return false;
            }
            if (FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), brush.put())) || !brush) {
                resetTarget();
                return false;
            }
        } else {
            FLOAT curDx = 0.0f, curDy = 0.0f;
            rt->GetDpi(&curDx, &curDy);
            if (std::abs(curDx - fDpi) > 0.1f || std::abs(curDy - fDpi) > 0.1f) {
                rt->SetDpi(fDpi, fDpi);
            }
        }

        RECT bindRc{0, 0, pxW, pxH};
        if (FAILED(rt->BindDC(memDC, &bindRc))) {
            resetTarget();
            return false;
        }

        outScale = fDpi / 96.0f;
        outDipW = static_cast<float>(pxW) / outScale;
        outDipH = static_cast<float>(pxH) / outScale;
        curPxW = pxW;
        curPxH = pxH;
        rt->BeginDraw();
        return true;
    }

    void endFrame(const PAINTSTRUCT& ps) {
        if (!rt) return;
        const HRESULT hr = rt->EndDraw();
        if (hr == D2DERR_RECREATE_TARGET) {
            resetTarget();
            return;
        }
        if (SUCCEEDED(hr) && ps.hdc && memDC) {
            BitBlt(ps.hdc, 0, 0, curPxW, curPxH, memDC, 0, 0, SRCCOPY);
        }
    }
};

}  // namespace

// ---------------------------------------------------------------------------
// MainWindow::Impl
// ---------------------------------------------------------------------------
struct MainWindow::Impl {
    std::shared_ptr<AppController> controller;
    HINSTANCE hInstance = nullptr;
    D2DResources d2d;
    Head3DMesh headMesh;

    HFONT mainEditFont = nullptr;
    HFONT measEditFont = nullptr;
    HFONT settingsEditFont = nullptr;
    HFONT offlineEditFont = nullptr;
    HBRUSH editBgBrush = nullptr;

    // Main window
    static constexpr float kTitleBarDipH = 32.0f;
    HWND hwndMain = nullptr;
    WindowSurface surfMain;
    std::vector<ClickTarget> mainClicks;
    D2D1_POINT_2F hoverPtMain{-1000.0f, -1000.0f};
    bool trackingMouseMain = false;
    bool showHeadTrackingDebug = false;
    float titleMenuLeftDip = 148.0f;
    float titleMenuRightDip = 392.0f;

    // Smooth meter ballistics state
    std::array<MeterChannelState, 16> inputMeters{};
    std::array<MeterChannelState, 2> outputMeters{};
    DWORD lastTickMs = 0;

    // Main window native seamless edits
    HWND editOSCPort = nullptr;
    HWND editYaw = nullptr;
    HWND editPitch = nullptr;
    HWND editRoll = nullptr;
    bool suppressingEditEvents = false;

    // 3D viewport orbit state (default: Dolby behind-and-above 3/4 studio room angle)
    D2D1_RECT_F headViewportRect{};
    bool draggingHead = false;
    POINT lastDragPt{};
    float orbitYaw = 0.28f;
    float orbitPitch = 0.48f;

    // Secondary Window: Measurement
    HWND hwndMeas = nullptr;
    WindowSurface surfMeas;
    std::vector<ClickTarget> measClicks;
    D2D1_POINT_2F hoverPtMeas{-1000.0f, -1000.0f};
    HWND editMeasName = nullptr;
    HWND editMeasSR = nullptr;
    HWND editMeasCh = nullptr;
    HWND editMeasSweep = nullptr;
    HWND editMeasLead = nullptr;
    HWND editMeasTail = nullptr;
    HWND editMeasFStart = nullptr;
    HWND editMeasFEnd = nullptr;
    HWND editMeasIRLen = nullptr;
    HWND editMeasPrePeak = nullptr;
    HWND editMeasSweepDB = nullptr;

    // Secondary Window: Solo Group
    HWND hwndSolo = nullptr;
    WindowSurface surfSolo;
    std::vector<ClickTarget> soloClicks;
    D2D1_POINT_2F hoverPtSolo{-1000.0f, -1000.0f};

    // Secondary Window: Engine & Global Settings
    HWND hwndSettings = nullptr;
    WindowSurface surfSettings;
    std::vector<ClickTarget> settingsClicks;
    D2D1_POINT_2F hoverPtSettings{-1000.0f, -1000.0f};
    HWND editSetLibDir = nullptr;
    HWND editSetBlock = nullptr;
    HWND editSetTrim = nullptr;
    HWND editSetPrefill = nullptr;
    HWND editSetSweepDB = nullptr;
    HWND editSetIRLen = nullptr;
    HWND editSetPrePeak = nullptr;

    // Secondary Window: Offline Render
    HWND hwndOffline = nullptr;
    WindowSurface surfOffline;
    std::vector<ClickTarget> offlineClicks;
    D2D1_POINT_2F hoverPtOffline{-1000.0f, -1000.0f};
    HWND editOffSource = nullptr;
    HWND editOffOut = nullptr;

    // Secondary Window: Log Viewer
    HWND hwndLog = nullptr;
    WindowSurface surfLog;
    std::vector<ClickTarget> logClicks;
    D2D1_POINT_2F hoverPtLog{-1000.0f, -1000.0f};

    explicit Impl(std::shared_ptr<AppController> ctrl) : controller(std::move(ctrl)) {
        lastTickMs = GetTickCount();
    }

    ~Impl() {
        if (mainEditFont) DeleteObject(mainEditFont);
        if (measEditFont) DeleteObject(measEditFont);
        if (settingsEditFont) DeleteObject(settingsEditFont);
        if (offlineEditFont) DeleteObject(offlineEditFont);
        if (editBgBrush) DeleteObject(editBgBrush);
    }

    void handleDpiChanged(HWND hwnd, WPARAM wParam, LPARAM lParam, ID2D1RenderTarget* rt, HFONT* fontSlot,
                          const std::vector<HWND>& edits) {
        const UINT newDpi = HIWORD(wParam) > 0 ? HIWORD(wParam) : dpiForWindow(hwnd);
        if (fontSlot) {
            applyEditFontForDpi(*fontSlot, newDpi, edits);
        }
        if (rt) {
            rt->SetDpi(static_cast<float>(newDpi), static_cast<float>(newDpi));
        }
        if (lParam != 0) {
            const RECT* suggested = reinterpret_cast<const RECT*>(lParam);
            SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                         suggested->right - suggested->left, suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
    }

    void syncDpiBeforeHitTest(HWND hwnd, ID2D1RenderTarget* rt) {
        if (!rt) return;
        FLOAT dx = 0.0f, dy = 0.0f;
        rt->GetDpi(&dx, &dy);
        if (std::abs(dx - static_cast<float>(dpiForWindow(hwnd))) > 0.5f) {
            RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        }
    }

    std::vector<HWND> mainEdits() const { return {editOSCPort, editYaw, editPitch, editRoll}; }

    void invalidateAll() {
        if (hwndMain) InvalidateRect(hwndMain, nullptr, FALSE);
        if (hwndMeas && IsWindowVisible(hwndMeas)) InvalidateRect(hwndMeas, nullptr, FALSE);
        if (hwndSolo && IsWindowVisible(hwndSolo)) InvalidateRect(hwndSolo, nullptr, FALSE);
        if (hwndSettings && IsWindowVisible(hwndSettings)) InvalidateRect(hwndSettings, nullptr, FALSE);
        if (hwndOffline && IsWindowVisible(hwndOffline)) InvalidateRect(hwndOffline, nullptr, FALSE);
        if (hwndLog && IsWindowVisible(hwndLog)) InvalidateRect(hwndLog, nullptr, FALSE);
    }

    void updateMeterBallistics(const AppStateSnapshot& st) {
        const DWORD nowMs = GetTickCount();
        const float dtSec = std::clamp(static_cast<float>(nowMs - lastTickMs) / 1000.0f, 0.005f, 0.25f);
        lastTickMs = nowMs;

        for (size_t i = 0; i < 16; ++i) {
            const float peak = (st.realtimeIsRunning && i < st.realtimeDiagnostics.inputChannelPeaks.size())
                                   ? st.realtimeDiagnostics.inputChannelPeaks[i]
                                   : 0.0f;
            inputMeters[i].update(peak, dtSec);
        }
        for (size_t i = 0; i < 2; ++i) {
            const float peak = (st.realtimeIsRunning && i < st.realtimeDiagnostics.outputChannelPeaks.size())
                                   ? st.realtimeDiagnostics.outputChannelPeaks[i]
                                   : 0.0f;
            outputMeters[i].update(peak, dtSec);
        }
    }

    bool anyMeterDecaying() const {
        for (const auto& m : inputMeters) {
            if (m.displayPeak > 0.0005f || m.holdPeak > 0.0005f || m.clipTimerSec > 0.0f) return true;
        }
        for (const auto& m : outputMeters) {
            if (m.displayPeak > 0.0005f || m.holdPeak > 0.0005f || m.clipTimerSec > 0.0f) return true;
        }
        return false;
    }

    void syncMainEditsFromState(const AppStateSnapshot& st) {
        suppressingEditEvents = true;
        setWindowTextUtf8IfDifferent(editOSCPort, st.headTrackingOSCPort);
        setWindowTextUtf8IfDifferent(editYaw, st.headTrackingYaw);
        setWindowTextUtf8IfDifferent(editPitch, st.headTrackingPitch);
        setWindowTextUtf8IfDifferent(editRoll, st.headTrackingRoll);
        suppressingEditEvents = false;
    }

    void syncMeasEditsFromState(const AppStateSnapshot& st) {
        suppressingEditEvents = true;
        setWindowTextUtf8IfDifferent(editMeasName, st.newMeasurementSessionName);
        setWindowTextUtf8IfDifferent(editMeasSR, st.sampleRate);
        setWindowTextUtf8IfDifferent(editMeasCh, st.channels);
        setWindowTextUtf8IfDifferent(editMeasSweep, st.sweepSeconds);
        setWindowTextUtf8IfDifferent(editMeasLead, st.leadSilenceSeconds);
        setWindowTextUtf8IfDifferent(editMeasTail, st.tailSilenceSeconds);
        setWindowTextUtf8IfDifferent(editMeasFStart, st.startFrequency);
        setWindowTextUtf8IfDifferent(editMeasFEnd, st.endFrequency);
        setWindowTextUtf8IfDifferent(editMeasIRLen, st.irLength);
        setWindowTextUtf8IfDifferent(editMeasPrePeak, st.prePeakSamples);
        setWindowTextUtf8IfDifferent(editMeasSweepDB, st.sweepLevelDB);
        suppressingEditEvents = false;
    }

    void syncSettingsEditsFromState(const AppStateSnapshot& st) {
        suppressingEditEvents = true;
        setWindowTextUtf8IfDifferent(editSetLibDir, st.sessionLibraryDirectory);
        setWindowTextUtf8IfDifferent(editSetBlock, st.realtimeBlockSize);
        setWindowTextUtf8IfDifferent(editSetTrim, st.realtimeOutputTrimDB);
        setWindowTextUtf8IfDifferent(editSetPrefill, st.realtimePrefillBlocks);
        setWindowTextUtf8IfDifferent(editSetSweepDB, st.sweepLevelDB);
        setWindowTextUtf8IfDifferent(editSetIRLen, st.irLength);
        setWindowTextUtf8IfDifferent(editSetPrePeak, st.prePeakSamples);
        suppressingEditEvents = false;
    }

    void syncOfflineEditsFromState(const AppStateSnapshot& st) {
        suppressingEditEvents = true;
        setWindowTextUtf8IfDifferent(editOffSource, st.sourceFilePath);
        setWindowTextUtf8IfDifferent(editOffOut, st.renderedFilePath);
        suppressingEditEvents = false;
    }

    // -----------------------------------------------------------------------
    // Popup menus launched from the Top Header Bar
    // -----------------------------------------------------------------------
    void showDevicesMenu(float dipX, float dipY) {
        const AppStateSnapshot st = controller->snapshot();
        HMENU menu = CreatePopupMenu();
        HMENU inSub = CreatePopupMenu();
        HMENU outSub = CreatePopupMenu();

        constexpr UINT kCmdBaseInput = 1000;
        constexpr UINT kCmdBaseOutput = 2000;
        constexpr UINT kCmdRefreshDev = 3001;
        constexpr UINT kCmdOpenEngine = 3002;

        if (st.inputDevices.empty()) {
            AppendMenuW(inSub, MF_STRING | MF_GRAYED, 0, L"(无可用输入设备)");
        } else {
            for (size_t i = 0; i < st.inputDevices.size() && i < 900; ++i) {
                UINT flags = MF_STRING | (st.inputDevices[i].uid == st.realtimeInputUID ? MF_CHECKED : 0);
                AppendMenuW(inSub, flags, kCmdBaseInput + static_cast<UINT>(i),
                            utf8ToWide(st.inputDevices[i].displayName()).c_str());
            }
        }

        if (st.outputDevices.empty()) {
            AppendMenuW(outSub, MF_STRING | MF_GRAYED, 0, L"(无可用输出设备)");
        } else {
            for (size_t i = 0; i < st.outputDevices.size() && i < 900; ++i) {
                UINT flags = MF_STRING | (st.outputDevices[i].uid == st.realtimeOutputUID ? MF_CHECKED : 0);
                AppendMenuW(outSub, flags, kCmdBaseOutput + static_cast<UINT>(i),
                            utf8ToWide(st.outputDevices[i].displayName()).c_str());
            }
        }

        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(inSub), L"输入驱动");
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(outSub), L"输出驱动");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kCmdRefreshDev, L"刷新音频设备列表");
        AppendMenuW(menu, MF_STRING, kCmdOpenEngine, L"音频引擎与高级设置...");

        const float scale = dpiScaleForTargetOrWindow(hwndMain, surfMain.rt.ptr);
        POINT pt{static_cast<LONG>(std::lround(dipX * scale)), static_cast<LONG>(std::lround(dipY * scale))};
        ClientToScreen(hwndMain, &pt);
        const UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, pt.x, pt.y, 0,
                                        hwndMain, nullptr);
        DestroyMenu(menu);

        if (cmd >= kCmdBaseInput && cmd < kCmdBaseOutput) {
            const size_t idx = static_cast<size_t>(cmd - kCmdBaseInput);
            if (idx < st.inputDevices.size()) controller->setRealtimeInputUID(st.inputDevices[idx].uid);
        } else if (cmd >= kCmdBaseOutput && cmd < kCmdRefreshDev) {
            const size_t idx = static_cast<size_t>(cmd - kCmdBaseOutput);
            if (idx < st.outputDevices.size()) controller->setRealtimeOutputUID(st.outputDevices[idx].uid);
        } else if (cmd == kCmdRefreshDev) {
            controller->loadDevices();
        } else if (cmd == kCmdOpenEngine) {
            openGlobalSettingsWindow();
        }
    }

    void showSessionMenu(float dipX, float dipY) {
        HMENU menu = CreatePopupMenu();
        constexpr UINT kCmdChooseDir = 4001;
        constexpr UINT kCmdRefreshSess = 4002;
        constexpr UINT kCmdOpenMeas = 4003;

        AppendMenuW(menu, MF_STRING, kCmdChooseDir, L"更改 IR 库目录...");
        AppendMenuW(menu, MF_STRING, kCmdRefreshSess, L"刷新 IR 会话列表");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kCmdOpenMeas, L"IR 测量与提取...");

        const float scale = dpiScaleForTargetOrWindow(hwndMain, surfMain.rt.ptr);
        POINT pt{static_cast<LONG>(std::lround(dipX * scale)), static_cast<LONG>(std::lround(dipY * scale))};
        ClientToScreen(hwndMain, &pt);
        const UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, pt.x, pt.y, 0,
                                        hwndMain, nullptr);
        DestroyMenu(menu);

        if (cmd == kCmdChooseDir) {
            const std::string dir = browseForFolder(hwndMain, L"选择 IR 会话库目录");
            if (!dir.empty()) controller->setSessionLibraryDirectory(dir);
        } else if (cmd == kCmdRefreshSess) {
            controller->refreshSessions();
        } else if (cmd == kCmdOpenMeas) {
            openMeasurementWindow();
        }
    }

    void showToolsMenu(float dipX, float dipY) {
        HMENU menu = CreatePopupMenu();
        constexpr UINT kCmdOffline = 5001;
        constexpr UINT kCmdSolo = 5002;
        constexpr UINT kCmdSettings = 5003;
        constexpr UINT kCmdLog = 5004;

        AppendMenuW(menu, MF_STRING, kCmdOffline, L"离线双耳渲染...");
        AppendMenuW(menu, MF_STRING, kCmdSolo, L"Solo Group 分配...");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kCmdSettings, L"引擎与全局设置...");
        AppendMenuW(menu, MF_STRING, kCmdLog, L"运行日志...");

        const float scale = dpiScaleForTargetOrWindow(hwndMain, surfMain.rt.ptr);
        POINT pt{static_cast<LONG>(std::lround(dipX * scale)), static_cast<LONG>(std::lround(dipY * scale))};
        ClientToScreen(hwndMain, &pt);
        const UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, pt.x, pt.y, 0,
                                        hwndMain, nullptr);
        DestroyMenu(menu);

        if (cmd == kCmdOffline) openOfflineRenderWindow();
        else if (cmd == kCmdSolo) openSoloGroupWindow();
        else if (cmd == kCmdSettings) openGlobalSettingsWindow();
        else if (cmd == kCmdLog) openLogWindow();
    }

    // -----------------------------------------------------------------------
    // Secondary Tool Windows
    // -----------------------------------------------------------------------
    void openPopupHelper(HWND& targetHwnd, const wchar_t* cls, const wchar_t* title, float dipW, float dipH) {
        if (targetHwnd && IsWindow(targetHwnd)) {
            ShowWindow(targetHwnd, SW_SHOWNORMAL);
            SetForegroundWindow(targetHwnd);
            return;
        }
        const DWORD style = (WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX) | WS_CLIPCHILDREN | WS_CLIPSIBLINGS;
        const RECT rc = centeredWindowRectForPopup(hwndMain, dipW, dipH, style, 0);
        targetHwnd = CreateWindowExW(0, cls, title, style, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
                                     hwndMain, nullptr, hInstance, this);
        enableDarkTitleBar(targetHwnd);
        ShowWindow(targetHwnd, SW_SHOWNORMAL);
        UpdateWindow(targetHwnd);
    }

    void openMeasurementWindow() { openPopupHelper(hwndMeas, L"IR16_MeasWindow", L"IR 测量", 748.0f, 360.0f); }
    void openSoloGroupWindow() { openPopupHelper(hwndSolo, L"IR16_SoloWindow", L"Solo Group 配置", 440.0f, 456.0f); }
    void openGlobalSettingsWindow() {
        openPopupHelper(hwndSettings, L"IR16_SettingsWindow", L"引擎与全局设置", 520.0f, 326.0f);
    }
    void openOfflineRenderWindow() {
        openPopupHelper(hwndOffline, L"IR16_OfflineWindow", L"离线双耳渲染", 640.0f, 224.0f);
    }
    void openLogWindow() { openPopupHelper(hwndLog, L"IR16_LogWindow", L"运行日志", 640.0f, 340.0f); }

    // -----------------------------------------------------------------------
    // Paint Main Window (Single-Screen Lightweight Pro-Audio Monitor)
    // -----------------------------------------------------------------------
    void paintMain(const PAINTSTRUCT& ps) {
        float scale = 1.0f, winW = 0.0f, winH = 0.0f;
        if (!surfMain.beginFrame(hwndMain, d2d.factory.ptr, ps, scale, winW, winH)) return;
        auto& rtMain = surfMain.rt;
        auto& brushMain = surfMain.brush;

        const AppStateSnapshot st = controller->snapshot();
        syncMainEditsFromState(st);
        updateMeterBallistics(st);

        rtMain->Clear(rgba(kColCanvas));
        mainClicks.clear();

        // -------------------------------------------------------------------
        // 1. Custom Dark Window Title Bar (App Title + Menus + Window Controls)
        // -------------------------------------------------------------------
        const float titleH = kTitleBarDipH;
        brushMain->SetColor(rgba(kColHeader));
        rtMain->FillRectangle({0.0f, 0.0f, winW, titleH}, brushMain.ptr);
        brushMain->SetColor(rgba(kColBorderSubtle));
        rtMain->DrawLine({0.0f, titleH}, {winW, titleH}, brushMain.ptr, 1.0f);

        // Minimalist geometric DAW badge icon + native-style window caption text
        {
            const float ix0 = 10.0f;
            const float iy0 = 9.0f;
            brushMain->SetColor(rgba(kColAccent));
            rtMain->FillRectangle({ix0, iy0 + 5.0f, ix0 + 3.0f, iy0 + 13.0f}, brushMain.ptr);
            rtMain->FillRectangle({ix0 + 4.5f, iy0 + 1.0f, ix0 + 7.5f, iy0 + 13.0f}, brushMain.ptr);
            brushMain->SetColor(rgba(kColTextSecondary));
            rtMain->FillRectangle({ix0 + 9.0f, iy0 + 3.5f, ix0 + 12.0f, iy0 + 13.0f}, brushMain.ptr);
        }
        drawText(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, "16ch IR Renderer",
                 {27.0f, 0.0f, 138.0f, titleH}, rgba(kColTextSecondary));

        brushMain->SetColor(rgba(kColBorderSubtle));
        rtMain->DrawLine({142.0f, 7.0f}, {142.0f, titleH - 7.0f}, brushMain.ptr, 1.0f);

        float mx = 148.0f;
        titleMenuLeftDip = mx;
        const float menuW = 76.0f;
        drawMenuItemButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {mx, 3.0f, mx + menuW, titleH - 3.0f},
                           "设备与路由", mainClicks, [this, mx, titleH]() { showDevicesMenu(mx, titleH); },
                           hoverPtMain);
        mx += menuW + 2.0f;
        drawMenuItemButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {mx, 3.0f, mx + menuW, titleH - 3.0f},
                           "会话与测量", mainClicks, [this, mx, titleH]() { showSessionMenu(mx, titleH); },
                           hoverPtMain);
        mx += menuW + 2.0f;
        drawMenuItemButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {mx, 3.0f, mx + menuW, titleH - 3.0f},
                           "工具与设置", mainClicks, [this, mx, titleH]() { showToolsMenu(mx, titleH); },
                           hoverPtMain);
        mx += menuW;
        titleMenuRightDip = mx;

        // Right caption buttons: Minimize / Maximize-Restore / Close (46 DIP each)
        const float capBtnW = 46.0f;
        const D2D1_RECT_F minRc = {winW - capBtnW * 3.0f, 0.0f, winW - capBtnW * 2.0f, titleH};
        const D2D1_RECT_F maxRc = {winW - capBtnW * 2.0f, 0.0f, winW - capBtnW, titleH};
        const D2D1_RECT_F closeRc = {winW - capBtnW, 0.0f, winW, titleH};

        auto paintCaptionBtn = [&](const D2D1_RECT_F& rc, bool isClose, std::function<void()> fn) {
            const bool hov = pointInRect(hoverPtMain.x, hoverPtMain.y, rc);
            if (hov) {
                brushMain->SetColor(isClose ? rgba(0xC42B1C) : rgba(0x282828));
                rtMain->FillRectangle(rc, brushMain.ptr);
            }
            mainClicks.push_back({rc, std::move(fn)});
            return hov;
        };

        {
            const bool hov = paintCaptionBtn(minRc, false, [this]() { ShowWindow(hwndMain, SW_MINIMIZE); });
            const float cx = (minRc.left + minRc.right) * 0.5f;
            const float cy = (minRc.top + minRc.bottom) * 0.5f;
            brushMain->SetColor(hov ? rgba(kColTextPrimary) : rgba(kColTextSecondary));
            rtMain->DrawLine({cx - 5.0f, cy}, {cx + 5.0f, cy}, brushMain.ptr, 1.0f);
        }
        {
            const bool zoomed = IsZoomed(hwndMain) != FALSE;
            const bool hov = paintCaptionBtn(maxRc, false, [this, zoomed]() {
                ShowWindow(hwndMain, zoomed ? SW_RESTORE : SW_MAXIMIZE);
            });
            const float cx = (maxRc.left + maxRc.right) * 0.5f;
            const float cy = (maxRc.top + maxRc.bottom) * 0.5f;
            brushMain->SetColor(hov ? rgba(kColTextPrimary) : rgba(kColTextSecondary));
            if (zoomed) {
                rtMain->DrawRectangle({cx - 5.0f, cy - 2.5f, cx + 2.5f, cy + 5.0f}, brushMain.ptr, 1.0f);
                rtMain->DrawLine({cx - 2.5f, cy - 2.5f}, {cx - 2.5f, cy - 5.0f}, brushMain.ptr, 1.0f);
                rtMain->DrawLine({cx - 2.5f, cy - 5.0f}, {cx + 5.0f, cy - 5.0f}, brushMain.ptr, 1.0f);
                rtMain->DrawLine({cx + 5.0f, cy - 5.0f}, {cx + 5.0f, cy + 2.5f}, brushMain.ptr, 1.0f);
                rtMain->DrawLine({cx + 2.5f, cy + 2.5f}, {cx + 5.0f, cy + 2.5f}, brushMain.ptr, 1.0f);
            } else {
                rtMain->DrawRectangle({cx - 4.5f, cy - 4.5f, cx + 4.5f, cy + 4.5f}, brushMain.ptr, 1.0f);
            }
        }
        {
            const bool hov = paintCaptionBtn(closeRc, true, [this]() { PostMessageW(hwndMain, WM_CLOSE, 0, 0); });
            const float cx = (closeRc.left + closeRc.right) * 0.5f;
            const float cy = (closeRc.top + closeRc.bottom) * 0.5f;
            brushMain->SetColor(hov ? rgba(0xFFFFFF) : rgba(kColTextSecondary));
            rtMain->DrawLine({cx - 4.5f, cy - 4.5f}, {cx + 4.5f, cy + 4.5f}, brushMain.ptr, 1.05f);
            rtMain->DrawLine({cx + 4.5f, cy - 4.5f}, {cx - 4.5f, cy + 4.5f}, brushMain.ptr, 1.05f);
        }

        float curY = titleH + 8.0f;
        const float sidePad = 12.0f;
        const float contentW = std::max(760.0f, winW - sidePad * 2.0f);

        // Optional slim dismissible alert strip
        if (!st.lastAlertMessage.empty()) {
            const D2D1_RECT_F alertRc = {sidePad, curY, sidePad + contentW, curY + 26.0f};
            brushMain->SetColor(rgba(0x2B1012));
            rtMain->FillRectangle(alertRc, brushMain.ptr);
            brushMain->SetColor(rgba(kColRed, 0.70f));
            rtMain->DrawRectangle(alertRc, brushMain.ptr, 1.0f);
            drawText(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, st.lastAlertMessage,
                     {alertRc.left + 10.0f, alertRc.top, alertRc.right - 72.0f, alertRc.bottom}, rgba(0xFFB4B4));
            drawText(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, "点击关闭",
                     {alertRc.right - 68.0f, alertRc.top, alertRc.right - 8.0f, alertRc.bottom}, rgba(0xFF6B6B),
                     DWRITE_TEXT_ALIGNMENT_TRAILING);
            mainClicks.push_back({alertRc, [this]() { controller->clearAlertMessage(); }});
            curY += 32.0f;
        }

        // -------------------------------------------------------------------
        // 2. Unified Workstation Toolbar: IR Source + Session + Route Status + Transport
        // -------------------------------------------------------------------
        const float irBarH = 38.0f;
        const D2D1_RECT_F irBarRect = {sidePad, curY, sidePad + contentW, curY + irBarH};
        brushMain->SetColor(rgba(kColPanel));
        rtMain->FillRectangle(irBarRect, brushMain.ptr);
        brushMain->SetColor(rgba(kColBorderSubtle));
        rtMain->DrawRectangle(irBarRect, brushMain.ptr, 1.0f);

        float ix = irBarRect.left + 10.0f;
        const float iy = irBarRect.top + 6.0f;
        const float ih = irBarH - 12.0f;
        drawText(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, "IR 源", {ix, iy, ix + 34.0f, iy + ih},
                 rgba(kColTextMuted));
        ix += 36.0f;

        const IRRenderSource sources[3] = {IRRenderSource::CurrentSession, IRRenderSource::AppleMusic,
                                           IRRenderSource::DolbyRenderer};
        const char* sourceShortLabels[3] = {"会话库 IR", "Apple Music", "Dolby Renderer"};
        const float segW[3] = {76.0f, 84.0f, 102.0f};
        for (int i = 0; i < 3; ++i) {
            const bool active = (st.selectedIRSource == sources[i]);
            drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {ix, iy, ix + segW[i], iy + ih},
                       sourceShortLabels[i], true, active, rgba(kColAccent), mainClicks,
                       [this, s = sources[i]]() { controller->selectIRSource(s); }, hoverPtMain, 0.0f,
                       rgba(kColWell));
            ix += segW[i] - 1.0f; // flush joined segmented rocker bar
        }
        ix += 9.0f;

        // Right-aligned Transport + Route LCD telemetry inside unified toolbar
        const float stopStartW = 88.0f;
        const D2D1_RECT_F transportBtn = {irBarRect.right - 8.0f - stopStartW, iy, irBarRect.right - 8.0f, iy + ih};
        const bool canStart = controller->canStartRealtime();
        if (st.realtimeIsRunning) {
            drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, transportBtn, "停止渲染", true, true,
                       rgba(kColRed), mainClicks, [this]() { controller->stopRealtimeRender(); }, hoverPtMain, 1.0f);
        } else {
            drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, transportBtn, "启动渲染", canStart, false,
                       rgba(kColAccent), mainClicks, [this]() { controller->startRealtimeRender(); }, hoverPtMain, 1.0f,
                       canStart ? rgba(kColAccentIdle) : rgba(kColPanelSubtle));
        }

        std::string inName = "未选输入";
        for (const auto& d : st.inputDevices) {
            if (d.uid == st.realtimeInputUID) {
                inName = compactDeviceLabel(d.name, 14);
                break;
            }
        }
        std::string outName = "未选输出";
        for (const auto& d : st.outputDevices) {
            if (d.uid == st.realtimeOutputUID) {
                outName = compactDeviceLabel(d.name, 14);
                break;
            }
        }
        std::string srLabel = st.sampleRate.empty() ? "" : (st.sampleRate + "Hz");
        if (st.realtimeDiagnostics.outputUnderrunCount > 0) {
            srLabel += " · XRUN " + std::to_string(st.realtimeDiagnostics.outputUnderrunCount);
        }
        const std::string routeText = inName + "  →  " + outName + (srLabel.empty() ? "" : ("  ·  " + srLabel));
        const float routeW = std::clamp(contentW * 0.25f, 175.0f, 290.0f);
        const D2D1_RECT_F routeRect = {transportBtn.left - 8.0f - routeW, iy, transportBtn.left - 8.0f, iy + ih};
        {
            const bool routeHovered = pointInRect(hoverPtMain.x, hoverPtMain.y, routeRect);
            brushMain->SetColor(routeHovered ? rgba(kColControl) : rgba(kColWell));
            rtMain->FillRectangle(routeRect, brushMain.ptr);
            brushMain->SetColor(rgba(st.realtimeIsRunning ? kColGreen : kColBorderControl,
                                     st.realtimeIsRunning ? 0.65f : 0.9f));
            rtMain->DrawRectangle(routeRect, brushMain.ptr, 1.0f);

            const D2D1_COLOR_F dotCol =
                st.realtimeDiagnostics.outputUnderrunCount > 0
                    ? rgba(kColAmber)
                    : (st.realtimeIsRunning ? rgba(kColGreen) : rgba(kColTextMuted));
            brushMain->SetColor(dotCol);
            const float ledC = (iy + (iy + ih)) * 0.5f;
            rtMain->FillRectangle({routeRect.left + 8.0f, ledC - 2.5f, routeRect.left + 13.0f, ledC + 2.5f},
                                  brushMain.ptr);
            drawText(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, routeText,
                     {routeRect.left + 18.0f, routeRect.top, routeRect.right - 6.0f, routeRect.bottom},
                     rgba(kColTextSecondary));
            mainClicks.push_back(
                {routeRect, [this, routeRect]() { showDevicesMenu(routeRect.left, routeRect.bottom + 2.0f); }});
        }

        std::string curSessLabel = "(无可用会话)";
        int curSessIdx = -1;
        std::vector<std::string> sessLabels;
        for (int i = 0; i < static_cast<int>(st.availableSessions.size()); ++i) {
            sessLabels.push_back(st.availableSessions[static_cast<size_t>(i)].displayName());
            if (st.availableSessions[static_cast<size_t>(i)].path == st.selectedSessionID) {
                curSessIdx = i;
                curSessLabel = sessLabels.back();
            }
        }
        const bool sessEnabled = (st.selectedIRSource == IRRenderSource::CurrentSession) && !sessLabels.empty();
        const float sessDropRight = std::max(ix + 110.0f, routeRect.left - 8.0f);
        drawDropdownButton(rtMain.ptr, d2d.fontBody.ptr, brushMain.ptr, {ix, iy, sessDropRight, iy + ih}, curSessLabel,
                           sessEnabled, mainClicks,
                           [this, ix, iy, ih, sessLabels, curSessIdx, st]() {
                               showSelectionMenu(hwndMain, surfMain.rt.ptr, ix, iy + ih + 2.0f, sessLabels, curSessIdx,
                                                 [this, st](int chosen) {
                                                     if (chosen >= 0 &&
                                                         chosen < static_cast<int>(st.availableSessions.size())) {
                                                         controller->selectSession(
                                                             st.availableSessions[static_cast<size_t>(chosen)].path);
                                                     }
                                                 });
                           },
                           hoverPtMain);

        curY += irBarH + 8.0f;

        // -------------------------------------------------------------------
        // 3. Main Split Workspace: Left 9.1.6 Spatial Matrix | Right Head Tracker
        // -------------------------------------------------------------------
        const float workH = std::max(360.0f, winH - curY - 10.0f);
        const float gapW = 8.0f;
        const float rightW = std::clamp(contentW * 0.36f, 330.0f, 430.0f);
        const float leftW = contentW - rightW - gapW;

        const D2D1_RECT_F monPanel = {sidePad, curY, sidePad + leftW, curY + workH};
        const D2D1_RECT_F htPanel = {monPanel.right + gapW, curY, sidePad + contentW, curY + workH};

        // --- Left Panel: 9.1.6 Spatial Monitor & Master ---
        brushMain->SetColor(rgba(kColPanel));
        rtMain->FillRectangle(monPanel, brushMain.ptr);

        const float monHeaderH = 30.0f;
        brushMain->SetColor(rgba(0x1A1A1A));
        rtMain->FillRectangle({monPanel.left, monPanel.top, monPanel.right, monPanel.top + monHeaderH}, brushMain.ptr);
        brushMain->SetColor(rgba(kColBorderSubtle));
        rtMain->DrawRectangle(monPanel, brushMain.ptr, 1.0f);

        drawText(rtMain.ptr, d2d.fontHeading.ptr, brushMain.ptr, "9.1.6 监听矩阵",
                 {monPanel.left + 12.0f, monPanel.top, monPanel.left + 150.0f, monPanel.top + monHeaderH},
                 rgba(kColTextPrimary));
        drawText(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr,
                 st.realtimeIsRunning ? "SIGNAL LIVE" : "STANDBY",
                 {monPanel.left + 128.0f, monPanel.top, monPanel.left + 240.0f, monPanel.top + monHeaderH},
                 st.realtimeIsRunning ? rgba(kColGreen) : rgba(kColTextMuted));

        const D2D1_RECT_F resetBtn = {monPanel.right - 88.0f, monPanel.top + 4.0f, monPanel.right - 10.0f,
                                      monPanel.top + monHeaderH - 4.0f};
        const std::string engBadge =
            "BLK " + st.realtimeBlockSize + " · TRIM " + st.realtimeOutputTrimDB + "dB";
        drawText(rtMain.ptr, d2d.fontMono.ptr, brushMain.ptr, engBadge,
                 {monPanel.left + 210.0f, monPanel.top, resetBtn.left - 12.0f, monPanel.top + monHeaderH},
                 rgba(kColTextMuted), DWRITE_TEXT_ALIGNMENT_TRAILING);
        drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, resetBtn, "清除 S / M", true, false,
                   rgba(kColAccent), mainClicks, [this]() { controller->resetMonitorChannels(); }, hoverPtMain, 0.0f,
                   rgba(kColWell));

        brushMain->SetColor(rgba(kColBorderSubtle));
        rtMain->DrawLine({monPanel.left, monPanel.top + monHeaderH}, {monPanel.right, monPanel.top + monHeaderH},
                         brushMain.ptr, 1.0f);

        // Master Rail inside right edge of Left Panel
        const float masterRailW = 128.0f;
        const float gridPad = 12.0f;
        const D2D1_RECT_F gridArea = {monPanel.left + gridPad, monPanel.top + monHeaderH + gridPad,
                                      monPanel.right - masterRailW - gridPad * 1.5f, monPanel.bottom - gridPad};
        const D2D1_RECT_F masterArea = {monPanel.right - masterRailW - gridPad * 0.5f,
                                        monPanel.top + monHeaderH + gridPad, monPanel.right - gridPad,
                                        monPanel.bottom - gridPad};

        // Subtle vertical divider before Master Rail
        brushMain->SetColor(rgba(kColBorderSubtle));
        rtMain->DrawLine({masterArea.left - 8.0f, monPanel.top + monHeaderH + 10.0f},
                         {masterArea.left - 8.0f, monPanel.bottom - 10.0f}, brushMain.ptr, 1.0f);

        // Responsive 4x5 spatial grid
        const float colGap = 10.0f;
        const float rowGap = 10.0f;
        const float tileW = std::max(64.0f, ((gridArea.right - gridArea.left) - colGap * 4.0f) / 5.0f);
        const float tileH = std::max(58.0f, ((gridArea.bottom - gridArea.top) - rowGap * 3.0f) / 4.0f);

        // Top View 9.1.6 spatial coordinates:
        // -1 = empty spacer, -2 = subtle listener orientation mark, 0..15 = speaker channel
        const int layoutGrid[4][5] = {
            {0, -1, 2, -1, 1},
            {8, 10, 3, 11, 9},
            {4, 12, -2, 13, 5},
            {6, 14, -1, 15, 7},
        };

        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 5; ++c) {
                const float tx = gridArea.left + static_cast<float>(c) * (tileW + colGap);
                const float ty = gridArea.top + static_cast<float>(r) * (tileH + rowGap);
                const D2D1_RECT_F tr = {tx, ty, tx + tileW, ty + tileH};
                const int slot = layoutGrid[r][c];
                if (slot == -1) continue;

                if (slot == -2) {
                    // Subtle listener sweet-spot marker in the center of the room
                    const float lcx = (tr.left + tr.right) * 0.5f;
                    const float lcy = (tr.top + tr.bottom) * 0.5f;
                    brushMain->SetColor(rgba(kColBorderSubtle, 0.9f));
                    rtMain->DrawEllipse(D2D1::Ellipse({lcx, lcy}, 14.0f, 14.0f), brushMain.ptr, 1.0f);
                    brushMain->SetColor(rgba(kColTextMuted, 0.65f));
                    rtMain->DrawLine({lcx, lcy - 14.0f}, {lcx, lcy - 20.0f}, brushMain.ptr, 1.25f);
                    drawText(rtMain.ptr, d2d.fontMicro.ptr, brushMain.ptr, "听音位",
                             {tr.left, lcy + 16.0f, tr.right, lcy + 30.0f}, rgba(kColTextMuted),
                             DWRITE_TEXT_ALIGNMENT_CENTER);
                    continue;
                }

                const bool soloed = (static_cast<size_t>(slot) < st.monitorChannelSolos.size()) &&
                                    st.monitorChannelSolos[static_cast<size_t>(slot)];
                const bool muted = (static_cast<size_t>(slot) < st.monitorChannelMutes.size()) &&
                                   st.monitorChannelMutes[static_cast<size_t>(slot)];
                const MeterChannelState& meter = inputMeters[static_cast<size_t>(slot)];
                const bool heightCh = isHeightChannel(slot);

                brushMain->SetColor(heightCh ? rgba(0x1C1C1C) : rgba(kColPanelSubtle));
                rtMain->FillRectangle(tr, brushMain.ptr);

                // Top crisp console accent bar for Solo / Mute / Height layer
                if (soloed || muted || heightCh) {
                    brushMain->SetColor(soloed ? rgba(kColAmber) : (muted ? rgba(kColRed) : rgba(0x285B88)));
                    rtMain->FillRectangle({tr.left, tr.top, tr.right, tr.top + 2.0f}, brushMain.ptr);
                }

                const D2D1_COLOR_F borderCol =
                    soloed ? rgba(kColAmber) : (muted ? rgba(kColRed) : rgba(kColBorderControl, 0.72f));
                brushMain->SetColor(borderCol);
                rtMain->DrawRectangle(tr, brushMain.ptr, (soloed || muted) ? 1.5f : 1.0f);

                // Left precision meter bar
                const D2D1_RECT_F meterRc = {tx + 6.0f, ty + 7.0f, tx + 13.0f, ty + tileH - 7.0f};
                drawPrecisionMeter(rtMain.ptr, brushMain.ptr, meterRc, meter, false);

                // Content area to right of meter
                const float ix = tx + 18.0f;
                const float ir = tx + tileW - 6.0f;

                char chTitle[24];
                std::snprintf(chTitle, sizeof(chTitle), "%s", kSpeakerNames[slot]);
                drawText(rtMain.ptr, d2d.fontBody.ptr, brushMain.ptr, chTitle, {ix, ty + 5.0f, ir - 18.0f, ty + 21.0f},
                         rgba(kColTextPrimary));

                char chNum[12];
                std::snprintf(chNum, sizeof(chNum), heightCh ? "T%d" : "%02d", slot + 1);
                drawText(rtMain.ptr, d2d.fontMicro.ptr, brushMain.ptr, chNum, {ir - 22.0f, ty + 6.0f, ir, ty + 20.0f},
                         heightCh ? rgba(kColAccent, 0.85f) : rgba(kColTextMuted), DWRITE_TEXT_ALIGNMENT_TRAILING);

                drawText(rtMain.ptr, d2d.fontMono.ptr, brushMain.ptr, formatDbText(meter.displayPeak),
                         {ix, ty + 21.0f, ir, ty + 36.0f}, rgba(kColTextSecondary));

                const float btnY = ty + tileH - 21.0f;
                const float btnH = 16.0f;
                const float halfW = std::max(18.0f, (ir - ix - 2.0f) * 0.5f);
                drawButton(rtMain.ptr, d2d.fontCenterSmall.ptr, brushMain.ptr, {ix, btnY, ix + halfW, btnY + btnH},
                           "S", true, soloed, rgba(kColAmber), mainClicks,
                           [this, slot]() { controller->toggleMonitorSolo(slot); }, hoverPtMain, 0.0f, rgba(kColWell));
                drawButton(rtMain.ptr, d2d.fontCenterSmall.ptr, brushMain.ptr,
                           {ix + halfW + 2.0f, btnY, ir, btnY + btnH}, "M", true, muted, rgba(kColRed), mainClicks,
                           [this, slot]() { controller->toggleMonitorMute(slot); }, hoverPtMain, 0.0f, rgba(kColWell));
            }
        }

        // Master L/R Rail (right side of Monitor Panel)
        {
            const float rx = masterArea.left;
            const float rr = masterArea.right;
            float ry = masterArea.top;

            drawText(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, "MASTER OUT", {rx, ry, rr, ry + 16.0f},
                     rgba(kColTextMuted), DWRITE_TEXT_ALIGNMENT_CENTER);
            ry += 20.0f;

            // L/R meters + center dB scale ticks
            const float meterAreaH = std::max(120.0f, masterArea.bottom - ry - 134.0f);
            const float centerX = (rx + rr) * 0.5f;
            const float meterW = 16.0f;
            const float lX = centerX - 18.0f - meterW;
            const float rX = centerX + 18.0f;

            drawText(rtMain.ptr, d2d.fontCenterSmall.ptr, brushMain.ptr, "L", {lX, ry, lX + meterW, ry + 14.0f},
                     rgba(kColTextSecondary));
            drawText(rtMain.ptr, d2d.fontCenterSmall.ptr, brushMain.ptr, "R", {rX, ry, rX + meterW, ry + 14.0f},
                     rgba(kColTextSecondary));
            ry += 16.0f;

            drawPrecisionMeter(rtMain.ptr, brushMain.ptr, {lX, ry, lX + meterW, ry + meterAreaH}, outputMeters[0],
                               true);
            drawPrecisionMeter(rtMain.ptr, brushMain.ptr, {rX, ry, rX + meterW, ry + meterAreaH}, outputMeters[1],
                               true);

            // Center dBFS scale ticks (0, -6, -12, -24, -48)
            for (const auto& tick : std::vector<std::pair<float, const char*>>{
                     {0.0f, "0"}, {-6.0f, "-6"}, {-12.0f, "-12"}, {-24.0f, "-24"}, {-48.0f, "-48"}}) {
                const float ty = (ry + meterAreaH) - meterAreaH * dbToNorm(tick.first);
                drawText(rtMain.ptr, d2d.fontMicro.ptr, brushMain.ptr, tick.second,
                         {centerX - 14.0f, ty - 7.0f, centerX + 14.0f, ty + 7.0f}, rgba(kColTextMuted),
                         DWRITE_TEXT_ALIGNMENT_CENTER);
            }

            ry += meterAreaH + 6.0f;
            const float maxOut = std::max(outputMeters[0].displayPeak, outputMeters[1].displayPeak);
            drawText(rtMain.ptr, d2d.fontMonoCenter.ptr, brushMain.ptr, formatDbText(maxOut) + " dBFS",
                     {rx, ry, rr, ry + 16.0f}, rgba(kColTextPrimary));
            ry += 20.0f;

            const float mw = (rr - rx - 4.0f) * 0.5f;
            drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {rx, ry, rx + mw, ry + 24.0f}, "MUTE", true,
                       st.monitorMasterMuted, rgba(kColRed), mainClicks,
                       [this, st]() { controller->setMonitorMasterMuted(!st.monitorMasterMuted); }, hoverPtMain, 0.0f,
                       rgba(kColWell));
            drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {rx + mw + 4.0f, ry, rr, ry + 24.0f}, "DIM",
                       true, st.monitorDimEnabled, rgba(kColAmber), mainClicks,
                       [this, st]() { controller->setMonitorDimEnabled(!st.monitorDimEnabled); }, hoverPtMain, 0.0f,
                       rgba(kColWell));
            ry += 32.0f;

            drawText(rtMain.ptr, d2d.fontMicro.ptr, brushMain.ptr, "SOLO GROUPS", {rx, ry, rr - 34.0f, ry + 16.0f},
                     rgba(kColTextMuted));
            drawButton(rtMain.ptr, d2d.fontMicro.ptr, brushMain.ptr, {rr - 32.0f, ry, rr, ry + 16.0f}, "编辑", true,
                       false, rgba(kColAccent), mainClicks, [this]() { openSoloGroupWindow(); }, hoverPtMain, 0.0f,
                       rgba(kColPanelSubtle));
            ry += 20.0f;

            const float gw = ((rr - rx) - 4.0f) / 3.0f;
            const char* gLabels[3] = {"A", "B", "C"};
            for (int g = 0; g < 3; ++g) {
                const float gx = rx + static_cast<float>(g) * (gw + 2.0f);
                drawButton(rtMain.ptr, d2d.fontCenterSmall.ptr, brushMain.ptr, {gx, ry, gx + gw, ry + 24.0f},
                           gLabels[g], true, controller->monitorSoloGroupIsActive(g), rgba(kColAmber), mainClicks,
                           [this, g]() { controller->applyMonitorSoloGroup(g); }, hoverPtMain, 0.0f, rgba(kColWell));
            }
        }

        // --- Right Panel: Clean 3D Head Tracking & OSC ---
        brushMain->SetColor(rgba(kColPanel));
        rtMain->FillRectangle(htPanel, brushMain.ptr);
        brushMain->SetColor(rgba(0x1A1A1A));
        rtMain->FillRectangle({htPanel.left, htPanel.top, htPanel.right, htPanel.top + monHeaderH}, brushMain.ptr);
        brushMain->SetColor(rgba(kColBorderSubtle));
        rtMain->DrawRectangle(htPanel, brushMain.ptr, 1.0f);

        drawText(rtMain.ptr, d2d.fontHeading.ptr, brushMain.ptr, "头部追踪",
                 {htPanel.left + 12.0f, htPanel.top, htPanel.left + 140.0f, htPanel.top + monHeaderH},
                 rgba(kColTextPrimary));
        const std::string oscBadge =
            st.headTrackingOSCEnabled ? ("OSC :" + st.headTrackingOSCPort) : "OSC STANDBY";
        drawText(rtMain.ptr, d2d.fontMono.ptr, brushMain.ptr, oscBadge,
                 {htPanel.left + 120.0f, htPanel.top, htPanel.right - 12.0f, htPanel.top + monHeaderH},
                 st.headTrackingOSCEnabled ? rgba(kColGreen) : rgba(kColTextMuted), DWRITE_TEXT_ALIGNMENT_TRAILING);

        brushMain->SetColor(rgba(kColBorderSubtle));
        rtMain->DrawLine({htPanel.left, htPanel.top + monHeaderH}, {htPanel.right, htPanel.top + monHeaderH},
                         brushMain.ptr, 1.0f);

        const float htPad = 10.0f;
        const float ctrlH = showHeadTrackingDebug ? 124.0f : 90.0f;
        const float vpTop = htPanel.top + monHeaderH + htPad;
        const float vpBottom = std::max(vpTop + 140.0f, htPanel.bottom - ctrlH - htPad);
        headViewportRect = {htPanel.left + htPad, vpTop, htPanel.right - htPad, vpBottom};

        double yaw = 0.0, pitch = 0.0, roll = 0.0;
        try { yaw = std::stod(st.headTrackingYaw); } catch (...) {}
        try { pitch = std::stod(st.headTrackingPitch); } catch (...) {}
        try { roll = std::stod(st.headTrackingRoll); } catch (...) {}

        std::array<SpeakerVisualState, 16> speakerVis{};
        for (size_t i = 0; i < 16; ++i) {
            speakerVis[i].peak = inputMeters[i].displayPeak;
            speakerVis[i].muted = (i < st.monitorChannelMutes.size()) && st.monitorChannelMutes[i];
            speakerVis[i].soloed = (i < st.monitorChannelSolos.size()) && st.monitorChannelSolos[i];
        }

        headMesh.render(d2d.factory.ptr, rtMain.ptr, brushMain.ptr, d2d.fontMicro.ptr, headViewportRect, yaw, pitch,
                        roll, st.headTrackingEnabled, orbitYaw, orbitPitch, speakerVis);
        brushMain->SetColor(rgba(kColBorderSubtle));
        rtMain->DrawRectangle(headViewportRect, brushMain.ptr, 1.0f);

        // Understated Dolby-style corner HUD overlays inside 3D room viewport
        drawText(rtMain.ptr, d2d.fontMicro.ptr, brushMain.ptr,
                 st.headTrackingEnabled ? "9.1.6 ROOM · LIVE" : "9.1.6 ROOM · BYPASS",
                 {headViewportRect.left + 10.0f, headViewportRect.top + 6.0f, headViewportRect.left + 150.0f,
                  headViewportRect.top + 20.0f},
                 st.headTrackingEnabled ? rgba(kColAccent) : rgba(kColTextMuted));
        drawText(rtMain.ptr, d2d.fontMicro.ptr, brushMain.ptr, "拖拽视角 · 双击复位",
                 {headViewportRect.right - 130.0f, headViewportRect.top + 6.0f, headViewportRect.right - 10.0f,
                  headViewportRect.top + 20.0f},
                 rgba(kColTextMuted), DWRITE_TEXT_ALIGNMENT_TRAILING);

        char yprBuf[96];
        std::snprintf(yprBuf, sizeof(yprBuf), "YAW %+6.1f°   PITCH %+6.1f°   ROLL %+6.1f°", yaw, pitch, roll);
        drawText(rtMain.ptr, d2d.fontMono.ptr, brushMain.ptr, yprBuf,
                 {headViewportRect.left + 10.0f, headViewportRect.bottom - 22.0f, headViewportRect.right - 10.0f,
                  headViewportRect.bottom - 5.0f},
                 st.headTrackingEnabled ? rgba(kColTextPrimary, 0.92f) : rgba(kColTextSecondary));

        // Compact tracking controls below viewport
        float hy = headViewportRect.bottom + 10.0f;
        const float hx = htPanel.left + htPad;
        const float hr = htPanel.right - htPad;

        drawToggleSwitch(rtMain.ptr, d2d.fontBody.ptr, brushMain.ptr, {hx, hy, hx + 126.0f, hy + 24.0f},
                         "声场旋转", st.headTrackingEnabled, rgba(kColAccent), mainClicks,
                         [this, st]() { controller->setHeadTrackingEnabled(!st.headTrackingEnabled); });

        drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {hr - 66.0f, hy, hr, hy + 24.0f}, "归零 (Z)", true,
                   false, rgba(kColAccent), mainClicks, [this]() { controller->zeroHeadTracking(); }, hoverPtMain, 1.0f,
                   rgba(kColWell));

        drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {hx + 122.0f, hy, hr - 72.0f, hy + 24.0f},
                   st.headTrackingOSCEnabled ? "停止 OSC" : "监听 OSC", true, st.headTrackingOSCEnabled,
                   rgba(kColAccent), mainClicks,
                   [this, st]() {
                       if (st.headTrackingOSCEnabled) controller->stopHeadTrackingOSC();
                       else controller->startHeadTrackingOSC();
                   },
                   hoverPtMain, 1.0f, rgba(kColWell));

        hy += 30.0f;
        drawText(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, "OSC 端口", {hx, hy, hx + 56.0f, hy + 22.0f},
                 rgba(kColTextSecondary));
        drawSeamlessEditWell(rtMain.ptr, brushMain.ptr, editOSCPort, hx + 58.0f, hy, 64.0f, 22.0f);
        positionEditInsideWell(editOSCPort, scale, hx + 58.0f, hy, 64.0f, 22.0f, true);
        drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {hx + 128.0f, hy, hx + 198.0f, hy + 22.0f},
                   st.headTrackingOSCEnabled ? "重连端口" : "应用端口", true, false, rgba(kColAccent), mainClicks,
                   [this]() { controller->setHeadTrackingOSCPort(getWindowTextUtf8(editOSCPort), true); }, hoverPtMain,
                   1.0f, rgba(kColAccentIdle));

        drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {hr - 88.0f, hy, hr, hy + 22.0f},
                   std::string(showHeadTrackingDebug ? "▾ " : "▸ ") + "手动角度", true, false, rgba(kColAccent),
                   mainClicks,
                   [this]() {
                       showHeadTrackingDebug = !showHeadTrackingDebug;
                       invalidateAll();
                   },
                   hoverPtMain, 1.0f, rgba(kColPanelSubtle));

        hy += 28.0f;
        if (showHeadTrackingDebug) {
            const float boxW = std::max(42.0f, ((hr - hx) - 126.0f) / 3.0f);
            float dx = hx;
            const char* lbls[3] = {"Yaw", "Pitch", "Roll"};
            HWND edits[3] = {editYaw, editPitch, editRoll};
            for (int i = 0; i < 3; ++i) {
                drawText(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, lbls[i], {dx, hy, dx + 34.0f, hy + 22.0f},
                         rgba(kColTextMuted));
                drawSeamlessEditWell(rtMain.ptr, brushMain.ptr, edits[i], dx + 36.0f, hy, boxW, 22.0f);
                positionEditInsideWell(edits[i], scale, dx + 36.0f, hy, boxW, 22.0f, true);
                dx += 36.0f + boxW + 8.0f;
            }
        } else {
            positionEditInsideWell(editYaw, scale, 0, 0, 0, 0, false);
            positionEditInsideWell(editPitch, scale, 0, 0, 0, 0, false);
            positionEditInsideWell(editRoll, scale, 0, 0, 0, 0, false);
        }

        surfMain.endFrame(ps);
    }

    // -----------------------------------------------------------------------
    // Paint Measurement Window
    // -----------------------------------------------------------------------
    void paintMeasurement(const PAINTSTRUCT& ps) {
        float scale = 1.0f, winW = 0.0f, winH = 0.0f;
        if (!surfMeas.beginFrame(hwndMeas, d2d.factory.ptr, ps, scale, winW, winH)) return;
        auto& rtMeas = surfMeas.rt;
        auto& brushMeas = surfMeas.brush;

        const AppStateSnapshot st = controller->snapshot();
        syncMeasEditsFromState(st);

        rtMeas->Clear(rgba(kColCanvas));
        measClicks.clear();

        const float pad = 14.0f;
        float y = pad;
        drawText(rtMeas.ptr, d2d.fontHeading.ptr, brushMeas.ptr, "IR 测量与反卷积提取",
                 {pad, y, pad + 260.0f, y + 22.0f}, rgba(kColTextPrimary));
        drawText(rtMeas.ptr, d2d.fontMono.ptr, brushMeas.ptr, "预计时长 " + st.estimatedMeasurementDuration,
                 {winW - pad - 180.0f, y, winW - pad, y + 22.0f}, rgba(kColTextSecondary),
                 DWRITE_TEXT_ALIGNMENT_TRAILING);
        y += 28.0f;

        const D2D1_RECT_F box = {pad, y, winW - pad, y + 292.0f};
        brushMeas->SetColor(rgba(kColPanel));
        rtMeas->FillRectangle(box, brushMeas.ptr);
        brushMeas->SetColor(rgba(kColBorderSubtle));
        rtMeas->DrawRectangle(box, brushMeas.ptr, 1.0f);

        const float lx = pad + 14.0f;
        float ry = y + 14.0f;

        // Row 1: 会话名
        drawText(rtMeas.ptr, d2d.fontBody.ptr, brushMeas.ptr, "新会话名", {lx, ry, lx + 74.0f, ry + 23.0f},
                 rgba(kColTextSecondary));
        drawSeamlessEditWell(rtMeas.ptr, brushMeas.ptr, editMeasName, lx + 80.0f, ry, 220.0f, 23.0f);
        positionEditInsideWell(editMeasName, scale, lx + 80.0f, ry, 220.0f, 23.0f, true);

        // Row 2: 测量输入
        ry += 32.0f;
        drawText(rtMeas.ptr, d2d.fontBody.ptr, brushMeas.ptr, "测量输入", {lx, ry, lx + 74.0f, ry + 23.0f},
                 rgba(kColTextSecondary));
        std::vector<std::string> inLabels;
        int inIdx = -1;
        std::string curIn = "(无可用输入设备)";
        for (int i = 0; i < static_cast<int>(st.inputDevices.size()); ++i) {
            inLabels.push_back(st.inputDevices[static_cast<size_t>(i)].displayName());
            if (st.inputDevices[static_cast<size_t>(i)].uid == st.measurementInputUID) {
                inIdx = i;
                curIn = inLabels.back();
            }
        }
        drawDropdownButton(rtMeas.ptr, d2d.fontBody.ptr, brushMeas.ptr,
                           {lx + 80.0f, ry, winW - pad - 14.0f, ry + 24.0f}, curIn, !inLabels.empty(), measClicks,
                           [this, lx, ry, inLabels, inIdx, st]() {
                               showSelectionMenu(hwndMeas, surfMeas.rt.ptr, lx + 80.0f, ry + 24.0f, inLabels, inIdx,
                                                 [this, st](int chosen) {
                                                     if (chosen >= 0 && chosen < static_cast<int>(st.inputDevices.size())) {
                                                         controller->setMeasurementInputUID(
                                                             st.inputDevices[static_cast<size_t>(chosen)].uid);
                                                     }
                                                 });
                           },
                           hoverPtMeas);

        // Row 3: 测量输出
        ry += 32.0f;
        drawText(rtMeas.ptr, d2d.fontBody.ptr, brushMeas.ptr, "测量输出", {lx, ry, lx + 74.0f, ry + 23.0f},
                 rgba(kColTextSecondary));
        std::vector<std::string> outLabels;
        int outIdx = -1;
        std::string curOut = "(无可用输出设备)";
        for (int i = 0; i < static_cast<int>(st.outputDevices.size()); ++i) {
            outLabels.push_back(st.outputDevices[static_cast<size_t>(i)].displayName());
            if (st.outputDevices[static_cast<size_t>(i)].uid == st.measurementOutputUID) {
                outIdx = i;
                curOut = outLabels.back();
            }
        }
        drawDropdownButton(rtMeas.ptr, d2d.fontBody.ptr, brushMeas.ptr,
                           {lx + 80.0f, ry, winW - pad - 14.0f, ry + 24.0f}, curOut, !outLabels.empty(), measClicks,
                           [this, lx, ry, outLabels, outIdx, st]() {
                               showSelectionMenu(hwndMeas, surfMeas.rt.ptr, lx + 80.0f, ry + 24.0f, outLabels, outIdx,
                                                 [this, st](int chosen) {
                                                     if (chosen >= 0 &&
                                                         chosen < static_cast<int>(st.outputDevices.size())) {
                                                         controller->setMeasurementOutputUID(
                                                             st.outputDevices[static_cast<size_t>(chosen)].uid);
                                                     }
                                                 });
                           },
                           hoverPtMeas);

        // Row 4 & 5 parameters
        struct ParamBox {
            const char* label;
            HWND edit;
            float editW;
        };
        ry += 34.0f;
        const ParamBox row4[5] = {
            {"SampleRate", editMeasSR, 66.0f}, {"Channels", editMeasCh, 46.0f},
            {"Sweep(s)", editMeasSweep, 48.0f}, {"Lead(s)", editMeasLead, 48.0f}, {"Tail(s)", editMeasTail, 48.0f},
        };
        float px = lx;
        for (const auto& p : row4) {
            drawText(rtMeas.ptr, d2d.fontSmall.ptr, brushMeas.ptr, p.label, {px, ry, px + 66.0f, ry + 22.0f},
                     rgba(kColTextSecondary));
            drawSeamlessEditWell(rtMeas.ptr, brushMeas.ptr, p.edit, px + 68.0f, ry, p.editW, 22.0f);
            positionEditInsideWell(p.edit, scale, px + 68.0f, ry, p.editW, 22.0f, true);
            px += 68.0f + p.editW + 10.0f;
        }

        ry += 32.0f;
        const ParamBox row5[5] = {
            {"F Start", editMeasFStart, 56.0f}, {"F End", editMeasFEnd, 62.0f},
            {"IR Len", editMeasIRLen, 58.0f},   {"PrePeak", editMeasPrePeak, 52.0f},
            {"Sweep dB", editMeasSweepDB, 48.0f},
        };
        px = lx;
        for (const auto& p : row5) {
            drawText(rtMeas.ptr, d2d.fontSmall.ptr, brushMeas.ptr, p.label, {px, ry, px + 58.0f, ry + 22.0f},
                     rgba(kColTextSecondary));
            drawSeamlessEditWell(rtMeas.ptr, brushMeas.ptr, p.edit, px + 60.0f, ry, p.editW, 22.0f);
            positionEditInsideWell(p.edit, scale, px + 60.0f, ry, p.editW, 22.0f, true);
            px += 60.0f + p.editW + 10.0f;
        }

        ry += 36.0f;
        const bool busy = st.isGeneratingMeasurement || st.isMeasuring;
        drawButton(rtMeas.ptr, d2d.fontSmall.ptr, brushMeas.ptr, {lx, ry, lx + 110.0f, ry + 26.0f}, "生成测试会话",
                   !busy, false, rgba(kColAccent), measClicks, [this]() { controller->generateMeasurementSession(); },
                   hoverPtMeas, 1.0f, rgba(kColWell));
        drawButton(rtMeas.ptr, d2d.fontSmall.ptr, brushMeas.ptr, {lx + 118.0f, ry, lx + 210.0f, ry + 26.0f},
                   "开始测试", !busy, false, rgba(kColAccent), measClicks, [this]() { controller->startMeasurement(); },
                   hoverPtMeas, 1.0f, rgba(kColAccentIdle));
        drawButton(rtMeas.ptr, d2d.fontSmall.ptr, brushMeas.ptr, {lx + 218.0f, ry, lx + 398.0f, ry + 26.0f},
                   "从当前所选会话重提取 IR", !busy, false, rgba(kColAccent), measClicks,
                   [this]() { controller->extractExistingRecording(); }, hoverPtMeas, 1.0f, rgba(kColWell));

        ry += 36.0f;
        const D2D1_RECT_F progBg = {lx, ry, winW - pad - 14.0f, ry + 6.0f};
        brushMeas->SetColor(rgba(kColWell));
        rtMeas->FillRectangle(progBg, brushMeas.ptr);
        brushMeas->SetColor(rgba(kColBorderSubtle));
        rtMeas->DrawRectangle(progBg, brushMeas.ptr, 1.0f);
        const float progW =
            (progBg.right - progBg.left) * static_cast<float>(std::clamp(st.measurementProgress, 0.0, 1.0));
        if (progW > 0.5f) {
            brushMeas->SetColor(rgba(kColAccent));
            rtMeas->FillRectangle({progBg.left, progBg.top, progBg.left + progW, progBg.bottom}, brushMeas.ptr);
        }
        ry += 12.0f;
        const bool isClippedWarn = st.measurementStatus.find("削波") != std::string::npos;
        drawText(rtMeas.ptr, d2d.fontSmall.ptr, brushMeas.ptr, st.measurementStatus,
                 {lx, ry, winW - pad - 14.0f, ry + 20.0f},
                 isClippedWarn ? rgba(kColAmber) : rgba(kColTextSecondary));

        surfMeas.endFrame(ps);
    }

    // -----------------------------------------------------------------------
    // Paint Solo Group Window
    // -----------------------------------------------------------------------
    void paintSoloGroup(const PAINTSTRUCT& ps) {
        float scale = 1.0f, winW = 0.0f, winH = 0.0f;
        if (!surfSolo.beginFrame(hwndSolo, d2d.factory.ptr, ps, scale, winW, winH)) return;
        auto& rtSolo = surfSolo.rt;
        auto& brushSolo = surfSolo.brush;

        const AppStateSnapshot st = controller->snapshot();

        rtSolo->Clear(rgba(kColCanvas));
        soloClicks.clear();

        const float pad = 14.0f;
        float y = pad;
        drawText(rtSolo.ptr, d2d.fontHeading.ptr, brushSolo.ptr, "Solo Group 配置",
                 {pad, y, pad + 200.0f, y + 24.0f}, rgba(kColTextPrimary));
        drawButton(rtSolo.ptr, d2d.fontSmall.ptr, brushSolo.ptr, {winW - pad - 82.0f, y, winW - pad, y + 24.0f},
                   "恢复默认", true, false, rgba(kColAccent), soloClicks,
                   [this]() { controller->resetSoloGroupsToDefaults(); }, hoverPtSolo, 1.0f, rgba(kColWell));
        y += 30.0f;

        const D2D1_RECT_F card = {pad, y, winW - pad, y + 382.0f};
        brushSolo->SetColor(rgba(kColPanel));
        rtSolo->FillRectangle(card, brushSolo.ptr);
        brushSolo->SetColor(rgba(kColBorderSubtle));
        rtSolo->DrawRectangle(card, brushSolo.ptr, 1.0f);

        y += 8.0f;
        drawText(rtSolo.ptr, d2d.fontSmall.ptr, brushSolo.ptr, "通道", {pad + 14.0f, y, pad + 110.0f, y + 20.0f},
                 rgba(kColTextMuted));
        drawText(rtSolo.ptr, d2d.fontSmall.ptr, brushSolo.ptr, "Group A", {pad + 130.0f, y, pad + 190.0f, y + 20.0f},
                 rgba(kColTextSecondary));
        drawText(rtSolo.ptr, d2d.fontSmall.ptr, brushSolo.ptr, "Group B", {pad + 215.0f, y, pad + 275.0f, y + 20.0f},
                 rgba(kColTextSecondary));
        drawText(rtSolo.ptr, d2d.fontSmall.ptr, brushSolo.ptr, "Group C", {pad + 300.0f, y, pad + 360.0f, y + 20.0f},
                 rgba(kColTextSecondary));
        y += 22.0f;

        for (int ch = 0; ch < 16; ++ch) {
            if (ch % 2 == 0) {
                brushSolo->SetColor(rgba(kColWell, 0.45f));
                rtSolo->FillRectangle({pad + 6.0f, y, winW - pad - 6.0f, y + 21.0f}, brushSolo.ptr);
            }
            char lbl[24];
            std::snprintf(lbl, sizeof(lbl), "%02d  %s", ch + 1, kSpeakerNames[ch]);
            drawText(rtSolo.ptr, d2d.fontMono.ptr, brushSolo.ptr, lbl, {pad + 14.0f, y, pad + 110.0f, y + 21.0f},
                     rgba(kColTextPrimary));
            for (int g = 0; g < 3; ++g) {
                const bool on = (static_cast<size_t>(g) < st.monitorSoloGroups.size() &&
                                 static_cast<size_t>(ch) < st.monitorSoloGroups[static_cast<size_t>(g)].size())
                                    ? st.monitorSoloGroups[static_cast<size_t>(g)][static_cast<size_t>(ch)]
                                    : false;
                const float cx = pad + 150.0f + static_cast<float>(g) * 85.0f;
                drawCheckbox(rtSolo.ptr, d2d.fontSmall.ptr, brushSolo.ptr, {cx, y + 1.0f, cx + 26.0f, y + 20.0f}, "",
                             on, soloClicks, [this, g, ch]() { controller->toggleSoloGroupMembership(g, ch); });
            }
            y += 21.5f;
        }

        surfSolo.endFrame(ps);
    }

    // -----------------------------------------------------------------------
    // Paint Global / Engine Settings Window
    // -----------------------------------------------------------------------
    void paintGlobalSettings(const PAINTSTRUCT& ps) {
        float scale = 1.0f, winW = 0.0f, winH = 0.0f;
        if (!surfSettings.beginFrame(hwndSettings, d2d.factory.ptr, ps, scale, winW, winH)) return;
        auto& rtSettings = surfSettings.rt;
        auto& brushSettings = surfSettings.brush;

        const AppStateSnapshot st = controller->snapshot();
        syncSettingsEditsFromState(st);

        rtSettings->Clear(rgba(kColCanvas));
        settingsClicks.clear();

        const float pad = 14.0f;
        float y = pad;
        drawText(rtSettings.ptr, d2d.fontHeading.ptr, brushSettings.ptr, "引擎与全局设置",
                 {pad, y, pad + 200.0f, y + 22.0f}, rgba(kColTextPrimary));
        y += 28.0f;

        // Section 1: IR 库路径
        const D2D1_RECT_F g0 = {pad, y, winW - pad, y + 60.0f};
        brushSettings->SetColor(rgba(kColPanel));
        rtSettings->FillRectangle(g0, brushSettings.ptr);
        brushSettings->SetColor(rgba(kColBorderSubtle));
        rtSettings->DrawRectangle(g0, brushSettings.ptr, 1.0f);

        drawText(rtSettings.ptr, d2d.fontSmall.ptr, brushSettings.ptr, "IR 会话库目录",
                 {g0.left + 12.0f, g0.top + 6.0f, g0.right - 12.0f, g0.top + 22.0f}, rgba(kColTextSecondary));
        const float dirW = (g0.right - g0.left) - 108.0f;
        drawSeamlessEditWell(rtSettings.ptr, brushSettings.ptr, editSetLibDir, g0.left + 12.0f, g0.top + 28.0f, dirW,
                             22.0f);
        positionEditInsideWell(editSetLibDir, scale, g0.left + 12.0f, g0.top + 28.0f, dirW, 22.0f, true);
        drawButton(rtSettings.ptr, d2d.fontSmall.ptr, brushSettings.ptr,
                   {g0.left + 18.0f + dirW, g0.top + 28.0f, g0.right - 12.0f, g0.top + 50.0f}, "浏览...", true, false,
                   rgba(kColAccent), settingsClicks,
                   [this]() {
                       const std::string dir = browseForFolder(hwndSettings, L"选择 IR 会话库目录");
                       if (!dir.empty()) controller->setSessionLibraryDirectory(dir);
                   },
                   hoverPtSettings, 1.0f, rgba(kColWell));

        y = g0.bottom + 10.0f;

        // Section 2: 实时渲染参数
        const D2D1_RECT_F g1 = {pad, y, winW - pad, y + 114.0f};
        brushSettings->SetColor(rgba(kColPanel));
        rtSettings->FillRectangle(g1, brushSettings.ptr);
        brushSettings->SetColor(rgba(kColBorderSubtle));
        rtSettings->DrawRectangle(g1, brushSettings.ptr, 1.0f);
        drawText(rtSettings.ptr, d2d.fontSmall.ptr, brushSettings.ptr, "实时渲染参数（下次启动渲染时生效）",
                 {g1.left + 12.0f, g1.top + 6.0f, g1.right - 12.0f, g1.top + 22.0f}, rgba(kColTextSecondary));

        float gy = g1.top + 28.0f;
        drawText(rtSettings.ptr, d2d.fontSmall.ptr, brushSettings.ptr, "Block Size",
                 {g1.left + 12.0f, gy, g1.left + 84.0f, gy + 22.0f}, rgba(kColTextSecondary));
        drawSeamlessEditWell(rtSettings.ptr, brushSettings.ptr, editSetBlock, g1.left + 86.0f, gy, 74.0f, 22.0f);
        positionEditInsideWell(editSetBlock, scale, g1.left + 86.0f, gy, 74.0f, 22.0f, true);

        // Quick block size presets
        float bx = g1.left + 168.0f;
        for (const char* blk : {"128", "256", "512", "1024"}) {
            const bool isCur = (st.realtimeBlockSize == blk);
            drawButton(rtSettings.ptr, d2d.fontSmall.ptr, brushSettings.ptr, {bx, gy, bx + 48.0f, gy + 22.0f}, blk,
                       true, isCur, rgba(kColAccent), settingsClicks,
                       [this, blk]() {
                           const auto cur = controller->snapshot();
                           controller->setRealtimeAdvancedParams(blk, cur.realtimeOutputTrimDB,
                                                                 cur.realtimePrefillBlocks);
                       },
                       hoverPtSettings, 0.0f, rgba(kColWell));
            bx += 50.0f;
        }

        gy += 28.0f;
        drawText(rtSettings.ptr, d2d.fontSmall.ptr, brushSettings.ptr, "Trim (dB)",
                 {g1.left + 12.0f, gy, g1.left + 84.0f, gy + 22.0f}, rgba(kColTextSecondary));
        drawSeamlessEditWell(rtSettings.ptr, brushSettings.ptr, editSetTrim, g1.left + 86.0f, gy, 74.0f, 22.0f);
        positionEditInsideWell(editSetTrim, scale, g1.left + 86.0f, gy, 74.0f, 22.0f, true);

        drawText(rtSettings.ptr, d2d.fontSmall.ptr, brushSettings.ptr, "Prefill Blocks",
                 {g1.left + 186.0f, gy, g1.left + 266.0f, gy + 22.0f}, rgba(kColTextSecondary));
        drawSeamlessEditWell(rtSettings.ptr, brushSettings.ptr, editSetPrefill, g1.left + 268.0f, gy, 74.0f, 22.0f);
        positionEditInsideWell(editSetPrefill, scale, g1.left + 268.0f, gy, 74.0f, 22.0f, true);

        y = g1.bottom + 10.0f;

        // Section 3: 测量默认参数
        const D2D1_RECT_F g2 = {pad, y, winW - pad, y + 66.0f};
        brushSettings->SetColor(rgba(kColPanel));
        rtSettings->FillRectangle(g2, brushSettings.ptr);
        brushSettings->SetColor(rgba(kColBorderSubtle));
        rtSettings->DrawRectangle(g2, brushSettings.ptr, 1.0f);
        drawText(rtSettings.ptr, d2d.fontSmall.ptr, brushSettings.ptr, "测量默认参数",
                 {g2.left + 12.0f, g2.top + 6.0f, g2.right - 12.0f, g2.top + 22.0f}, rgba(kColTextSecondary));

        gy = g2.top + 30.0f;
        float px = g2.left + 12.0f;
        drawText(rtSettings.ptr, d2d.fontSmall.ptr, brushSettings.ptr, "Sweep dB", {px, gy, px + 60.0f, gy + 22.0f},
                 rgba(kColTextSecondary));
        drawSeamlessEditWell(rtSettings.ptr, brushSettings.ptr, editSetSweepDB, px + 62.0f, gy, 62.0f, 22.0f);
        positionEditInsideWell(editSetSweepDB, scale, px + 62.0f, gy, 62.0f, 22.0f, true);
        px += 140.0f;
        drawText(rtSettings.ptr, d2d.fontSmall.ptr, brushSettings.ptr, "IR Len", {px, gy, px + 46.0f, gy + 22.0f},
                 rgba(kColTextSecondary));
        drawSeamlessEditWell(rtSettings.ptr, brushSettings.ptr, editSetIRLen, px + 48.0f, gy, 68.0f, 22.0f);
        positionEditInsideWell(editSetIRLen, scale, px + 48.0f, gy, 68.0f, 22.0f, true);
        px += 132.0f;
        drawText(rtSettings.ptr, d2d.fontSmall.ptr, brushSettings.ptr, "PrePeak", {px, gy, px + 54.0f, gy + 22.0f},
                 rgba(kColTextSecondary));
        drawSeamlessEditWell(rtSettings.ptr, brushSettings.ptr, editSetPrePeak, px + 56.0f, gy, 62.0f, 22.0f);
        positionEditInsideWell(editSetPrePeak, scale, px + 56.0f, gy, 62.0f, 22.0f, true);

        surfSettings.endFrame(ps);
    }

    // -----------------------------------------------------------------------
    // Paint Offline Render Window
    // -----------------------------------------------------------------------
    void paintOfflineRender(const PAINTSTRUCT& ps) {
        float scale = 1.0f, winW = 0.0f, winH = 0.0f;
        if (!surfOffline.beginFrame(hwndOffline, d2d.factory.ptr, ps, scale, winW, winH)) return;
        auto& rtOffline = surfOffline.rt;
        auto& brushOffline = surfOffline.brush;

        const AppStateSnapshot st = controller->snapshot();
        syncOfflineEditsFromState(st);

        rtOffline->Clear(rgba(kColCanvas));
        offlineClicks.clear();

        const float pad = 14.0f;
        float y = pad;
        drawText(rtOffline.ptr, d2d.fontHeading.ptr, brushOffline.ptr, "离线双耳渲染",
                 {pad, y, pad + 200.0f, y + 22.0f}, rgba(kColTextPrimary));
        y += 28.0f;

        const D2D1_RECT_F card = {pad, y, winW - pad, y + 158.0f};
        brushOffline->SetColor(rgba(kColPanel));
        rtOffline->FillRectangle(card, brushOffline.ptr);
        brushOffline->SetColor(rgba(kColBorderSubtle));
        rtOffline->DrawRectangle(card, brushOffline.ptr, 1.0f);

        const float lx = card.left + 14.0f;
        const float fx = lx + 78.0f;
        const float fw = (card.right - fx) - 104.0f;
        float oy = card.top + 14.0f;

        drawText(rtOffline.ptr, d2d.fontSmall.ptr, brushOffline.ptr, "源文件 (16ch)", {lx, oy, fx, oy + 22.0f},
                 rgba(kColTextSecondary));
        drawSeamlessEditWell(rtOffline.ptr, brushOffline.ptr, editOffSource, fx, oy, fw, 22.0f);
        positionEditInsideWell(editOffSource, scale, fx, oy, fw, 22.0f, true);
        drawButton(rtOffline.ptr, d2d.fontSmall.ptr, brushOffline.ptr,
                   {fx + fw + 8.0f, oy, card.right - 14.0f, oy + 22.0f}, "浏览...", true, false, rgba(kColAccent),
                   offlineClicks,
                   [this]() {
                       const std::string p = browseForWavFile(hwndOffline);
                       if (!p.empty()) controller->setSourceFilePath(p);
                   },
                   hoverPtOffline, 1.0f, rgba(kColWell));

        oy += 30.0f;
        drawText(rtOffline.ptr, d2d.fontSmall.ptr, brushOffline.ptr, "输出路径", {lx, oy, fx, oy + 22.0f},
                 rgba(kColTextSecondary));
        drawSeamlessEditWell(rtOffline.ptr, brushOffline.ptr, editOffOut, fx, oy, card.right - fx - 14.0f, 22.0f);
        positionEditInsideWell(editOffOut, scale, fx, oy, card.right - fx - 14.0f, 22.0f, true);

        oy += 34.0f;
        const bool canRender = controller->canRenderOffline();
        drawButton(rtOffline.ptr, d2d.fontSmall.ptr, brushOffline.ptr, {lx, oy, lx + 116.0f, oy + 26.0f},
                   "渲染双耳 WAV", canRender, false, rgba(kColAccent), offlineClicks,
                   [this]() { controller->renderBinaural(); }, hoverPtOffline, 1.0f,
                   canRender ? rgba(kColAccentIdle) : rgba(kColPanelSubtle));
        drawButton(rtOffline.ptr, d2d.fontSmall.ptr, brushOffline.ptr, {lx + 124.0f, oy, lx + 286.0f, oy + 26.0f},
                   st.isPlayingRendered ? "停止回放" : "用主输出设备回放", true, st.isPlayingRendered, rgba(kColGreen),
                   offlineClicks,
                   [this, st]() {
                       if (st.isPlayingRendered) controller->stopRenderedPlayback();
                       else controller->playRendered();
                   },
                   hoverPtOffline, 1.0f, rgba(kColWell));

        oy += 36.0f;
        const D2D1_RECT_F progBg = {lx, oy, card.right - 14.0f, oy + 6.0f};
        brushOffline->SetColor(rgba(kColWell));
        rtOffline->FillRectangle(progBg, brushOffline.ptr);
        brushOffline->SetColor(rgba(kColBorderSubtle));
        rtOffline->DrawRectangle(progBg, brushOffline.ptr, 1.0f);
        const float progW =
            (progBg.right - progBg.left) * static_cast<float>(std::clamp(st.renderProgress, 0.0, 1.0));
        if (progW > 0.5f) {
            brushOffline->SetColor(rgba(kColAccent));
            rtOffline->FillRectangle({progBg.left, progBg.top, progBg.left + progW, progBg.bottom}, brushOffline.ptr);
        }
        oy += 10.0f;
        drawText(rtOffline.ptr, d2d.fontSmall.ptr, brushOffline.ptr, st.renderStatus,
                 {lx, oy, card.right - 14.0f, oy + 18.0f}, rgba(kColTextSecondary));

        surfOffline.endFrame(ps);
    }

    // -----------------------------------------------------------------------
    // Paint Log Window
    // -----------------------------------------------------------------------
    void paintLog(const PAINTSTRUCT& ps) {
        float scale = 1.0f, winW = 0.0f, winH = 0.0f;
        if (!surfLog.beginFrame(hwndLog, d2d.factory.ptr, ps, scale, winW, winH)) return;
        auto& rtLog = surfLog.rt;
        auto& brushLog = surfLog.brush;

        const AppStateSnapshot st = controller->snapshot();

        rtLog->Clear(rgba(kColCanvas));
        logClicks.clear();

        const float pad = 14.0f;
        drawText(rtLog.ptr, d2d.fontHeading.ptr, brushLog.ptr, "运行日志", {pad, pad, pad + 180.0f, pad + 22.0f},
                 rgba(kColTextPrimary));

        const D2D1_RECT_F logBox = {pad, pad + 30.0f, winW - pad, winH - pad};
        brushLog->SetColor(rgba(kColWell));
        rtLog->FillRectangle(logBox, brushLog.ptr);
        brushLog->SetColor(rgba(kColBorderSubtle));
        rtLog->DrawRectangle(logBox, brushLog.ptr, 1.0f);

        std::string displayLog = st.logText.empty() ? "等待操作..." : st.logText;
        if (displayLog.size() > 3600) {
            const size_t cut = displayLog.find('\n', displayLog.size() - 3200);
            if (cut != std::string::npos) displayLog = displayLog.substr(cut + 1);
        }
        drawText(rtLog.ptr, d2d.fontMono.ptr, brushLog.ptr, displayLog,
                 {logBox.left + 10.0f, logBox.top + 8.0f, logBox.right - 10.0f, logBox.bottom - 8.0f},
                 rgba(kColTextSecondary), DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_WORD_WRAPPING_WRAP,
                 DWRITE_PARAGRAPH_ALIGNMENT_NEAR);

        surfLog.endFrame(ps);
    }

    // -----------------------------------------------------------------------
    // Input / Edit handlers
    // -----------------------------------------------------------------------
    void handleEditChanged(int id) {
        if (suppressingEditEvents) return;
        switch (id) {
        case EDIT_HT_YAW:
        case EDIT_HT_PITCH:
        case EDIT_HT_ROLL:
            controller->setHeadTrackingAngles(getWindowTextUtf8(editYaw), getWindowTextUtf8(editPitch),
                                              getWindowTextUtf8(editRoll));
            break;
        case EDIT_HT_OSC_PORT:
            controller->setHeadTrackingOSCPort(getWindowTextUtf8(editOSCPort), false);
            break;
        case EDIT_OFF_SOURCE:
            controller->setSourceFilePath(getWindowTextUtf8(editOffSource));
            break;
        case EDIT_OFF_OUT:
            controller->setRenderedFilePath(getWindowTextUtf8(editOffOut));
            break;
        case EDIT_MEAS_NAME:
            controller->setNewMeasurementSessionName(getWindowTextUtf8(editMeasName));
            break;
        case EDIT_MEAS_SR:
        case EDIT_MEAS_CH:
        case EDIT_MEAS_SWEEP:
        case EDIT_MEAS_LEAD:
        case EDIT_MEAS_TAIL:
        case EDIT_MEAS_FSTART:
        case EDIT_MEAS_FEND:
        case EDIT_MEAS_IRLEN:
        case EDIT_MEAS_PREPEAK:
        case EDIT_MEAS_SWEEPDB:
            controller->setMeasurementParams(
                getWindowTextUtf8(editMeasSR), getWindowTextUtf8(editMeasCh), getWindowTextUtf8(editMeasSweep),
                getWindowTextUtf8(editMeasLead), getWindowTextUtf8(editMeasTail), getWindowTextUtf8(editMeasFStart),
                getWindowTextUtf8(editMeasFEnd), getWindowTextUtf8(editMeasIRLen), getWindowTextUtf8(editMeasPrePeak),
                getWindowTextUtf8(editMeasSweepDB));
            break;
        case EDIT_SET_LIBDIR:
            controller->setSessionLibraryDirectory(getWindowTextUtf8(editSetLibDir));
            break;
        case EDIT_SET_BLOCK:
        case EDIT_SET_TRIM:
        case EDIT_SET_PREFILL:
            controller->setRealtimeAdvancedParams(getWindowTextUtf8(editSetBlock), getWindowTextUtf8(editSetTrim),
                                                  getWindowTextUtf8(editSetPrefill));
            break;
        case EDIT_SET_SWEEPDB:
        case EDIT_SET_IRLEN:
        case EDIT_SET_PREPEAK: {
            const auto st = controller->snapshot();
            controller->setMeasurementParams(st.sampleRate, st.channels, st.sweepSeconds, st.leadSilenceSeconds,
                                             st.tailSilenceSeconds, st.startFrequency, st.endFrequency,
                                             getWindowTextUtf8(editSetIRLen), getWindowTextUtf8(editSetPrePeak),
                                             getWindowTextUtf8(editSetSweepDB));
            break;
        }
        default:
            break;
        }
    }

    static bool isFocusInEditControl() {
        HWND focus = GetFocus();
        if (!focus) return false;
        wchar_t cls[32] = {};
        GetClassNameW(focus, cls, 32);
        return _wcsicmp(cls, L"EDIT") == 0;
    }

    // -----------------------------------------------------------------------
    // Window Procedures
    // -----------------------------------------------------------------------
    static LRESULT CALLBACK mainWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        Impl* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = reinterpret_cast<Impl*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(hwnd, msg, wParam, lParam);

        switch (msg) {
        case WM_CREATE: {
            self->hwndMain = hwnd;
            const MARGINS margins{0, 0, 1, 0};
            DwmExtendFrameIntoClientArea(hwnd, &margins);
            self->mainEditFont = createScaledEditFont(dpiForWindow(hwnd));
            self->editOSCPort = createSeamlessEdit(hwnd, EDIT_HT_OSC_PORT, self->mainEditFont, ES_CENTER);
            self->editYaw = createSeamlessEdit(hwnd, EDIT_HT_YAW, self->mainEditFont);
            self->editPitch = createSeamlessEdit(hwnd, EDIT_HT_PITCH, self->mainEditFont);
            self->editRoll = createSeamlessEdit(hwnd, EDIT_HT_ROLL, self->mainEditFont);
            SetTimer(hwnd, kUiRefreshTimerId, 33, nullptr);
            return 0;
        }
        case WM_NCCALCSIZE: {
            if (wParam == TRUE) {
                auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
                const RECT orig = params->rgrc[0];
                DefWindowProcW(hwnd, msg, wParam, lParam);
                if (IsZoomed(hwnd)) {
                    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                    MONITORINFO mi{};
                    mi.cbSize = sizeof(mi);
                    if (mon && GetMonitorInfoW(mon, &mi)) {
                        params->rgrc[0].top = mi.rcWork.top;
                        params->rgrc[0].left = std::max(params->rgrc[0].left, mi.rcWork.left);
                        params->rgrc[0].right = std::min(params->rgrc[0].right, mi.rcWork.right);
                        params->rgrc[0].bottom = std::min(params->rgrc[0].bottom, mi.rcWork.bottom);
                    }
                } else {
                    params->rgrc[0].top = orig.top + 1;
                }
                return 0;
            }
            break;
        }
        case WM_NCHITTEST: {
            const LRESULT defHit = DefWindowProcW(hwnd, msg, wParam, lParam);
            if (defHit != HTCLIENT) {
                return defHit;
            }
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ScreenToClient(hwnd, &pt);
            const float scale = dpiScaleForTargetOrWindow(hwnd, self->surfMain.rt.ptr);
            const float dipX = static_cast<float>(pt.x) / scale;
            const float dipY = static_cast<float>(pt.y) / scale;
            RECT cli{};
            GetClientRect(hwnd, &cli);
            const float dipW = static_cast<float>(cli.right - cli.left) / scale;

            if (!IsZoomed(hwnd)) {
                const int topEdgePx = std::max(4, static_cast<int>(std::lround(5.0f * scale)));
                const int cornerPx = std::max(8, static_cast<int>(std::lround(10.0f * scale)));
                if (pt.y < topEdgePx) {
                    if (pt.x < cornerPx) return HTTOPLEFT;
                    if (pt.x >= (cli.right - cli.left) - cornerPx) return HTTOPRIGHT;
                    return HTTOP;
                }
            }
            if (dipY >= 0.0f && dipY < Impl::kTitleBarDipH) {
                if (dipX >= self->titleMenuLeftDip && dipX < self->titleMenuRightDip) {
                    return HTCLIENT;
                }
                if (dipX >= dipW - 138.0f) {
                    return HTCLIENT;
                }
                return HTCAPTION;
            }
            return HTCLIENT;
        }
        case WM_NCMOUSEMOVE: {
            if (self->hoverPtMain.x > -500.0f) {
                self->hoverPtMain = {-1000.0f, -1000.0f};
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            break;
        }
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            const float scale = dpiScaleForWindow(hwnd);
            const RECT work = workAreaForWindow(hwnd);
            const LONG workW = std::max<LONG>(320, work.right - work.left);
            const LONG workH = std::max<LONG>(240, work.bottom - work.top);
            mmi->ptMinTrackSize.x = std::min<LONG>(workW, static_cast<LONG>(std::lround(900.0f * scale)));
            mmi->ptMinTrackSize.y = std::min<LONG>(workH, static_cast<LONG>(std::lround(560.0f * scale)));
            return 0;
        }
        case WM_DPICHANGED: {
            self->handleDpiChanged(hwnd, wParam, lParam, self->surfMain.rt.ptr, &self->mainEditFont, self->mainEdits());
            return 0;
        }
        case WM_SIZE: {
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_KEYDOWN: {
            if (!isFocusInEditControl()) {
                if (wParam == VK_SPACE) {
                    const auto st = self->controller->snapshot();
                    if (st.realtimeIsRunning) self->controller->stopRealtimeRender();
                    else if (self->controller->canStartRealtime()) self->controller->startRealtimeRender();
                    return 0;
                } else if (wParam == 'Z') {
                    self->controller->zeroHeadTracking();
                    return 0;
                } else if (wParam == 'M') {
                    const auto st = self->controller->snapshot();
                    self->controller->setMonitorMasterMuted(!st.monitorMasterMuted);
                    return 0;
                } else if (wParam == 'D') {
                    const auto st = self->controller->snapshot();
                    self->controller->setMonitorDimEnabled(!st.monitorDimEnabled);
                    return 0;
                }
            }
            break;
        }
        case WM_LBUTTONDOWN: {
            self->syncDpiBeforeHitTest(hwnd, self->surfMain.rt.ptr);
            const D2D1_POINT_2F ptDip = clientLParamToDip(hwnd, self->surfMain.rt.ptr, lParam);
            SetFocus(hwnd);
            if (pointInRect(ptDip.x, ptDip.y, self->headViewportRect)) {
                self->draggingHead = true;
                self->lastDragPt = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                SetCapture(hwnd);
                return 0;
            }
            for (auto it = self->mainClicks.rbegin(); it != self->mainClicks.rend(); ++it) {
                if (pointInRect(ptDip.x, ptDip.y, it->rect)) {
                    it->onClick();
                    break;
                }
            }
            return 0;
        }
        case WM_LBUTTONDBLCLK: {
            self->syncDpiBeforeHitTest(hwnd, self->surfMain.rt.ptr);
            const D2D1_POINT_2F ptDip = clientLParamToDip(hwnd, self->surfMain.rt.ptr, lParam);
            if (pointInRect(ptDip.x, ptDip.y, self->headViewportRect)) {
                self->orbitYaw = 0.28f;
                self->orbitPitch = 0.48f;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            break;
        }
        case WM_MOUSEMOVE: {
            if (!self->trackingMouseMain) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                self->trackingMouseMain = true;
            }
            if (self->draggingHead) {
                const float scale = dpiScaleForTargetOrWindow(hwnd, self->surfMain.rt.ptr);
                const POINT pt = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                const float dx = static_cast<float>(pt.x - self->lastDragPt.x) / scale;
                const float dy = static_cast<float>(pt.y - self->lastDragPt.y) / scale;
                self->lastDragPt = pt;
                self->orbitYaw += dx * 0.008f;
                self->orbitPitch = std::max(-0.20f, std::min(1.30f, self->orbitPitch + dy * 0.006f));
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            self->hoverPtMain = clientLParamToDip(hwnd, self->surfMain.rt.ptr, lParam);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_MOUSELEAVE: {
            self->trackingMouseMain = false;
            self->hoverPtMain = {-1000.0f, -1000.0f};
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_LBUTTONUP: {
            if (self->draggingHead) {
                self->draggingHead = false;
                ReleaseCapture();
                return 0;
            }
            break;
        }
        case WM_COMMAND: {
            if (HIWORD(wParam) == EN_CHANGE) {
                self->handleEditChanged(LOWORD(wParam));
            } else if (HIWORD(wParam) == EN_SETFOCUS || HIWORD(wParam) == EN_KILLFOCUS) {
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_CTLCOLOREDIT: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetTextColor(hdc, RGB(255, 255, 255));
            SetBkColor(hdc, RGB(7, 7, 7));
            return reinterpret_cast<LRESULT>(self->editBgBrush);
        }
        case WM_TIMER: {
            if (wParam == kUiRefreshTimerId) {
                const auto st = self->controller->snapshot();
                if (st.realtimeIsRunning || st.isMeasuring || st.isRendering || st.headTrackingOSCEnabled ||
                    self->anyMeterDecaying()) {
                    InvalidateRect(hwnd, nullptr, FALSE);
                    if (self->hwndMeas && st.isMeasuring) InvalidateRect(self->hwndMeas, nullptr, FALSE);
                    if (self->hwndOffline && st.isRendering) InvalidateRect(self->hwndOffline, nullptr, FALSE);
                }
            }
            return 0;
        }
        case WM_APP_STATE_CHANGED:
            self->invalidateAll();
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            self->paintMain(ps);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_DESTROY:
            KillTimer(hwnd, kUiRefreshTimerId);
            self->surfMain.resetAll();
            PostQuitMessage(0);
            return 0;
        default:
            break;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    static LRESULT CALLBACK measWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        Impl* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = reinterpret_cast<Impl*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(hwnd, msg, wParam, lParam);

        switch (msg) {
        case WM_CREATE: {
            self->hwndMeas = hwnd;
            self->measEditFont = createScaledEditFont(dpiForWindow(hwnd));
            self->editMeasName = createSeamlessEdit(hwnd, EDIT_MEAS_NAME, self->measEditFont);
            self->editMeasSR = createSeamlessEdit(hwnd, EDIT_MEAS_SR, self->measEditFont);
            self->editMeasCh = createSeamlessEdit(hwnd, EDIT_MEAS_CH, self->measEditFont);
            self->editMeasSweep = createSeamlessEdit(hwnd, EDIT_MEAS_SWEEP, self->measEditFont);
            self->editMeasLead = createSeamlessEdit(hwnd, EDIT_MEAS_LEAD, self->measEditFont);
            self->editMeasTail = createSeamlessEdit(hwnd, EDIT_MEAS_TAIL, self->measEditFont);
            self->editMeasFStart = createSeamlessEdit(hwnd, EDIT_MEAS_FSTART, self->measEditFont);
            self->editMeasFEnd = createSeamlessEdit(hwnd, EDIT_MEAS_FEND, self->measEditFont);
            self->editMeasIRLen = createSeamlessEdit(hwnd, EDIT_MEAS_IRLEN, self->measEditFont);
            self->editMeasPrePeak = createSeamlessEdit(hwnd, EDIT_MEAS_PREPEAK, self->measEditFont);
            self->editMeasSweepDB = createSeamlessEdit(hwnd, EDIT_MEAS_SWEEPDB, self->measEditFont);
            return 0;
        }
        case WM_DPICHANGED: {
            self->handleDpiChanged(hwnd, wParam, lParam, self->surfMeas.rt.ptr, &self->measEditFont,
                                   {self->editMeasName, self->editMeasSR, self->editMeasCh, self->editMeasSweep,
                                    self->editMeasLead, self->editMeasTail, self->editMeasFStart, self->editMeasFEnd,
                                    self->editMeasIRLen, self->editMeasPrePeak, self->editMeasSweepDB});
            return 0;
        }
        case WM_SIZE:
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_MOUSEMOVE:
            self->hoverPtMeas = clientLParamToDip(hwnd, self->surfMeas.rt.ptr, lParam);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_LBUTTONDOWN: {
            self->syncDpiBeforeHitTest(hwnd, self->surfMeas.rt.ptr);
            const D2D1_POINT_2F ptDip = clientLParamToDip(hwnd, self->surfMeas.rt.ptr, lParam);
            SetFocus(hwnd);
            for (auto it = self->measClicks.rbegin(); it != self->measClicks.rend(); ++it) {
                if (pointInRect(ptDip.x, ptDip.y, it->rect)) {
                    it->onClick();
                    break;
                }
            }
            return 0;
        }
        case WM_COMMAND:
            if (HIWORD(wParam) == EN_CHANGE) self->handleEditChanged(LOWORD(wParam));
            else if (HIWORD(wParam) == EN_SETFOCUS || HIWORD(wParam) == EN_KILLFOCUS) InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_CTLCOLOREDIT: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetTextColor(hdc, RGB(255, 255, 255));
            SetBkColor(hdc, RGB(7, 7, 7));
            return reinterpret_cast<LRESULT>(self->editBgBrush);
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            self->paintMeasurement(ps);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_DESTROY:
            self->surfMeas.resetAll();
            if (self->measEditFont) {
                DeleteObject(self->measEditFont);
                self->measEditFont = nullptr;
            }
            self->hwndMeas = nullptr;
            return 0;
        default:
            break;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    static LRESULT CALLBACK soloWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        Impl* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = reinterpret_cast<Impl*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(hwnd, msg, wParam, lParam);

        switch (msg) {
        case WM_DPICHANGED:
            self->handleDpiChanged(hwnd, wParam, lParam, self->surfSolo.rt.ptr, nullptr, {});
            return 0;
        case WM_SIZE:
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_MOUSEMOVE:
            self->hoverPtSolo = clientLParamToDip(hwnd, self->surfSolo.rt.ptr, lParam);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_LBUTTONDOWN: {
            self->syncDpiBeforeHitTest(hwnd, self->surfSolo.rt.ptr);
            const D2D1_POINT_2F ptDip = clientLParamToDip(hwnd, self->surfSolo.rt.ptr, lParam);
            for (auto it = self->soloClicks.rbegin(); it != self->soloClicks.rend(); ++it) {
                if (pointInRect(ptDip.x, ptDip.y, it->rect)) {
                    it->onClick();
                    break;
                }
            }
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            self->paintSoloGroup(ps);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_DESTROY:
            self->surfSolo.resetAll();
            self->hwndSolo = nullptr;
            return 0;
        default:
            break;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    static LRESULT CALLBACK settingsWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        Impl* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = reinterpret_cast<Impl*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(hwnd, msg, wParam, lParam);

        switch (msg) {
        case WM_CREATE:
            self->hwndSettings = hwnd;
            self->settingsEditFont = createScaledEditFont(dpiForWindow(hwnd));
            self->editSetLibDir = createSeamlessEdit(hwnd, EDIT_SET_LIBDIR, self->settingsEditFont);
            self->editSetBlock = createSeamlessEdit(hwnd, EDIT_SET_BLOCK, self->settingsEditFont);
            self->editSetTrim = createSeamlessEdit(hwnd, EDIT_SET_TRIM, self->settingsEditFont);
            self->editSetPrefill = createSeamlessEdit(hwnd, EDIT_SET_PREFILL, self->settingsEditFont);
            self->editSetSweepDB = createSeamlessEdit(hwnd, EDIT_SET_SWEEPDB, self->settingsEditFont);
            self->editSetIRLen = createSeamlessEdit(hwnd, EDIT_SET_IRLEN, self->settingsEditFont);
            self->editSetPrePeak = createSeamlessEdit(hwnd, EDIT_SET_PREPEAK, self->settingsEditFont);
            return 0;
        case WM_DPICHANGED: {
            self->handleDpiChanged(hwnd, wParam, lParam, self->surfSettings.rt.ptr, &self->settingsEditFont,
                                   {self->editSetLibDir, self->editSetBlock, self->editSetTrim, self->editSetPrefill,
                                    self->editSetSweepDB, self->editSetIRLen, self->editSetPrePeak});
            return 0;
        }
        case WM_SIZE:
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_MOUSEMOVE:
            self->hoverPtSettings = clientLParamToDip(hwnd, self->surfSettings.rt.ptr, lParam);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_LBUTTONDOWN: {
            self->syncDpiBeforeHitTest(hwnd, self->surfSettings.rt.ptr);
            const D2D1_POINT_2F ptDip = clientLParamToDip(hwnd, self->surfSettings.rt.ptr, lParam);
            SetFocus(hwnd);
            for (auto it = self->settingsClicks.rbegin(); it != self->settingsClicks.rend(); ++it) {
                if (pointInRect(ptDip.x, ptDip.y, it->rect)) {
                    it->onClick();
                    break;
                }
            }
            return 0;
        }
        case WM_COMMAND:
            if (HIWORD(wParam) == EN_CHANGE) self->handleEditChanged(LOWORD(wParam));
            else if (HIWORD(wParam) == EN_SETFOCUS || HIWORD(wParam) == EN_KILLFOCUS) InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_CTLCOLOREDIT: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetTextColor(hdc, RGB(255, 255, 255));
            SetBkColor(hdc, RGB(7, 7, 7));
            return reinterpret_cast<LRESULT>(self->editBgBrush);
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            self->paintGlobalSettings(ps);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_DESTROY:
            self->surfSettings.resetAll();
            if (self->settingsEditFont) {
                DeleteObject(self->settingsEditFont);
                self->settingsEditFont = nullptr;
            }
            self->hwndSettings = nullptr;
            return 0;
        default:
            break;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    static LRESULT CALLBACK offlineWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        Impl* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = reinterpret_cast<Impl*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(hwnd, msg, wParam, lParam);

        switch (msg) {
        case WM_CREATE:
            self->hwndOffline = hwnd;
            self->offlineEditFont = createScaledEditFont(dpiForWindow(hwnd));
            self->editOffSource = createSeamlessEdit(hwnd, EDIT_OFF_SOURCE, self->offlineEditFont);
            self->editOffOut = createSeamlessEdit(hwnd, EDIT_OFF_OUT, self->offlineEditFont);
            return 0;
        case WM_DPICHANGED:
            self->handleDpiChanged(hwnd, wParam, lParam, self->surfOffline.rt.ptr, &self->offlineEditFont,
                                   {self->editOffSource, self->editOffOut});
            return 0;
        case WM_SIZE:
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_MOUSEMOVE:
            self->hoverPtOffline = clientLParamToDip(hwnd, self->surfOffline.rt.ptr, lParam);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_LBUTTONDOWN: {
            self->syncDpiBeforeHitTest(hwnd, self->surfOffline.rt.ptr);
            const D2D1_POINT_2F ptDip = clientLParamToDip(hwnd, self->surfOffline.rt.ptr, lParam);
            SetFocus(hwnd);
            for (auto it = self->offlineClicks.rbegin(); it != self->offlineClicks.rend(); ++it) {
                if (pointInRect(ptDip.x, ptDip.y, it->rect)) {
                    it->onClick();
                    break;
                }
            }
            return 0;
        }
        case WM_COMMAND:
            if (HIWORD(wParam) == EN_CHANGE) self->handleEditChanged(LOWORD(wParam));
            else if (HIWORD(wParam) == EN_SETFOCUS || HIWORD(wParam) == EN_KILLFOCUS) InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_CTLCOLOREDIT: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetTextColor(hdc, RGB(255, 255, 255));
            SetBkColor(hdc, RGB(7, 7, 7));
            return reinterpret_cast<LRESULT>(self->editBgBrush);
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            self->paintOfflineRender(ps);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_DESTROY:
            self->surfOffline.resetAll();
            if (self->offlineEditFont) {
                DeleteObject(self->offlineEditFont);
                self->offlineEditFont = nullptr;
            }
            self->hwndOffline = nullptr;
            return 0;
        default:
            break;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    static LRESULT CALLBACK logWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        Impl* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = reinterpret_cast<Impl*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(hwnd, msg, wParam, lParam);

        switch (msg) {
        case WM_DPICHANGED:
            self->handleDpiChanged(hwnd, wParam, lParam, self->surfLog.rt.ptr, nullptr, {});
            return 0;
        case WM_SIZE:
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            self->paintLog(ps);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_DESTROY:
            self->surfLog.resetAll();
            self->hwndLog = nullptr;
            return 0;
        default:
            break;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
};

MainWindow::MainWindow(std::shared_ptr<AppController> controller) : impl_(new Impl(std::move(controller))) {}

MainWindow::~MainWindow() = default;

bool MainWindow::create(HINSTANCE hInstance, int nCmdShow) {
    impl_->hInstance = hInstance;
    if (!initD2DResources(impl_->d2d)) {
        return false;
    }

    impl_->editBgBrush = CreateSolidBrush(RGB(7, 7, 7));

    auto registerClass = [&](const wchar_t* name, WNDPROC proc) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
        wc.lpfnWndProc = proc;
        wc.hInstance = hInstance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszClassName = name;
        RegisterClassExW(&wc);
    };

    registerClass(L"IR16_MainWindow", Impl::mainWndProc);
    registerClass(L"IR16_MeasWindow", Impl::measWndProc);
    registerClass(L"IR16_SoloWindow", Impl::soloWndProc);
    registerClass(L"IR16_SettingsWindow", Impl::settingsWndProc);
    registerClass(L"IR16_OfflineWindow", Impl::offlineWndProc);
    registerClass(L"IR16_LogWindow", Impl::logWndProc);

    constexpr DWORD kMainStyle = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN | WS_CLIPSIBLINGS;
    const UINT sysDpi = GetDpiForSystem();
    const SIZE initOuter = outerSizeForClientDip(1060.0f, 640.0f, kMainStyle, 0, sysDpi);
    impl_->hwndMain = CreateWindowExW(0, L"IR16_MainWindow", L"16ch IR Renderer", kMainStyle,
                                      CW_USEDEFAULT, CW_USEDEFAULT, initOuter.cx, initOuter.cy, nullptr, nullptr,
                                      hInstance, impl_.get());
    if (!impl_->hwndMain) {
        return false;
    }

    const UINT actualDpi = dpiForWindow(impl_->hwndMain);
    SIZE actualOuter = outerSizeForClientDip(1060.0f, 640.0f, kMainStyle, 0, actualDpi);
    const RECT work = workAreaForWindow(impl_->hwndMain);
    actualOuter.cx = std::min<LONG>(actualOuter.cx, std::max<LONG>(320, work.right - work.left));
    actualOuter.cy = std::min<LONG>(actualOuter.cy, std::max<LONG>(240, work.bottom - work.top));
    SetWindowPos(impl_->hwndMain, nullptr, 0, 0, actualOuter.cx, actualOuter.cy,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    applyEditFontForDpi(impl_->mainEditFont, actualDpi, impl_->mainEdits());

    enableDarkTitleBar(impl_->hwndMain);

    HWND mainHwnd = impl_->hwndMain;
    impl_->controller->setStateChangedCallback([mainHwnd]() {
        if (mainHwnd && IsWindow(mainHwnd)) {
            PostMessageW(mainHwnd, WM_APP_STATE_CHANGED, 0, 0);
        }
    });

    ShowWindow(impl_->hwndMain, nCmdShow);
    UpdateWindow(impl_->hwndMain);
    return true;
}

int MainWindow::runMessageLoop() {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(GetActiveWindow(), &msg)) {
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

}  // namespace ir16
