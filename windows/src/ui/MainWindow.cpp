// MainWindow.cpp - Win32 + Direct2D/DirectWrite GUI with 5 collapsible cards,
// 4x5 9.1.6 audio monitor grid, software-projected 3D head-tracking viewport in Direct2D,
// and 3 independent popup windows (Measurement, Solo Group Settings, Global Settings).

#include "MainWindow.h"
#include "WaveFileIo.h"

#include <commdlg.h>
#include <d2d1.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

namespace ir16 {

namespace {

constexpr UINT WM_APP_STATE_CHANGED = WM_APP + 101;
constexpr UINT_PTR kUiRefreshTimerId = 1;

constexpr float kPi = 3.14159265358979323846f;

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

float dpiScaleForTargetOrWindow(HWND hwnd, ID2D1HwndRenderTarget* rt) {
    if (rt) {
        FLOAT dx = 0.0f, dy = 0.0f;
        rt->GetDpi(&dx, &dy);
        if (dx > 0.0f) return dx / 96.0f;
    }
    return dpiScaleForWindow(hwnd);
}

D2D1_POINT_2F clientLParamToDip(HWND hwnd, ID2D1HwndRenderTarget* rt, LPARAM lParam) {
    const float scale = dpiScaleForTargetOrWindow(hwnd, rt);
    return {static_cast<float>(GET_X_LPARAM(lParam)) / scale,
            static_cast<float>(GET_Y_LPARAM(lParam)) / scale};
}

HFONT createScaledEditFont(UINT dpi) {
    const int pxHeight = -MulDiv(14, static_cast<int>(dpi > 0 ? dpi : 96), 96);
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
    if (GetFocus() == hwnd) return;  // Do not clobber active user typing.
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
    if (peak <= 0.000001f) return "-inf";
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%.1f", 20.0f * std::log10(peak));
    return buf;
}

float normalizeMeter(float peak) {
    if (peak <= 0.0f) return 0.0f;
    const float db = std::max(-60.0f, std::min(6.0f, 20.0f * std::log10(peak)));
    return (db + 60.0f) / 66.0f;
}

D2D1_COLOR_F meterColor(float peak) {
    const float db = peak > 0.000001f ? 20.0f * std::log10(peak) : -120.0f;
    if (db > -3.0f) return rgba(0xEF4444);
    if (db > -12.0f) return rgba(0xEAB308);
    return rgba(0x22C55E);
}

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

// SceneKit Euler order (Z then Y then X extrinsic = X * Y * Z)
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

class Head3DMesh {
public:
    Head3DMesh() { build(); }

    void render(ID2D1Factory* factory, ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush,
                const D2D1_RECT_F& rect, double yawDeg, double pitchDeg, double rollDeg, bool active,
                float orbitYaw, float orbitPitch) const {
        rt->FillRectangle(rect, brushWithColor(brush, rgba(0x2E2E30)));

        const float rx = static_cast<float>(-pitchDeg * kPi / 180.0);
        const float ry = static_cast<float>(yawDeg * kPi / 180.0);
        const float rz = static_cast<float>(rollDeg * kPi / 180.0);

        // Camera rig matching AppEntry.swift: target (0, 0.50, 0), camera distance 4.25, ortho scale 2.0
        const Vec3 target{0.0f, 0.50f, 0.0f};
        Vec3 camOffset = rotX({0.0f, 0.0f, 4.25f}, orbitPitch);
        camOffset = rotY(camOffset, orbitYaw);
        const Vec3 camPos = target + camOffset;
        const Vec3 camForward = normalize3(target - camPos);
        Vec3 worldUp{0.0f, 1.0f, 0.0f};
        const Vec3 camRight = normalize3(cross3(camForward, worldUp));
        const Vec3 camUp = normalize3(cross3(camRight, camForward));

        auto toCam = [&](Vec3 w) -> Vec3 {
            const Vec3 d = w - camPos;
            return {dot3(d, camRight), dot3(d, camUp), dot3(d, camForward)};
        };

        const float w = rect.right - rect.left;
        const float h = rect.bottom - rect.top;
        const float cx = rect.left + w * 0.5f;
        const float cy = rect.top + h * 0.5f;
        const float pixelsPerUnit = h / 4.0f;  // orthographicScale = 2.0 -> half-height = 2.0

        auto project = [&](Vec3 c) -> D2D1_POINT_2F {
            return {cx + c.x * pixelsPerUnit, cy - c.y * pixelsPerUnit};
        };

        struct DrawTri {
            D2D1_POINT_2F p0, p1, p2;
            float depth;
            D2D1_COLOR_F color;
        };
        std::vector<DrawTri> drawList;
        drawList.reserve(roomTris_.size() + headTris_.size());

        const float roomAlphaScale = active ? 1.0f : 0.58f;
        for (const auto& t : roomTris_) {
            const Vec3 ca = toCam(t.a);
            const Vec3 cb = toCam(t.b);
            const Vec3 cc = toCam(t.c);
            D2D1_COLOR_F col = t.baseColor;
            col.a *= roomAlphaScale;
            drawList.push_back({project(ca), project(cb), project(cc), (ca.z + cb.z + cc.z) / 3.0f, col});
        }

        const Vec3 keyDir = normalize3({-1.8f, 2.2f, 2.8f});
        const Vec3 fillDir = normalize3({1.8f, 1.0f, 1.8f});

        for (const auto& t : headTris_) {
            const Vec3 wa = applyEulerXYZ(t.a, rx, ry, rz) * 1.18f;
            const Vec3 wb = applyEulerXYZ(t.b, rx, ry, rz) * 1.18f;
            const Vec3 wc = applyEulerXYZ(t.c, rx, ry, rz) * 1.18f;
            const Vec3 ca = toCam(wa);
            const Vec3 cb = toCam(wb);
            const Vec3 cc = toCam(wc);

            const Vec3 normalCam = cross3(cb - ca, cc - ca);
            if (!t.doubleSided && normalCam.z > 0.0f) {
                continue;  // back-face cull (camForward is +Z)
            }

            const Vec3 normalW = normalize3(cross3(wb - wa, wc - wa));
            float shade = 1.0f;
            if (!t.unlit) {
                const float k = std::max(0.0f, dot3(normalW, keyDir));
                const float f = std::max(0.0f, dot3(normalW, fillDir));
                shade = std::min(1.05f, 0.24f + 0.68f * k + 0.22f * f);
            }
            const float headTint = active ? 1.0f : 0.72f;
            D2D1_COLOR_F col{t.baseColor.r * shade * headTint, t.baseColor.g * shade * headTint,
                             t.baseColor.b * shade * headTint, t.baseColor.a};
            drawList.push_back({project(ca), project(cb), project(cc), (ca.z + cb.z + cc.z) / 3.0f, col});
        }

        // Painter's algorithm: farthest (+Z in cam space) drawn first
        std::sort(drawList.begin(), drawList.end(),
                  [](const DrawTri& x, const DrawTri& y) { return x.depth > y.depth; });

        rt->PushAxisAlignedClip(rect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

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

        // Room wireframe edges
        const D2D1_COLOR_F edgeCol = rgba(0xC7C7CC, active ? 0.85f : 0.48f);
        ID2D1SolidColorBrush* edgeBrush = brushWithColor(brush, edgeCol);
        for (const auto& e : roomEdges_) {
            const Vec3 ca = toCam(e.first);
            const Vec3 cb = toCam(e.second);
            rt->DrawLine(project(ca), project(cb), edgeBrush, 1.15f);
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
                if (i != 0) out.push_back({p0, p2, p3, col, false, false});
                if (i + 1 != stacks) out.push_back({p0, p1, p2, col, false, false});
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
            addQuad(out, b0, b1, t1, t0, col);
        }
    }

    void addNoseCone(std::vector<Tri3D>& out, Vec3 baseCenter, float radius, float length, D2D1_COLOR_F col,
                     int slices = 12) {
        const Vec3 tip{baseCenter.x, baseCenter.y, baseCenter.z + length};
        for (int i = 0; i < slices; ++i) {
            const float a0 = 2.0f * kPi * static_cast<float>(i) / static_cast<float>(slices);
            const float a1 = 2.0f * kPi * static_cast<float>(i + 1) / static_cast<float>(slices);
            const Vec3 p0{baseCenter.x + radius * std::cos(a0), baseCenter.y + radius * std::sin(a0), baseCenter.z};
            const Vec3 p1{baseCenter.x + radius * std::cos(a1), baseCenter.y + radius * std::sin(a1), baseCenter.z};
            out.push_back({p0, p1, tip, col, false, false});
        }
    }

    void build() {
        // Room box: width 3.35, height 1.78, length 2.65, centerY 0.38
        const float hx = 3.35f * 0.5f;
        const float hy = 1.78f * 0.5f;
        const float hz = 2.65f * 0.5f;
        const float cy = 0.38f;
        const float y0 = cy - hy;
        const float y1 = cy + hy;

        addQuad(roomTris_, {-hx, y0, -hz}, {hx, y0, -hz}, {hx, y0, hz}, {-hx, y0, hz},
                D2D1::ColorF(0.68f, 0.68f, 0.70f, 0.22f), true, true);  // floor
        addQuad(roomTris_, {-hx, y1, -hz}, {hx, y1, -hz}, {hx, y1, hz}, {-hx, y1, hz},
                D2D1::ColorF(0.68f, 0.68f, 0.70f, 0.08f), true, true);  // ceiling
        addQuad(roomTris_, {-hx, y0, -hz}, {hx, y0, -hz}, {hx, y1, -hz}, {-hx, y1, -hz},
                D2D1::ColorF(0.68f, 0.68f, 0.70f, 0.16f), true, true);  // front
        addQuad(roomTris_, {-hx, y0, hz}, {hx, y0, hz}, {hx, y1, hz}, {-hx, y1, hz},
                D2D1::ColorF(0.68f, 0.68f, 0.70f, 0.10f), true, true);  // back
        addQuad(roomTris_, {-hx, y0, -hz}, {-hx, y0, hz}, {-hx, y1, hz}, {-hx, y1, -hz},
                D2D1::ColorF(0.68f, 0.68f, 0.70f, 0.14f), true, true);  // left
        addQuad(roomTris_, {hx, y0, -hz}, {hx, y0, hz}, {hx, y1, hz}, {hx, y1, -hz},
                D2D1::ColorF(0.68f, 0.68f, 0.70f, 0.14f), true, true);  // right

        const Vec3 c[8] = {{-hx, y0, -hz}, {hx, y0, -hz}, {hx, y0, hz}, {-hx, y0, hz},
                           {-hx, y1, -hz}, {hx, y1, -hz}, {hx, y1, hz}, {-hx, y1, hz}};
        const int idx[12][2] = {{0, 1}, {1, 2}, {2, 3}, {3, 0}, {4, 5}, {5, 6},
                                {6, 7}, {7, 4}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
        for (const auto& pair : idx) {
            roomEdges_.push_back({c[pair[0]], c[pair[1]]});
        }

        const D2D1_COLOR_F headColor = D2D1::ColorF(0.78f, 0.78f, 0.76f, 1.0f);
        const D2D1_COLOR_F accentOrange = D2D1::ColorF(0.96f, 0.62f, 0.22f, 1.0f);
        addEllipsoid(headTris_, {0.0f, 0.74f, 0.0f}, {0.27f * 0.86f, 0.27f * 1.12f, 0.27f * 0.82f}, headColor, 10, 16);
        addBox(headTris_, {0.0f, 0.48f, 0.02f}, {0.16f, 0.11f, 0.15f}, headColor);
        addCylinder(headTris_, {0.0f, 0.25f, -0.02f}, 0.13f, 0.34f, headColor, 12);
        addNoseCone(headTris_, {0.0f, 0.70f, 0.19f}, 0.055f, 0.17f, accentOrange, 12);
        // Ears + orange inner highlight
        addEllipsoid(headTris_, {-0.25f, 0.70f, 0.0f}, {0.075f * 0.62f, 0.075f * 1.15f, 0.075f * 0.32f}, headColor, 6, 8);
        addEllipsoid(headTris_, {0.25f, 0.70f, 0.0f}, {0.075f * 0.62f, 0.075f * 1.15f, 0.075f * 0.32f}, headColor, 6, 8);
        addEllipsoid(headTris_, {-0.268f, 0.70f, 0.004f}, {0.015f, 0.044f, 0.024f}, accentOrange, 5, 8);
        addEllipsoid(headTris_, {0.268f, 0.70f, 0.004f}, {0.015f, 0.044f, 0.024f}, accentOrange, 5, 8);
    }

    std::vector<Tri3D> roomTris_;
    std::vector<std::pair<Vec3, Vec3>> roomEdges_;
    std::vector<Tri3D> headTris_;
};

// ---------------------------------------------------------------------------
// Immediate-mode UI hit-test primitives
// ---------------------------------------------------------------------------
struct ClickTarget {
    D2D1_RECT_F rect{};
    std::function<void()> onClick;
};

bool pointInRect(float x, float y, const D2D1_RECT_F& r) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

D2D1_ROUNDED_RECT roundedRect(float l, float t, float r, float b, float radius = 6.0f) {
    return D2D1::RoundedRect(D2D1::RectF(l, t, r, b), radius, radius);
}

enum EditId {
    EDIT_LIB_DIR = 1001,
    EDIT_BLOCK_SIZE,
    EDIT_HT_YAW,
    EDIT_HT_PITCH,
    EDIT_HT_ROLL,
    EDIT_HT_OSC_PORT,
    EDIT_SOURCE_PATH,
    EDIT_RENDER_OUT_PATH,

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

    // Global settings edits
    EDIT_SET_BLOCK = 3001,
    EDIT_SET_TRIM,
    EDIT_SET_PREFILL,
    EDIT_SET_SWEEPDB,
    EDIT_SET_IRLEN,
    EDIT_SET_PREPEAK,
};

struct D2DResources {
    ComPtr<ID2D1Factory> factory;
    ComPtr<IDWriteFactory> dwrite;
    ComPtr<IDWriteTextFormat> fontTitle;
    ComPtr<IDWriteTextFormat> fontHeading;
    ComPtr<IDWriteTextFormat> fontBody;
    ComPtr<IDWriteTextFormat> fontSmall;
    ComPtr<IDWriteTextFormat> fontMono;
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
    auto makeFont = [&](const wchar_t* family, float size, DWRITE_FONT_WEIGHT weight, IDWriteTextFormat** out) {
        res.dwrite->CreateTextFormat(family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                     size, L"zh-cn", out);
        if (*out) {
            (*out)->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    };
    makeFont(L"Microsoft YaHei UI", 18.0f, DWRITE_FONT_WEIGHT_BOLD, res.fontTitle.put());
    makeFont(L"Microsoft YaHei UI", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, res.fontHeading.put());
    makeFont(L"Microsoft YaHei UI", 12.5f, DWRITE_FONT_WEIGHT_NORMAL, res.fontBody.put());
    makeFont(L"Microsoft YaHei UI", 11.0f, DWRITE_FONT_WEIGHT_NORMAL, res.fontSmall.put());
    makeFont(L"Consolas", 11.5f, DWRITE_FONT_WEIGHT_NORMAL, res.fontMono.put());
    makeFont(L"Microsoft YaHei UI", 11.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, res.fontCenterSmall.put());
    if (res.fontCenterSmall) {
        res.fontCenterSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    if (res.fontMono) {
        res.fontMono->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    }
    return true;
}

void drawText(ID2D1RenderTarget* rt, IDWriteTextFormat* fmt, ID2D1SolidColorBrush* brush, const std::string& utf8,
              const D2D1_RECT_F& rect, D2D1_COLOR_F color,
              DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING,
              DWRITE_WORD_WRAPPING wrap = DWRITE_WORD_WRAPPING_NO_WRAP) {
    if (!fmt || !brush) return;
    const std::wstring w = utf8ToWide(utf8);
    fmt->SetTextAlignment(align);
    fmt->SetWordWrapping(wrap);
    brush->SetColor(color);
    rt->DrawTextW(w.c_str(), static_cast<UINT32>(w.size()), fmt, rect, brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void drawButton(ID2D1RenderTarget* rt, IDWriteTextFormat* fmt, ID2D1SolidColorBrush* brush, const D2D1_RECT_F& r,
                const std::string& label, bool enabled, bool active, D2D1_COLOR_F activeFill,
                std::vector<ClickTarget>& clicks, std::function<void()> onClick, float radius = 5.0f) {
    D2D1_COLOR_F bg = active ? activeFill : (enabled ? rgba(0x3A3F47) : rgba(0x2B2E34));
    D2D1_COLOR_F border = active ? activeFill : rgba(0x525864, enabled ? 0.9f : 0.4f);
    D2D1_COLOR_F textCol = active ? rgba(0x111317) : (enabled ? rgba(0xF1F3F5) : rgba(0x7A808A));
    if (active && (activeFill.r < 0.45f && activeFill.g < 0.45f)) {
        textCol = rgba(0xFFFFFF);
    }
    brush->SetColor(bg);
    rt->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), brush);
    brush->SetColor(border);
    rt->DrawRoundedRectangle(D2D1::RoundedRect(r, radius, radius), brush, 1.0f);
    drawText(rt, fmt, brush, label, r, textCol, DWRITE_TEXT_ALIGNMENT_CENTER);
    if (enabled && onClick) {
        clicks.push_back({r, std::move(onClick)});
    }
}

void drawDropdownButton(ID2D1RenderTarget* rt, IDWriteTextFormat* fmt, ID2D1SolidColorBrush* brush,
                        const D2D1_RECT_F& r, const std::string& text, bool enabled,
                        std::vector<ClickTarget>& clicks, std::function<void()> onClick) {
    brush->SetColor(enabled ? rgba(0x23262B) : rgba(0x1E2024));
    rt->FillRoundedRectangle(D2D1::RoundedRect(r, 5.0f, 5.0f), brush);
    brush->SetColor(rgba(0x4E5460, enabled ? 0.9f : 0.4f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(r, 5.0f, 5.0f), brush, 1.0f);

    D2D1_RECT_F textRect = {r.left + 8.0f, r.top, r.right - 22.0f, r.bottom};
    drawText(rt, fmt, brush, text.empty() ? "(无)" : text, textRect, enabled ? rgba(0xE8EAEE) : rgba(0x7A808A));

    D2D1_RECT_F arrowRect = {r.right - 20.0f, r.top, r.right - 4.0f, r.bottom};
    drawText(rt, fmt, brush, "▾", arrowRect, enabled ? rgba(0xB0B7C3) : rgba(0x60656E),
             DWRITE_TEXT_ALIGNMENT_CENTER);
    if (enabled && onClick) {
        clicks.push_back({r, std::move(onClick)});
    }
}

void drawCheckbox(ID2D1RenderTarget* rt, IDWriteTextFormat* fmt, ID2D1SolidColorBrush* brush, const D2D1_RECT_F& r,
                  const std::string& label, bool checked, std::vector<ClickTarget>& clicks,
                  std::function<void()> onClick) {
    const float boxSize = 15.0f;
    const float by = r.top + ((r.bottom - r.top) - boxSize) * 0.5f;
    const D2D1_RECT_F box = {r.left, by, r.left + boxSize, by + boxSize};
    brush->SetColor(checked ? rgba(0x3B82F6) : rgba(0x23262B));
    rt->FillRoundedRectangle(D2D1::RoundedRect(box, 3.0f, 3.0f), brush);
    brush->SetColor(checked ? rgba(0x60A5FA) : rgba(0x555B66));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(box, 3.0f, 3.0f), brush, 1.0f);
    if (checked) {
        drawText(rt, fmt, brush, "✓", box, rgba(0xFFFFFF), DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    if (!label.empty()) {
        drawText(rt, fmt, brush, label, {box.right + 6.0f, r.top, r.right, r.bottom}, rgba(0xE8EAEE));
    }
    if (onClick) {
        clicks.push_back({r, std::move(onClick)});
    }
}

void drawVerticalMeter(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush, const D2D1_RECT_F& r, float peak) {
    brush->SetColor(rgba(0x141619));
    rt->FillRoundedRectangle(D2D1::RoundedRect(r, 4.0f, 4.0f), brush);
    const float norm = normalizeMeter(peak);
    if (norm > 0.0f) {
        const float h = (r.bottom - r.top) * norm;
        const D2D1_RECT_F fill = {r.left, r.bottom - h, r.right, r.bottom};
        brush->SetColor(meterColor(peak));
        rt->FillRoundedRectangle(D2D1::RoundedRect(fill, 4.0f, 4.0f), brush);
    }
    brush->SetColor(rgba(0x4E5460, 0.6f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(r, 4.0f, 4.0f), brush, 1.0f);
}

void showSelectionMenu(HWND owner, ID2D1HwndRenderTarget* rt, float dipX, float dipY,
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

HWND createDarkEdit(HWND parent, int id, HFONT font) {
    HWND h = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | WS_BORDER,
                             0, 0, 100, 22, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                             GetModuleHandleW(nullptr), nullptr);
    if (h && font) {
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    }
    return h;
}

void positionEditDip(HWND edit, float scale, float l, float t, float w, float h, bool visible) {
    if (!edit) return;
    if (!visible) {
        if (IsWindowVisible(edit)) {
            ShowWindow(edit, SW_HIDE);
        }
        return;
    }
    const int px = static_cast<int>(std::lround(l * scale));
    const int py = static_cast<int>(std::lround(t * scale));
    const int pw = static_cast<int>(std::lround(w * scale));
    const int ph = static_cast<int>(std::lround(h * scale));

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

const char* kSpeakerNames[16] = {"L",  "R",  "C",   "LFE", "Ls",  "Rs",  "Lrs", "Rrs",
                                 "Lw", "Rw", "Ltf", "Rtf", "Ltm", "Rtm", "Ltr", "Rtr"};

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
    HBRUSH editBgBrush = nullptr;

    // Main window
    HWND hwndMain = nullptr;
    ComPtr<ID2D1HwndRenderTarget> rtMain;
    ComPtr<ID2D1SolidColorBrush> brushMain;
    std::vector<ClickTarget> mainClicks;
    float scrollY = 0.0f;
    float contentHeight = 900.0f;

    bool showRealtime = true;
    bool showMonitor = true;
    bool showHeadTracking = true;
    bool showOfflineRender = false;
    bool showLog = false;
    bool showHeadTrackingDebug = false;

    // Main window native edits
    HWND editLibDir = nullptr;
    HWND editBlockSize = nullptr;
    HWND editYaw = nullptr;
    HWND editPitch = nullptr;
    HWND editRoll = nullptr;
    HWND editOSCPort = nullptr;
    HWND editSourcePath = nullptr;
    HWND editRenderOutPath = nullptr;
    bool suppressingEditEvents = false;

    // 3D viewport orbit state
    D2D1_RECT_F headViewportRect{};
    bool draggingHead = false;
    POINT lastDragPt{};
    float orbitYaw = -0.46f;
    float orbitPitch = -0.20f;

    // Popup: Measurement Window
    HWND hwndMeas = nullptr;
    ComPtr<ID2D1HwndRenderTarget> rtMeas;
    ComPtr<ID2D1SolidColorBrush> brushMeas;
    std::vector<ClickTarget> measClicks;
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

    // Popup: Solo Group Window
    HWND hwndSolo = nullptr;
    ComPtr<ID2D1HwndRenderTarget> rtSolo;
    ComPtr<ID2D1SolidColorBrush> brushSolo;
    std::vector<ClickTarget> soloClicks;

    // Popup: Global Settings Window
    HWND hwndSettings = nullptr;
    ComPtr<ID2D1HwndRenderTarget> rtSettings;
    ComPtr<ID2D1SolidColorBrush> brushSettings;
    std::vector<ClickTarget> settingsClicks;
    HWND editSetBlock = nullptr;
    HWND editSetTrim = nullptr;
    HWND editSetPrefill = nullptr;
    HWND editSetSweepDB = nullptr;
    HWND editSetIRLen = nullptr;
    HWND editSetPrePeak = nullptr;

    explicit Impl(std::shared_ptr<AppController> ctrl) : controller(std::move(ctrl)) {}

    ~Impl() {
        if (mainEditFont) DeleteObject(mainEditFont);
        if (measEditFont) DeleteObject(measEditFont);
        if (settingsEditFont) DeleteObject(settingsEditFont);
        if (editBgBrush) DeleteObject(editBgBrush);
    }

    void syncTargetToWindow(HWND hwnd, ID2D1HwndRenderTarget* rt) {
        if (!hwnd || !rt) return;
        const UINT dpi = dpiForWindow(hwnd);
        FLOAT curDx = 0.0f, curDy = 0.0f;
        rt->GetDpi(&curDx, &curDy);
        const float targetDpi = static_cast<float>(dpi);
        if (std::abs(curDx - targetDpi) > 0.1f || std::abs(curDy - targetDpi) > 0.1f) {
            rt->SetDpi(targetDpi, targetDpi);
        }
        RECT rc{};
        if (GetClientRect(hwnd, &rc)) {
            const UINT32 pxW = static_cast<UINT32>(std::max<LONG>(1, rc.right - rc.left));
            const UINT32 pxH = static_cast<UINT32>(std::max<LONG>(1, rc.bottom - rc.top));
            const D2D1_SIZE_U curPx = rt->GetPixelSize();
            if (curPx.width != pxW || curPx.height != pxH) {
                rt->Resize(D2D1::SizeU(pxW, pxH));
            }
        }
    }

    void ensureTarget(HWND hwnd, ComPtr<ID2D1HwndRenderTarget>& rt, ComPtr<ID2D1SolidColorBrush>& brush) {
        if (!rt) {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            D2D1_SIZE_U size = D2D1::SizeU(static_cast<UINT32>(std::max<LONG>(1, rc.right - rc.left)),
                                            static_cast<UINT32>(std::max<LONG>(1, rc.bottom - rc.top)));
            D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties();
            const float dpi = static_cast<float>(dpiForWindow(hwnd));
            props.dpiX = dpi;
            props.dpiY = dpi;
            d2d.factory->CreateHwndRenderTarget(props, D2D1::HwndRenderTargetProperties(hwnd, size), rt.put());
            if (rt) {
                rt->CreateSolidColorBrush(rgba(0xFFFFFF), brush.put());
            }
        } else {
            syncTargetToWindow(hwnd, rt.ptr);
        }
    }

    void handleDpiChanged(HWND hwnd, WPARAM wParam, LPARAM lParam, ID2D1HwndRenderTarget* rt, HFONT* fontSlot,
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
        if (rt) {
            syncTargetToWindow(hwnd, rt);
        }
        RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
    }

    void syncDpiBeforeHitTest(HWND hwnd, ID2D1HwndRenderTarget* rt) {
        if (!rt) return;
        FLOAT dx = 0.0f, dy = 0.0f;
        rt->GetDpi(&dx, &dy);
        if (std::abs(dx - static_cast<float>(dpiForWindow(hwnd))) > 0.5f) {
            syncTargetToWindow(hwnd, rt);
            RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        }
    }

    std::vector<HWND> mainEdits() const {
        return {editLibDir, editBlockSize, editYaw, editPitch, editRoll, editOSCPort, editSourcePath,
                editRenderOutPath};
    }

    void invalidateAll() {
        if (hwndMain) InvalidateRect(hwndMain, nullptr, FALSE);
        if (hwndMeas && IsWindowVisible(hwndMeas)) InvalidateRect(hwndMeas, nullptr, FALSE);
        if (hwndSolo && IsWindowVisible(hwndSolo)) InvalidateRect(hwndSolo, nullptr, FALSE);
        if (hwndSettings && IsWindowVisible(hwndSettings)) InvalidateRect(hwndSettings, nullptr, FALSE);
    }

    void syncMainEditsFromState(const AppStateSnapshot& st) {
        suppressingEditEvents = true;
        setWindowTextUtf8IfDifferent(editLibDir, st.sessionLibraryDirectory);
        setWindowTextUtf8IfDifferent(editBlockSize, st.realtimeBlockSize);
        setWindowTextUtf8IfDifferent(editYaw, st.headTrackingYaw);
        setWindowTextUtf8IfDifferent(editPitch, st.headTrackingPitch);
        setWindowTextUtf8IfDifferent(editRoll, st.headTrackingRoll);
        setWindowTextUtf8IfDifferent(editOSCPort, st.headTrackingOSCPort);
        setWindowTextUtf8IfDifferent(editSourcePath, st.sourceFilePath);
        setWindowTextUtf8IfDifferent(editRenderOutPath, st.renderedFilePath);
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
        setWindowTextUtf8IfDifferent(editSetBlock, st.realtimeBlockSize);
        setWindowTextUtf8IfDifferent(editSetTrim, st.realtimeOutputTrimDB);
        setWindowTextUtf8IfDifferent(editSetPrefill, st.realtimePrefillBlocks);
        setWindowTextUtf8IfDifferent(editSetSweepDB, st.sweepLevelDB);
        setWindowTextUtf8IfDifferent(editSetIRLen, st.irLength);
        setWindowTextUtf8IfDifferent(editSetPrePeak, st.prePeakSamples);
        suppressingEditEvents = false;
    }

    // -----------------------------------------------------------------------
    // Open popup windows
    // -----------------------------------------------------------------------
    void openMeasurementWindow() {
        if (hwndMeas && IsWindow(hwndMeas)) {
            ShowWindow(hwndMeas, SW_SHOWNORMAL);
            SetForegroundWindow(hwndMeas);
            return;
        }
        const DWORD style = WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX;
        const RECT rc = centeredWindowRectForPopup(hwndMain, 748.0f, 354.0f, style, 0);
        hwndMeas = CreateWindowExW(0, L"IR16_MeasWindow", L"IR 测量", style, rc.left, rc.top, rc.right - rc.left,
                                   rc.bottom - rc.top, hwndMain, nullptr, hInstance, this);
        enableDarkTitleBar(hwndMeas);
        ShowWindow(hwndMeas, SW_SHOWNORMAL);
        UpdateWindow(hwndMeas);
    }

    void openSoloGroupWindow() {
        if (hwndSolo && IsWindow(hwndSolo)) {
            ShowWindow(hwndSolo, SW_SHOWNORMAL);
            SetForegroundWindow(hwndSolo);
            return;
        }
        const DWORD style = WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX;
        const RECT rc = centeredWindowRectForPopup(hwndMain, 480.0f, 456.0f, style, 0);
        hwndSolo = CreateWindowExW(0, L"IR16_SoloWindow", L"Solo Group 设置", style, rc.left, rc.top,
                                   rc.right - rc.left, rc.bottom - rc.top, hwndMain, nullptr, hInstance, this);
        enableDarkTitleBar(hwndSolo);
        ShowWindow(hwndSolo, SW_SHOWNORMAL);
        UpdateWindow(hwndSolo);
    }

    void openGlobalSettingsWindow() {
        if (hwndSettings && IsWindow(hwndSettings)) {
            ShowWindow(hwndSettings, SW_SHOWNORMAL);
            SetForegroundWindow(hwndSettings);
            return;
        }
        const DWORD style = WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX;
        const RECT rc = centeredWindowRectForPopup(hwndMain, 444.0f, 252.0f, style, 0);
        hwndSettings = CreateWindowExW(0, L"IR16_SettingsWindow", L"全局设置", style, rc.left, rc.top,
                                       rc.right - rc.left, rc.bottom - rc.top, hwndMain, nullptr, hInstance, this);
        enableDarkTitleBar(hwndSettings);
        ShowWindow(hwndSettings, SW_SHOWNORMAL);
        UpdateWindow(hwndSettings);
    }

    // -----------------------------------------------------------------------
    // Paint Main Window
    // -----------------------------------------------------------------------
    void paintMain() {
        ensureTarget(hwndMain, rtMain, brushMain);
        if (!rtMain || !brushMain) return;

        const AppStateSnapshot st = controller->snapshot();
        syncMainEditsFromState(st);

        const float scale = dpiScaleForTargetOrWindow(hwndMain, rtMain.ptr);
        const D2D1_SIZE_F size = rtMain->GetSize();
        const float winW = size.width;
        const float winH = size.height;

        rtMain->BeginDraw();
        rtMain->Clear(rgba(0x181A1E));
        mainClicks.clear();

        const float pad = 14.0f;
        const float cardW = std::max(720.0f, winW - pad * 2.0f);
        float y = pad - scrollY;

        // Title + alert banner
        drawText(rtMain.ptr, d2d.fontTitle.ptr, brushMain.ptr, "16ch IR Renderer",
                 {pad, y, pad + 320.0f, y + 28.0f}, rgba(0xF5F7FA));
        if (!st.lastAlertMessage.empty()) {
            const D2D1_RECT_F alertRect = {pad + 220.0f, y, pad + cardW, y + 28.0f};
            brushMain->SetColor(rgba(0x7F1D1D, 0.85f));
            rtMain->FillRoundedRectangle(D2D1::RoundedRect(alertRect, 5.0f, 5.0f), brushMain.ptr);
            drawText(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, "⚠ " + st.lastAlertMessage + " (点击关闭)",
                     {alertRect.left + 8.0f, alertRect.top, alertRect.right - 8.0f, alertRect.bottom}, rgba(0xFCA5A5));
            mainClicks.push_back({alertRect, [this]() { controller->clearAlertMessage(); }});
        }
        y += 36.0f;

        auto drawCardHeader = [&](const std::string& title, bool& expanded, float bodyH) -> float {
            const float headerH = 34.0f;
            const float totalH = expanded ? (headerH + bodyH + 10.0f) : headerH;
            const D2D1_RECT_F cardRect = {pad, y, pad + cardW, y + totalH};
            brushMain->SetColor(rgba(0x22252A));
            rtMain->FillRoundedRectangle(D2D1::RoundedRect(cardRect, 8.0f, 8.0f), brushMain.ptr);
            brushMain->SetColor(rgba(0x363B44));
            rtMain->DrawRoundedRectangle(D2D1::RoundedRect(cardRect, 8.0f, 8.0f), brushMain.ptr, 1.0f);

            const D2D1_RECT_F hdrRect = {pad + 10.0f, y, pad + cardW - 10.0f, y + headerH};
            const std::string prefix = expanded ? "▾  " : "▸  ";
            drawText(rtMain.ptr, d2d.fontHeading.ptr, brushMain.ptr, prefix + title, hdrRect, rgba(0xE8EAEE));
            mainClicks.push_back({{pad, y, pad + cardW, y + headerH}, [this, &expanded]() {
                                      expanded = !expanded;
                                      invalidateAll();
                                  }});
            const float bodyTop = y + headerH;
            y += totalH + 10.0f;
            return bodyTop;
        };

        // ===================================================================
        // Card 1: 实时渲染 (Realtime Rendering)
        // ===================================================================
        const float rtBodyH = 216.0f;
        const float rtTop = drawCardHeader("实时渲染", showRealtime, rtBodyH);
        if (showRealtime) {
            const float lx = pad + 14.0f;
            const float lw = 82.0f;
            const float fx = lx + lw + 6.0f;
            float ry = rtTop + 4.0f;

            // Row 1: IR库 + buttons
            drawText(rtMain.ptr, d2d.fontBody.ptr, brushMain.ptr, "IR库", {lx, ry, lx + lw, ry + 24.0f},
                     rgba(0xC7CDD6));
            const float libW = std::min(380.0f, std::max(200.0f, cardW - 440.0f));
            positionEditDip(editLibDir, scale, fx, ry + 1.0f, libW, 23.0f,
                            (ry + 24.0f > 0.0f && ry < winH));
            float bx = fx + libW + 8.0f;
            drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {bx, ry, bx + 72.0f, ry + 24.0f}, "选择目录",
                       true, false, rgba(0x3B82F6), mainClicks, [this]() {
                           const std::string dir = browseForFolder(hwndMain, L"选择 IR 会话库目录");
                           if (!dir.empty()) controller->setSessionLibraryDirectory(dir);
                       });
            bx += 78.0f;
            drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {bx, ry, bx + 80.0f, ry + 24.0f}, "刷新IR列表",
                       true, false, rgba(0x3B82F6), mainClicks, [this]() { controller->refreshSessions(); });
            bx += 86.0f;
            drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {bx, ry, bx + 64.0f, ry + 24.0f}, "IR测试",
                       true, false, rgba(0x3B82F6), mainClicks, [this]() { openMeasurementWindow(); });
            bx += 70.0f;
            drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {bx, ry, bx + 72.0f, ry + 24.0f}, "全局设置",
                       true, false, rgba(0x3B82F6), mainClicks, [this]() { openGlobalSettingsWindow(); });

            // Row 2: IR来源 segmented
            ry += 32.0f;
            drawText(rtMain.ptr, d2d.fontBody.ptr, brushMain.ptr, "IR来源", {lx, ry, lx + lw, ry + 24.0f},
                     rgba(0xC7CDD6));
            const IRRenderSource sources[3] = {IRRenderSource::CurrentSession, IRRenderSource::AppleMusic,
                                               IRRenderSource::DolbyRenderer};
            float sx = fx;
            const float segWidths[3] = {112.0f, 152.0f, 166.0f};
            for (int i = 0; i < 3; ++i) {
                const bool active = (st.selectedIRSource == sources[i]);
                drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {sx, ry, sx + segWidths[i], ry + 24.0f},
                           displayName(sources[i]), true, active, rgba(0x3B82F6), mainClicks,
                           [this, s = sources[i]]() { controller->selectIRSource(s); });
                sx += segWidths[i] + 6.0f;
            }
            const std::string srcHint =
                st.selectedIRSource == IRRenderSource::CurrentSession ? "使用会话库IR" : "内置IR未放入时会提示未安装";
            drawText(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, srcHint, {sx + 4.0f, ry, pad + cardW - 14.0f, ry + 24.0f},
                     rgba(0x8D95A2));

            // Row 3: IR会话 dropdown
            ry += 32.0f;
            drawText(rtMain.ptr, d2d.fontBody.ptr, brushMain.ptr, "IR会话", {lx, ry, lx + lw, ry + 24.0f},
                     rgba(0xC7CDD6));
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
            const float ddW = std::min(560.0f, cardW - lw - 40.0f);
            drawDropdownButton(rtMain.ptr, d2d.fontBody.ptr, brushMain.ptr, {fx, ry, fx + ddW, ry + 24.0f},
                               curSessLabel, sessEnabled, mainClicks,
                               [this, fx, ry, sessLabels, curSessIdx, st]() {
                                   showSelectionMenu(hwndMain, rtMain.ptr, fx, ry + 24.0f, sessLabels, curSessIdx,
                                                     [this, st](int chosen) {
                                                         if (chosen >= 0 &&
                                                             chosen < static_cast<int>(st.availableSessions.size())) {
                                                             controller->selectSession(
                                                                 st.availableSessions[static_cast<size_t>(chosen)].path);
                                                         }
                                                     });
                               });

            // Row 4: 输入驱动
            ry += 32.0f;
            drawText(rtMain.ptr, d2d.fontBody.ptr, brushMain.ptr, "输入驱动", {lx, ry, lx + lw, ry + 24.0f},
                     rgba(0xC7CDD6));
            std::vector<std::string> inLabels;
            int inIdx = -1;
            std::string curInLabel = "(无可用输入设备)";
            for (int i = 0; i < static_cast<int>(st.inputDevices.size()); ++i) {
                inLabels.push_back(st.inputDevices[static_cast<size_t>(i)].displayName());
                if (st.inputDevices[static_cast<size_t>(i)].uid == st.realtimeInputUID) {
                    inIdx = i;
                    curInLabel = inLabels.back();
                }
            }
            drawDropdownButton(rtMain.ptr, d2d.fontBody.ptr, brushMain.ptr, {fx, ry, fx + ddW, ry + 24.0f}, curInLabel,
                               !inLabels.empty(), mainClicks, [this, fx, ry, inLabels, inIdx, st]() {
                                   showSelectionMenu(hwndMain, rtMain.ptr, fx, ry + 24.0f, inLabels, inIdx,
                                                     [this, st](int chosen) {
                                                         if (chosen >= 0 &&
                                                             chosen < static_cast<int>(st.inputDevices.size())) {
                                                             controller->setRealtimeInputUID(
                                                                 st.inputDevices[static_cast<size_t>(chosen)].uid);
                                                         }
                                                     });
                               });

            // Row 5: 输出驱动
            ry += 32.0f;
            drawText(rtMain.ptr, d2d.fontBody.ptr, brushMain.ptr, "输出驱动", {lx, ry, lx + lw, ry + 24.0f},
                     rgba(0xC7CDD6));
            std::vector<std::string> outLabels;
            int outIdx = -1;
            std::string curOutLabel = "(无可用输出设备)";
            for (int i = 0; i < static_cast<int>(st.outputDevices.size()); ++i) {
                outLabels.push_back(st.outputDevices[static_cast<size_t>(i)].displayName());
                if (st.outputDevices[static_cast<size_t>(i)].uid == st.realtimeOutputUID) {
                    outIdx = i;
                    curOutLabel = outLabels.back();
                }
            }
            drawDropdownButton(rtMain.ptr, d2d.fontBody.ptr, brushMain.ptr, {fx, ry, fx + ddW, ry + 24.0f}, curOutLabel,
                               !outLabels.empty(), mainClicks, [this, fx, ry, outLabels, outIdx, st]() {
                                   showSelectionMenu(hwndMain, rtMain.ptr, fx, ry + 24.0f, outLabels, outIdx,
                                                     [this, st](int chosen) {
                                                         if (chosen >= 0 &&
                                                             chosen < static_cast<int>(st.outputDevices.size())) {
                                                             controller->setRealtimeOutputUID(
                                                                 st.outputDevices[static_cast<size_t>(chosen)].uid);
                                                         }
                                                     });
                               });

            // Row 6: Block + Status
            ry += 32.0f;
            drawText(rtMain.ptr, d2d.fontBody.ptr, brushMain.ptr, "Block", {lx, ry, lx + lw, ry + 24.0f},
                     rgba(0xC7CDD6));
            positionEditDip(editBlockSize, scale, fx, ry + 1.0f, 96.0f, 23.0f, (ry + 24.0f > 0.0f && ry < winH));
            drawText(rtMain.ptr, d2d.fontBody.ptr, brushMain.ptr, st.realtimeStatus,
                     {fx + 110.0f, ry, pad + cardW - 14.0f, ry + 24.0f},
                     st.realtimeIsRunning ? rgba(0x4ADE80) : rgba(0x9CA3AF));

            // Row 7: Start / Stop + Route hint
            ry += 32.0f;
            const bool canStart = controller->canStartRealtime();
            drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {lx, ry, lx + 110.0f, ry + 25.0f}, "启动实时渲染",
                       canStart, false, rgba(0x22C55E), mainClicks, [this]() { controller->startRealtimeRender(); });
            drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {lx + 118.0f, ry, lx + 228.0f, ry + 25.0f},
                       "停止实时渲染", st.realtimeIsRunning, false, rgba(0xEF4444), mainClicks,
                       [this]() { controller->stopRealtimeRender(); });
            drawText(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr,
                     "路由场景: 系统输出 -> 16 通道虚拟驱动 -> 本软件实时卷积 -> 所选输出设备前两路。",
                     {lx + 242.0f, ry, pad + cardW - 14.0f, ry + 25.0f}, rgba(0x8D95A2));
        } else {
            positionEditDip(editLibDir, scale, 0, 0, 0, 0, false);
            positionEditDip(editBlockSize, scale, 0, 0, 0, 0, false);
        }

        // ===================================================================
        // Card 2: 输入 / 输出检测 (Audio Monitor)
        // ===================================================================
        const float monBodyH = 326.0f;
        const float monTop = drawCardHeader("输入 / 输出检测", showMonitor, monBodyH);
        if (showMonitor) {
            const float gx = pad + 14.0f;
            float gy = monTop + 4.0f;
            drawText(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, "Top View / 9.1.6", {gx, gy, gx + 160.0f, gy + 18.0f},
                     rgba(0x9CA3AF));
            gy += 22.0f;

            const float tileW = 84.0f;
            const float tileH = 64.0f;
            const float colGap = 24.0f;
            const float rowGap = 10.0f;
            const float gridBoxW = tileW * 5.0f + colGap * 4.0f + 20.0f;
            const float gridBoxH = tileH * 4.0f + rowGap * 3.0f + 20.0f;
            const D2D1_RECT_F gridBg = {gx, gy, gx + gridBoxW, gy + gridBoxH};
            brushMain->SetColor(rgba(0x1B1E23));
            rtMain->FillRoundedRectangle(D2D1::RoundedRect(gridBg, 8.0f, 8.0f), brushMain.ptr);

            // -1 = empty spacer, -2 = Reset Channels button, 0..15 = speaker index
            const int layoutGrid[4][5] = {
                {0, -1, 2, -1, 1},
                {8, 10, 3, 11, 9},
                {4, 12, -1, 13, 5},
                {6, 14, -2, 15, 7},
            };

            for (int r = 0; r < 4; ++r) {
                for (int c = 0; c < 5; ++c) {
                    const float tx = gx + 10.0f + static_cast<float>(c) * (tileW + colGap);
                    const float ty = gy + 10.0f + static_cast<float>(r) * (tileH + rowGap);
                    const D2D1_RECT_F tr = {tx, ty, tx + tileW, ty + tileH};
                    const int slot = layoutGrid[r][c];
                    if (slot == -1) {
                        continue;
                    }
                    if (slot == -2) {
                        const D2D1_RECT_F btn = {tx - 8.0f, ty + 18.0f, tx + tileW + 8.0f, ty + 46.0f};
                        drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, btn, "Reset Channels", true, false,
                                   rgba(0x3B82F6), mainClicks, [this]() { controller->resetMonitorChannels(); });
                        continue;
                    }

                    const bool soloed = (static_cast<size_t>(slot) < st.monitorChannelSolos.size()) &&
                                        st.monitorChannelSolos[static_cast<size_t>(slot)];
                    const bool muted = (static_cast<size_t>(slot) < st.monitorChannelMutes.size()) &&
                                       st.monitorChannelMutes[static_cast<size_t>(slot)];
                    const float peak = (static_cast<size_t>(slot) < st.realtimeDiagnostics.inputChannelPeaks.size())
                                           ? st.realtimeDiagnostics.inputChannelPeaks[static_cast<size_t>(slot)]
                                           : 0.0f;

                    brushMain->SetColor(rgba(0x2A2E36));
                    rtMain->FillRoundedRectangle(D2D1::RoundedRect(tr, 7.0f, 7.0f), brushMain.ptr);
                    D2D1_COLOR_F border =
                        soloed ? rgba(0xEAB308) : (muted ? rgba(0xEF4444) : rgba(0x454B56, 0.6f));
                    brushMain->SetColor(border);
                    rtMain->DrawRoundedRectangle(D2D1::RoundedRect(tr, 7.0f, 7.0f), brushMain.ptr,
                                                 (soloed || muted) ? 2.0f : 1.0f);

                    // Left vertical meter
                    drawVerticalMeter(rtMain.ptr, brushMain.ptr, {tx + 6.0f, ty + 7.0f, tx + 16.0f, ty + tileH - 7.0f},
                                      peak);

                    // Right labels + S/M buttons
                    const float ix = tx + 21.0f;
                    drawText(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr,
                             std::to_string(slot + 1) + " " + kSpeakerNames[slot],
                             {ix, ty + 5.0f, tx + tileW - 4.0f, ty + 21.0f}, rgba(0xECEEF2));
                    drawText(rtMain.ptr, d2d.fontMono.ptr, brushMain.ptr, formatDbText(peak),
                             {ix, ty + 22.0f, tx + tileW - 4.0f, ty + 37.0f}, rgba(0x9CA3AF));

                    drawButton(rtMain.ptr, d2d.fontCenterSmall.ptr, brushMain.ptr,
                               {ix, ty + 39.0f, ix + 25.0f, ty + 58.0f}, "S", true, soloed, rgba(0xEAB308), mainClicks,
                               [this, slot]() { controller->toggleMonitorSolo(slot); }, 3.0f);
                    drawButton(rtMain.ptr, d2d.fontCenterSmall.ptr, brushMain.ptr,
                               {ix + 29.0f, ty + 39.0f, ix + 54.0f, ty + 58.0f}, "M", true, muted, rgba(0xEF4444),
                               mainClicks, [this, slot]() { controller->toggleMonitorMute(slot); }, 3.0f);
                }
            }

            // Right output & Solo Group panel
            const float rx = gx + gridBoxW + 20.0f;
            float ry = gy;
            drawText(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr,
                     st.realtimeIsRunning ? "实时渲染运行中" : "等待实时渲染",
                     {rx, ry, rx + 160.0f, ry + 18.0f},
                     st.realtimeIsRunning ? rgba(0x4ADE80) : rgba(0x9CA3AF));
            ry += 24.0f;

            const float outL =
                st.realtimeDiagnostics.outputChannelPeaks.size() > 0 ? st.realtimeDiagnostics.outputChannelPeaks[0] : 0.0f;
            const float outR =
                st.realtimeDiagnostics.outputChannelPeaks.size() > 1 ? st.realtimeDiagnostics.outputChannelPeaks[1] : 0.0f;
            drawText(rtMain.ptr, d2d.fontCenterSmall.ptr, brushMain.ptr, "L", {rx, ry, rx + 26.0f, ry + 16.0f},
                     rgba(0xE8EAEE));
            drawText(rtMain.ptr, d2d.fontCenterSmall.ptr, brushMain.ptr, "R", {rx + 36.0f, ry, rx + 62.0f, ry + 16.0f},
                     rgba(0xE8EAEE));
            ry += 18.0f;
            drawVerticalMeter(rtMain.ptr, brushMain.ptr, {rx, ry, rx + 26.0f, ry + 108.0f}, outL);
            drawVerticalMeter(rtMain.ptr, brushMain.ptr, {rx + 36.0f, ry, rx + 62.0f, ry + 108.0f}, outR);
            ry += 114.0f;

            drawText(rtMain.ptr, d2d.fontMono.ptr, brushMain.ptr,
                     "Master " + formatDbText(std::max(outL, outR)), {rx, ry, rx + 150.0f, ry + 18.0f},
                     rgba(0xD1D5DB));
            ry += 22.0f;

            drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {rx, ry, rx + 64.0f, ry + 23.0f}, "Mute", true,
                       st.monitorMasterMuted, rgba(0xEF4444), mainClicks,
                       [this, st]() { controller->setMonitorMasterMuted(!st.monitorMasterMuted); });
            drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {rx + 72.0f, ry, rx + 136.0f, ry + 23.0f}, "Dim",
                       true, st.monitorDimEnabled, rgba(0xEAB308), mainClicks,
                       [this, st]() { controller->setMonitorDimEnabled(!st.monitorDimEnabled); });
            ry += 30.0f;

            drawText(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, "Solo Groups", {rx, ry, rx + 120.0f, ry + 18.0f},
                     rgba(0xC7CDD6));
            ry += 20.0f;
            const char* gLabels[3] = {"A", "B", "C"};
            for (int g = 0; g < 3; ++g) {
                const float gxBtn = rx + static_cast<float>(g) * 38.0f;
                drawButton(rtMain.ptr, d2d.fontCenterSmall.ptr, brushMain.ptr,
                           {gxBtn, ry, gxBtn + 32.0f, ry + 24.0f}, gLabels[g], true,
                           controller->monitorSoloGroupIsActive(g), rgba(0xEAB308), mainClicks,
                           [this, g]() { controller->applyMonitorSoloGroup(g); });
            }
            ry += 30.0f;
            drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {rx, ry, rx + 82.0f, ry + 23.0f}, "设置...", true,
                       false, rgba(0x3B82F6), mainClicks, [this]() { openSoloGroupWindow(); });
        }

        // ===================================================================
        // Card 3: 头部追踪 / 声场旋转 (Head Tracking)
        // ===================================================================
        const float htBodyH = 314.0f;
        const float htTop = drawCardHeader("头部追踪 / 声场旋转", showHeadTracking, htBodyH);
        if (showHeadTracking) {
            const float vx = pad + 14.0f;
            const float vy = htTop + 6.0f;
            headViewportRect = {vx, vy, vx + 500.0f, vy + 300.0f};

            double yaw = 0.0, pitch = 0.0, roll = 0.0;
            try { yaw = std::stod(st.headTrackingYaw); } catch (...) {}
            try { pitch = std::stod(st.headTrackingPitch); } catch (...) {}
            try { roll = std::stod(st.headTrackingRoll); } catch (...) {}

            headMesh.render(d2d.factory.ptr, rtMain.ptr, brushMain.ptr, headViewportRect, yaw, pitch, roll,
                            st.headTrackingEnabled, orbitYaw, orbitPitch);
            brushMain->SetColor(rgba(0x454B56));
            rtMain->DrawRectangle(headViewportRect, brushMain.ptr, 1.0f);

            const float rx = headViewportRect.right + 16.0f;
            float ry = vy;
            drawCheckbox(rtMain.ptr, d2d.fontBody.ptr, brushMain.ptr, {rx, ry, rx + 126.0f, ry + 24.0f},
                         "启用声场旋转", st.headTrackingEnabled, mainClicks,
                         [this, st]() { controller->setHeadTrackingEnabled(!st.headTrackingEnabled); });
            drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {rx + 132.0f, ry, rx + 232.0f, ry + 24.0f},
                       st.headTrackingOSCEnabled ? "停止 OSC" : "监听 OSC", true, st.headTrackingOSCEnabled,
                       rgba(0x22C55E), mainClicks, [this, st]() {
                           if (st.headTrackingOSCEnabled) {
                               controller->stopHeadTrackingOSC();
                           } else {
                               controller->startHeadTrackingOSC();
                           }
                       });
            drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {rx + 240.0f, ry, rx + 296.0f, ry + 24.0f}, "归零",
                       true, false, rgba(0x3B82F6), mainClicks, [this]() { controller->zeroHeadTracking(); });

            ry += 30.0f;
            const bool portVisible = (ry + 22.0f > 0.0f && ry < winH);
            drawText(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, "OSC 端口", {rx, ry, rx + 62.0f, ry + 22.0f},
                     rgba(0xC7CDD6));
            positionEditDip(editOSCPort, scale, rx + 64.0f, ry, 68.0f, 22.0f, portVisible);
            drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {rx + 140.0f, ry, rx + 216.0f, ry + 22.0f},
                       st.headTrackingOSCEnabled ? "重连端口" : "应用端口", true, false, rgba(0x3B82F6), mainClicks,
                       [this, st]() {
                           controller->setHeadTrackingOSCPort(getWindowTextUtf8(editOSCPort), true);
                       });
            const std::string portHint =
                st.headTrackingOSCEnabled ? ("正在监听 :" + st.headTrackingOSCPort) : "UDP 0.0.0.0";
            drawText(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, portHint,
                     {rx + 224.0f, ry, pad + cardW - 14.0f, ry + 22.0f}, rgba(0x9CA3AF));

            ry += 28.0f;
            drawText(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, "默认布局: 9.1.6 Mixing Room",
                     {rx, ry, pad + cardW - 14.0f, ry + 18.0f}, rgba(0x9CA3AF));
            ry += 22.0f;
            drawText(rtMain.ptr, d2d.fontMono.ptr, brushMain.ptr, st.headTrackingStatus,
                     {rx, ry, pad + cardW - 14.0f, ry + 20.0f},
                     st.headTrackingOSCEnabled ? rgba(0x4ADE80) : rgba(0x9CA3AF));
            ry += 26.0f;

            drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {rx, ry, rx + 140.0f, ry + 22.0f},
                       std::string(showHeadTrackingDebug ? "▾ " : "▸ ") + "手动 / OSC 调试", true, false,
                       rgba(0x3B82F6), mainClicks, [this]() {
                           showHeadTrackingDebug = !showHeadTrackingDebug;
                           invalidateAll();
                       });
            ry += 30.0f;

            if (showHeadTrackingDebug) {
                const bool visible = (ry + 24.0f > 0.0f && ry < winH);
                drawText(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, "Yaw", {rx, ry, rx + 32.0f, ry + 22.0f},
                         rgba(0xC7CDD6));
                positionEditDip(editYaw, scale, rx + 34.0f, ry, 58.0f, 22.0f, visible);
                drawText(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, "Pitch", {rx + 102.0f, ry, rx + 136.0f, ry + 22.0f},
                         rgba(0xC7CDD6));
                positionEditDip(editPitch, scale, rx + 138.0f, ry, 58.0f, 22.0f, visible);
                drawText(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, "Roll", {rx + 206.0f, ry, rx + 234.0f, ry + 22.0f},
                         rgba(0xC7CDD6));
                positionEditDip(editRoll, scale, rx + 236.0f, ry, 58.0f, 22.0f, visible);
            } else {
                positionEditDip(editYaw, scale, 0, 0, 0, 0, false);
                positionEditDip(editPitch, scale, 0, 0, 0, 0, false);
                positionEditDip(editRoll, scale, 0, 0, 0, 0, false);
            }
        } else {
            headViewportRect = {};
            positionEditDip(editOSCPort, scale, 0, 0, 0, 0, false);
            positionEditDip(editYaw, scale, 0, 0, 0, 0, false);
            positionEditDip(editPitch, scale, 0, 0, 0, 0, false);
            positionEditDip(editRoll, scale, 0, 0, 0, 0, false);
        }

        // ===================================================================
        // Card 4: 离线渲染 (Offline Rendering, default collapsed)
        // ===================================================================
        const float offBodyH = 132.0f;
        const float offTop = drawCardHeader("离线渲染", showOfflineRender, offBodyH);
        if (showOfflineRender) {
            const float lx = pad + 14.0f;
            const float fx = lx + 86.0f;
            const float fw = std::min(440.0f, cardW - 220.0f);
            float oy = offTop + 4.0f;

            drawText(rtMain.ptr, d2d.fontBody.ptr, brushMain.ptr, "Source", {lx, oy, fx, oy + 24.0f}, rgba(0xC7CDD6));
            positionEditDip(editSourcePath, scale, fx, oy + 1.0f, fw, 23.0f, (oy + 24.0f > 0.0f && oy < winH));
            drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {fx + fw + 8.0f, oy, fx + fw + 92.0f, oy + 24.0f},
                       "选择源文件", true, false, rgba(0x3B82F6), mainClicks, [this]() {
                           const std::string p = browseForWavFile(hwndMain);
                           if (!p.empty()) controller->setSourceFilePath(p);
                       });

            oy += 30.0f;
            drawText(rtMain.ptr, d2d.fontBody.ptr, brushMain.ptr, "Render Out", {lx, oy, fx, oy + 24.0f},
                     rgba(0xC7CDD6));
            positionEditDip(editRenderOutPath, scale, fx, oy + 1.0f, fw, 23.0f, (oy + 24.0f > 0.0f && oy < winH));

            oy += 32.0f;
            const bool canRender = controller->canRenderOffline();
            drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {lx, oy, lx + 110.0f, oy + 24.0f}, "渲染双耳输出",
                       canRender, false, rgba(0x3B82F6), mainClicks, [this]() { controller->renderBinaural(); });
            drawButton(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, {lx + 118.0f, oy, lx + 280.0f, oy + 24.0f},
                       st.isPlayingRendered ? "停止回放" : "使用主界面输出设备回放", true, st.isPlayingRendered,
                       rgba(0x22C55E), mainClicks, [this, st]() {
                           if (st.isPlayingRendered) {
                               controller->stopRenderedPlayback();
                           } else {
                               controller->playRendered();
                           }
                       });

            oy += 30.0f;
            const D2D1_RECT_F progBg = {lx, oy, pad + cardW - 14.0f, oy + 8.0f};
            brushMain->SetColor(rgba(0x141619));
            rtMain->FillRoundedRectangle(D2D1::RoundedRect(progBg, 4.0f, 4.0f), brushMain.ptr);
            const float progW = (progBg.right - progBg.left) * static_cast<float>(std::clamp(st.renderProgress, 0.0, 1.0));
            if (progW > 0.5f) {
                brushMain->SetColor(rgba(0x3B82F6));
                rtMain->FillRoundedRectangle(D2D1::RoundedRect({progBg.left, progBg.top, progBg.left + progW, progBg.bottom}, 4.0f, 4.0f),
                                             brushMain.ptr);
            }
            oy += 12.0f;
            drawText(rtMain.ptr, d2d.fontSmall.ptr, brushMain.ptr, st.renderStatus,
                     {lx, oy, pad + cardW - 14.0f, oy + 18.0f}, rgba(0x9CA3AF));
        } else {
            positionEditDip(editSourcePath, scale, 0, 0, 0, 0, false);
            positionEditDip(editRenderOutPath, scale, 0, 0, 0, 0, false);
        }

        // ===================================================================
        // Card 5: 日志 (Log, default collapsed)
        // ===================================================================
        const float logBodyH = 152.0f;
        const float logTop = drawCardHeader("日志", showLog, logBodyH);
        if (showLog) {
            const D2D1_RECT_F logBox = {pad + 14.0f, logTop + 4.0f, pad + cardW - 14.0f, logTop + logBodyH - 4.0f};
            brushMain->SetColor(rgba(0x141619));
            rtMain->FillRoundedRectangle(D2D1::RoundedRect(logBox, 6.0f, 6.0f), brushMain.ptr);
            std::string displayLog = st.logText.empty() ? "等待操作..." : st.logText;
            // Show trailing lines so newest log messages are visible.
            if (displayLog.size() > 2200) {
                const size_t cut = displayLog.find('\n', displayLog.size() - 2000);
                if (cut != std::string::npos) displayLog = displayLog.substr(cut + 1);
            }
            drawText(rtMain.ptr, d2d.fontMono.ptr, brushMain.ptr, displayLog,
                     {logBox.left + 8.0f, logBox.top + 6.0f, logBox.right - 8.0f, logBox.bottom - 6.0f},
                     rgba(0xD1D5DB), DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_WORD_WRAPPING_WRAP);
        }

        contentHeight = (y + scrollY) + 12.0f;
        const float maxScroll = std::max(0.0f, contentHeight - winH);
        const bool scrollClamped = (scrollY > maxScroll + 0.5f);
        if (scrollY > maxScroll) scrollY = maxScroll;

        const HRESULT hr = rtMain->EndDraw();
        if (hr == D2DERR_RECREATE_TARGET) {
            rtMain.reset();
            brushMain.reset();
        } else if (scrollClamped && hwndMain) {
            InvalidateRect(hwndMain, nullptr, FALSE);
        }
    }

    // -----------------------------------------------------------------------
    // Paint Measurement Window
    // -----------------------------------------------------------------------
    void paintMeasurement() {
        ensureTarget(hwndMeas, rtMeas, brushMeas);
        if (!rtMeas || !brushMeas) return;

        const AppStateSnapshot st = controller->snapshot();
        syncMeasEditsFromState(st);
        const float scale = dpiScaleForTargetOrWindow(hwndMeas, rtMeas.ptr);
        const float winW = rtMeas->GetSize().width;

        rtMeas->BeginDraw();
        rtMeas->Clear(rgba(0x181A1E));
        measClicks.clear();

        const float pad = 14.0f;
        float y = pad;
        drawText(rtMeas.ptr, d2d.fontHeading.ptr, brushMeas.ptr, "IR 测量", {pad, y, pad + 200.0f, y + 24.0f},
                 rgba(0xF5F7FA));
        y += 30.0f;

        const D2D1_RECT_F box = {pad, y, winW - pad, y + 286.0f};
        brushMeas->SetColor(rgba(0x22252A));
        rtMeas->FillRoundedRectangle(D2D1::RoundedRect(box, 8.0f, 8.0f), brushMeas.ptr);
        brushMeas->SetColor(rgba(0x363B44));
        rtMeas->DrawRoundedRectangle(D2D1::RoundedRect(box, 8.0f, 8.0f), brushMeas.ptr, 1.0f);

        const float lx = pad + 12.0f;
        float ry = y + 12.0f;

        // Row 1: 新会话名 + 预计时长
        drawText(rtMeas.ptr, d2d.fontBody.ptr, brushMeas.ptr, "新会话名", {lx, ry, lx + 74.0f, ry + 23.0f},
                 rgba(0xC7CDD6));
        positionEditDip(editMeasName, scale, lx + 80.0f, ry, 190.0f, 23.0f, true);
        drawText(rtMeas.ptr, d2d.fontSmall.ptr, brushMeas.ptr, "预计时长 " + st.estimatedMeasurementDuration,
                 {lx + 284.0f, ry, winW - pad - 12.0f, ry + 23.0f}, rgba(0x9CA3AF));

        // Row 2: 测量输入
        ry += 32.0f;
        drawText(rtMeas.ptr, d2d.fontBody.ptr, brushMeas.ptr, "测量输入", {lx, ry, lx + 74.0f, ry + 23.0f},
                 rgba(0xC7CDD6));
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
                               showSelectionMenu(hwndMeas, rtMeas.ptr, lx + 80.0f, ry + 24.0f, inLabels, inIdx,
                                                 [this, st](int chosen) {
                                                     if (chosen >= 0 && chosen < static_cast<int>(st.inputDevices.size())) {
                                                         controller->setMeasurementInputUID(
                                                             st.inputDevices[static_cast<size_t>(chosen)].uid);
                                                     }
                                                 });
                           });

        // Row 3: 测量输出
        ry += 32.0f;
        drawText(rtMeas.ptr, d2d.fontBody.ptr, brushMeas.ptr, "测量输出", {lx, ry, lx + 74.0f, ry + 23.0f},
                 rgba(0xC7CDD6));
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
                               showSelectionMenu(hwndMeas, rtMeas.ptr, lx + 80.0f, ry + 24.0f, outLabels, outIdx,
                                                 [this, st](int chosen) {
                                                     if (chosen >= 0 &&
                                                         chosen < static_cast<int>(st.outputDevices.size())) {
                                                         controller->setMeasurementOutputUID(
                                                             st.outputDevices[static_cast<size_t>(chosen)].uid);
                                                     }
                                                 });
                           });

        // Row 4: SampleRate, Channels, Sweep(s), Lead(s), Tail(s)
        ry += 34.0f;
        struct ParamBox {
            const char* label;
            HWND edit;
            float editW;
        };
        const ParamBox row4[5] = {
            {"SampleRate", editMeasSR, 66.0f}, {"Channels", editMeasCh, 46.0f},
            {"Sweep(s)", editMeasSweep, 48.0f}, {"Lead(s)", editMeasLead, 48.0f}, {"Tail(s)", editMeasTail, 48.0f},
        };
        float px = lx;
        for (const auto& p : row4) {
            drawText(rtMeas.ptr, d2d.fontSmall.ptr, brushMeas.ptr, p.label, {px, ry, px + 66.0f, ry + 22.0f},
                     rgba(0xC7CDD6));
            positionEditDip(p.edit, scale, px + 68.0f, ry, p.editW, 22.0f, true);
            px += 68.0f + p.editW + 10.0f;
        }

        // Row 5: F Start, F End, IR Len, PrePeak, Sweep dB
        ry += 32.0f;
        const ParamBox row5[5] = {
            {"F Start", editMeasFStart, 56.0f}, {"F End", editMeasFEnd, 62.0f},
            {"IR Len", editMeasIRLen, 58.0f},   {"PrePeak", editMeasPrePeak, 52.0f},
            {"Sweep dB", editMeasSweepDB, 48.0f},
        };
        px = lx;
        for (const auto& p : row5) {
            drawText(rtMeas.ptr, d2d.fontSmall.ptr, brushMeas.ptr, p.label, {px, ry, px + 58.0f, ry + 22.0f},
                     rgba(0xC7CDD6));
            positionEditDip(p.edit, scale, px + 60.0f, ry, p.editW, 22.0f, true);
            px += 60.0f + p.editW + 10.0f;
        }

        // Row 6: Action buttons
        ry += 36.0f;
        const bool busy = st.isGeneratingMeasurement || st.isMeasuring;
        drawButton(rtMeas.ptr, d2d.fontSmall.ptr, brushMeas.ptr, {lx, ry, lx + 106.0f, ry + 25.0f}, "生成测试会话",
                   !busy, false, rgba(0x3B82F6), measClicks, [this]() { controller->generateMeasurementSession(); });
        drawButton(rtMeas.ptr, d2d.fontSmall.ptr, brushMeas.ptr, {lx + 114.0f, ry, lx + 204.0f, ry + 25.0f}, "开始测试",
                   !busy, false, rgba(0x22C55E), measClicks, [this]() { controller->startMeasurement(); });
        drawButton(rtMeas.ptr, d2d.fontSmall.ptr, brushMeas.ptr, {lx + 212.0f, ry, lx + 392.0f, ry + 25.0f},
                   "从当前所选会话重提取 IR", !busy, false, rgba(0x3B82F6), measClicks,
                   [this]() { controller->extractExistingRecording(); });

        // Row 7: Progress + status
        ry += 34.0f;
        const D2D1_RECT_F progBg = {lx, ry, winW - pad - 14.0f, ry + 8.0f};
        brushMeas->SetColor(rgba(0x141619));
        rtMeas->FillRoundedRectangle(D2D1::RoundedRect(progBg, 4.0f, 4.0f), brushMeas.ptr);
        const float progW =
            (progBg.right - progBg.left) * static_cast<float>(std::clamp(st.measurementProgress, 0.0, 1.0));
        if (progW > 0.5f) {
            brushMeas->SetColor(rgba(0x3B82F6));
            rtMeas->FillRoundedRectangle(
                D2D1::RoundedRect({progBg.left, progBg.top, progBg.left + progW, progBg.bottom}, 4.0f, 4.0f),
                brushMeas.ptr);
        }
        ry += 14.0f;
        const bool isClippedWarn = st.measurementStatus.find("削波") != std::string::npos;
        drawText(rtMeas.ptr, d2d.fontSmall.ptr, brushMeas.ptr, st.measurementStatus,
                 {lx, ry, winW - pad - 14.0f, ry + 20.0f}, isClippedWarn ? rgba(0xFBBF24) : rgba(0x9CA3AF));

        if (rtMeas->EndDraw() == D2DERR_RECREATE_TARGET) {
            rtMeas.reset();
            brushMeas.reset();
        }
    }

    // -----------------------------------------------------------------------
    // Paint Solo Group Window
    // -----------------------------------------------------------------------
    void paintSoloGroup() {
        ensureTarget(hwndSolo, rtSolo, brushSolo);
        if (!rtSolo || !brushSolo) return;

        const AppStateSnapshot st = controller->snapshot();
        const float winW = rtSolo->GetSize().width;

        rtSolo->BeginDraw();
        rtSolo->Clear(rgba(0x181A1E));
        soloClicks.clear();

        const float pad = 14.0f;
        float y = pad;
        drawText(rtSolo.ptr, d2d.fontHeading.ptr, brushSolo.ptr, "Solo Group 设置",
                 {pad, y, pad + 200.0f, y + 24.0f}, rgba(0xF5F7FA));
        drawButton(rtSolo.ptr, d2d.fontSmall.ptr, brushSolo.ptr, {winW - pad - 82.0f, y, winW - pad, y + 24.0f},
                   "恢复默认", true, false, rgba(0x3B82F6), soloClicks,
                   [this]() { controller->resetSoloGroupsToDefaults(); });
        y += 28.0f;

        drawText(rtSolo.ptr, d2d.fontSmall.ptr, brushSolo.ptr,
                 "A 默认平面音箱；B 默认天空音箱；C 默认除 L/C/R/LFE 外的其他音箱。",
                 {pad, y, winW - pad, y + 20.0f}, rgba(0x9CA3AF));
        y += 24.0f;

        drawText(rtSolo.ptr, d2d.fontSmall.ptr, brushSolo.ptr, "通道", {pad + 4.0f, y, pad + 90.0f, y + 20.0f},
                 rgba(0xE8EAEE));
        drawText(rtSolo.ptr, d2d.fontSmall.ptr, brushSolo.ptr, "A", {pad + 120.0f, y, pad + 160.0f, y + 20.0f},
                 rgba(0xE8EAEE));
        drawText(rtSolo.ptr, d2d.fontSmall.ptr, brushSolo.ptr, "B", {pad + 190.0f, y, pad + 230.0f, y + 20.0f},
                 rgba(0xE8EAEE));
        drawText(rtSolo.ptr, d2d.fontSmall.ptr, brushSolo.ptr, "C", {pad + 260.0f, y, pad + 300.0f, y + 20.0f},
                 rgba(0xE8EAEE));
        y += 22.0f;

        for (int ch = 0; ch < 16; ++ch) {
            drawText(rtSolo.ptr, d2d.fontMono.ptr, brushSolo.ptr,
                     std::to_string(ch + 1) + " " + kSpeakerNames[ch], {pad + 4.0f, y, pad + 100.0f, y + 20.0f},
                     rgba(0xD1D5DB));
            for (int g = 0; g < 3; ++g) {
                const bool on = (static_cast<size_t>(g) < st.monitorSoloGroups.size() &&
                                 static_cast<size_t>(ch) < st.monitorSoloGroups[static_cast<size_t>(g)].size())
                                    ? st.monitorSoloGroups[static_cast<size_t>(g)][static_cast<size_t>(ch)]
                                    : false;
                const float cx = pad + 120.0f + static_cast<float>(g) * 70.0f;
                drawCheckbox(rtSolo.ptr, d2d.fontSmall.ptr, brushSolo.ptr, {cx, y, cx + 26.0f, y + 20.0f}, "", on,
                             soloClicks, [this, g, ch]() { controller->toggleSoloGroupMembership(g, ch); });
            }
            y += 22.0f;
        }

        if (rtSolo->EndDraw() == D2DERR_RECREATE_TARGET) {
            rtSolo.reset();
            brushSolo.reset();
        }
    }

    // -----------------------------------------------------------------------
    // Paint Global Settings Window
    // -----------------------------------------------------------------------
    void paintGlobalSettings() {
        ensureTarget(hwndSettings, rtSettings, brushSettings);
        if (!rtSettings || !brushSettings) return;

        const AppStateSnapshot st = controller->snapshot();
        syncSettingsEditsFromState(st);
        const float scale = dpiScaleForTargetOrWindow(hwndSettings, rtSettings.ptr);
        const float winW = rtSettings->GetSize().width;

        rtSettings->BeginDraw();
        rtSettings->Clear(rgba(0x181A1E));
        settingsClicks.clear();

        const float pad = 14.0f;
        float y = pad;
        drawText(rtSettings.ptr, d2d.fontHeading.ptr, brushSettings.ptr, "全局设置",
                 {pad, y, pad + 200.0f, y + 22.0f}, rgba(0xF5F7FA));
        y += 28.0f;

        // Group 1: 实时渲染高级参数
        const D2D1_RECT_F g1 = {pad, y, winW - pad, y + 126.0f};
        brushSettings->SetColor(rgba(0x22252A));
        rtSettings->FillRoundedRectangle(D2D1::RoundedRect(g1, 8.0f, 8.0f), brushSettings.ptr);
        drawText(rtSettings.ptr, d2d.fontSmall.ptr, brushSettings.ptr, "实时渲染高级参数",
                 {g1.left + 10.0f, g1.top + 6.0f, g1.right - 10.0f, g1.top + 22.0f}, rgba(0xE8EAEE));

        float gy = g1.top + 28.0f;
        drawText(rtSettings.ptr, d2d.fontSmall.ptr, brushSettings.ptr, "Block", {g1.left + 12.0f, gy, g1.left + 76.0f, gy + 22.0f}, rgba(0xC7CDD6));
        positionEditDip(editSetBlock, scale, g1.left + 80.0f, gy, 84.0f, 22.0f, true);
        gy += 26.0f;
        drawText(rtSettings.ptr, d2d.fontSmall.ptr, brushSettings.ptr, "Trim dB", {g1.left + 12.0f, gy, g1.left + 76.0f, gy + 22.0f}, rgba(0xC7CDD6));
        positionEditDip(editSetTrim, scale, g1.left + 80.0f, gy, 84.0f, 22.0f, true);
        gy += 26.0f;
        drawText(rtSettings.ptr, d2d.fontSmall.ptr, brushSettings.ptr, "Prefill", {g1.left + 12.0f, gy, g1.left + 76.0f, gy + 22.0f}, rgba(0xC7CDD6));
        positionEditDip(editSetPrefill, scale, g1.left + 80.0f, gy, 84.0f, 22.0f, true);
        gy += 24.0f;
        drawText(rtSettings.ptr, d2d.fontSmall.ptr, brushSettings.ptr, "这些参数会在下一次启动实时渲染时生效。",
                 {g1.left + 12.0f, gy, g1.right - 12.0f, gy + 18.0f}, rgba(0x9CA3AF));

        y = g1.bottom + 12.0f;

        // Group 2: 测量默认参数
        const D2D1_RECT_F g2 = {pad, y, winW - pad, y + 66.0f};
        brushSettings->SetColor(rgba(0x22252A));
        rtSettings->FillRoundedRectangle(D2D1::RoundedRect(g2, 8.0f, 8.0f), brushSettings.ptr);
        drawText(rtSettings.ptr, d2d.fontSmall.ptr, brushSettings.ptr, "测量默认参数",
                 {g2.left + 10.0f, g2.top + 6.0f, g2.right - 10.0f, g2.top + 22.0f}, rgba(0xE8EAEE));

        gy = g2.top + 30.0f;
        float px = g2.left + 12.0f;
        drawText(rtSettings.ptr, d2d.fontSmall.ptr, brushSettings.ptr, "Sweep dB", {px, gy, px + 60.0f, gy + 22.0f}, rgba(0xC7CDD6));
        positionEditDip(editSetSweepDB, scale, px + 62.0f, gy, 56.0f, 22.0f, true);
        px += 128.0f;
        drawText(rtSettings.ptr, d2d.fontSmall.ptr, brushSettings.ptr, "IR Len", {px, gy, px + 46.0f, gy + 22.0f}, rgba(0xC7CDD6));
        positionEditDip(editSetIRLen, scale, px + 48.0f, gy, 60.0f, 22.0f, true);
        px += 118.0f;
        drawText(rtSettings.ptr, d2d.fontSmall.ptr, brushSettings.ptr, "PrePeak", {px, gy, px + 54.0f, gy + 22.0f}, rgba(0xC7CDD6));
        positionEditDip(editSetPrePeak, scale, px + 56.0f, gy, 56.0f, 22.0f, true);

        if (rtSettings->EndDraw() == D2DERR_RECREATE_TARGET) {
            rtSettings.reset();
            brushSettings.reset();
        }
    }

    // -----------------------------------------------------------------------
    // Input / Edit handlers
    // -----------------------------------------------------------------------
    void handleEditChanged(int id) {
        if (suppressingEditEvents) return;
        switch (id) {
        case EDIT_LIB_DIR:
            controller->setSessionLibraryDirectory(getWindowTextUtf8(editLibDir));
            break;
        case EDIT_BLOCK_SIZE:
            controller->setRealtimeAdvancedParams(getWindowTextUtf8(editBlockSize),
                                                  controller->snapshot().realtimeOutputTrimDB,
                                                  controller->snapshot().realtimePrefillBlocks);
            break;
        case EDIT_HT_YAW:
        case EDIT_HT_PITCH:
        case EDIT_HT_ROLL:
            controller->setHeadTrackingAngles(getWindowTextUtf8(editYaw), getWindowTextUtf8(editPitch),
                                              getWindowTextUtf8(editRoll));
            break;
        case EDIT_HT_OSC_PORT:
            controller->setHeadTrackingOSCPort(getWindowTextUtf8(editOSCPort), false);
            break;
        case EDIT_SOURCE_PATH:
            controller->setSourceFilePath(getWindowTextUtf8(editSourcePath));
            break;
        case EDIT_RENDER_OUT_PATH:
            controller->setRenderedFilePath(getWindowTextUtf8(editRenderOutPath));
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
            self->mainEditFont = createScaledEditFont(dpiForWindow(hwnd));
            self->editLibDir = createDarkEdit(hwnd, EDIT_LIB_DIR, self->mainEditFont);
            self->editBlockSize = createDarkEdit(hwnd, EDIT_BLOCK_SIZE, self->mainEditFont);
            self->editYaw = createDarkEdit(hwnd, EDIT_HT_YAW, self->mainEditFont);
            self->editPitch = createDarkEdit(hwnd, EDIT_HT_PITCH, self->mainEditFont);
            self->editRoll = createDarkEdit(hwnd, EDIT_HT_ROLL, self->mainEditFont);
            self->editOSCPort = createDarkEdit(hwnd, EDIT_HT_OSC_PORT, self->mainEditFont);
            self->editSourcePath = createDarkEdit(hwnd, EDIT_SOURCE_PATH, self->mainEditFont);
            self->editRenderOutPath = createDarkEdit(hwnd, EDIT_RENDER_OUT_PATH, self->mainEditFont);
            SetTimer(hwnd, kUiRefreshTimerId, 50, nullptr);
            return 0;
        }
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            const float scale = dpiScaleForWindow(hwnd);
            const RECT work = workAreaForWindow(hwnd);
            const LONG workW = std::max<LONG>(320, work.right - work.left);
            const LONG workH = std::max<LONG>(240, work.bottom - work.top);
            mmi->ptMinTrackSize.x = std::min<LONG>(workW, static_cast<LONG>(std::lround(960.0f * scale)));
            mmi->ptMinTrackSize.y = std::min<LONG>(workH, static_cast<LONG>(std::lround(660.0f * scale)));
            return 0;
        }
        case WM_DPICHANGED: {
            self->handleDpiChanged(hwnd, wParam, lParam, self->rtMain.ptr, &self->mainEditFont, self->mainEdits());
            return 0;
        }
        case WM_SIZE: {
            self->syncTargetToWindow(hwnd, self->rtMain.ptr);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_MOUSEWHEEL: {
            const short delta = GET_WHEEL_DELTA_WPARAM(wParam);
            const float winH = self->rtMain ? self->rtMain->GetSize().height : 780.0f;
            const float maxScroll = std::max(0.0f, self->contentHeight - winH);
            self->scrollY = std::clamp(self->scrollY - static_cast<float>(delta) * 0.4f, 0.0f, maxScroll);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_LBUTTONDOWN: {
            self->syncDpiBeforeHitTest(hwnd, self->rtMain.ptr);
            const D2D1_POINT_2F ptDip = clientLParamToDip(hwnd, self->rtMain.ptr, lParam);
            SetFocus(hwnd);
            if (self->showHeadTracking && pointInRect(ptDip.x, ptDip.y, self->headViewportRect)) {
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
        case WM_MOUSEMOVE: {
            if (self->draggingHead) {
                const float scale = dpiScaleForTargetOrWindow(hwnd, self->rtMain.ptr);
                const POINT pt = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                const float dx = static_cast<float>(pt.x - self->lastDragPt.x) / scale;
                const float dy = static_cast<float>(pt.y - self->lastDragPt.y) / scale;
                self->lastDragPt = pt;
                self->orbitYaw += dx * 0.008f;
                self->orbitPitch = std::max(-0.55f, std::min(0.45f, self->orbitPitch + dy * 0.006f));
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            break;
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
            }
            return 0;
        }
        case WM_CTLCOLOREDIT: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetTextColor(hdc, RGB(232, 234, 238));
            SetBkColor(hdc, RGB(35, 38, 43));
            return reinterpret_cast<LRESULT>(self->editBgBrush);
        }
        case WM_TIMER: {
            if (wParam == kUiRefreshTimerId) {
                const auto st = self->controller->snapshot();
                if (st.realtimeIsRunning || st.isMeasuring || st.isRendering || st.headTrackingOSCEnabled) {
                    InvalidateRect(hwnd, nullptr, FALSE);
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
            self->paintMain();
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_DESTROY:
            KillTimer(hwnd, kUiRefreshTimerId);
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
            self->editMeasName = createDarkEdit(hwnd, EDIT_MEAS_NAME, self->measEditFont);
            self->editMeasSR = createDarkEdit(hwnd, EDIT_MEAS_SR, self->measEditFont);
            self->editMeasCh = createDarkEdit(hwnd, EDIT_MEAS_CH, self->measEditFont);
            self->editMeasSweep = createDarkEdit(hwnd, EDIT_MEAS_SWEEP, self->measEditFont);
            self->editMeasLead = createDarkEdit(hwnd, EDIT_MEAS_LEAD, self->measEditFont);
            self->editMeasTail = createDarkEdit(hwnd, EDIT_MEAS_TAIL, self->measEditFont);
            self->editMeasFStart = createDarkEdit(hwnd, EDIT_MEAS_FSTART, self->measEditFont);
            self->editMeasFEnd = createDarkEdit(hwnd, EDIT_MEAS_FEND, self->measEditFont);
            self->editMeasIRLen = createDarkEdit(hwnd, EDIT_MEAS_IRLEN, self->measEditFont);
            self->editMeasPrePeak = createDarkEdit(hwnd, EDIT_MEAS_PREPEAK, self->measEditFont);
            self->editMeasSweepDB = createDarkEdit(hwnd, EDIT_MEAS_SWEEPDB, self->measEditFont);
            return 0;
        }
        case WM_DPICHANGED: {
            self->handleDpiChanged(hwnd, wParam, lParam, self->rtMeas.ptr, &self->measEditFont,
                                   {self->editMeasName, self->editMeasSR, self->editMeasCh, self->editMeasSweep,
                                    self->editMeasLead, self->editMeasTail, self->editMeasFStart, self->editMeasFEnd,
                                    self->editMeasIRLen, self->editMeasPrePeak, self->editMeasSweepDB});
            return 0;
        }
        case WM_SIZE:
            self->syncTargetToWindow(hwnd, self->rtMeas.ptr);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_LBUTTONDOWN: {
            self->syncDpiBeforeHitTest(hwnd, self->rtMeas.ptr);
            const D2D1_POINT_2F ptDip = clientLParamToDip(hwnd, self->rtMeas.ptr, lParam);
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
            return 0;
        case WM_CTLCOLOREDIT: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetTextColor(hdc, RGB(232, 234, 238));
            SetBkColor(hdc, RGB(35, 38, 43));
            return reinterpret_cast<LRESULT>(self->editBgBrush);
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            self->paintMeasurement();
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_DESTROY:
            self->rtMeas.reset();
            self->brushMeas.reset();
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
        case WM_DPICHANGED: {
            self->handleDpiChanged(hwnd, wParam, lParam, self->rtSolo.ptr, nullptr, {});
            return 0;
        }
        case WM_SIZE:
            self->syncTargetToWindow(hwnd, self->rtSolo.ptr);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_LBUTTONDOWN: {
            self->syncDpiBeforeHitTest(hwnd, self->rtSolo.ptr);
            const D2D1_POINT_2F ptDip = clientLParamToDip(hwnd, self->rtSolo.ptr, lParam);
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
            self->paintSoloGroup();
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_DESTROY:
            self->rtSolo.reset();
            self->brushSolo.reset();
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
            self->editSetBlock = createDarkEdit(hwnd, EDIT_SET_BLOCK, self->settingsEditFont);
            self->editSetTrim = createDarkEdit(hwnd, EDIT_SET_TRIM, self->settingsEditFont);
            self->editSetPrefill = createDarkEdit(hwnd, EDIT_SET_PREFILL, self->settingsEditFont);
            self->editSetSweepDB = createDarkEdit(hwnd, EDIT_SET_SWEEPDB, self->settingsEditFont);
            self->editSetIRLen = createDarkEdit(hwnd, EDIT_SET_IRLEN, self->settingsEditFont);
            self->editSetPrePeak = createDarkEdit(hwnd, EDIT_SET_PREPEAK, self->settingsEditFont);
            return 0;
        case WM_DPICHANGED: {
            self->handleDpiChanged(hwnd, wParam, lParam, self->rtSettings.ptr, &self->settingsEditFont,
                                   {self->editSetBlock, self->editSetTrim, self->editSetPrefill, self->editSetSweepDB,
                                    self->editSetIRLen, self->editSetPrePeak});
            return 0;
        }
        case WM_SIZE:
            self->syncTargetToWindow(hwnd, self->rtSettings.ptr);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_COMMAND:
            if (HIWORD(wParam) == EN_CHANGE) self->handleEditChanged(LOWORD(wParam));
            return 0;
        case WM_CTLCOLOREDIT: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetTextColor(hdc, RGB(232, 234, 238));
            SetBkColor(hdc, RGB(35, 38, 43));
            return reinterpret_cast<LRESULT>(self->editBgBrush);
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            self->paintGlobalSettings();
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_DESTROY:
            self->rtSettings.reset();
            self->brushSettings.reset();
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
};

MainWindow::MainWindow(std::shared_ptr<AppController> controller) : impl_(new Impl(std::move(controller))) {}

MainWindow::~MainWindow() = default;

bool MainWindow::create(HINSTANCE hInstance, int nCmdShow) {
    impl_->hInstance = hInstance;
    if (!initD2DResources(impl_->d2d)) {
        return false;
    }

    impl_->editBgBrush = CreateSolidBrush(RGB(35, 38, 43));

    auto registerClass = [&](const wchar_t* name, WNDPROC proc) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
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

    const UINT sysDpi = GetDpiForSystem();
    const SIZE initOuter = outerSizeForClientDip(1040.0f, 780.0f, WS_OVERLAPPEDWINDOW, 0, sysDpi);
    impl_->hwndMain = CreateWindowExW(0, L"IR16_MainWindow", L"16ch IR Renderer", WS_OVERLAPPEDWINDOW,
                                      CW_USEDEFAULT, CW_USEDEFAULT, initOuter.cx, initOuter.cy, nullptr, nullptr,
                                      hInstance, impl_.get());
    if (!impl_->hwndMain) {
        return false;
    }

    const UINT actualDpi = dpiForWindow(impl_->hwndMain);
    SIZE actualOuter = outerSizeForClientDip(1040.0f, 780.0f, WS_OVERLAPPEDWINDOW, 0, actualDpi);
    const RECT work = workAreaForWindow(impl_->hwndMain);
    actualOuter.cx = std::min<LONG>(actualOuter.cx, std::max<LONG>(320, work.right - work.left));
    actualOuter.cy = std::min<LONG>(actualOuter.cy, std::max<LONG>(240, work.bottom - work.top));
    SetWindowPos(impl_->hwndMain, nullptr, 0, 0, actualOuter.cx, actualOuter.cy,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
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
