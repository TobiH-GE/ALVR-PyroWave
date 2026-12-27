// ALVR Home (home.h): the floor, the sky, and the game wall.
//
// Drawing per eye: a background pass (sky and a floor grid at the tracking space's floor, from
// each pixel's view ray), the game wall (a quad with a texture Direct2D draws into when something
// on it changes), and per controller a pointer beam and a cursor where it meets the wall.
// Coordinates: the tracking space the driver's poses are in (y up, metres, floor at y = 0).

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "home.h"
#include "home_desktop.h"
#include "home_text.h"
#include "home_profiles.h"

#include "json/json.h"

#include <d2d1.h>
#include <d3dcompiler.h>
#include <dwrite.h>
#include <dxgi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <vector>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "user32.lib") // the PC's mouse, driven by a pointer on a monitor's picture

using Microsoft::WRL::ComPtr;

namespace {

// --- Small vector maths ---

struct V3 {
    float x = 0, y = 0, z = 0;
};
V3 operator+(V3 a, V3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
V3 operator-(V3 a, V3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
V3 operator*(V3 a, float s) { return { a.x * s, a.y * s, a.z * s }; }
float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 Cross(V3 a, V3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
V3 Normalize(V3 a) {
    const float l = std::sqrt(Dot(a, a));
    return l > 1e-6f ? a * (1.0f / l) : V3 { 0, 0, -1 };
}

struct Q {
    float x = 0, y = 0, z = 0, w = 1;
};
Q Mul(Q a, Q b) {
    return { a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
             a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z };
}
V3 Rotate(Q q, V3 v) {
    const V3 u = { q.x, q.y, q.z };
    const V3 t = Cross(u, v) * 2.0f;
    return v + t * q.w + Cross(u, t);
}
Q ToQ(const HomePose& p) { return { p.orientation[0], p.orientation[1], p.orientation[2], p.orientation[3] }; }
V3 ToV(const float p[3]) { return { p[0], p[1], p[2] }; }

// The controller's pointing pose from the driver's raw pose, as SteamVR makes it (the Quest 2
// render model's openxr_aim: raw * [(+-0.007, -0.039, 0.0095), -39.4 deg about x]); -z points.
void AimRay(const HomePose& raw, int hand, V3& origin, V3& direction) {
    const Q r = ToQ(raw);
    const Q aim = Mul(r, Q { -0.3370953f, 0.f, 0.f, 0.9414705f });
    origin = ToV(raw.position) + Rotate(r, V3 { hand == 0 ? 0.007f : -0.007f, -0.03894766f, 0.00949694f });
    direction = Rotate(aim, V3 { 0, 0, -1 });
}

// --- Shaders ---

const char kShaders[] = R"(
cbuffer Scene : register(b0) {
    float4 view0, view1, view2; // rows of the view rotation (eye from world)
    float4 eyePos;              // world
    float4 tangents;            // left, right, up, down
    float4 center;              // quads: centre (world)
    float4 axisX;               // xyz: unit right, w: half width
    float4 axisY;               // xyz: unit up, w: half height
    float4 color;               // textured: x the share of the texture's width shown (0: all)
    float4 params;              // x: 0 textured, 1 disc, 2 beam; y: beam width / textured: 1 opaque (a monitor); z, w: textured: the texture's rows shown (v start, v size)
    float4 beamA, beamB;
};
Texture2D wall : register(t0);
SamplerState linearClamp : register(s0);

struct V { float4 position : SV_Position; float2 uv : TEXCOORD0; };

float4 Project(float3 world) {
    float3 d = world - eyePos.xyz;
    float3 v = float3(dot(view0.xyz, d), dot(view1.xyz, d), dot(view2.xyz, d));
    float l = tangents.x, r = tangents.y, u = tangents.z, dn = tangents.w;
    return float4((2 * v.x + (r - l) * v.z) / (l + r), (2 * v.y + (u - dn) * v.z) / (u + dn), -v.z * 0.5, -v.z);
}

// Background: a fullscreen triangle; uv carries the pixel's view-space ray (x/-z, y/-z).
V vsBackground(uint id : SV_VertexID) {
    float2 q = float2((id << 1) & 2, id & 2);
    float2 ndc = q * float2(2, -2) + float2(-1, 1);
    V o;
    o.position = float4(ndc, 0.5, 1);
    o.uv = float2((ndc.x * (tangents.x + tangents.y) - tangents.x + tangents.y) * 0.5,
                  (ndc.y * (tangents.z + tangents.w) - tangents.w + tangents.z) * 0.5);
    return o;
}
float GridLine(float2 p, float spacing, float width) {
    float2 g = abs(frac(p / spacing - 0.5) - 0.5) * spacing;
    float2 w = fwidth(p) * 1.2 + width;
    float2 a = 1 - saturate((g - width) / w);
    return max(a.x, a.y);
}
float4 psBackground(V i) : SV_Target {
    float3 dv = normalize(float3(i.uv, -1));
    float3 d = view0.xyz * dv.x + view1.xyz * dv.y + view2.xyz * dv.z; // world = view^T * dv
    float3 skyLow = float3(0.050, 0.060, 0.085), skyHigh = float3(0.006, 0.008, 0.016), glow = float3(0.10, 0.16, 0.24);
    float3 c = lerp(skyLow, skyHigh, saturate(d.y * 1.5)) + glow * pow(saturate(1 - abs(d.y)), 24);
    if (d.y < -0.0005) {
        float t = -eyePos.y / d.y;
        float3 p = eyePos.xyz + d * t;
        float dist = length(p.xz - eyePos.xz);
        float fade = saturate(1 - dist / 30);
        float lines = max(GridLine(p.xz, 1.0, 0.012), 0.35 * GridLine(p.xz, 0.25, 0.004));
        float ring = 1 - saturate(abs(length(p.xz) - 1.0) / (fwidth(length(p.xz)) * 1.5 + 0.01));
        float3 floorColor = float3(0.012, 0.014, 0.020);
        float3 lineColor = float3(0.10, 0.32, 0.42);
        float3 f = floorColor + lineColor * (lines * fade) + float3(0.25, 0.18, 0.05) * ring * fade;
        float horizon = saturate(-d.y * 25);
        c = lerp(c, f, horizon);
    }
    return float4(c, 1);
}

// Quads in the world: the wall (textured), the cursor (a disc) and the beams.
V vsQuad(uint id : SV_VertexID) {
    float2 s = float2((id & 1) ? 1 : -1, (id & 2) ? -1 : 1);
    V o;
    float3 world;
    if (params.x > 1.5) {
        float3 a = beamA.xyz, b = beamB.xyz;
        float3 side = normalize(cross(b - a, eyePos.xyz - a)) * params.y;
        world = ((id & 2) ? b : a) + side * s.x;
    } else {
        world = center.xyz + axisX.xyz * (axisX.w * s.x) + axisY.xyz * (axisY.w * s.y);
    }
    o.position = Project(world);
    o.uv = s * float2(0.5, -0.5) + 0.5;
    return o;
}
float3 SrgbToLinear(float3 c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
float4 psQuad(V i) : SV_Target {
    if (params.x < 0.5) {
        float4 t = wall.Sample(linearClamp, float2(i.uv.x * (color.x > 0 ? color.x : 1), params.z + i.uv.y * params.w));
        if (params.y > 0.5) {
            return float4(SrgbToLinear(saturate(t.rgb)), 1); // a monitor's picture (its alpha means nothing)
        }
        float a = max(t.a, 1e-4);
        return float4(SrgbToLinear(saturate(t.rgb / a)) * a, t.a);
    }
    if (params.x < 1.5) {
        float r = length(i.uv - 0.5) * 2;
        float edge = fwidth(r) * 1.5;
        float disc = 1 - smoothstep(1 - edge, 1, r);
        float ring = smoothstep(0.55 - edge, 0.55, r);
        return float4(color.rgb * disc * lerp(1, 1.4, ring), color.a * disc);
    }
    float across = abs(i.uv.x - 0.5) * 2;
    float a = color.a * (1 - across * across) * (params.z > 0.5 ? 1 : lerp(1, 0.25, i.uv.y)); // z: no fade (a frame)
    return float4(color.rgb * a, a);
}
)";

struct alignas(16) SceneConstants {
    float view0[4], view1[4], view2[4];
    float eyePos[4];
    float tangents[4];
    float center[4];
    float axisX[4];
    float axisY[4];
    float color[4];
    float params[4];
    float beamA[4], beamB[4];
};

// --- The wall's layout, in its texture's pixels ---

constexpr int kWallW = 2560, kWallH = 1440;
constexpr float kWallWidthM = 2.4f; // in the world
constexpr int kColumns = 6, kRows = 2, kPerPage = kColumns * kRows;
constexpr int kTileW = 300, kTileH = 450, kTileGap = 50, kNameH = 48;
constexpr int kTilesX = (kWallW - (kColumns * kTileW + (kColumns - 1) * kTileGap)) / 2, kTilesY = 190;
constexpr int kRowStep = kTileH + kNameH + 42;
constexpr int kBarY = kTilesY + kRows * kRowStep + 10, kBarH = 90;
// The error line: a strip as wide as the wall below it in the world; in the texture below the
// wall's pixels after a few empty rows (so filtering keeps them apart).
// The handles: a bar below the wall (moves it) and a quarter circle around its bottom right
// corner (resizes it), a gap away, in a strip of the texture right of and below the wall.
constexpr float kHandleGap = 24, kHandleThick = 30, kCornerR = 48;
constexpr int kHandleExtent = 64;
constexpr int kErrorH = 100, kErrorGapPx = 8, kErrorTop = kWallH + kHandleExtent + kErrorGapPx, kTexH = kErrorTop + kErrorH;
// Windows: at most four, each in a strip kTexH high of the texture (window i from row i * kTexH).
constexpr int kMaxWindows = 4, kAtlasH = kTexH * kMaxWindows;
// The wall grows wider for a wide monitor (up to the texture's width), at the same pixels per metre.
constexpr int kTexW = 5120;
// A monitor's picture: below the header, a margin left and right.
constexpr float kWallScaleMin = 0.4f, kWallScaleMax = 3.0f;
constexpr float kMonitorTop = 180, kMonitorBottom = kWallH - 50, kMonitorMargin = 60;
constexpr float kErrorGapM = 0.03f;

struct Rect {
    float left, top, right, bottom;
    bool Contains(float x, float y) const { return x >= left && x < right && y >= top && y < bottom; }
};

// Hits >= 0 are tiles (their slot), kHitDots + slot the "..." of a tile's cover.
enum Hit {
    HitNone = -1, HitPrev = -2, HitNext = -3, HitExit = -6, HitGear = -7, HitSort = -8, HitHome = -9, HitMove = -4, HitResize = -5,
    // The settings of a game.
    HitOverride = -11, HitSlider = -12, HitStart = -13,
    // The global settings.
    HitSteam = -17, HitGog = -18, HitEpic = -19, HitRestore = -20, HitRemove = -21, HitLangPrev = -22, HitLangNext = -23, HitTestPicture = -24,
};
constexpr int kHitDots = 1000;

Rect TileRect(int slot) {
    const int col = slot % kColumns, row = slot / kColumns;
    const float x = float(kTilesX + col * (kTileW + kTileGap)), y = float(kTilesY + row * kRowStep);
    return { x, y, x + kTileW, y + kTileH + kNameH };
}
// The "..." in the cover's top right corner.
Rect DotsRect(int slot) {
    const Rect r = TileRect(slot);
    return { r.right - 84, r.top + 10, r.right - 10, r.top + 66 };
}
// The arrows left and right of the tiles, in the middle of their height.
constexpr float kTilesBottom = float(kTilesY + (kRows - 1) * kRowStep + kTileH + kNameH);
constexpr float kTilesMid = (kTilesY + kTilesBottom) * 0.5f;
const Rect kPrev = { 85, kTilesMid - 120, 215, kTilesMid + 120 };
const Rect kNext = { kWallW - 215, kTilesMid - 120, kWallW - 85, kTilesMid + 120 };
// The header's buttons: settings (gear) and the host's end (X).
const Rect kExit = { kWallW - 90 - 100, 45, kWallW - 90, 145 };
const Rect kGear = { kExit.left - 125, 45, kExit.left - 25, 145 };
const Rect kSort = { kGear.left - 125, 45, kGear.left - 25, 145 }; // the games' order
const Rect kHome = { 90, 45, 190, 145 };                         // back to the games, from anywhere
// The monitors' buttons right of the house, one per monitor (kHitMonitor + its index).
Rect MonitorButton(int index) { return { kHome.right + 25 + index * 125.0f, 45, kHome.right + 125 + index * 125.0f, 145 }; }
constexpr int kHitMonitor = 2000;

// The settings of a game.
const Rect kSetCover = { 120, 200, 540, 830 };
constexpr float kInfoX = 640, kInfoValueX = 1060, kInfoRight = kWallW - 120;
const Rect kOverride = { kInfoX, 1000, kInfoX + 150, 1070 };       // the switch
constexpr float kSliderL = kInfoX + 40, kSliderR = 1940, kSliderY = 1150; // the slider's track (centre line)
const Rect kSlider = { kInfoX, kSliderY - 50, kSliderR + 40, kSliderY + 50 };
const Rect kStart = { 2060, kBarY, 2480, kBarY + kBarH };
const Rect kRemove = { 80, kBarY, 500, kBarY + kBarH };   // a game out of the database
const Rect kRestore = { 1780, kBarY, 2480, kBarY + kBarH }; // the removed games back (the gear's page)

// The global settings.
constexpr float kGlobalX = 160;
// "Spiele suchen in": Steam, GOG, Epic, and right of them what the search does.
const Rect kSearchSteam = { kGlobalX + 440, 690, kGlobalX + 680, 780 };
const Rect kSearchGog = { kGlobalX + 710, 690, kGlobalX + 950, 780 };
const Rect kSearchEpic = { kGlobalX + 980, 690, kGlobalX + 1220, 780 };
constexpr float kSearchTextX = kGlobalX + 1260;
constexpr float kGlobalValueX = kGlobalX + 440;
const Rect kLangPrev = { kGlobalX + 440, 560, kGlobalX + 540, 650 }; // the language: back ...
const Rect kLangNext = { kGlobalX + 1120, 560, kGlobalX + 1220, 650 }; // ... and forth
// The test picture (logo and text on black, fixed in the room), right of the language.
const Rect kTestPicture = { kGlobalX + 1400, 560, kGlobalX + 2000, 650 };
constexpr ULONGLONG kTooltipMs = 1500; // a ray on a header button this long shows its tooltip

// --- Steam (the games need its client running and signed in, else they start it and end) ---

DWORD SteamValue(const wchar_t* name) {
    DWORD value = 0, size = sizeof(value);
    return RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam\\ActiveProcess", name, RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS
               ? value
               : 0;
}

// Steam's client runs (the process it notes is alive and is steam.exe) with a user signed in.
bool SteamReady() {
    const DWORD pid = SteamValue(L"pid");
    if (pid == 0 || SteamValue(L"ActiveUser") == 0) {
        return false;
    }
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (!process) {
        return false;
    }
    wchar_t path[MAX_PATH] = {};
    DWORD size = MAX_PATH;
    const bool alive = WaitForSingleObject(process, 0) == WAIT_TIMEOUT && QueryFullProcessImageNameW(process, 0, path, &size);
    CloseHandle(process);
    const size_t n = wcslen(path);
    return alive && n >= 9 && _wcsicmp(path + n - 9, L"steam.exe") == 0;
}

// Starts Steam's client without its window (as a game would, which then ends).
bool StartSteam(HomeLogFn log) {
    wchar_t exe[MAX_PATH] = {};
    DWORD size = sizeof(exe);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamExe", RRF_RT_REG_SZ, nullptr, exe, &size) != ERROR_SUCCESS) {
        log("home: Steam's program is not in the registry");
        return false;
    }
    std::wstring command = L"\"" + std::wstring(exe) + L"\" -silent";
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS, nullptr, nullptr, &si, &pi)) {
        log("home: cannot start Steam (%lu)", GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    log("home: Steam was not running, started it");
    return true;
}

// An exit code that means the program crashed (an exception's code), in words.
bool IsCrash(DWORD code) { return code >= 0x80000000u; }
std::wstring CrashText(DWORD code) {
    HomeTx what = TxException;
    switch (code) {
    case 0xC0000005: what = TxAccessViolation; break;
    case 0xC0000409: what = TxFastFail; break;
    case 0xC00000FD: what = TxStackOverflow; break;
    case 0xC0000374: what = TxHeapCorruption; break;
    case 0xC0000017:
    case 0xC000012D: what = TxOutOfMemory; break;
    case 0xC000001D: what = TxIllegalInstruction; break;
    case 0xC0000094: what = TxDivideByZero; break;
    case 0xE06D7363: what = TxCppException; break;
    case 0x80000003: what = TxBreakpoint; break;
    }
    wchar_t hex[16];
    swprintf(hex, 16, L"0x%08X", unsigned(code));
    return HomeT(what) + L", " + hex;
}

constexpr ULONGLONG kExitConfirmMs = 3000;
constexpr ULONGLONG kSlideMs = 260; // a page's tiles sliding in

} // namespace

struct Home::Impl {
    HomeLogFn log = nullptr;
    std::wstring root;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11VertexShader> vsBackground, vsQuad;
    ComPtr<ID3D11PixelShader> psBackground, psQuad;
    ComPtr<ID3D11Buffer> constants;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11BlendState> blend;
    ComPtr<ID3D11RasterizerState> noCull;
    ComPtr<ID3D11Texture2D> wallTexture;
    ComPtr<ID3D11ShaderResourceView> wallView;

    ComPtr<ID2D1Factory> d2d;
    ComPtr<ID2D1RenderTarget> target;
    ComPtr<IDWriteFactory> dwrite;
    ComPtr<IDWriteTextFormat> titleFormat, statusFormat, nameFormat, barFormat, badgeFormat, headFormat, labelFormat, valueFormat, optionFormat;
    ComPtr<IWICImagingFactory> wic;
    std::map<uint32_t, ComPtr<ID2D1Bitmap>> covers;

    // The wall's placement (on first sight, and again with a thumbstick click).
    bool placed = false;
    V3 wallCenter, wallX, wallY;

    // The windows: each its own place, size and view. The fields above and below hold the window
    // being handled (Use / Keep); `dirty` draws them all again.
    struct Window {
        bool placed = false;
        V3 wallCenter, wallX, wallY;
        int monitorShown = 0;
        int wallW = kWallW;
        float wallScale = 1.0f;
        bool monitorHadPicture = false;
        std::wstring monitorProblem;
        uint32_t settingsApp = 0;
        bool globalOpen = false;
        int page = 0;
        int slideFrom = -1, slideDir = 0;
        ULONGLONG slideStart = 0;
        int hover[2] = { HitNone, HitNone };
        ULONGLONG hoverSince[2] = { 0, 0 };
        int tooltipShown = HitNone;
    };
    std::vector<Window> windows;
    int current = -1; // the window in the fields (-1: none)
    // Home or a monitor taken out of a window with the trigger held: its frame shown where it
    // would go, opened there when let go outside the window it came from.
    struct DragOut {
        int window = -1; // where it came from (-1: none)
        int hit = HitNone;
        bool outside = false;
        int monitor = 0;
        V3 center, x, y;
        float scale = 1;
        int wallW = kWallW;
    } dragOut[2];
    // Windows to open (after the input of all windows) and to close.
    struct Opening {
        int monitor = 0;
        int beside = -1; // right of this window, else at `center`
        V3 center, x, y;
        float scale = 1;
    };
    std::vector<Opening> opening;
    int closing = -1;
    int pointing[2] = { -1, -1 }; // the window each pointer is on (or holds)
    bool gripDown[2] = {};
    // The PC's mouse driven by a pointer on a monitor's picture (2026-12-25): where each pointer is
    // on a picture this frame (Input), and the hand that has the mouse with the buttons it holds.
    struct PicturePoint {
        bool on = false;
        int monitor = 0;
        float u = 0, v = 0; // 0..1 across the picture
    } picturePoint[2];
    struct DesktopMouse {
        int hand = -1;              // -1: no hand has the mouse
        int monitor = 0;
        bool left = false, right = false;
        float wheel = 0;            // wheel units not sent yet
        ULONGLONG last = 0;         // the last frame (the wheel's time step)
        bool haveFiltered = false;
        float fx = 0, fy = 0;       // the smoothed cursor position (desktop pixels)
        LONG pressX = 0, pressY = 0; // where the trigger went down (the click stays there a moment)
        ULONGLONG pressTime = 0;
        ULONGLONG offSince = 0;     // when the hand's pointer left the picture (0: on it)
        RECT rect = {};             // the monitor's place on the desktop (physical pixels)
        int rectMonitor = 0;
        ULONGLONG rectTime = 0;
    } mouse;

    // The game database (home\games.json), only changed on Home's thread; searches run on a
    // thread of their own and hand their finds over (pending*).
    std::mutex gamesMutex;
    HomeDb db;
    std::vector<HomeGame>& games = db.games;
    bool gamesReady = false;
    std::atomic<bool> scanning { false };
    std::thread scanThread;
    std::string scanSource;               // "steam", "gog", "epic"
    std::wstring searchWhere;             // where the search looks now (gamesMutex)
    int searchFound = 0;
    std::wstring searchResult;            // the last search's result
    bool pendingReady = false;            // a search's finds wait to be merged (gamesMutex)
    std::vector<HomeGame> pendingFound;
    ULONGLONG lastSearchDraw = 0;
    // Old text files (before the database): their per-game values, applied to the first Steam finds.
    std::map<uint32_t, std::pair<bool, float>> oldGameSettings;
    std::map<uint32_t, uint64_t> oldRecent;
    bool migrating = false;
    ULONGLONG removeArmed = 0;            // "Entfernen" clicked once (a second click within kExitConfirmMs removes)

    int page = 0;
    int hover[2] = { HitNone, HitNone };
    ULONGLONG hoverSince[2] = { 0, 0 }; // when the ray came onto hover[hand]
    int tooltipShown = HitNone;           // the tooltip the wall has now
    bool triggerDown[2] = {}, stickDown[2] = {}, stickClickDown[2] = {};
    std::wstring status;
    bool appRunning = false;
    uint32_t launchedProcess = 0;
    uint32_t launchingApp = 0; // the game starting now: its tile shows it
    ULONGLONG lastAnimation = 0;
    ULONGLONG launchTime = 0;
    // The server's game profiles: each game's resolution override (instead of the Video setting).
    std::unique_ptr<HomeProfiles> profiles;
    HomeHeadsetView headsetView; // the headset's own and the emulated view size (headset_view.json)
    ULONGLONG lastViewRead = 0;
    // The override being changed on a game's page (written into its profile when let go).
    std::wstring editExe, editName;
    HomeResolutionOverride edit;
    bool editDirty = false;
    // The factor last handed to the runtime (RenderFactor), and the program it was worked out for.
    uint32_t factorPid = 0;
    std::wstring factorExe;
    float lastFactor = 0;
    // The PC's monitors (the list), the ones shown (a capture per monitor, whatever the windows),
    // and the one shown in the window being handled instead of the games (0: none); the wall's width now.
    HomeDesktop monitorList;
    std::map<int, std::unique_ptr<HomeDesktop>> captures;
    int monitorShown = 0;
    int wallW = kWallW;
    // The wall's size (1: kWallWidthM for kWallW pixels), saved in home.json; and the handles held.
    float wallScale = 1.0f;
    struct Grab {
        int kind = HitNone;      // HitMove or HitResize
        int window = -1;
        float distance = 0;      // move: from the controller to the point held
        float ox = 0, oy = 0;    // move: the point held, from the wall's centre along its axes
        V3 topLeft;              // resize: the corner that stays
        float vx = 0, vy = 0;    // resize: the point held from that corner, along the axes (y down)
        float scale = 1;         // resize: the size when grabbed
        ULONGLONG last = 0;
    } grab[2];
    ComPtr<ID2D1StrokeStyle> roundCaps;
    bool monitorHadPicture = false;
    std::wstring monitorProblem;
    std::atomic<bool> sortByName { false }; // the games' order: by name, else the last played first
    uint32_t eyeWidth = 0, eyeHeight = 0; // the driver's size per eye (what 100 % means)
    uint32_t scaleApp = 0;     // the game started from Home whose resolution counts (until Home shows again)
    uint32_t settingsApp = 0;  // the game whose settings the wall shows (0: the games)
    bool globalOpen = false;   // the gear's settings shown
    int dragging[2] = { HitNone, HitNone }; // the slider a trigger holds (HitSlider)
    int draggingWindow[2] = { -1, -1 };
    int slideFrom = -1, slideDir = 0; // a page change sliding in (slideFrom: the page before)
    ULONGLONG slideStart = 0;
    bool exitRequested = false;
    // The error line below the wall (empty: not shown); until the next start.
    std::wstring error;
    // A game start waiting for Steam's client, which Home started (0: none).
    uint32_t steamWaitApp = 0;
    ULONGLONG steamReadySince = 0;
    // The game's process Home watches, to tell when it crashed (also one started from Steam:
    // the process of the OpenXR app that connected).
    struct GameWatch {
        HANDLE process = nullptr;
        std::wstring name;
        ULONGLONG start = 0;
        bool connected = false; // it sent frames
    } watch;
    bool dirty = true;
    // The test picture (the gear's page): only it, on window 0's wall, on black; a trigger ends it.
    bool testPicture = false;
    bool testDrawn = false;
    std::vector<ComPtr<IDWriteTextFormat>> testFormats;
    bool loaded = false, loadFailed = false;

    bool Load();
    void Unload();

    void Use(int i) {
        const Window& w = windows[i];
        placed = w.placed;
        wallCenter = w.wallCenter, wallX = w.wallX, wallY = w.wallY;
        monitorShown = w.monitorShown;
        wallW = w.wallW;
        wallScale = w.wallScale;
        monitorHadPicture = w.monitorHadPicture;
        monitorProblem = w.monitorProblem;
        settingsApp = w.settingsApp;
        globalOpen = w.globalOpen;
        page = w.page;
        slideFrom = w.slideFrom, slideDir = w.slideDir, slideStart = w.slideStart;
        hover[0] = w.hover[0], hover[1] = w.hover[1];
        hoverSince[0] = w.hoverSince[0], hoverSince[1] = w.hoverSince[1];
        tooltipShown = w.tooltipShown;
        current = i;
    }
    void Keep() {
        Window& w = windows[current];
        w.placed = placed;
        w.wallCenter = wallCenter, w.wallX = wallX, w.wallY = wallY;
        w.monitorShown = monitorShown;
        w.wallW = wallW;
        w.wallScale = wallScale;
        w.monitorHadPicture = monitorHadPicture;
        w.monitorProblem = monitorProblem;
        w.settingsApp = settingsApp;
        w.globalOpen = globalOpen;
        w.page = page;
        w.slideFrom = slideFrom, w.slideDir = slideDir, w.slideStart = slideStart;
        w.hover[0] = hover[0], w.hover[1] = hover[1];
        w.hoverSince[0] = hoverSince[0], w.hoverSince[1] = hoverSince[1];
        w.tooltipShown = tooltipShown;
        current = -1;
    }
    // The game Home started connected: when that is another program than the one started (a
    // launcher's game) and lies in the game's folder, it is kept as the game's program (its
    // profile goes by it), and a profile made for the launcher moves to it.
    void LearnGameProgram(uint32_t processId) {
        if (launchingApp == 0) {
            return;
        }
        std::wstring program;
        if (HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId)) {
            wchar_t path[MAX_PATH] = {};
            DWORD size = MAX_PATH;
            if (QueryFullProcessImageNameW(process, 0, path, &size)) {
                program.assign(path, size);
            }
            CloseHandle(process);
        }
        HomeGame* game = GameRef(launchingApp);
        if (program.empty() || !game) {
            return;
        }
        std::wstring folder = game->installDir;
        if (folder.empty()) {
            folder = game->executable.substr(0, game->executable.find_last_of(L'\\'));
        }
        const bool same = _wcsicmp(program.c_str(), game->executable.c_str()) == 0;
        const bool inside = !folder.empty() && program.size() > folder.size() && _wcsnicmp(program.c_str(), folder.c_str(), folder.size()) == 0
                            && (program[folder.size()] == L'\\' || program[folder.size()] == L'/');
        if (!same && !inside) {
            log("home: %s connected as %s, not in its folder: not kept as its program", HomeNarrow(game->name).c_str(), HomeNarrow(program).c_str());
            return;
        }
        const std::wstring now = same ? std::wstring() : program;
        if (_wcsicmp(now.c_str(), game->gameProgram.c_str()) == 0) {
            return;
        }
        if (!now.empty() && profiles) {
            profiles->MoveToProgram(game->executable, now, log);
        }
        game->gameProgram = now;
        log("home: %s: its game program is %s", HomeNarrow(game->name).c_str(), now.empty() ? "the one started" : HomeNarrow(now).c_str());
        SaveDb();
    }
    // Game profiles from before that have no path: the programs' paths from the games.
    void FillProfilePaths() {
        if (!profiles) {
            return;
        }
        std::vector<std::wstring> programs;
        for (const HomeGame& game : games) {
            programs.push_back(game.ProfileProgram());
        }
        profiles->FillPaths(programs, log);
    }
    // The first window's size (the one kept in home.json).
    float MainScale() const { return current == 0 || windows.empty() ? wallScale : windows[0].wallScale; }
    // The capture of the monitor the window being handled shows.
    HomeDesktop* Capture() const {
        auto it = captures.find(monitorShown);
        return monitorShown != 0 && it != captures.end() ? it->second.get() : nullptr;
    }

    std::wstring HomeDir() const { return root + L"\\home"; }
    // The runtime for the game's bitness: a 32-bit OpenVR game gets OpenComposite and the runtime in 32 bit.
    std::wstring RuntimeJson(const HomeGame* game = nullptr) const {
        const bool bits32 = game && !game->openxr && game->openvr && !game->openvr64;
        return root + (bits32 ? L"\\openxr\\alvr-openxr-32.json" : L"\\openxr\\alvr-openxr.json");
    }
    std::wstring OpenCompositeDll32() const { return root + L"\\openxr\\opencomposite\\openvr_api32.dll"; }
    // OpenComposite (OpenVR -> OpenXR, 64 bit), put in for a start of an OpenVR game.
    std::wstring OpenCompositeDll() const { return root + L"\\openxr\\opencomposite\\openvr_api.dll"; }
    std::wstring SwapStateFile() const { return root + L"\\alvr_home_opencomposite.txt"; }
    std::vector<HANDLE> gameProcesses; // the processes of a game Home put OpenComposite in for
    ULONGLONG lastRestoreTry = 0;

    // Before the database existed: the old text files, once (their sort and the games' own
    // resolutions, a share of the Video setting, which go into the games' profiles).
    void LoadOldSettings() {
        // Lines "render_scale <share>", "sort name|recent", "game <app id> <0|1> <share>"; and the
        // starts "<app id> <unix time>".
        std::ifstream old(root + L"\\alvr_home_settings.txt");
        std::string line;
        while (std::getline(old, line)) {
            std::istringstream words(line);
            std::string key;
            words >> key;
            if (key == "sort") {
                std::string value;
                words >> value;
                sortByName = value == "name";
            } else if (key == "game") {
                uint32_t appId;
                int on;
                float value;
                if (words >> appId >> on >> value && appId != 0) {
                    oldGameSettings[appId] = { on != 0, std::clamp(value, 0.4f, 1.0f) };
                }
            }
        }
        std::ifstream recent(root + L"\\alvr_home_recent.txt");
        uint32_t app;
        uint64_t when;
        while (recent >> app >> when) {
            oldRecent[app] = std::max(oldRecent[app], when);
        }
    }
    // Home's own settings live in home.json with the games.
    // The language (a home_text.h code): texts, dates and the fonts' locale.
    void ApplyLanguage(const std::string& code) {
        const int language = std::max(0, HomeLanguageByCode(code));
        if (language == HomeLanguage()) {
            return;
        }
        HomeSetLanguage(language);
        MakeFormats();
        {
            std::lock_guard<std::mutex> lock(gamesMutex);
            SortGames(games);
        }
        log("home: language %s", HomeLanguageCode(language));
        dirty = true;
    }
    void SaveSettings() {
        db.sortByName = sortByName;
        db.wallScale = MainScale();
        SaveDb();
    }
    // home.json as Home last wrote or read it: when the file is newer, the dashboard changed it.
    FILETIME dbStamp = {};
    ULONGLONG lastDbCheck = 0;
    FILETIME DbFileTime() const {
        WIN32_FILE_ATTRIBUTE_DATA a;
        return GetFileAttributesExW((HomeDir() + L"\\home.json").c_str(), GetFileExInfoStandard, &a) ? a.ftLastWriteTime : FILETIME {};
    }
    void SaveDb() {
        db.sortByName = sortByName;
        db.language = HomeLanguageCode(HomeLanguage());
        db.wallScale = MainScale();
        if (SaveHomeDb(HomeDir(), db, log)) {
            db.fromOldFiles = false; // home.json written, the old files kept aside
        }
        dbStamp = DbFileTime();
    }
    // The dashboard's changes (Games tab): read again before Home changes anything, and once a second.
    void ReloadIfChanged() {
        const FILETIME now = DbFileTime();
        if (CompareFileTime(&now, &dbStamp) == 0) {
            return;
        }
        dbStamp = now;
        HomeDb fresh;
        if (!LoadHomeDb(HomeDir(), fresh, log)) {
            return;
        }
        db = std::move(fresh);
        sortByName = db.sortByName;
        ApplyLanguage(db.language);
        if (!windows.empty()) {
            windows[0].wallScale = db.wallScale;
        }
        if (current == 0) {
            wallScale = db.wallScale;
        }
        MarkOpenComposite();
        SortGames(games);
        covers.clear();
        dirty = true;
        log("home: home.json changed outside Home, read again (%zu games)", games.size());
        if (db.changed) {
            db.changed = false;
            SaveDb();
        }
    }
    HomeGame* GameRef(uint32_t id) {
        for (HomeGame& game : games) {
            if (game.id == id) {
                return &game;
            }
        }
        return nullptr;
    }
    // headset_view.json (the server writes it when a headset connects), read every few seconds.
    void ReadView() {
        if (lastViewRead != 0 && GetTickCount64() - lastViewRead < 3000) {
            return;
        }
        lastViewRead = GetTickCount64();
        HomeHeadsetView v;
        if (ReadHomeHeadsetView(root + L"\\headset_view.json", v)
            && (v.nativeWidth != headsetView.nativeWidth || v.nativeHeight != headsetView.nativeHeight
                || v.emulatedWidth != headsetView.emulatedWidth || v.emulatedHeight != headsetView.emulatedHeight)) {
            headsetView = v;
            dirty = true;
        }
    }
    // The Video setting as a factor of the headset's own size.
    float VideoFactor() const { return headsetView.Known() ? float(headsetView.emulatedWidth) / headsetView.nativeWidth : 1.0f; }
    // A game's override as shown: the one being changed, else its profile's.
    HomeResolutionOverride OverrideOf(const HomeGame& game) const {
        if (editDirty && _wcsicmp(editExe.c_str(), game.ProfileProgram().c_str()) == 0) {
            return edit;
        }
        return profiles ? profiles->OverrideFor(game.ProfileProgram()) : HomeResolutionOverride {};
    }
    // The factor of the headset's own size an override stands for (off: the Video setting's).
    float FactorOf(const HomeResolutionOverride& o) const {
        if (!o.enabled) {
            return VideoFactor();
        }
        if (o.absolute && o.width > 0 && headsetView.Known()) {
            return float(o.width) / headsetView.nativeWidth;
        }
        return o.scale;
    }
    static float Step10(float value) { return std::clamp(std::round(value * 10) / 10, 0.3f, 2.0f); }
    // The override being changed into the game's profile.
    void CommitOverride() {
        if (!editDirty || !profiles) {
            return;
        }
        editDirty = false;
        if (profiles->SetOverride(editExe, editName, edit, log)) {
            log("home: resolution override of %s: %s %d %%", HomeNarrow(editName).c_str(), edit.enabled ? "on" : "off",
                int(std::lround(edit.scale * 100)));
        } else {
            Fail(HomeF(TxProfileNotWritten, { editName }));
        }
        dirty = true;
    }
    // Own resolutions from before (a share of the Video setting) into the games' profiles, once
    // the headset's size is known.
    void MigrateOwnScales() {
        if (!profiles || !headsetView.Known()) {
            return;
        }
        bool moved = false;
        for (HomeGame& game : games) {
            if (!game.ownScale) {
                continue;
            }
            HomeResolutionOverride o;
            o.enabled = true;
            o.scale = std::round(game.scale * VideoFactor() * 100) / 100;
            if (profiles->SetOverride(game.ProfileProgram(), game.name, o, log)) {
                log("home: %s: its own resolution (%d %% of the Video setting) went into its profile as %d %%", HomeNarrow(game.name).c_str(),
                    int(std::lround(game.scale * 100)), int(std::lround(o.scale * 100)));
                game.ownScale = false;
                moved = true;
            }
        }
        if (moved) {
            SaveDb();
            dirty = true;
        }
    }

    // A search on its own thread ("steam", "gog", "epic"); its finds are merged on Home's thread
    // (ApplySearch). One at a time.
    void StartSearch(const std::string& source) {
        if (scanning.exchange(true)) {
            return;
        }
        if (scanThread.joinable()) {
            scanThread.join();
        }
        scanSource = source;
        {
            std::lock_guard<std::mutex> lock(gamesMutex);
            searchWhere.clear();
            searchFound = 0;
        }
        dirty = true;
        std::vector<HomeGame> known = games; // Steam: the folder searches it can skip
        scanThread = std::thread([this, source, known = std::move(known)] {
            const HomeProgressFn progress = [this](const std::wstring& where, int found) {
                std::lock_guard<std::mutex> lock(gamesMutex);
                searchWhere = where;
                searchFound = found;
            };
            std::vector<HomeGame> found = source == "gog"    ? FindGogVrGames(progress, log)
                                          : source == "epic" ? FindEpicVrGames(progress, log)
                                                             : FindSteamVrGames(known, progress, log);
            {
                std::lock_guard<std::mutex> lock(gamesMutex);
                pendingFound = std::move(found);
                pendingReady = true;
            }
            scanning = false;
        });
    }

    static std::wstring SourceName(const std::string& source) {
        return source == "gog"      ? L"GOG"
               : source == "epic"   ? L"Epic"
               : source == "steam"  ? L"Steam"
               : source == "manual" ? HomeT(TxSourceManual)
                                    : HomeWide(source);
    }

    // Which OpenVR games can start through OpenComposite (its DLLs and the 32-bit runtime there).
    void MarkOpenComposite() {
        auto exists = [](const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; };
        const bool openComposite64 = exists(OpenCompositeDll()), openComposite32 = exists(OpenCompositeDll32()),
                   runtime32 = exists(root + L"\\openxr\\alvr-openxr-32.json");
        for (HomeGame& game : games) {
            game.openComposite = !game.openxr && game.openvr && (game.openvr64 ? openComposite64 : openComposite32 && runtime32);
        }
    }

    // A finished search's finds into the database (Home's thread).
    void ApplySearch() {
        std::vector<HomeGame> found;
        {
            std::lock_guard<std::mutex> lock(gamesMutex);
            if (!pendingReady) {
                return;
            }
        }
        ReloadIfChanged(); // merged into what the dashboard may have changed meanwhile
        {
            std::lock_guard<std::mutex> lock(gamesMutex);
            pendingReady = false;
            found = std::move(pendingFound);
        }
        const HomeMergeResult result = MergeHomeGames(HomeDir(), db, std::move(found), log);
        if (migrating && scanSource == "steam") {
            // The values of the old text files, once.
            for (HomeGame& game : games) {
                if (game.source != "steam") {
                    continue;
                }
                if (auto it = oldGameSettings.find(game.id); it != oldGameSettings.end()) {
                    game.ownScale = it->second.first;
                    game.scale = it->second.second;
                }
                if (auto it = oldRecent.find(game.id); it != oldRecent.end()) {
                    game.lastPlayed = std::max(game.lastPlayed, it->second);
                }
            }
            migrating = false;
            for (const wchar_t* name : { L"alvr_home_settings.txt", L"alvr_home_recent.txt", L"alvr_home_games_cache2.txt" }) {
                const std::wstring file = root + L"\\" + name;
                MoveFileExW(file.c_str(), (file + L".migrated").c_str(), MOVEFILE_REPLACE_EXISTING);
            }
            log("home: the old settings files went into home\\ (kept as *.migrated)");
        }
        MarkOpenComposite();
        SortGames(games);
        SaveDb();
        FillProfilePaths();
        covers.clear(); // new or changed covers
        searchResult = HomeF(TxSearchResult, { SourceName(scanSource), std::to_wstring(result.added), std::to_wstring(result.known) })
                       + (result.skipped ? HomeF(TxSearchSkipped, { std::to_wstring(result.skipped) }) : std::wstring());
        log("home: search %s: %d new, %d known, %d skipped (removed)", scanSource.c_str(), result.added, result.known, result.skipped);
        gamesReady = true;
        dirty = true;
    }

    // The order the sort button sets (the scan gives the last played first).
    void SortGames(std::vector<HomeGame>& list) const {
        if (sortByName) {
            std::stable_sort(list.begin(), list.end(), [](const HomeGame& a, const HomeGame& b) {
                return CompareStringEx(HomeLocale(), NORM_IGNORECASE | SORT_DIGITSASNUMBERS, a.name.c_str(), int(a.name.size()), b.name.c_str(),
                                       int(b.name.size()), nullptr, nullptr, 0)
                       == CSTR_LESS_THAN;
            });
        } else {
            std::stable_sort(list.begin(), list.end(), [](const HomeGame& a, const HomeGame& b) {
                return a.lastPlayed != b.lastPlayed ? a.lastPlayed > b.lastPlayed : a.name < b.name;
            });
        }
    }

    // The text formats, in the current language's locale (Home's language setting).
    void MakeFormats() {
        if (!dwrite) {
            return;
        }
        auto format = [&](float size, DWRITE_FONT_WEIGHT weight, DWRITE_TEXT_ALIGNMENT align, ComPtr<IDWriteTextFormat>& out) {
            out.Reset();
            dwrite->CreateTextFormat(L"Segoe UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, HomeLocale(), &out);
            if (out) {
                out->SetTextAlignment(align);
                out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                ComPtr<IDWriteInlineObject> ellipsis;
                dwrite->CreateEllipsisTrimmingSign(out.Get(), &ellipsis);
                DWRITE_TRIMMING trimming = { DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
                out->SetTrimming(&trimming, ellipsis.Get());
            }
        };
        format(72, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, titleFormat);
        format(34, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, statusFormat);
        format(28, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, nameFormat);
        format(38, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, barFormat);
        format(24, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, badgeFormat);
        if (titleFormat) {
            titleFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
        if (nameFormat) {
            nameFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        }
        // The settings of a game: its name, the labels and the values (paths wrap anywhere).
        format(58, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, headFormat);
        format(30, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, labelFormat);
        format(30, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, valueFormat);
        format(38, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, optionFormat);
        if (labelFormat) {
            labelFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        }
        if (valueFormat) {
            valueFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            valueFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
        }

    }

    bool MakeText() {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.GetAddressOf()))
            || FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dwrite.GetAddressOf())))
            || FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
            log("home: no Direct2D / DirectWrite / WIC");
            return false;
        }
        MakeFormats();

        D3D11_TEXTURE2D_DESC td = {};
        td.Width = kTexW;  // the wall (wider for a wide monitor)
        td.Height = kAtlasH; // per window its wall, the handles, below the first the error line
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<IDXGISurface> surface;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &wallTexture)) || FAILED(device->CreateShaderResourceView(wallTexture.Get(), nullptr, &wallView))
            || FAILED(wallTexture.As(&surface))) {
            log("home: cannot make the wall's texture");
            return false;
        }
        const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
        if (FAILED(d2d->CreateDxgiSurfaceRenderTarget(surface.Get(), &props, &target))) {
            log("home: Direct2D cannot draw into the wall's texture (is the device made with BGRA support?)");
            return false;
        }
        target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        return true;
    }

    ID2D1Bitmap* Cover(const HomeGame& game) {
        auto it = covers.find(game.id);
        if (it != covers.end()) {
            return it->second.Get();
        }
        ComPtr<ID2D1Bitmap>& bitmap = covers[game.id];
        if (game.cover.empty()) {
            return nullptr;
        }
        ComPtr<IWICBitmapDecoder> decoder;
        ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICFormatConverter> converter;
        if (SUCCEEDED(wic->CreateDecoderFromFilename(game.cover.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder))
            && SUCCEEDED(decoder->GetFrame(0, &frame)) && SUCCEEDED(wic->CreateFormatConverter(&converter))
            && SUCCEEDED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                               WICBitmapPaletteTypeMedianCut))) {
            target->CreateBitmapFromWicBitmap(converter.Get(), nullptr, &bitmap);
        }
        return bitmap.Get();
    }

    bool Hot(int hit) const { return hover[0] == hit || hover[1] == hit; }

    float PxPerM() const { return kWallW / (kWallWidthM * wallScale); }
    // The bar below the wall, and whether a wall pixel is on the quarter circle at its corner.
    Rect MoveBar() const { return { wallW * 0.5f - 300, kWallH + kHandleGap, wallW * 0.5f + 300, kWallH + kHandleGap + kHandleThick }; }
    bool OnResizeArc(float x, float y) const {
        const float dx = x - (wallW - kCornerR), dy = y - (kWallH - kCornerR);
        const float r = std::sqrt(dx * dx + dy * dy);
        return dx > -8 && dy > -8 && r >= kCornerR + kHandleGap - 10 && r <= kCornerR + kHandleGap + kHandleThick + 10;
    }
    bool Held(int kind) const {
        return (grab[0].kind == kind && grab[0].window == current) || (grab[1].kind == kind && grab[1].window == current);
    }

    // The handles, in the frame's colour (lit while pointed at or held).
    void DrawHandles(ID2D1SolidColorBrush* brush) {
        const auto color = [&](int kind) {
            return Hot(kind) || Held(kind) ? D2D1::ColorF(0.35f, 0.85f, 1.0f, 0.95f) : D2D1::ColorF(0.30f, 0.62f, 0.78f, 0.6f);
        };
        const Rect bar = MoveBar();
        brush->SetColor(color(HitMove));
        target->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bar.left, bar.top, bar.right, bar.bottom), kHandleThick * 0.5f, kHandleThick * 0.5f), brush);
        if (!roundCaps) {
            d2d->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND), nullptr, 0, &roundCaps);
        }
        ComPtr<ID2D1PathGeometry> arc;
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(d2d->CreatePathGeometry(&arc)) && SUCCEEDED(arc->Open(&sink))) {
            const float cx = wallW - kCornerR, cy = kWallH - kCornerR, r = kCornerR + kHandleGap + kHandleThick * 0.5f;
            sink->BeginFigure(D2D1::Point2F(cx + r, cy), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(cx, cy + r), D2D1::SizeF(r, r), 0, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->Close();
            brush->SetColor(color(HitResize));
            target->DrawGeometry(arc.Get(), brush, kHandleThick, roundCaps.Get());
        }
    }

    // A handle taken: what stays fixed while it is held.
    void StartGrab(int hand, int kind, const HomeController& c, const V3& point) {
        Grab& g = grab[hand];
        g = {};
        g.kind = kind;
        g.last = GetTickCount64();
        V3 origin, dir;
        AimRay(c.raw, hand, origin, dir);
        if (kind == HitMove) {
            g.distance = std::sqrt(Dot(point - origin, point - origin));
            g.ox = Dot(point - wallCenter, wallX);
            g.oy = Dot(point - wallCenter, wallY);
        } else {
            const float halfW = wallW * 0.5f / PxPerM(), halfH = kWallH * 0.5f / PxPerM();
            g.topLeft = wallCenter - wallX * halfW + wallY * halfH;
            g.vx = Dot(point - g.topLeft, wallX);
            g.vy = -Dot(point - g.topLeft, wallY);
            g.scale = wallScale;
        }
        dirty = true;
    }

    // A handle held: the wall follows the pointer (move: it turns to face the head; the stick up /
    // down pushes it away or pulls it closer), or grows and shrinks from its top left corner.
    void UpdateGrab(int hand, const HomeController& c, const HomeView& view) {
        Grab& g = grab[hand];
        V3 origin, dir;
        AimRay(c.raw, hand, origin, dir);
        const ULONGLONG now = GetTickCount64();
        const float dt = std::min(0.1f, (now - g.last) / 1000.0f);
        g.last = now;
        if (g.kind == HitMove) {
            if (std::abs(c.thumbstick[1]) > 0.3f) {
                g.distance = std::clamp(g.distance + c.thumbstick[1] * 1.5f * dt, 0.4f, 10.0f);
            }
            const V3 held = origin + dir * g.distance;
            V3 forward = held - ToV(view.head.position);
            forward.y = 0;
            if (Dot(forward, forward) > 1e-4f) {
                forward = Normalize(forward);
                wallX = Normalize(Cross(forward, V3 { 0, 1, 0 }));
                wallY = { 0, 1, 0 };
            }
            wallCenter = held - wallX * g.ox - wallY * g.oy;
            return;
        }
        // Resize: where the pointer meets the wall's plane, from the corner that stays.
        const V3 normal = Cross(wallX, wallY);
        const float denom = Dot(dir, normal);
        if (std::abs(denom) < 1e-4f) {
            return;
        }
        const V3 point = origin + dir * (Dot(g.topLeft - origin, normal) / denom);
        const float vx = Dot(point - g.topLeft, wallX), vy = -Dot(point - g.topLeft, wallY);
        const float along = (vx * g.vx + vy * g.vy) / std::max(1e-4f, g.vx * g.vx + g.vy * g.vy);
        wallScale = std::clamp(g.scale * along, kWallScaleMin, kWallScaleMax);
        const float halfW = wallW * 0.5f / PxPerM(), halfH = kWallH * 0.5f / PxPerM();
        wallCenter = g.topLeft + wallX * halfW - wallY * halfH;
    }

    // The header's right buttons stay at the right edge of a wider wall.
    Rect Right(const Rect& r) const {
        const float dx = float(wallW - kWallW);
        return { r.left + dx, r.top, r.right + dx, r.bottom };
    }
    // The shown monitor's size (its picture's, else what Windows says).
    bool MonitorSize(uint32_t& w, uint32_t& h) const {
        if (monitorShown == 0) {
            return false;
        }
        const HomeDesktop* capture = Capture();
        if (capture && capture->Width() && capture->Height()) {
            w = capture->Width();
            h = capture->Height();
            return true;
        }
        return ListedSize(monitorShown, w, h);
    }
    // What Windows says about a monitor's size.
    bool ListedSize(int number, uint32_t& w, uint32_t& h) const {
        for (const HomeMonitor& monitor : monitorList.Monitors()) {
            if (monitor.number == number) {
                w = monitor.width;
                h = monitor.height;
                return w && h;
            }
        }
        return false;
    }
    // The wall's width for a view (Home: kWallW; a monitor wider than 16:9: wider).
    int WallWidthFor(int number) const {
        uint32_t w = 0, h = 0;
        if (number == 0 || !ListedSize(number, w, h)) {
            return kWallW;
        }
        const float content = (kMonitorBottom - kMonitorTop) * float(w) / float(h) + 2 * kMonitorMargin;
        return std::clamp(int(std::ceil(content / 8.0f)) * 8, kWallW, kTexW - kHandleExtent);
    }
    // The wall's width: wider for a monitor wider than 16:9.
    int WallWidth() const {
        uint32_t w = 0, h = 0;
        if (!MonitorSize(w, h)) {
            return kWallW;
        }
        const float content = (kMonitorBottom - kMonitorTop) * float(w) / float(h) + 2 * kMonitorMargin;
        return std::clamp(int(std::ceil(content / 8.0f)) * 8, kWallW, kTexW - kHandleExtent);
    }
    // Where the monitor's picture is on the wall (wall pixels).
    Rect MonitorArea() const {
        uint32_t w = 16, h = 9;
        MonitorSize(w, h);
        const float height = kMonitorBottom - kMonitorTop;
        float width = height * float(w) / float(h);
        float top = kMonitorTop, bottom = kMonitorBottom;
        if (width > wallW - 2 * kMonitorMargin) {
            // Wider than the texture allows: fitted to the width.
            width = wallW - 2 * kMonitorMargin;
            const float fitted = width * float(h) / float(w);
            top = kMonitorTop + (height - fitted) * 0.5f;
            bottom = top + fitted;
        }
        const float left = (wallW - width) * 0.5f;
        return { left, top, left + width, bottom };
    }
    void ShowMonitor(int number) {
        monitorShown = number; // its capture starts with the next frame (UpdateCaptures)
        monitorHadPicture = false;
        monitorProblem.clear();
        if (number != 0) {
            settingsApp = 0;
            globalOpen = false;
        }
        dirty = true;
    }
    bool RemoveArmed() const { return removeArmed != 0 && GetTickCount64() - removeArmed < kExitConfirmMs; }
    bool Sliding() const { return slideFrom >= 0 && GetTickCount64() - slideStart < kSlideMs; }

    void ButtonBack(ID2D1SolidColorBrush* brush, const Rect& b, bool enabled, bool hot, D2D1_COLOR_F fill, float radius = 20) {
        if (hot && enabled) {
            fill = D2D1::ColorF(0.20f, 0.42f, 0.55f);
        }
        brush->SetColor(fill);
        target->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(b.left, b.top, b.right, b.bottom), radius, radius), brush);
    }

    // One of the wall's buttons.
    void Button(ID2D1SolidColorBrush* brush, const Rect& b, const wchar_t* text, bool enabled, int hit) {
        ButtonBack(brush, b, enabled, Hot(hit), D2D1::ColorF(0.12f, 0.15f, 0.20f, enabled ? 1.0f : 0.4f));
        brush->SetColor(D2D1::ColorF(0.9f, 0.94f, 1.0f, enabled ? 1.0f : 0.35f));
        target->DrawText(text, UINT32(wcslen(text)), barFormat.Get(), D2D1::RectF(b.left, b.top, b.right, b.bottom), brush);
    }

    // The X and the gear in the header.
    void DrawHeaderButtons(ID2D1SolidColorBrush* brush) {
        const Rect kExit = Right(::kExit), kGear = Right(::kGear), kSort = Right(::kSort);
        const float cx = (kExit.left + kExit.right) * 0.5f, cy = (kExit.top + kExit.bottom) * 0.5f;
        D2D1_COLOR_F fill = D2D1::ColorF(0.12f, 0.15f, 0.20f);
        if (Hot(HitExit)) {
            fill = D2D1::ColorF(0.55f, 0.17f, 0.16f);
        }
        brush->SetColor(fill);
        target->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(kExit.left, kExit.top, kExit.right, kExit.bottom), 24, 24), brush);
        brush->SetColor(D2D1::ColorF(0.92f, 0.95f, 1.0f));
        const float a = 20;
        target->DrawLine(D2D1::Point2F(cx - a, cy - a), D2D1::Point2F(cx + a, cy + a), brush, 7);
        target->DrawLine(D2D1::Point2F(cx - a, cy + a), D2D1::Point2F(cx + a, cy - a), brush, 7);

        const float gx = (kGear.left + kGear.right) * 0.5f, gy = (kGear.top + kGear.bottom) * 0.5f;
        ButtonBack(brush, kGear, true, Hot(HitGear) || globalOpen,
                   globalOpen ? D2D1::ColorF(0.20f, 0.42f, 0.55f) : D2D1::ColorF(0.12f, 0.15f, 0.20f), 24);
        brush->SetColor(D2D1::ColorF(0.92f, 0.95f, 1.0f));
        D2D1_MATRIX_3X2_F old;
        target->GetTransform(&old);
        for (int tooth = 0; tooth < 8; tooth++) {
            target->SetTransform(D2D1::Matrix3x2F::Rotation(tooth * 45.0f, D2D1::Point2F(gx, gy)) * old);
            target->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(gx - 6, gy - 30, gx + 6, gy - 16), 2, 2), brush);
        }
        target->SetTransform(old);
        target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(gx, gy), 20, 20), brush);
        brush->SetColor(globalOpen || Hot(HitGear) ? D2D1::ColorF(0.20f, 0.42f, 0.55f) : D2D1::ColorF(0.12f, 0.15f, 0.20f));
        target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(gx, gy), 8, 8), brush);

        // The house (top left): back to the games.
        const float hx = (kHome.left + kHome.right) * 0.5f, hy = (kHome.top + kHome.bottom) * 0.5f;
        const D2D1_COLOR_F homeBack = D2D1::ColorF(0.12f, 0.15f, 0.20f);
        ButtonBack(brush, kHome, true, Hot(HitHome), homeBack, 24);
        ComPtr<ID2D1PathGeometry> roof;
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(d2d->CreatePathGeometry(&roof)) && SUCCEEDED(roof->Open(&sink))) {
            sink->BeginFigure(D2D1::Point2F(hx, hy - 31), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(D2D1::Point2F(hx + 33, hy - 2));
            sink->AddLine(D2D1::Point2F(hx - 33, hy - 2));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            brush->SetColor(D2D1::ColorF(0.92f, 0.95f, 1.0f));
            target->FillGeometry(roof.Get(), brush);
        }
        brush->SetColor(D2D1::ColorF(0.92f, 0.95f, 1.0f));
        target->FillRectangle(D2D1::RectF(hx - 23, hy - 4, hx + 23, hy + 28), brush);
        brush->SetColor(Hot(HitHome) ? D2D1::ColorF(0.20f, 0.42f, 0.55f) : homeBack);
        target->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(hx - 7, hy + 8, hx + 7, hy + 29), 3, 3), brush);

        // A monitor per monitor of the PC, with its number (lit while shown).
        const auto& monitors = monitorList.Monitors();
        for (int i = 0; i < int(monitors.size()); i++) {
            const Rect b = MonitorButton(i);
            const bool shown = monitors[i].number == monitorShown;
            const bool hot = Hot(kHitMonitor + i);
            ButtonBack(brush, b, true, hot || shown, shown ? D2D1::ColorF(0.20f, 0.42f, 0.55f) : homeBack, 24);
            const float mx = (b.left + b.right) * 0.5f, my = (b.top + b.bottom) * 0.5f;
            brush->SetColor(D2D1::ColorF(0.92f, 0.95f, 1.0f));
            target->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(mx - 32, my - 28, mx + 32, my + 14), 4, 4), brush, 5);
            target->DrawLine(D2D1::Point2F(mx, my + 16), D2D1::Point2F(mx, my + 25), brush, 5);
            target->DrawLine(D2D1::Point2F(mx - 16, my + 27), D2D1::Point2F(mx + 16, my + 27), brush, 5);
            const std::wstring number = std::to_wstring(monitors[i].number);
            target->DrawText(number.c_str(), UINT32(number.size()), badgeFormat.Get(), D2D1::RectF(mx - 30, my - 27, mx + 30, my + 13), brush);
        }

        // The sort button: an arrow down, and right of it what the order goes by ("A Z" or a clock).
        const float sx = (kSort.left + kSort.right) * 0.5f, sy = (kSort.top + kSort.bottom) * 0.5f;
        ButtonBack(brush, kSort, true, Hot(HitSort), D2D1::ColorF(0.12f, 0.15f, 0.20f), 24);
        brush->SetColor(D2D1::ColorF(0.92f, 0.95f, 1.0f));
        const float ax = sx - 18;
        target->DrawLine(D2D1::Point2F(ax, sy - 28), D2D1::Point2F(ax, sy + 26), brush, 5);
        target->DrawLine(D2D1::Point2F(ax - 11, sy + 15), D2D1::Point2F(ax, sy + 28), brush, 5);
        target->DrawLine(D2D1::Point2F(ax + 11, sy + 15), D2D1::Point2F(ax, sy + 28), brush, 5);
        const float rx = sx + 16;
        if (sortByName) {
            target->DrawText(L"A", 1, badgeFormat.Get(), D2D1::RectF(rx - 16, sy - 34, rx + 16, sy - 2), brush);
            target->DrawText(L"Z", 1, badgeFormat.Get(), D2D1::RectF(rx - 16, sy + 2, rx + 16, sy + 34), brush);
        } else {
            target->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(rx, sy), 17, 17), brush, 4);
            target->DrawLine(D2D1::Point2F(rx, sy), D2D1::Point2F(rx, sy - 10), brush, 4);
            target->DrawLine(D2D1::Point2F(rx, sy), D2D1::Point2F(rx + 8, sy + 4), brush, 4);
        }
    }

    // The wall's picture, drawn again when something on it changed.
    void DrawWall() {
        std::vector<HomeGame> list;
        bool ready;
        {
            std::lock_guard<std::mutex> lock(gamesMutex);
            list = games;
            ready = gamesReady;
        }
        const int pages = std::max(1, int((list.size() + kPerPage - 1) / kPerPage));
        page = std::clamp(page, 0, pages - 1);
        const HomeGame* shown = nullptr;
        if (settingsApp != 0) {
            for (const HomeGame& game : list) {
                if (game.id == settingsApp) {
                    shown = &game;
                    break;
                }
            }
            if (!shown) {
                settingsApp = 0; // no longer in the list
            }
        }

        wallW = WallWidth();
        ComPtr<ID2D1SolidColorBrush> brush;
        target->BeginDraw();
        // The window's strip of the texture.
        target->SetTransform(D2D1::Matrix3x2F::Translation(0, float(current * kTexH)));
        target->PushAxisAlignedClip(D2D1::RectF(0, 0, float(kTexW), float(kTexH)), D2D1_ANTIALIAS_MODE_ALIASED);
        target->Clear(D2D1::ColorF(0, 0, 0, 0));
        target->CreateSolidColorBrush(D2D1::ColorF(0.06f, 0.075f, 0.10f, 1.0f), &brush);
        target->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0, 0, float(wallW), kWallH), 48, 48), brush.Get());
        brush->SetColor(D2D1::ColorF(0.30f, 0.62f, 0.78f, 0.6f));
        target->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(3, 3, wallW - 3.0f, kWallH - 3), 46, 46), brush.Get(), 4);

        brush->SetColor(D2D1::ColorF(0.92f, 0.95f, 1.0f));
        target->DrawText(L"ALVR Home", 9, titleFormat.Get(), D2D1::RectF(wallW * 0.5f - 400, 40, wallW * 0.5f + 400, 150), brush.Get());
        std::wstring line = status;
        if (line.empty() && !ready) {
            line = HomeT(TxReadingGames);
        }
        brush->SetColor(D2D1::ColorF(0.62f, 0.70f, 0.80f));
        const float statusLeft = (monitorList.Monitors().empty() ? kHome.right : MonitorButton(int(monitorList.Monitors().size()) - 1).right) + 40;
        target->DrawText(line.c_str(), UINT32(line.size()), statusFormat.Get(), D2D1::RectF(statusLeft, 50, wallW * 0.5f - 200, 140), brush.Get());
        DrawHeaderButtons(brush.Get());

        if (monitorShown != 0) {
            DrawMonitorView(brush.Get());
        } else if (globalOpen) {
            DrawGlobal(brush.Get(), list);
        } else if (shown) {
            DrawSettings(brush.Get(), *shown);
        } else {
            DrawGames(brush.Get(), list, pages);
        }
        DrawHandles(brush.Get());
        DrawTooltip(brush.Get());
        if (current == 0) {
            DrawError(brush.Get()); // below the first window only
        }
        target->PopAxisAlignedClip();
        target->SetTransform(D2D1::Matrix3x2F::Identity());
        target->EndDraw();
        dirty = false;
    }

    // The test picture into this window's strip (window 0): on black a logo, text from large to
    // tiny, lines 1 to 6 px wide, a thin ring like a game's reticle, a fine checker and a grid of
    // dots: sharp, high contrast edges on a still background, where the frame interpolation's
    // small mistakes show (a loading screen's logo had blocks jumping out).
    void DrawTestPicture() {
        if (testFormats.empty()) {
            for (float size : { 140.0f, 96.0f, 64.0f, 40.0f, 28.0f, 20.0f, 14.0f }) {
                ComPtr<IDWriteTextFormat> f;
                dwrite->CreateTextFormat(L"Segoe UI", nullptr, size >= 64 ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                                         DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"en-US", &f);
                if (f) {
                    f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                }
                testFormats.push_back(f);
            }
        }
        wallW = kWallW;
        ComPtr<ID2D1SolidColorBrush> brush;
        target->BeginDraw();
        target->SetTransform(D2D1::Matrix3x2F::Translation(0, float(current * kTexH)));
        target->PushAxisAlignedClip(D2D1::RectF(0, 0, float(kTexW), float(kTexH)), D2D1_ANTIALIAS_MODE_ALIASED);
        target->Clear(D2D1::ColorF(0, 0, 0, 1));
        target->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush);
        auto text = [&](const wchar_t* t, int format, float x, float y, float w, float h) {
            if (testFormats[format]) {
                target->DrawText(t, UINT32(wcslen(t)), testFormats[format].Get(), D2D1::RectF(x, y, x + w, y + h), brush.Get());
            }
        };
        // The logo: two rings and a triangle, and "ALVR" beside it.
        const D2D1_POINT_2F logo = D2D1::Point2F(360, 330);
        target->DrawEllipse(D2D1::Ellipse(logo, 190, 190), brush.Get(), 14);
        target->DrawEllipse(D2D1::Ellipse(logo, 130, 130), brush.Get(), 6);
        ComPtr<ID2D1PathGeometry> triangle;
        ComPtr<ID2D1Factory> factory;
        target->GetFactory(&factory);
        if (SUCCEEDED(factory->CreatePathGeometry(&triangle))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(triangle->Open(&sink))) {
                sink->BeginFigure(D2D1::Point2F(logo.x - 50, logo.y - 80), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(logo.x + 85, logo.y));
                sink->AddLine(D2D1::Point2F(logo.x - 50, logo.y + 80));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                target->FillGeometry(triangle.Get(), brush.Get());
            }
        }
        text(L"ALVR", 0, 620, 200, 900, 200);
        text(L"Test 0123456789", 2, 620, 400, 1200, 90);
        // Text from large to tiny.
        float y = 600;
        const wchar_t* lines[] = { L"The quick brown fox jumps over the lazy dog", L"Falsches \x00DC" L"ben von Xylophonmusik qu\x00E4" L"lt jeden gr\x00F6\x00DF" L"eren Zwerg",
                                   L"ABCDEFGHIJKLMNOPQRSTUVWXYZ 0123456789", L"abcdefghijklmnopqrstuvwxyz !?.,;:()[]{}",
                                   L"Speed 19u/s  +34.53, -38.37  Shield 100%" };
        for (int i = 0; i < 5; i++) {
            const int format = 2 + i; // 64 down to 14
            text(lines[i], format, 140, y, 2000, 110);
            y += i < 2 ? 100 : 70;
        }
        // Lines 1, 2, 3, 6 px wide, horizontal and vertical.
        float lx = 1700;
        for (float width : { 1.0f, 2.0f, 3.0f, 6.0f }) {
            target->DrawLine(D2D1::Point2F(lx, 120), D2D1::Point2F(lx, 520), brush.Get(), width);
            lx += 40;
        }
        float ly = 140;
        for (float width : { 1.0f, 2.0f, 3.0f, 6.0f }) {
            target->DrawLine(D2D1::Point2F(1900, ly), D2D1::Point2F(2420, ly), brush.Get(), width);
            ly += 40;
        }
        // A thin ring with a small one inside, as a game's reticle.
        target->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(2160, 420), 110, 110), brush.Get(), 3);
        target->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(2160, 420), 16, 16), brush.Get(), 3);
        // A fine checker (4 px squares) and a grid of 2 px dots.
        for (int cy = 0; cy < 40; cy++) {
            for (int cx = 0; cx < 60; cx++) {
                if ((cx + cy) % 2 == 0) {
                    target->FillRectangle(D2D1::RectF(1900.0f + cx * 4, 600.0f + cy * 4, 1904.0f + cx * 4, 604.0f + cy * 4), brush.Get());
                }
            }
        }
        for (int cy = 0; cy < 12; cy++) {
            for (int cx = 0; cx < 20; cx++) {
                target->FillRectangle(D2D1::RectF(1900.0f + cx * 12, 800.0f + cy * 12, 1902.0f + cx * 12, 802.0f + cy * 12), brush.Get());
            }
        }
        // How to leave it.
        brush->SetColor(D2D1::ColorF(0.55f, 0.6f, 0.68f, 1));
        const std::wstring back = HomeT(TxTestPictureBack);
        if (testFormats[4]) {
            target->DrawText(back.c_str(), UINT32(back.size()), testFormats[4].Get(), D2D1::RectF(140, kWallH - 140, 2400, kWallH - 60), brush.Get());
        }
        target->PopAxisAlignedClip();
        target->SetTransform(D2D1::Matrix3x2F::Identity());
        target->EndDraw();
    }

    // The header button a ray has pointed at for kTooltipMs (HitNone: none): its tooltip shows.
    int TooltipDue() const {
        const ULONGLONG now = GetTickCount64();
        for (int hand : { 1, 0 }) {
            const int h = hover[hand];
            if ((h == HitHome || h == HitSort || h == HitGear || h == HitExit || h >= kHitMonitor) && now - hoverSince[hand] >= kTooltipMs) {
                return h;
            }
        }
        return HitNone;
    }

    // What a header button does, in a small label right below it once a ray has pointed at it for
    // kTooltipMs.
    void DrawTooltip(ID2D1SolidColorBrush* brush) {
        const int hit = TooltipDue();
        tooltipShown = hit;
        if (hit == HitNone) {
            return;
        }
        Rect b;
        std::wstring text;
        bool warning = false;
        if (hit == HitHome) {
            b = kHome;
            text = HomeT(TxTipHome);
        } else if (hit == HitSort) {
            b = Right(::kSort);
            text = HomeT(sortByName ? TxTipSortName : TxTipSortRecent);
        } else if (hit == HitGear) {
            b = Right(::kGear);
            text = HomeT(TxSettings);
        } else if (hit == HitExit) {
            b = Right(::kExit);
            text = HomeT(current == 0 ? TxTipQuit : TxTipCloseWindow);
            warning = current == 0;
        } else {
            const auto& monitors = monitorList.Monitors();
            if (hit - kHitMonitor >= int(monitors.size())) {
                return;
            }
            b = MonitorButton(hit - kHitMonitor);
            text = HomeF(TxTipMonitor, { std::to_wstring(monitors[hit - kHitMonitor].number) });
        }
        float textW = 300;
        ComPtr<IDWriteTextLayout> layout;
        DWRITE_TEXT_METRICS metrics;
        if (SUCCEEDED(dwrite->CreateTextLayout(text.c_str(), UINT32(text.size()), labelFormat.Get(), 2000, 100, &layout))
            && SUCCEEDED(layout->GetMetrics(&metrics))) {
            textW = metrics.widthIncludingTrailingWhitespace;
        }
        const float w = textW + 40, h = 56;
        float left = (b.left + b.right) * 0.5f - w * 0.5f;
        left = std::clamp(left, 20.0f, float(wallW) - 20 - w);
        const float top = b.bottom + 12;
        const D2D1_ROUNDED_RECT box = D2D1::RoundedRect(D2D1::RectF(left, top, left + w, top + h), 14, 14);
        brush->SetColor(D2D1::ColorF(0.10f, 0.13f, 0.18f, 0.96f));
        target->FillRoundedRectangle(box, brush);
        brush->SetColor(warning ? D2D1::ColorF(0.85f, 0.35f, 0.30f) : D2D1::ColorF(0.30f, 0.62f, 0.78f, 0.8f));
        target->DrawRoundedRectangle(box, brush, 3);
        brush->SetColor(warning ? D2D1::ColorF(1.0f, 0.72f, 0.66f) : D2D1::ColorF(0.92f, 0.95f, 1.0f));
        target->DrawText(text.c_str(), UINT32(text.size()), labelFormat.Get(), D2D1::RectF(left + 20, top + 8, left + w, top + h), brush);
    }

    // A monitor instead of the games: its area dark (the picture is drawn over it as a quad of its
    // own), and why there is no picture where there is none.
    void DrawMonitorView(ID2D1SolidColorBrush* brush) {
        const Rect a = MonitorArea();
        brush->SetColor(D2D1::ColorF(0, 0, 0, 1));
        target->FillRectangle(D2D1::RectF(a.left, a.top, a.right, a.bottom), brush);
        const HomeDesktop* capture = Capture();
        if (!capture || !capture->Picture()) {
            const std::wstring text = capture && !capture->Problem().empty() ? capture->Problem()
                                                                              : HomeF(TxMonitorFetching, { std::to_wstring(monitorShown) });
            brush->SetColor(D2D1::ColorF(0.62f, 0.70f, 0.80f));
            target->DrawText(text.c_str(), UINT32(text.size()), barFormat.Get(), D2D1::RectF(a.left, a.top, a.right, a.bottom), brush);
        }
    }

    // The error line, in the texture's rows below the wall: the wall's look with a red frame and
    // one line of red text as big as the games' names.
    void DrawError(ID2D1SolidColorBrush* brush) {
        if (error.empty()) {
            return;
        }
        const float top = float(kErrorTop), bottom = float(kTexH), radius = 36;
        brush->SetColor(D2D1::ColorF(0.06f, 0.075f, 0.10f, 1.0f));
        target->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0, top, float(wallW), bottom), radius, radius), brush);
        brush->SetColor(D2D1::ColorF(0.88f, 0.25f, 0.23f, 0.9f));
        target->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(3, top + 3, wallW - 3.0f, bottom - 3), radius - 2, radius - 2), brush, 4);
        brush->SetColor(D2D1::ColorF(1.0f, 0.40f, 0.36f));
        nameFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        target->DrawText(error.c_str(), UINT32(error.size()), nameFormat.Get(), D2D1::RectF(60, top, wallW - 60.0f, bottom), brush);
        nameFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    }

    void Fail(const std::wstring& text) {
        error = text;
        status.clear();
        dirty = true;
        const int n = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), int(text.size()), nullptr, 0, nullptr, nullptr);
        std::string utf8(size_t(std::max(n, 0)), '\0');
        WideCharToMultiByte(CP_UTF8, 0, text.c_str(), int(text.size()), utf8.data(), n, nullptr, nullptr);
        log("home: error shown: %s", utf8.c_str());
    }

    void DrawCover(ID2D1SolidColorBrush* brush, const HomeGame& game, const D2D1_RECT_F& cover) {
        if (ID2D1Bitmap* bitmap = Cover(game)) {
            target->DrawBitmap(bitmap, cover, game.Startable() ? 1.0f : 0.45f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            return;
        }
        brush->SetColor(D2D1::ColorF(0.13f, 0.17f, 0.24f, game.Startable() ? 1.0f : 0.5f));
        target->FillRectangle(cover, brush);
        brush->SetColor(D2D1::ColorF(0.85f, 0.9f, 1.0f, game.Startable() ? 1.0f : 0.5f));
        nameFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        const float h = cover.bottom - cover.top;
        target->DrawText(game.name.c_str(), UINT32(game.name.size()), nameFormat.Get(),
                         D2D1::RectF(cover.left + 20, cover.top + h * 0.35f, cover.right - 20, cover.bottom - 40), brush);
        nameFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    // One page of tiles, shifted by `dx` (a page sliding in or out); `live`: hover and "...".
    void DrawPage(ID2D1SolidColorBrush* brush, const std::vector<HomeGame>& list, int shownPage, float dx, bool live) {
        for (int slot = 0; slot < kPerPage; slot++) {
            const size_t index = size_t(shownPage * kPerPage + slot);
            if (index >= list.size()) {
                break;
            }
            const HomeGame& game = list[index];
            Rect r = TileRect(slot);
            r.left += dx;
            r.right += dx;
            const D2D1_RECT_F cover = D2D1::RectF(r.left, r.top, r.right, r.top + kTileH);
            const bool hovered = live && (Hot(slot) || Hot(kHitDots + slot));
            DrawCover(brush, game, cover);
            // No labels on the tiles (how a game starts is in its settings, the "..."); a game
            // that cannot start is only dimmed.
            if (game.id == launchingApp) {
                // Starting: the tile darkened, a turning ring of dots, and the seconds since the click.
                const float t = float(GetTickCount64() - launchTime) / 1000.0f;
                brush->SetColor(D2D1::ColorF(0.02f, 0.03f, 0.05f, 0.72f));
                target->FillRectangle(cover, brush);
                const float cx = (cover.left + cover.right) * 0.5f, cy = cover.top + kTileH * 0.42f;
                for (int dot = 0; dot < 12; dot++) {
                    const float angle = dot * 3.14159265f / 6.0f;
                    const float phase = std::fmod(t * 1.2f - dot / 12.0f + 10.0f, 1.0f);
                    brush->SetColor(D2D1::ColorF(0.35f, 0.85f, 1.0f, 0.15f + 0.85f * (1.0f - phase)));
                    target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 52 * std::sin(angle), cy - 52 * std::cos(angle)), 9, 9), brush);
                }
                const std::wstring text = HomeF(TxStartingSeconds, { std::to_wstring(int(t)) });
                brush->SetColor(D2D1::ColorF(0.92f, 0.96f, 1.0f));
                target->DrawText(text.c_str(), UINT32(text.size()), barFormat.Get(), D2D1::RectF(cover.left, cy + 80, cover.right, cy + 140),
                                 brush);
                const float pulse = 0.55f + 0.45f * std::sin(t * 5.0f);
                brush->SetColor(D2D1::ColorF(0.35f, 0.85f, 1.0f, pulse));
                target->DrawRectangle(D2D1::RectF(cover.left - 6, cover.top - 6, cover.right + 6, cover.bottom + 6), brush, 8);
            } else if (hovered) {
                brush->SetColor(game.Startable() ? D2D1::ColorF(0.35f, 0.85f, 1.0f) : D2D1::ColorF(0.95f, 0.75f, 0.35f));
                target->DrawRectangle(D2D1::RectF(cover.left - 6, cover.top - 6, cover.right + 6, cover.bottom + 6), brush, 8);
                // The "..." for the game's settings.
                const Rect d = DotsRect(slot);
                const bool hot = Hot(kHitDots + slot);
                brush->SetColor(hot ? D2D1::ColorF(0.20f, 0.50f, 0.66f, 0.95f) : D2D1::ColorF(0.02f, 0.03f, 0.05f, 0.66f));
                target->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(d.left, d.top, d.right, d.bottom), 16, 16), brush);
                brush->SetColor(D2D1::ColorF(1, 1, 1));
                const float cy = (d.top + d.bottom) * 0.5f, cx = (d.left + d.right) * 0.5f;
                for (int dot = -1; dot <= 1; dot++) {
                    target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + dot * 19.0f, cy), 6, 6), brush);
                }
            }
            brush->SetColor(hovered ? D2D1::ColorF(1, 1, 1) : D2D1::ColorF(0.72f, 0.78f, 0.86f));
            target->DrawText(game.name.c_str(), UINT32(game.name.size()), nameFormat.Get(),
                             D2D1::RectF(r.left - 10, r.top + kTileH + 10, r.right + 10, r.bottom), brush);
        }
    }

    void DrawArrow(ID2D1SolidColorBrush* brush, const Rect& b, bool right, bool enabled, int hit) {
        ButtonBack(brush, b, enabled, Hot(hit), D2D1::ColorF(0.12f, 0.15f, 0.20f, enabled ? 0.9f : 0.3f), 28);
        brush->SetColor(D2D1::ColorF(0.9f, 0.94f, 1.0f, enabled ? 1.0f : 0.25f));
        const float cx = (b.left + b.right) * 0.5f + (right ? 6 : -6), cy = (b.top + b.bottom) * 0.5f, w = 22, h = 44;
        const float tip = right ? cx + w : cx - w, back = right ? cx - w : cx + w;
        target->DrawLine(D2D1::Point2F(back, cy - h), D2D1::Point2F(tip, cy), brush, 10);
        target->DrawLine(D2D1::Point2F(tip, cy), D2D1::Point2F(back, cy + h), brush, 10);
        target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(tip, cy), 5, 5), brush);
    }

    void DrawGames(ID2D1SolidColorBrush* brush, const std::vector<HomeGame>& list, int pages) {
        // The tiles; while a page changes, the old one slides out and the new one in.
        const float span = float(kColumns * (kTileW + kTileGap)) + 60;
        if (Sliding()) {
            const float t = float(GetTickCount64() - slideStart) / kSlideMs;
            const float e = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t); // ease out
            target->PushAxisAlignedClip(D2D1::RectF(kPrev.right + 10, kTilesY - 12, kNext.left - 10, kTilesBottom + 4),
                                        D2D1_ANTIALIAS_MODE_ALIASED);
            DrawPage(brush, list, slideFrom, -slideDir * span * e, false);
            DrawPage(brush, list, page, slideDir * span * (1.0f - e), false);
            target->PopAxisAlignedClip();
        } else {
            DrawPage(brush, list, page, 0, true);
        }

        DrawArrow(brush, kPrev, false, page > 0, HitPrev);
        DrawArrow(brush, kNext, true, page + 1 < pages, HitNext);
        // Below: a dot per page.
        if (pages > 1) {
            const float step = 40, y = kBarY + kBarH * 0.5f - 10;
            const float x0 = kWallW * 0.5f - (pages - 1) * step * 0.5f;
            for (int p = 0; p < pages; p++) {
                brush->SetColor(p == page ? D2D1::ColorF(0.35f, 0.85f, 1.0f) : D2D1::ColorF(0.35f, 0.40f, 0.48f));
                target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x0 + p * step, y), p == page ? 11.0f : 8.0f, p == page ? 11.0f : 8.0f), brush);
            }
        }
    }

    static std::wstring Percent(float scale) { return std::to_wstring(int(std::lround(scale * 100))) + L" %"; }

    static std::wstring LocalTime(uint64_t unixTime) {
        if (unixTime == 0) {
            return HomeT(TxNever);
        }
        ULARGE_INTEGER ticks;
        ticks.QuadPart = (unixTime + 11644473600ull) * 10000000ull;
        FILETIME utc = { ticks.LowPart, ticks.HighPart };
        SYSTEMTIME st, local;
        if (!FileTimeToSystemTime(&utc, &st) || !SystemTimeToTzSpecificLocalTime(nullptr, &st, &local)) {
            return L"?";
        }
        wchar_t date[64] = {}, clock[64] = {};
        GetDateFormatEx(HomeLocale(), DATE_SHORTDATE, &local, nullptr, date, 64, nullptr);
        GetTimeFormatEx(HomeLocale(), TIME_NOSECONDS, &local, nullptr, clock, 64);
        return std::wstring(date) + L", " + clock;
    }

    static std::wstring StartsWith(const HomeGame& game) {
        if (!game.present) {
            return HomeT(TxProgramMissing);
        }
        if (game.openxr) {
            return HomeT(TxStartsOpenXr);
        }
        if (game.openvr) {
            const std::wstring bits = HomeT(game.openvr64 ? TxBits64 : TxBits32);
            return HomeF(game.openComposite ? TxStartsOpenComposite : TxStartsNoOpenComposite, { bits });
        }
        return HomeT(TxStartsNothing);
    }

    // A label and its value (wrapping, at most 3 lines) at `y`, which moves below it.
    void InfoRow(ID2D1SolidColorBrush* brush, float labelX, float valueX, float right, float& y, float bottom, const wchar_t* label,
                 const std::wstring& value) {
        if (value.empty() || y > bottom - 40) {
            return;
        }
        brush->SetColor(D2D1::ColorF(0.55f, 0.62f, 0.72f));
        target->DrawText(label, UINT32(wcslen(label)), labelFormat.Get(), D2D1::RectF(labelX, y, valueX - 20, y + 46), brush);
        ComPtr<IDWriteTextLayout> layout;
        const float maxH = std::min(3 * 42.0f, bottom - y);
        if (FAILED(dwrite->CreateTextLayout(value.c_str(), UINT32(value.size()), valueFormat.Get(), right - valueX, maxH, &layout))) {
            return;
        }
        DWRITE_TEXT_METRICS metrics = {};
        layout->GetMetrics(&metrics);
        brush->SetColor(D2D1::ColorF(0.90f, 0.93f, 0.98f));
        target->DrawTextLayout(D2D1::Point2F(valueX, y), layout.Get(), brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        y += std::max(42.0f, std::min(metrics.height, maxH)) + 14;
    }

    // A slider over lo .. hi with a tick per `step` (longer ones at whole halves); `mark` >= 0: an
    // orange mark there (the Video setting).
    void DrawSlider(ID2D1SolidColorBrush* brush, float left, float right, float y, float value, bool active, float mark, bool hot, float lo,
                    float hi, float step) {
        const auto xOf = [&](float v) { return left + (std::clamp(v, lo, hi) - lo) / (hi - lo) * (right - left); };
        brush->SetColor(D2D1::ColorF(0.20f, 0.24f, 0.30f));
        target->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(left, y - 6, right, y + 6), 6, 6), brush);
        brush->SetColor(active ? D2D1::ColorF(0.25f, 0.66f, 0.86f) : D2D1::ColorF(0.38f, 0.43f, 0.50f));
        target->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(left, y - 6, xOf(value), y + 6), 6, 6), brush);
        const int ticks = int(std::lround((hi - lo) / step));
        for (int i = 0; i <= ticks; i++) {
            const float v = lo + i * step;
            const bool major = std::abs(v * 2 - std::round(v * 2)) < 1e-3f;
            const float x = xOf(v);
            brush->SetColor(D2D1::ColorF(0.45f, 0.50f, 0.58f, major ? 0.9f : 0.5f));
            target->DrawLine(D2D1::Point2F(x, y + 18), D2D1::Point2F(x, y + (major ? 34 : 26)), brush, 2);
        }
        if (mark >= 0) {
            brush->SetColor(D2D1::ColorF(0.95f, 0.75f, 0.35f, 0.9f));
            target->DrawLine(D2D1::Point2F(xOf(mark), y - 34), D2D1::Point2F(xOf(mark), y - 14), brush, 4);
        }
        brush->SetColor(active ? D2D1::ColorF(0.95f, 0.97f, 1.0f) : D2D1::ColorF(0.62f, 0.66f, 0.72f));
        const float radius = hot ? 32.0f : 27.0f;
        target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(xOf(value), y), radius, radius), brush);
    }

    static std::wstring Pixels(uint32_t width, uint32_t height) { return std::to_wstring(width) + L" \x00D7 " + std::to_wstring(height); }

    // A slider's value right of it: the share above, the pixels it means below.
    void DrawValue(ID2D1SolidColorBrush* brush, float left, float right, float y, const std::wstring& top, const std::wstring& bottom, bool bright) {
        brush->SetColor(bright ? D2D1::ColorF(0.95f, 0.97f, 1.0f) : D2D1::ColorF(0.62f, 0.66f, 0.72f));
        target->DrawText(top.c_str(), UINT32(top.size()), optionFormat.Get(), D2D1::RectF(left, y - 52, right, y + 2), brush);
        brush->SetColor(D2D1::ColorF(0.55f, 0.62f, 0.72f));
        target->DrawText(bottom.c_str(), UINT32(bottom.size()), labelFormat.Get(), D2D1::RectF(left, y + 6, right, y + 48), brush);
    }

    // A game's settings: its cover, where it is and how it starts, and its own resolution.
    void DrawSettings(ID2D1SolidColorBrush* brush, const HomeGame& game) {
        DrawCover(brush, game, D2D1::RectF(kSetCover.left, kSetCover.top, kSetCover.right, kSetCover.bottom));
        brush->SetColor(D2D1::ColorF(0.92f, 0.95f, 1.0f));
        target->DrawText(game.name.c_str(), UINT32(game.name.size()), headFormat.Get(), D2D1::RectF(kInfoX, 180, kInfoRight, 270), brush);

        float y = 300;
        auto row = [&](const wchar_t* label, const std::wstring& value) { InfoRow(brush, kInfoX, kInfoValueX, kInfoRight, y, 920, label, value); };
        row(HomeT(TxRowStartsVia).c_str(), StartsWith(game));
        row(HomeT(TxRowFolder).c_str(), game.installDir);
        row(HomeT(TxRowProgram).c_str(), game.executable);
        row(HomeT(TxRowArguments).c_str(), game.arguments.empty() ? HomeT(TxNone) : game.arguments);
        if (!game.workingDir.empty() && _wcsicmp(game.workingDir.c_str(), game.installDir.c_str()) != 0) {
            row(HomeT(TxRowWorkingDir).c_str(), game.workingDir);
        }
        if (game.openvr && !game.openxr && !game.openvrDirs.empty()) {
            std::wstring dirs;
            for (const std::wstring& dir : game.openvrDirs) {
                dirs += (dirs.empty() ? L"" : L"\n") + dir;
            }
            row(HomeT(game.openvrDirs.size() > 1 ? TxRowOpenVrDlls : TxRowOpenVrDll).c_str(), dirs);
        }
        row(HomeT(TxRowSource).c_str(), game.source == "manual" ? HomeT(TxSourceManualLong)
                                                : SourceName(game.source) + (game.source == "steam" ? L" \x00B7 App " : L" \x00B7 ") + HomeWide(game.sourceId));
        // What the user set in the dashboard (a search leaves it).
        std::wstring own;
        for (const std::string& field : game.userSet) {
            const HomeTx text = field == "name"          ? TxFieldName
                                : field == "executable"  ? TxRowProgram
                                : field == "arguments"   ? TxRowArguments
                                : field == "working_dir" ? TxRowWorkingDir
                                : field == "cover"       ? TxFieldCover
                                                         : TxCount;
            if (text != TxCount) {
                own += (own.empty() ? L"" : L", ") + HomeT(text);
            }
        }
        if (!own.empty() && game.source != "manual") {
            row(HomeT(TxRowSetByYou).c_str(), own);
        }
        row(HomeT(TxRowLastPlayed).c_str(), LocalTime(game.lastPlayed));

        // The resolution override (the game's profile, instead of the Video setting).
        brush->SetColor(D2D1::ColorF(0.30f, 0.62f, 0.78f, 0.5f));
        target->DrawLine(D2D1::Point2F(kInfoX, 950), D2D1::Point2F(kInfoRight, 950), brush, 2);
        const HomeResolutionOverride o = OverrideOf(game);
        const bool known = headsetView.Known();
        const bool on = o.enabled && known;
        const float value = FactorOf(o);

        const bool switchHot = Hot(HitOverride);
        const D2D1_ROUNDED_RECT track = D2D1::RoundedRect(D2D1::RectF(kOverride.left, kOverride.top, kOverride.right, kOverride.bottom), 35, 35);
        brush->SetColor(on ? D2D1::ColorF(0.25f, 0.66f, 0.86f) : D2D1::ColorF(0.20f, 0.24f, 0.30f));
        target->FillRoundedRectangle(track, brush);
        if (switchHot && known) {
            brush->SetColor(D2D1::ColorF(0.35f, 0.85f, 1.0f));
            target->DrawRoundedRectangle(track, brush, 4);
        }
        brush->SetColor(D2D1::ColorF(0.95f, 0.97f, 1.0f, known ? 1.0f : 0.4f));
        const float knobX = on ? kOverride.right - 35 : kOverride.left + 35;
        target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobX, (kOverride.top + kOverride.bottom) * 0.5f), 27, 27), brush);
        const std::wstring switchText = HomeT(TxOwnResolution);
        brush->SetColor(switchHot && known ? D2D1::ColorF(1, 1, 1) : D2D1::ColorF(0.88f, 0.92f, 0.98f, known ? 1.0f : 0.5f));
        target->DrawText(switchText.c_str(), UINT32(switchText.size()), optionFormat.Get(),
                         D2D1::RectF(kOverride.right + 30, kOverride.top, kOverride.right + 1100, kOverride.bottom), brush);

        DrawSlider(brush, kSliderL, kSliderR, kSliderY, value, on, known ? VideoFactor() : -1.0f,
                   known && (Hot(HitSlider) || dragging[0] == HitSlider || dragging[1] == HitSlider), 0.3f, 2.0f, 0.1f);
        uint32_t width = 0, height = 0;
        const bool pixels = HomeOverridePixels(o, headsetView, width, height);
        DrawValue(brush, kSliderR + 60, kInfoRight, kSliderY, Percent(value) + (on ? (o.absolute ? HomeT(TxPixelsSuffix) : L"") : L" (Video)"),
                  pixels ? HomeF(TxPerEye, { Pixels(width, height) }) : L"", on);
        std::wstring hint;
        if (!known) {
            hint = HomeT(TxHintUnknownHeadset);
        } else {
            const std::wstring profile = profiles ? profiles->ProfileName(game.ProfileProgram()) : std::wstring();
            hint = HomeF(TxHintPercent, { Percent(VideoFactor()), profile.empty() ? HomeT(TxHintNewProfile) : HomeF(TxHintProfile, { profile }) });
            // The upscaling renders smaller still: what the game then really renders.
            const float up = profiles ? profiles->UpscaleFor(game.ProfileProgram()) : 1.0f;
            if (up < 1.0f && pixels) {
                hint += HomeF(TxHintUpscaling, { Percent(up), Pixels(uint32_t(width * up), uint32_t(height * up)) });
            }
        }
        brush->SetColor(D2D1::ColorF(0.5f, 0.56f, 0.64f));
        target->DrawText(hint.c_str(), UINT32(hint.size()), labelFormat.Get(), D2D1::RectF(kInfoX, kSliderY + 50, kInfoRight, kSliderY + 100), brush);

        Button(brush, kStart, HomeT(TxStartGame).c_str(), game.Startable() && game.id != launchingApp, HitStart);
        // Out of the database: red, and a second click within a few seconds.
        const bool armed = RemoveArmed();
        ButtonBack(brush, kRemove, true, false,
                   armed ? D2D1::ColorF(0.72f, 0.22f, 0.20f) : Hot(HitRemove) ? D2D1::ColorF(0.55f, 0.17f, 0.16f) : D2D1::ColorF(0.12f, 0.15f, 0.20f));
        brush->SetColor(D2D1::ColorF(0.92f, 0.95f, 1.0f));
        const std::wstring removeTextOwned = HomeT(armed ? TxRemoveReally : TxRemove);
        const wchar_t* removeText = removeTextOwned.c_str();
        target->DrawText(removeText, UINT32(wcslen(removeText)), barFormat.Get(), D2D1::RectF(kRemove.left, kRemove.top, kRemove.right, kRemove.bottom), brush);
    }

    // The gear: the global resolution, the game list, the wall, and where things are.
    void DrawGlobal(ID2D1SolidColorBrush* brush, const std::vector<HomeGame>& list) {
        brush->SetColor(D2D1::ColorF(0.92f, 0.95f, 1.0f));
        const std::wstring title = HomeT(TxSettings);
        target->DrawText(title.c_str(), UINT32(title.size()), headFormat.Get(), D2D1::RectF(kGlobalX - 40, 180, 1400, 270), brush);

        // The resolution: the Video setting (the dashboard's), and the games that have their own.
        float y = 300;
        const auto overrideText = [&](const HomeResolutionOverride& o) {
            uint32_t w = 0, h = 0;
            return o.absolute ? (HomeOverridePixels(o, headsetView, w, h) ? Pixels(w, h) : std::to_wstring(o.width) + L" px")
                              : Percent(o.scale);
        };
        // The driver's size per eye (the Video setting).
        InfoRow(brush, kGlobalX, kGlobalValueX, kInfoRight, y, 540, HomeT(TxBaseResolution).c_str(), eyeWidth ? Pixels(eyeWidth, eyeHeight) : std::wstring());
        std::wstring own;
        if (profiles) {
            for (const auto& [name, o] : profiles->Overrides()) {
                own += (own.empty() ? L"" : L" \x00B7 ") + name + L" " + overrideText(o);
            }
        }
        InfoRow(brush, kGlobalX, kGlobalValueX, kInfoRight, y, 540, HomeT(TxOwnResolutions).c_str(), own.empty() ? HomeT(TxOwnResolutionsNone) : own);

        // The language: back and forth through them.
        brush->SetColor(D2D1::ColorF(0.88f, 0.92f, 0.98f));
        const std::wstring languageTitle = HomeT(TxRowLanguage);
        target->DrawText(languageTitle.c_str(), UINT32(languageTitle.size()), optionFormat.Get(), D2D1::RectF(kGlobalX, kLangPrev.top, kLangPrev.left - 20, kLangPrev.bottom), brush);
        Button(brush, kLangPrev, L"\x2039", true, HitLangPrev);
        Button(brush, kLangNext, L"\x203A", true, HitLangNext);
        const std::wstring languageName = HomeLanguageName(HomeLanguage());
        brush->SetColor(D2D1::ColorF(0.95f, 0.97f, 1.0f));
        target->DrawText(languageName.c_str(), UINT32(languageName.size()), barFormat.Get(), D2D1::RectF(kLangPrev.right, kLangPrev.top, kLangNext.left, kLangPrev.bottom), brush);
        Button(brush, kTestPicture, HomeT(TxTestPicture).c_str(), true, HitTestPicture);

        // The searches: the source being searched lit, and what it does right of the buttons.
        brush->SetColor(D2D1::ColorF(0.88f, 0.92f, 0.98f));
        const std::wstring searchTitle = HomeT(TxSearchGamesIn);
        target->DrawText(searchTitle.c_str(), UINT32(searchTitle.size()), optionFormat.Get(), D2D1::RectF(kGlobalX, 690, kSearchSteam.left - 20, 780), brush);
        const bool busy = scanning;
        const struct {
            Rect rect;
            const wchar_t* text;
            const char* source;
            int hit;
        } searches[] = { { kSearchSteam, L"Steam", "steam", HitSteam }, { kSearchGog, L"GOG", "gog", HitGog }, { kSearchEpic, L"Epic", "epic", HitEpic } };
        for (const auto& b : searches) {
            if (busy && scanSource == b.source) {
                ButtonBack(brush, b.rect, true, false, D2D1::ColorF(0.20f, 0.42f, 0.55f));
                brush->SetColor(D2D1::ColorF(0.95f, 0.97f, 1.0f));
                target->DrawText(b.text, UINT32(wcslen(b.text)), barFormat.Get(), D2D1::RectF(b.rect.left, b.rect.top, b.rect.right, b.rect.bottom), brush);
            } else {
                Button(brush, b.rect, b.text, !busy, b.hit);
            }
        }
        std::wstring searchText = searchResult;
        if (busy) {
            std::lock_guard<std::mutex> lock(gamesMutex);
            searchText = HomeF(TxSearchProgress, { SourceName(scanSource), searchWhere.empty() ? std::wstring(L"\x2026") : searchWhere, std::to_wstring(searchFound) });
        }
        brush->SetColor(busy ? D2D1::ColorF(0.35f, 0.85f, 1.0f) : D2D1::ColorF(0.62f, 0.70f, 0.80f));
        target->DrawText(searchText.c_str(), UINT32(searchText.size()), statusFormat.Get(), D2D1::RectF(kSearchTextX, 690, kInfoRight, 780), brush);
        if (!db.removed.empty()) {
            const std::wstring restore = HomeF(TxRestoreRemoved, { std::to_wstring(db.removed.size()) });
            Button(brush, kRestore, restore.c_str(), !busy, HitRestore);
        }

        brush->SetColor(D2D1::ColorF(0.30f, 0.62f, 0.78f, 0.5f));
        target->DrawLine(D2D1::Point2F(kGlobalX, 830), D2D1::Point2F(kInfoRight, 830), brush, 2);
        auto exists = [](const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; };
        const std::wstring runtime32 = root + L"\\openxr\\alvr-openxr-32.json";
        y = 860;
        auto row = [&](const wchar_t* label, const std::wstring& value) { InfoRow(brush, kGlobalX, kGlobalValueX, kInfoRight, y, 1260, label, value); };
        std::map<std::string, int> perSource;
        int missing = 0;
        for (const HomeGame& game : list) {
            perSource[game.source]++;
            missing += game.present ? 0 : 1;
        }
        std::wstring counts = HomeF(TxGamesInDatabase, { std::to_wstring(list.size()) });
        for (const auto& [source, n] : perSource) {
            counts += L" \x00B7 " + SourceName(source) + L" " + std::to_wstring(n);
        }
        if (missing) {
            counts += HomeF(TxNotInstalled, { std::to_wstring(missing) });
        }
        row(HomeT(TxRowGames).c_str(), counts);
        row(HomeT(TxRowRuntime).c_str(), RuntimeJson(nullptr) + (exists(runtime32) ? L"\n" + runtime32 : std::wstring()));
        row(L"OpenComposite", HomeT(TxBits64) + L": " + HomeT(exists(OpenCompositeDll()) ? TxPresent : TxMissing) + L" \x00B7 " + HomeT(TxBits32) + L": "
                                  + HomeT(exists(OpenCompositeDll32()) ? TxPresent : TxMissing));
        row(HomeT(TxRowDatabase).c_str(), HomeDir() + L"\\home.json");
        row(HomeT(TxRowProfiles).c_str(), root + L"\\foveation_profiles (Dashboard \x2192 Settings \x2192 Profiles)");
        row(HomeT(TxRowControls).c_str(), HomeT(TxControls));

    }

    void Place(const HomeView& view) {
        const Q head = ToQ(view.head);
        V3 forward = Rotate(head, V3 { 0, 0, -1 });
        forward.y = 0;
        forward = Normalize(forward);
        const V3 headPos = ToV(view.head.position);
        wallCenter = headPos + forward * 1.7f;
        wallCenter.y = std::max(0.6f, headPos.y - 0.12f);
        wallX = Normalize(Cross(forward, V3 { 0, 1, 0 }));
        wallY = { 0, 1, 0 };
        placed = true;
    }

    // Where a controller points at the wall: true with the hit point and its wall pixel.
    bool HitWall(const HomeController& c, int hand, V3& point, float& px, float& py) const {
        V3 origin, dir;
        AimRay(c.raw, hand, origin, dir);
        const V3 normal = Cross(wallX, wallY); // towards the viewer
        const float denom = Dot(dir, normal);
        if (denom > -1e-4f) {
            return false;
        }
        const float t = Dot(wallCenter - origin, normal) / denom;
        if (t < 0 || t > 20) {
            return false;
        }
        point = origin + dir * t;
        px = wallW * 0.5f + Dot(point - wallCenter, wallX) * PxPerM();
        py = kWallH * 0.5f - Dot(point - wallCenter, wallY) * PxPerM();
        return px >= 0 && py >= 0 && px <= wallW + kHandleExtent && py <= kWallH + kHandleExtent;
    }

    int HitAt(float x, float y) {
        const Rect bar = MoveBar();
        if (Rect { bar.left - 10, bar.top - 10, bar.right + 10, bar.bottom + 10 }.Contains(x, y)) return HitMove;
        if (OnResizeArc(x, y)) return HitResize;
        if (x > wallW || y > kWallH) {
            return HitNone; // beside the handles, outside the wall
        }
        if (Right(kExit).Contains(x, y)) return HitExit;
        if (Right(kGear).Contains(x, y)) return HitGear;
        if (Right(kSort).Contains(x, y)) return HitSort;
        if (kHome.Contains(x, y)) return HitHome;
        for (int i = 0; i < int(monitorList.Monitors().size()); i++) {
            if (MonitorButton(i).Contains(x, y)) return kHitMonitor + i;
        }
        if (monitorShown != 0) {
            return HitNone; // only looked at
        }
        if (globalOpen) {
            if (kSearchSteam.Contains(x, y)) return HitSteam;
            if (kSearchGog.Contains(x, y)) return HitGog;
            if (kSearchEpic.Contains(x, y)) return HitEpic;
            if (!db.removed.empty() && kRestore.Contains(x, y)) return HitRestore;
            if (kLangPrev.Contains(x, y)) return HitLangPrev;
            if (kLangNext.Contains(x, y)) return HitLangNext;
            if (kTestPicture.Contains(x, y)) return HitTestPicture;
            return HitNone;
        }
        if (settingsApp != 0) {
            const Rect overrideArea = { kOverride.left, kOverride.top, kOverride.right + 1100, kOverride.bottom }; // with its label
            if (kStart.Contains(x, y)) return HitStart;
            if (kRemove.Contains(x, y)) return HitRemove;
            if (overrideArea.Contains(x, y)) return HitOverride;
            if (kSlider.Contains(x, y)) return HitSlider;
            return HitNone;
        }
        if (kPrev.Contains(x, y)) return HitPrev;
        if (kNext.Contains(x, y)) return HitNext;
        for (int slot = 0; slot < kPerPage; slot++) {
            if (TileRect(slot).Contains(x, y)) {
                std::lock_guard<std::mutex> lock(gamesMutex);
                if (size_t(page * kPerPage + slot) >= games.size()) {
                    return HitNone;
                }
                return DotsRect(slot).Contains(x, y) ? kHitDots + slot : slot;
            }
        }
        return HitNone;
    }

    bool GameAt(int slot, HomeGame& game) {
        std::lock_guard<std::mutex> lock(gamesMutex);
        const size_t index = size_t(page * kPerPage + slot);
        if (slot < 0 || index >= games.size()) {
            return false;
        }
        game = games[index];
        return true;
    }
    bool GameById(uint32_t appId, HomeGame& game) {
        std::lock_guard<std::mutex> lock(gamesMutex);
        for (const HomeGame& g : games) {
            if (g.id == appId) {
                game = g;
                return true;
            }
        }
        return false;
    }
    int Pages() {
        std::lock_guard<std::mutex> lock(gamesMutex);
        return std::max(1, int((games.size() + kPerPage - 1) / kPerPage));
    }

    // To the next / previous page: the tiles slide over.
    void TurnPage(int delta) {
        const int to = std::clamp(page + delta, 0, Pages() - 1);
        if (to == page) {
            return;
        }
        slideFrom = page;
        slideDir = delta > 0 ? 1 : -1;
        slideStart = GetTickCount64();
        page = to;
    }

    // The game's resolution override from the slider at wall pixel `px` (or `steps` of 10 %),
    // and on; kept in `edit` until written (CommitOverride). True when the value changed.
    bool SetGameScale(float px, int steps) {
        HomeGame game;
        if (!GameById(settingsApp, game) || !headsetView.Known() || !profiles) {
            return false;
        }
        HomeResolutionOverride o = OverrideOf(game);
        const float before = o.enabled ? FactorOf(o) : -1.0f;
        const float from = FactorOf(o);
        const float value = steps != 0 ? Step10(from + steps * 0.1f) : Step10(0.3f + (px - kSliderL) / (kSliderR - kSliderL) * 1.7f);
        o.enabled = true;
        o.absolute = false;
        o.scale = value;
        editExe = game.ProfileProgram();
        editName = game.name;
        edit = o;
        editDirty = true;
        if (value != before) {
            dirty = true;
            return true;
        }
        return false;
    }

    void Launch(const HomeGame& game) {
        if ((launchedProcess != 0 || steamWaitApp != 0) && GetTickCount64() - launchTime < 60000) {
            status = HomeT(TxGameAlreadyStarting);
            dirty = true;
            return;
        }
        error.clear();
        if (!game.Startable()) {
            Fail(HomeF(TxCannotStartBecause, { game.name, StartsWith(game) }));
        } else if (game.source == "steam" && !SteamReady()) {
            // Without Steam's client the game would start it and end: Home starts it first and
            // the game once Steam is up (see CheckSteamWait).
            if (StartSteam(log)) {
                steamWaitApp = game.id;
                steamReadySince = 0;
                launchingApp = game.id;
                launchTime = GetTickCount64();
                status = HomeT(TxStartingSteam);
            } else {
                Fail(HomeF(TxSteamCannotStart, { game.name }));
            }
        } else {
            StartGame(game);
        }
        dirty = true;
    }

    void StartGame(const HomeGame& game) {
        if (game.openComposite && !InstallOpenComposite(game, OpenCompositeDll(), OpenCompositeDll32(), SwapStateFile(), log)) {
            Fail(HomeF(TxOpenCompositeFailed, { game.name }));
            RestoreOpenComposite(SwapStateFile(), log);
            launchingApp = 0;
        } else if (LaunchHomeGame(game, RuntimeJson(&game), log, &launchedProcess)) {
            if (game.openComposite) {
                WatchProcess(launchedProcess);
            }
            WatchGame(launchedProcess, game.name);
            launchTime = GetTickCount64();
            launchingApp = game.id;
            scaleApp = game.id;
            if (HomeGame* g = GameRef(game.id)) {
                g->lastPlayed = uint64_t(time(nullptr)); // Home's own start counts as played
                SaveDb();
            }
            const HomeResolutionOverride o = profiles ? profiles->OverrideFor(game.ProfileProgram()) : HomeResolutionOverride {};
            log("home: app %u starts with %s", game.id,
                o.enabled ? ("its resolution override, " + std::to_string(int(std::lround(FactorOf(o) * 100))) + " % of the headset's").c_str()
                          : "the Video setting's resolution");
            status = HomeF(TxGameStarting, { game.name });
        } else {
            Fail(HomeF(TxGameStartFailed, { game.name, game.executable }));
            launchingApp = 0;
        }
        dirty = true;
    }

    // A start waiting for Steam: the game once Steam's client has had a few seconds signed in.
    void CheckSteamWait() {
        if (steamWaitApp == 0) {
            return;
        }
        const ULONGLONG now = GetTickCount64();
        if (SteamReady()) {
            if (steamReadySince == 0) {
                steamReadySince = now;
            } else if (now - steamReadySince >= 3000) {
                HomeGame game;
                const uint32_t appId = steamWaitApp;
                steamWaitApp = 0;
                if (GameById(appId, game)) {
                    StartGame(game);
                } else {
                    launchingApp = 0;
                }
            }
        } else if (now - launchTime > 90000) {
            steamWaitApp = 0;
            launchingApp = 0;
            Fail(HomeT(TxSteamNotReady));
        }
    }

    // Watches a game's process from now on (the one before is let go).
    void WatchGame(uint32_t processId, const std::wstring& name) {
        if (watch.process) {
            CloseHandle(watch.process);
        }
        watch = {};
        watch.process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
        watch.name = name;
        watch.start = GetTickCount64();
    }

    // The watched game's end: an error line when it crashed, or ended with an error before it
    // showed anything (one that ended fine before that may be a launcher: CheckLaunched waits).
    void CheckWatch() {
        if (!watch.process || WaitForSingleObject(watch.process, 0) != WAIT_OBJECT_0) {
            return;
        }
        DWORD code = 0;
        GetExitCodeProcess(watch.process, &code);
        const unsigned seconds = unsigned((GetTickCount64() - watch.start) / 1000);
        log("home: the game's process ended with code 0x%08X after %u s (%s)", unsigned(code), seconds,
            watch.connected ? "it had sent frames" : "before any frame");
        if (IsCrash(code)) {
            Fail(HomeF(TxCrashed, { watch.name, std::to_wstring(seconds), CrashText(code) }));
        } else if (code != 0 && !watch.connected) {
            Fail(HomeF(TxQuitAfter, { watch.name, std::to_wstring(seconds), std::to_wstring(code) }));
        }
        if (!error.empty()) {
            launchedProcess = 0;
            launchingApp = 0;
            scaleApp = 0;
        }
        CloseHandle(watch.process);
        watch = {};
    }

    void Activate(int hit, int hand) {
        ReloadIfChanged();
        if (hit == HitExit && current > 0) {
            closing = current; // another window: closed (only the first one's X ends the host)
            return;
        }
        if (hit == HitExit) {
            // At once (its tooltip says so).
            exitRequested = true;
            log("home: exit (X)");
            dirty = true;
            return;
        }
        if (hit != HitRemove) {
            removeArmed = 0;
        }
        if (hit >= kHitMonitor) {
            const auto& monitors = monitorList.Monitors();
            if (hit - kHitMonitor < int(monitors.size())) {
                ShowMonitor(monitors[hit - kHitMonitor].number);
            }
            dirty = true;
            return;
        }
        if (monitorShown != 0 && (hit == HitGear || hit == HitSort || hit == HitHome)) {
            ShowMonitor(0); // back from the monitor
        }
        if (hit == HitTestPicture) {
            testPicture = true;
            testDrawn = false;
            return;
        }
        if (hit == HitLangPrev || hit == HitLangNext) {
            const int n = HomeLanguageCount();
            ApplyLanguage(HomeLanguageCode((HomeLanguage() + (hit == HitLangNext ? 1 : n - 1)) % n));
            SaveSettings();
            return;
        }
        if (hit == HitGear) {
            globalOpen = !globalOpen;
            settingsApp = 0;
        } else if (hit == HitSort) {
            sortByName = !sortByName;
            {
                std::lock_guard<std::mutex> lock(gamesMutex);
                SortGames(games);
            }
            page = 0;
            slideFrom = -1;
            globalOpen = false;
            settingsApp = 0;
            SaveSettings();
        } else if (hit == HitPrev || hit == HitNext) {
            TurnPage(hit == HitNext ? 1 : -1);
        } else if (hit == HitHome) {
            // Back to the games (on their first page).
            if (settingsApp == 0 && !globalOpen) {
                TurnPage(-page);
            } else {
                page = 0;
                slideFrom = -1;
            }
            settingsApp = 0;
            globalOpen = false;
        } else if (hit == HitOverride) {
            // On from the Video setting (in 10 % steps), or a value it had; off keeps the value.
            HomeGame game;
            if (GameById(settingsApp, game) && headsetView.Known() && profiles) {
                HomeResolutionOverride o = OverrideOf(game);
                if (!o.enabled && !o.absolute && o.scale == 1.0f) {
                    o.scale = Step10(VideoFactor());
                }
                o.enabled = !o.enabled;
                editExe = game.ProfileProgram();
                editName = game.name;
                edit = o;
                editDirty = true;
                CommitOverride();
            }
        } else if (hit == HitSlider) {
            dragging[hand] = hit; // the value follows the pointer while the trigger is held (Input)
        } else if (hit == HitSteam || hit == HitGog || hit == HitEpic) {
            StartSearch(hit == HitGog ? "gog" : hit == HitEpic ? "epic" : "steam");
        } else if (hit == HitRestore) {
            // The removed games back: the next searches find them again (Steam's right away).
            db.removed.clear();
            SaveDb();
            StartSearch("steam");
        } else if (hit == HitRemove) {
            if (RemoveArmed()) {
                removeArmed = 0;
                covers.erase(settingsApp);
                RemoveHomeGame(HomeDir(), db, settingsApp, log);
                SaveDb();
                settingsApp = 0;
            } else {
                removeArmed = GetTickCount64();
            }
        } else if (hit == HitStart) {
            HomeGame game;
            if (GameById(settingsApp, game)) {
                Launch(game);
                if (game.id == launchingApp) {
                    settingsApp = 0; // back to the games: the tile shows the start
                }
            }
        } else if (hit >= kHitDots) {
            HomeGame game;
            if (GameAt(hit - kHitDots, game)) {
                settingsApp = game.id;
                dragging[0] = dragging[1] = HitNone;
            }
        } else if (hit >= 0) {
            HomeGame game;
            if (GameAt(hit, game)) {
                Launch(game);
            }
        }
        dirty = true;
    }

    void WatchProcess(uint32_t processId) {
        if (HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, processId)) {
            gameProcesses.push_back(process);
        }
    }

    // OpenComposite out again once the game's processes have all ended (every 2 s while Home shows).
    void TryRestore() {
        if (appRunning || GetTickCount64() - lastRestoreTry < 2000) {
            return;
        }
        lastRestoreTry = GetTickCount64();
        for (auto it = gameProcesses.begin(); it != gameProcesses.end();) {
            if (WaitForSingleObject(*it, 0) == WAIT_TIMEOUT) {
                return; // still running
            }
            CloseHandle(*it);
            it = gameProcesses.erase(it);
        }
        if (GetFileAttributesW(SwapStateFile().c_str()) != INVALID_FILE_ATTRIBUTES) {
            RestoreOpenComposite(SwapStateFile(), log);
        }
    }

    // A launched game that ended before it showed anything.
    void CheckLaunched() {
        if (launchedProcess == 0) {
            return;
        }
        HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, launchedProcess);
        const bool alive = process && WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
        if (process) {
            CloseHandle(process);
        }
        // A launcher may start the real game and end (Midnight.exe does): only a timeout counts.
        if (GetTickCount64() - launchTime > 90000 || (!alive && GetTickCount64() - launchTime > 30000)) {
            launchedProcess = 0;
            const uint32_t appId = launchingApp;
            launchingApp = 0;
            scaleApp = 0;
            HomeGame game;
            const std::wstring name = GameById(appId, game) ? game.name : HomeT(TxTheGame);
            Fail(HomeF(alive ? TxNoPicture90 : TxQuitNoPicture, { name }));
        }
    }

    // The view a header hit opens in a new window: 0 Home, else a monitor's number (-1: not one).
    int ViewOf(int hit) const {
        if (hit == HitHome) {
            return 0;
        }
        const auto& monitors = monitorList.Monitors();
        return hit >= kHitMonitor && hit - kHitMonitor < int(monitors.size()) ? monitors[hit - kHitMonitor].number : -1;
    }

    // A window facing the head (turned about the vertical) at `center`.
    static void FaceHead(const V3& center, const V3& head, V3& x, V3& y) {
        V3 forward = center - head;
        forward.y = 0;
        if (Dot(forward, forward) < 1e-4f) {
            forward = { 0, 0, -1 };
        }
        forward = Normalize(forward);
        x = Normalize(Cross(forward, V3 { 0, 1, 0 }));
        y = { 0, 1, 0 };
    }

    // --- The PC's mouse, driven by a pointer on a monitor's picture ---
    // The pointer is the mouse pointer: where its ray meets the picture, the cursor goes; the
    // trigger is the left button, the grip the right one, the stick up / down the wheel. A hand
    // takes the mouse when it comes onto a picture and no other hand holds a button there (or it
    // presses one); the buttons are let go when it leaves, the controller goes away or a game starts.

    // Monitor `number`'s place on the desktop in physical pixels (looked up again every 2 s; the
    // thread is made per-monitor DPI aware for it, like the desktop duplication's picture).
    bool DesktopRect(int number, RECT& rect) {
        const ULONGLONG now = GetTickCount64();
        if (mouse.rectMonitor == number && now - mouse.rectTime < 2000) {
            rect = mouse.rect;
            return true;
        }
        std::wstring device;
        for (const HomeMonitor& monitor : monitorList.Monitors()) {
            if (monitor.number == number) {
                device = monitor.device;
            }
        }
        if (device.empty()) {
            return false;
        }
        struct Find {
            const std::wstring* device;
            RECT rect;
            bool found;
        } find = { &device, {}, false };
        const DPI_AWARENESS_CONTEXT old = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        EnumDisplayMonitors(
            nullptr, nullptr,
            [](HMONITOR handle, HDC, LPRECT, LPARAM param) -> BOOL {
                Find* f = reinterpret_cast<Find*>(param);
                MONITORINFOEXW info = {};
                info.cbSize = sizeof(info);
                if (GetMonitorInfoW(handle, &info) && _wcsicmp(info.szDevice, f->device->c_str()) == 0) {
                    f->rect = info.rcMonitor;
                    f->found = true;
                    return FALSE;
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&find));
        if (old) {
            SetThreadDpiAwarenessContext(old);
        }
        if (!find.found || find.rect.right <= find.rect.left || find.rect.bottom <= find.rect.top) {
            return false;
        }
        mouse.rect = find.rect;
        mouse.rectMonitor = number;
        mouse.rectTime = now;
        rect = find.rect;
        return true;
    }

    static void SendMouse(DWORD flags, DWORD data = 0) {
        INPUT input = {};
        input.type = INPUT_MOUSE;
        input.mi.dwFlags = flags;
        input.mi.mouseData = data;
        SendInput(1, &input, sizeof(input));
    }

    // Lets go of the buttons the pointer holds and gives the mouse back.
    void ReleaseMouse() {
        if (mouse.left) {
            SendMouse(MOUSEEVENTF_LEFTUP);
        }
        if (mouse.right) {
            SendMouse(MOUSEEVENTF_RIGHTUP);
        }
        if (mouse.hand >= 0 && log) {
            log("home: the pointer gives the mouse back");
        }
        mouse.left = mouse.right = false;
        mouse.hand = -1;
        mouse.wheel = 0;
        mouse.haveFiltered = false;
        mouse.offSince = 0;
    }

    // Once per frame, after the windows' input (picturePoint filled by Input).
    void UpdateDesktopMouse(const HomeController controllers[2], const bool pressed[2], const bool gripped[2]) {
        const ULONGLONG now = GetTickCount64();
        const float dt = mouse.last ? std::min(0.1f, (now - mouse.last) / 1000.0f) : 0.0f;
        mouse.last = now;
        // The hand that has it: kept while it is on a picture or holds a button, and for a moment
        // after its pointer left the picture (at the edge the ray wanders out and back in; the
        // first live test gave the mouse back and took it again three times in 0.4 s there).
        constexpr ULONGLONG kLeaveGraceMs = 200;
        if (mouse.hand >= 0) {
            const int h = mouse.hand;
            const bool holding = mouse.left || mouse.right;
            if (picturePoint[h].on) {
                mouse.offSince = 0;
            } else if (mouse.offSince == 0) {
                mouse.offSince = now;
            }
            const bool gone = !picturePoint[h].on && !holding && now - mouse.offSince >= kLeaveGraceMs;
            if (!controllers[h].active || gone || (picturePoint[h].on && picturePoint[h].monitor != mouse.monitor && !holding)) {
                ReleaseMouse();
            }
        }
        for (int hand = 0; hand < 2; hand++) {
            if (!picturePoint[hand].on || hand == mouse.hand) {
                continue;
            }
            const bool ownerHolds = mouse.hand >= 0 && (mouse.left || mouse.right);
            const bool ownerAway = mouse.hand < 0 || !picturePoint[mouse.hand].on;
            if (!ownerHolds && (ownerAway || pressed[hand] || gripped[hand])) {
                ReleaseMouse();
                mouse.hand = hand;
                mouse.monitor = picturePoint[hand].monitor;
                if (log) {
                    log("home: the %s pointer drives the mouse on monitor %d", hand == 0 ? "left" : "right", mouse.monitor);
                }
            }
        }
        if (mouse.hand < 0) {
            return;
        }
        const int h = mouse.hand;
        const PicturePoint& p = picturePoint[h];
        RECT rect;
        if (p.on && DesktopRect(mouse.monitor, rect)) {
            const float w = float(rect.right - rect.left), hgt = float(rect.bottom - rect.top);
            const float rx = rect.left + std::clamp(p.u, 0.0f, 0.9999f) * w;
            const float ry = rect.top + std::clamp(p.v, 0.0f, 0.9999f) * hgt;
            // Smoothed against the hand's tremor (a pixel on the picture is ~1 mm at arm's length):
            // small moves follow slowly, big ones at once.
            if (!mouse.haveFiltered) {
                mouse.fx = rx;
                mouse.fy = ry;
                mouse.haveFiltered = true;
            } else {
                const float dx = rx - mouse.fx, dy = ry - mouse.fy;
                const float a = std::clamp(std::sqrt(dx * dx + dy * dy) / 12.0f, 0.2f, 1.0f);
                mouse.fx += dx * a;
                mouse.fy += dy * a;
            }
            LONG x = LONG(std::lround(mouse.fx)), y = LONG(std::lround(mouse.fy));
            // Pulling the trigger tips the controller: the click stays where it started for a
            // moment, unless the pointer clearly moves on (a drag).
            if (mouse.left && now - mouse.pressTime < 250 && std::abs(x - mouse.pressX) < 16 && std::abs(y - mouse.pressY) < 16) {
                x = mouse.pressX;
                y = mouse.pressY;
            }
            const DPI_AWARENESS_CONTEXT old = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            SetCursorPos(x, y);
            if (old) {
                SetThreadDpiAwarenessContext(old);
            }
            if (pressed[h] && !mouse.left) {
                mouse.pressX = x;
                mouse.pressY = y;
                mouse.pressTime = now;
                SendMouse(MOUSEEVENTF_LEFTDOWN);
                mouse.left = true;
            }
            if (gripped[h] && !mouse.right) {
                SendMouse(MOUSEEVENTF_RIGHTDOWN);
                mouse.right = true;
            }
        }
        if (mouse.left && !triggerDown[h]) {
            SendMouse(MOUSEEVENTF_LEFTUP);
            mouse.left = false;
        }
        if (mouse.right && !gripDown[h]) {
            SendMouse(MOUSEEVENTF_RIGHTUP);
            mouse.right = false;
        }
        // The stick up / down: the wheel, up to 6 notches a second (sent in small steps, which
        // Windows passes on as precise scrolling).
        const float stickY = controllers[h].thumbstick[1];
        if (p.on && std::abs(stickY) > 0.25f) {
            const float speed = (std::abs(stickY) - 0.25f) / 0.75f * 6.0f * WHEEL_DELTA;
            mouse.wheel += (stickY > 0 ? speed : -speed) * dt;
            const int units = int(mouse.wheel);
            if (units != 0) {
                SendMouse(MOUSEEVENTF_WHEEL, DWORD(units));
                mouse.wheel -= float(units);
            }
        } else {
            mouse.wheel = 0;
        }
    }

    // The window a pointer is on: the nearest it hits (a hand holding something stays on its window).
    void FindTargets(const HomeController controllers[2]) {
        for (int hand = 0; hand < 2; hand++) {
            const int held = grab[hand].kind != HitNone ? grab[hand].window : dragging[hand] != HitNone ? draggingWindow[hand] : dragOut[hand].window;
            if (held >= 0 && held < int(windows.size())) {
                pointing[hand] = held;
                continue;
            }
            pointing[hand] = -1;
            float best = 1e9f;
            V3 origin, dir;
            AimRay(controllers[hand].raw, hand, origin, dir);
            for (int i = 0; i < int(windows.size()) && controllers[hand].active; i++) {
                Use(i);
                V3 point;
                float px, py;
                if (HitWall(controllers[hand], hand, point, px, py)) {
                    const float distance = Dot(point - origin, point - origin);
                    if (distance < best) {
                        best = distance;
                        pointing[hand] = i;
                    }
                }
                Keep();
            }
        }
    }

    // The input of the window in the fields: `pressed` / `gripped` / `stepped` / `clicked` are the
    // hands' new presses this frame (worked out once for all windows).
    void Input(const HomeView& view, const HomeController controllers[2], HomeRequests& requests, const bool pressed[2], const bool gripped[2],
               const int stepped[2], const bool clicked[2]) {
        for (int hand = 0; hand < 2; hand++) {
            const HomeController& c = controllers[hand];
            const bool mine = pointing[hand] == current;
            int hit = HitNone;
            V3 point;
            float px = 0, py = 0;
            const bool onWall = mine && c.active && HitWall(c, hand, point, px, py);
            if (onWall) {
                hit = HitAt(px, py);
            }
            // On the monitor's picture (nothing else there to click, no handle held): this pointer
            // may drive the PC's mouse (UpdateDesktopMouse, after all windows).
            if (onWall && hit == HitNone && monitorShown != 0 && grab[hand].kind == HitNone && dragging[hand] == HitNone
                && dragOut[hand].window < 0) {
                const Rect area = MonitorArea();
                if (area.Contains(px, py) && area.right > area.left && area.bottom > area.top) {
                    picturePoint[hand].on = true;
                    picturePoint[hand].monitor = monitorShown;
                    picturePoint[hand].u = (px - area.left) / (area.right - area.left);
                    picturePoint[hand].v = (py - area.top) / (area.bottom - area.top);
                }
            }
            if (hit != hover[hand]) {
                if (hit != HitNone) {
                    requests.pulse[hand] = true;
                }
                hover[hand] = hit;
                hoverSince[hand] = GetTickCount64();
                dirty = true;
            }
            if (mine && pressed[hand] && (hit == HitMove || hit == HitResize)) {
                StartGrab(hand, hit, c, point);
                grab[hand].window = current;
            } else if (mine && pressed[hand] && ViewOf(hit) >= 0) {
                // Home / a monitor: a click when let go on it, a new window when taken out.
                dragOut[hand] = {};
                dragOut[hand].window = current;
                dragOut[hand].hit = hit;
                dragOut[hand].monitor = ViewOf(hit);
            } else if (mine && pressed[hand] && hit != HitNone) {
                Activate(hit, hand);
                if (dragging[hand] != HitNone) {
                    draggingWindow[hand] = current;
                }
            }
            // Grip on Home / a monitor: that view in a new window right of this one.
            if (mine && gripped[hand] && ViewOf(hit) >= 0) {
                Opening o;
                o.monitor = ViewOf(hit);
                o.beside = current;
                o.scale = wallScale;
                opening.push_back(o);
            }
            if (grab[hand].kind != HitNone && grab[hand].window == current) {
                if (!triggerDown[hand]) {
                    if (grab[hand].kind == HitResize && current == 0) {
                        SaveSettings(); // the first window's size is kept (the place not: Home puts it in front of you)
                    }
                    grab[hand] = {};
                    dirty = true;
                } else {
                    UpdateGrab(hand, c, view);
                }
            }
            // A slider follows the pointer while the trigger is held; saved when it is let go.
            if (dragging[hand] != HitNone && draggingWindow[hand] == current) {
                if (!triggerDown[hand] || settingsApp == 0) {
                    dragging[hand] = HitNone;
                    draggingWindow[hand] = -1;
                    dirty = true;
                    CommitOverride();
                } else if (onWall && SetGameScale(px, 0)) {
                    requests.pulse[hand] = true; // a tick per 10 %
                }
            }
            // The stick left / right: pages on the wall, 10 % steps on a game's page.
            if (mine && stepped[hand] != 0 && grab[hand].kind == HitNone) {
                if (settingsApp != 0) {
                    if (SetGameScale(0, stepped[hand])) {
                        requests.pulse[hand] = true;
                        CommitOverride();
                    }
                } else if (!globalOpen && monitorShown == 0) {
                    TurnPage(stepped[hand]);
                    dirty = true;
                }
            }
            if (mine && clicked[hand]) {
                Place(view); // the stick's click: this window in front of you
            }
        }
    }

    // Home / a monitor taken out of a window: its frame where the pointer is, at the window's
    // distance from the head; opened there when let go outside the window, a click inside it.
    void UpdateDragOut(const HomeView& view, const HomeController controllers[2]) {
        for (int hand = 0; hand < 2; hand++) {
            DragOut& d = dragOut[hand];
            if (d.window < 0 || d.window >= int(windows.size())) {
                d = {};
                continue;
            }
            const HomeController& c = controllers[hand];
            Use(d.window);
            V3 point;
            float px, py;
            const bool onSource = c.active && HitWall(c, hand, point, px, py);
            const float scale = wallScale;
            const V3 sourceCenter = wallCenter;
            if (!triggerDown[hand]) {
                // Let go.
                if (!d.outside && onSource && HitAt(px, py) == d.hit) {
                    Activate(d.hit, hand);
                }
                Keep();
                if (d.outside) {
                    Opening o;
                    o.monitor = d.monitor;
                    o.center = d.center;
                    o.x = d.x;
                    o.y = d.y;
                    o.scale = d.scale;
                    opening.push_back(o);
                }
                d = {};
                dirty = true;
                continue;
            }
            Keep();
            const bool outside = !onSource;
            if (outside) {
                // Where the pointer meets the sphere around the head through the window's centre.
                const V3 head = ToV(view.head.position);
                V3 origin, dir;
                AimRay(c.raw, hand, origin, dir);
                const float r = std::sqrt(Dot(sourceCenter - head, sourceCenter - head));
                const V3 oh = origin - head;
                const float b = Dot(dir, oh), q = Dot(oh, oh) - r * r, disc = b * b - q;
                const float t = disc >= 0 ? -b + std::sqrt(disc) : r;
                d.center = origin + dir * t;
                FaceHead(d.center, head, d.x, d.y);
                d.scale = scale;
                d.wallW = WallWidthFor(d.monitor);
            }
            d.outside = outside;
        }
    }

    // The windows asked for: opened (at most kMaxWindows), and one closed.
    void OpenAndClose(const HomeView& view) {
        for (const Opening& o : opening) {
            if (int(windows.size()) >= kMaxWindows) {
                status = HomeF(TxMaxWindows, { std::to_wstring(kMaxWindows) });
                break;
            }
            Window w;
            w.placed = true;
            w.monitorShown = o.monitor;
            w.wallScale = o.scale;
            w.wallW = WallWidthFor(o.monitor);
            const float pxPerM = kWallW / (kWallWidthM * o.scale);
            if (o.beside >= 0 && o.beside < int(windows.size())) {
                // Right of that window, a gap between them.
                const Window& b = windows[o.beside];
                const float bHalf = b.wallW * 0.5f / (kWallW / (kWallWidthM * b.wallScale)), half = w.wallW * 0.5f / pxPerM;
                w.wallCenter = b.wallCenter + b.wallX * (bHalf + 0.12f + half);
            } else {
                w.wallCenter = o.center;
            }
            FaceHead(w.wallCenter, ToV(view.head.position), w.wallX, w.wallY);
            windows.push_back(w);
            log("home: window %zu opened (%s)", windows.size(), o.monitor ? ("monitor " + std::to_string(o.monitor)).c_str() : "Home");
        }
        opening.clear();
        if (closing > 0 && closing < int(windows.size())) {
            windows.erase(windows.begin() + closing);
            // What the hands held refers to the windows by their place: let go.
            for (int hand = 0; hand < 2; hand++) {
                grab[hand] = {};
                dragOut[hand] = {};
                dragging[hand] = HitNone;
                draggingWindow[hand] = -1;
            }
            log("home: window %d closed", closing + 1);
        }
        closing = -1;
        dirty = true;
    }

    // The captures the windows need: started, updated, the others ended.
    void UpdateCaptures() {
        std::set<int> needed;
        for (const Window& w : windows) {
            if (w.monitorShown != 0) {
                needed.insert(w.monitorShown);
            }
        }
        for (auto it = captures.begin(); it != captures.end();) {
            it = needed.count(it->first) ? std::next(it) : captures.erase(it);
        }
        for (int number : needed) {
            auto& capture = captures[number];
            if (!capture) {
                capture = std::make_unique<HomeDesktop>();
                capture->Show(device.Get(), number, log);
            }
            capture->Update(context.Get());
        }
    }

    void SetCommon(SceneConstants& k, const HomeView& view, int eye) {
        const Q head = ToQ(view.head);
        const V3 eyePos = ToV(view.head.position) + Rotate(head, ToV(view.eyePosition[eye]));
        // View rotation rows = the world axes of the eye (columns of its rotation).
        const V3 x = Rotate(head, V3 { 1, 0, 0 }), y = Rotate(head, V3 { 0, 1, 0 }), z = Rotate(head, V3 { 0, 0, 1 });
        const float rows[3][3] = { { x.x, x.y, x.z }, { y.x, y.y, y.z }, { z.x, z.y, z.z } };
        memcpy(k.view0, rows[0], 12);
        memcpy(k.view1, rows[1], 12);
        memcpy(k.view2, rows[2], 12);
        k.eyePos[0] = eyePos.x;
        k.eyePos[1] = eyePos.y;
        k.eyePos[2] = eyePos.z;
        for (int i = 0; i < 4; i++) {
            k.tangents[i] = view.fov[eye][i] > 0 ? view.fov[eye][i] : 1.0f;
        }
    }

    void Upload(const SceneConstants& k) { context->UpdateSubresource(constants.Get(), 0, nullptr, &k, 0, 0); }
};

Home::Home() : m(std::make_unique<Impl>()) {}

Home::~Home() {
    for (HANDLE process : m->gameProcesses) {
        CloseHandle(process);
    }
    if (m->watch.process) {
        CloseHandle(m->watch.process);
    }
    if (m->scanThread.joinable()) {
        m->scanThread.join();
    }
}

// The heavy part (shaders, the wall's texture, Direct2D, DirectWrite, WIC, the covers): made
// when Home is shown, released completely while a game runs.
bool Home::Impl::Load() {
    if (loaded) {
        return true;
    }
    if (loadFailed) {
        return false;
    }
    loadFailed = true;
    ComPtr<ID3DBlob> code[4], errors;
    const char* entries[4] = { "vsBackground", "psBackground", "vsQuad", "psQuad" };
    const char* profiles[4] = { "vs_5_0", "ps_5_0", "vs_5_0", "ps_5_0" };
    for (int i = 0; i < 4; i++) {
        if (FAILED(D3DCompile(kShaders, sizeof(kShaders) - 1, "home", nullptr, nullptr, entries[i], profiles[i], 0, 0, &code[i], &errors))) {
            log("home: shader %s: %s", entries[i], errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
            return false;
        }
    }
    device->CreateVertexShader(code[0]->GetBufferPointer(), code[0]->GetBufferSize(), nullptr, &vsBackground);
    device->CreatePixelShader(code[1]->GetBufferPointer(), code[1]->GetBufferSize(), nullptr, &psBackground);
    device->CreateVertexShader(code[2]->GetBufferPointer(), code[2]->GetBufferSize(), nullptr, &vsQuad);
    device->CreatePixelShader(code[3]->GetBufferPointer(), code[3]->GetBufferSize(), nullptr, &psQuad);
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = sizeof(SceneConstants);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_ANISOTROPIC;
    sd.MaxAnisotropy = 8;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    D3D11_BLEND_DESC blendDesc = {};
    blendDesc.RenderTarget[0].BlendEnable = TRUE;
    blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE; // premultiplied
    blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    if (FAILED(device->CreateBuffer(&bd, nullptr, &constants)) || FAILED(device->CreateSamplerState(&sd, &sampler))
        || FAILED(device->CreateBlendState(&blendDesc, &blend)) || FAILED(device->CreateRasterizerState(&rd, &noCull)) || !vsQuad || !psQuad) {
        log("home: cannot make its pipeline");
        Unload();
        return false;
    }
    if (!MakeText()) {
        Unload();
        return false;
    }
    loaded = true;
    loadFailed = false;
    dirty = true;
    return true;
}

void Home::Impl::Unload() {
    ReleaseMouse(); // a game starts: no button stays down
    roundCaps.Reset();
    grab[0] = grab[1] = {};
    dragOut[0] = dragOut[1] = {};
    // A game starts: the monitors' captures end too (the windows stay, and show them again after).
    captures.clear();
    covers.clear();
    target.Reset();
    titleFormat.Reset();
    statusFormat.Reset();
    nameFormat.Reset();
    barFormat.Reset();
    badgeFormat.Reset();
    headFormat.Reset();
    labelFormat.Reset();
    valueFormat.Reset();
    optionFormat.Reset();
    dwrite.Reset();
    d2d.Reset();
    wic.Reset();
    wallView.Reset();
    wallTexture.Reset();
    vsBackground.Reset();
    vsQuad.Reset();
    psBackground.Reset();
    psQuad.Reset();
    constants.Reset();
    sampler.Reset();
    blend.Reset();
    noCull.Reset();
    if (context) {
        // Released objects are freed by the driver once nothing refers to them any more.
        context->ClearState();
        context->Flush();
    }
    loaded = false;
}

bool Home::Init(ID3D11Device* device, ID3D11DeviceContext* context, const std::wstring& root, HomeLogFn log) {
    m->log = log;
    m->root = root;
    m->device = device;
    m->context = context;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (!m->Load()) {
        return false;
    }
    m->windows.assign(1, Impl::Window {});
    m->profiles = std::make_unique<HomeProfiles>(root + L"\\foveation_profiles");
    m->profiles->Reload(log);
    m->ReadView();
    // The database: shown at once; Steam is searched in the background for new or changed games.
    if (LoadHomeDb(m->HomeDir(), m->db, log)) {
        m->sortByName = m->db.sortByName;
        m->ApplyLanguage(m->db.language);
        m->windows[0].wallScale = m->db.wallScale;
        m->dbStamp = m->DbFileTime();
        if (m->db.changed) {
            m->db.changed = false;
            m->SaveDb();
        }
        m->MarkOpenComposite();
        m->SortGames(m->games);
        m->FillProfilePaths();
        m->gamesReady = true;
        log("home: %zu games in the database", m->games.size());
    } else {
        m->LoadOldSettings();
        m->migrating = true; // the first Steam search builds it (with the old files' values)
    }
    // Left from a host that ended while a game ran: the originals back (in use ones stay noted).
    if (GetFileAttributesW(m->SwapStateFile().c_str()) != INVALID_FILE_ATTRIBUTES) {
        RestoreOpenComposite(m->SwapStateFile(), log);
    }
    m->StartSearch("steam");
    log("home ready (headset view %ux%u, Video %ux%u)", m->headsetView.nativeWidth, m->headsetView.nativeHeight, m->headsetView.emulatedWidth,
        m->headsetView.emulatedHeight);
    return true;
}

void Home::SetAppProcess(uint32_t processId) {
    if (GetFileAttributesW(m->SwapStateFile().c_str()) != INVALID_FILE_ATTRIBUTES) {
        m->WatchProcess(processId); // a launcher's game process: OpenComposite stays until it ends too
    }
    m->LearnGameProgram(processId);
    // From now on the app's own process tells whether the game crashed (a launcher's game, or
    // one started from Steam: then named after its program).
    if (!m->watch.process || GetProcessId(m->watch.process) != processId) {
        HomeGame game;
        std::wstring name = m->watch.name;
        if (m->launchingApp != 0 && m->GameById(m->launchingApp, game)) {
            name = game.name;
        } else if (!m->watch.process || name.empty()) {
            name = HomeT(TxTheGame);
            if (HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId)) {
                wchar_t path[MAX_PATH] = {};
                DWORD size = MAX_PATH;
                if (QueryFullProcessImageNameW(process, 0, path, &size)) {
                    std::wstring file = path;
                    file = file.substr(file.find_last_of(L"\\/") + 1);
                    if (file.size() > 4 && _wcsicmp(file.c_str() + file.size() - 4, L".exe") == 0) {
                        file.resize(file.size() - 4);
                    }
                    name = file;
                }
                CloseHandle(process);
            }
        }
        const ULONGLONG start = m->launchingApp != 0 ? m->launchTime : GetTickCount64();
        m->WatchGame(processId, name);
        m->watch.start = start;
    }
}

void Home::SetAppRunning(bool running) {
    if (running == m->appRunning) {
        return;
    }
    m->appRunning = running;
    if (running) {
        m->launchedProcess = 0;
        m->launchingApp = 0;
        m->status.clear();
        m->error.clear();
        m->watch.connected = true;
        m->Unload();
        m->log("home: a game runs, Home's GPU memory and objects are released");
    } else {
        m->status.clear(); // back from a game: no greeting
        m->scaleApp = 0; // the next start goes by its own program's profile
        m->SortGames(m->games); // Home's start counts as played
        m->StartSearch("steam"); // also games played from Steam, newly installed or updated
    }
    m->dirty = true;
}

float Home::RenderFactor(uint32_t processId, uint32_t eyeWidth) {
    Impl& s = *m;
    if (!s.profiles) {
        return 1.0f;
    }
    s.profiles->Reload(s.log);
    s.ReadView();
    // The connected app's program: its profile's override.
    if (processId != s.factorPid) {
        s.factorPid = processId;
        s.factorExe.clear();
        if (HANDLE process = processId ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId) : nullptr) {
            wchar_t path[MAX_PATH] = {};
            DWORD size = MAX_PATH;
            if (QueryFullProcessImageNameW(process, 0, path, &size)) {
                s.factorExe = path;
            }
            CloseHandle(process);
        }
    }
    HomeResolutionOverride o = s.factorExe.empty() ? HomeResolutionOverride {} : s.profiles->OverrideFor(s.factorExe);
    std::wstring from = s.factorExe;
    // The game started from Home (before its app connects, or a launcher's game without a profile
    // of its own).
    HomeGame game;
    if (!o.enabled && s.scaleApp != 0 && s.GameById(s.scaleApp, game)) {
        o = s.profiles->OverrideFor(game.ProfileProgram());
        from = game.ProfileProgram();
    }
    float factor = 1.0f;
    uint32_t width = 0, height = 0;
    if (o.enabled && eyeWidth > 0 && HomeOverridePixels(o, s.headsetView, width, height)) {
        factor = float(width) / float(eyeWidth);
    }
    if (factor != s.lastFactor) {
        s.lastFactor = factor;
        if (o.enabled) {
            s.log("resolution override for %s: %ux%u per eye (factor %.3f on the driver's %u)", HomeNarrow(from).c_str(), width, height, factor,
                  eyeWidth);
        } else {
            s.log("resolution: the Video setting (no override)");
        }
    }
    return factor;
}

bool Home::LensMask(float& radius) {
    Impl& s = *m;
    if (!s.profiles) {
        return false;
    }
    // The program RenderFactor found (the connected app's), else the game started from Home.
    std::wstring exe = s.factorExe;
    HomeGame game;
    if (exe.empty() && s.scaleApp != 0 && s.GameById(s.scaleApp, game)) {
        exe = game.ProfileProgram();
    }
    const bool on = s.profiles->LensFor(exe, radius);
    static int lastOn = -1;
    static float lastRadius = 0;
    if (int(on) != lastOn || radius != lastRadius) {
        lastOn = int(on);
        lastRadius = radius;
        // (Two calls: one format with the radius only when on crashed with the mask off, the
        // radius read as the name's pointer.)
        const std::string name = exe.empty() ? std::string("no game") : HomeNarrow(exe.substr(exe.find_last_of(L"\\/") + 1));
        if (on) {
            s.log("lens mask for the runtime: radius %.2f (%s)", radius, name.c_str());
        } else {
            s.log("lens mask for the runtime: off (%s)", name.c_str());
        }
    }
    return on;
}

void Home::Draw(const HomeView& view, const HomeController controllers[2], ID3D11RenderTargetView* targets[2], uint32_t width, uint32_t height,
                HomeRequests& requests) {
    Impl& s = *m;
    if (!s.Load()) {
        return;
    }
    if (!s.windows[0].placed) {
        s.Use(0);
        s.Place(view);
        s.Keep();
    }
    if (width != s.eyeWidth || height != s.eyeHeight) {
        s.eyeWidth = width; // the driver's eye textures: the size the runtime scales
        s.eyeHeight = height;
        s.dirty = true;
    }
    if (GetTickCount64() - s.lastDbCheck >= 1000) {
        s.lastDbCheck = GetTickCount64();
        s.ReloadIfChanged();
    }
    s.ApplySearch();
    if (s.profiles && s.profiles->Reload(s.log)) {
        s.dirty = true; // the dashboard changed a profile
    }
    s.ReadView();
    s.MigrateOwnScales();
    bool anyGlobal = false;
    for (const Impl::Window& w : s.windows) {
        anyGlobal |= w.globalOpen;
    }
    if (s.scanning && anyGlobal && GetTickCount64() - s.lastSearchDraw >= 200) {
        s.lastSearchDraw = GetTickCount64();
        s.dirty = true; // the search's progress
    }
    if (s.monitorList.UpdateMonitors(s.device.Get())) {
        s.dirty = true;
        // A window showing an unplugged monitor goes back to Home.
        for (Impl::Window& w : s.windows) {
            bool still = w.monitorShown == 0;
            for (const HomeMonitor& monitor : s.monitorList.Monitors()) {
                still |= monitor.number == w.monitorShown;
            }
            if (!still) {
                w.monitorShown = 0;
            }
        }
    }
    s.UpdateCaptures();
    // The walls again when a picture comes or goes, or its size or problem changes.
    for (int i = 0; i < int(s.windows.size()); i++) {
        s.Use(i);
        if (s.monitorShown != 0) {
            const HomeDesktop* capture = s.Capture();
            const bool picture = capture && capture->Picture();
            const std::wstring problem = capture ? capture->Problem() : std::wstring();
            if (picture != s.monitorHadPicture || problem != s.monitorProblem || s.WallWidth() != s.wallW) {
                s.monitorHadPicture = picture;
                s.monitorProblem = problem;
                s.dirty = true;
            }
        }
        // A tooltip due (or gone) since the wall was drawn.
        if (s.TooltipDue() != s.tooltipShown) {
            s.dirty = true;
        }
        s.Keep();
    }
    s.CheckSteamWait();
    s.CheckWatch(); // before CheckLaunched: a crash says more than "no picture"
    s.CheckLaunched();
    s.TryRestore();
    // The hands' presses this frame, once for all windows.
    if (s.removeArmed != 0 && !s.RemoveArmed()) {
        s.removeArmed = 0;
        s.dirty = true;
    }
    bool pressed[2], gripped[2], clicked[2];
    int stepped[2];
    for (int hand = 0; hand < 2; hand++) {
        const HomeController& c = controllers[hand];
        pressed[hand] = c.active && c.trigger > 0.75f && !s.triggerDown[hand];
        s.triggerDown[hand] = c.active && c.trigger > (s.triggerDown[hand] ? 0.4f : 0.75f);
        gripped[hand] = c.active && c.grip > 0.75f && !s.gripDown[hand];
        s.gripDown[hand] = c.active && c.grip > (s.gripDown[hand] ? 0.4f : 0.75f);
        const bool stick = c.active && std::abs(c.thumbstick[0]) > 0.7f;
        stepped[hand] = stick && !s.stickDown[hand] ? (c.thumbstick[0] > 0 ? 1 : -1) : 0;
        s.stickDown[hand] = c.active && std::abs(c.thumbstick[0]) > (s.stickDown[hand] ? 0.4f : 0.7f);
        clicked[hand] = c.active && c.thumbstickClick && !s.stickClickDown[hand];
        s.stickClickDown[hand] = c.active && c.thumbstickClick;
    }
    s.picturePoint[0] = s.picturePoint[1] = {};
    if (s.testPicture) {
        // The test picture: a trigger ends it, nothing else takes input.
        if (pressed[0] || pressed[1]) {
            s.testPicture = false;
            s.testDrawn = false;
            s.dirty = true; // window 0's wall again
        }
    } else {
    s.FindTargets(controllers);
    for (int i = 0; i < int(s.windows.size()); i++) {
        s.Use(i);
        s.Input(view, controllers, requests, pressed, gripped, stepped, clicked);
        s.Keep();
    }
    }
    s.UpdateDesktopMouse(controllers, pressed, gripped); // after all windows' Input (picturePoint)
    s.UpdateDragOut(view, controllers);
    s.OpenAndClose(view);
    // The stick's click pointing at no window: the first one in front of you.
    for (int hand = 0; hand < 2; hand++) {
        if (clicked[hand] && s.pointing[hand] < 0) {
            s.Use(0);
            s.Place(view);
            s.Keep();
        }
    }
    if (s.exitRequested) {
        requests.exit = true;
    }
    s.Use(0); // the test switches below work on the first window
    // ALVR_HOME_TEST=dots / settings / global: the first tile hovered with its "...", the first
    // game's settings or the gear's, without a controller (to check the layout with ALVR_HOST_FAKE_POSE and the snapshot).
    static const std::string test = [] {
        char value[32] = {};
        return GetEnvironmentVariableA("ALVR_HOME_TEST", value, sizeof(value)) > 0 ? std::string(value) : std::string();
    }();
    if (test == "error" && s.error.empty()) {
        s.error = L"DOOM VFR ist nach 7 s abgest\x00FCrzt (Zugriffsverletzung, 0xC0000005)";
        s.dirty = true;
    }
    // crash: a stand-in game process that ends with an access violation's code after 2 s.
    static bool crashStarted = false;
    if (test == "crash" && !crashStarted) {
        crashStarted = true;
        wchar_t command[] = L"cmd.exe /c ping -n 3 127.0.0.1 >nul & exit -1073741819";
        STARTUPINFOW si = { sizeof(si) };
        PROCESS_INFORMATION pi = {};
        if (CreateProcessW(nullptr, command, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            s.WatchGame(pi.dwProcessId, L"Testspiel");
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }
    if (test == "testpicture" && !s.testPicture && !s.testDrawn) {
        s.testPicture = true; // the test picture without a controller (once)
    }
    if (test == "sortname" && !s.sortByName) {
        s.sortByName = true; // not saved
        std::lock_guard<std::mutex> lock(s.gamesMutex);
        s.SortGames(s.games);
        s.dirty = true;
    }
    if (!test.empty() && test != "error" && test != "sortname" && test != "crash" && test != "testpicture") {
        HomeGame first;
        if (s.GameAt(0, first)) {
            const int forced = test == "settings" ? HitSlider : test == "remove" ? HitRemove : test == "global" ? HitSteam : kHitDots;
            if (test == "global" && !s.globalOpen) {
                s.globalOpen = true;
                s.dirty = true;
            }
            if ((test == "settings" || test == "remove") && s.settingsApp != first.id) {
                s.settingsApp = first.id;
                s.dirty = true;
            }
            if (s.hover[0] != forced) {
                s.hover[0] = forced;
                s.dirty = true;
            }
        }
    }
    s.Keep();
    for (int i = 0; i < int(s.windows.size()); i++) {
        s.Use(i);
        if (s.slideFrom >= 0) {
            if (!s.Sliding()) {
                s.slideFrom = -1; // drawn once more at rest
            }
            s.dirty = true;
        }
        s.Keep();
    }
    if (s.launchingApp != 0 && GetTickCount64() - s.lastAnimation >= 50) {
        s.lastAnimation = GetTickCount64();
        s.dirty = true; // the starting tile's animation
    }
    if (s.testPicture) {
        if (!s.testDrawn) {
            s.Use(0);
            s.DrawTestPicture();
            s.Keep();
            s.testDrawn = true;
        }
    } else if (s.dirty) {
        for (int i = 0; i < int(s.windows.size()); i++) {
            s.Use(i);
            s.DrawWall(); // clears `dirty`
            s.Keep();
        }
    }

    ID3D11DeviceContext* c = s.context.Get();
    const D3D11_VIEWPORT viewport = { 0, 0, float(width), float(height), 0, 1 };
    c->RSSetViewports(1, &viewport);
    c->RSSetState(s.noCull.Get());
    c->IASetInputLayout(nullptr);
    c->VSSetConstantBuffers(0, 1, s.constants.GetAddressOf());
    c->PSSetConstantBuffers(0, 1, s.constants.GetAddressOf());
    c->PSSetSamplers(0, 1, s.sampler.GetAddressOf());

    for (int eye = 0; eye < 2; eye++) {
        c->OMSetRenderTargets(1, &targets[eye], nullptr);
        SceneConstants k = {};
        s.SetCommon(k, view, eye);

        if (s.testPicture) {
            // Black, and only window 0's wall with the test picture (no sky, floor, other windows
            // or beams: nothing that moves).
            const float black[4] = { 0, 0, 0, 1 };
            c->ClearRenderTargetView(targets[eye], black);
            c->OMSetBlendState(nullptr, nullptr, 0xffffffff);
            c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            c->VSSetShader(s.vsQuad.Get(), nullptr, 0);
            c->PSSetShader(s.psQuad.Get(), nullptr, 0);
            s.Use(0);
            const float pxPerM = s.PxPerM();
            c->PSSetShaderResources(0, 1, s.wallView.GetAddressOf());
            k.axisX[0] = s.wallX.x, k.axisX[1] = s.wallX.y, k.axisX[2] = s.wallX.z;
            k.axisY[0] = s.wallY.x, k.axisY[1] = s.wallY.y, k.axisY[2] = s.wallY.z;
            k.center[0] = s.wallCenter.x, k.center[1] = s.wallCenter.y, k.center[2] = s.wallCenter.z;
            k.axisX[3] = float(kWallW) * 0.5f / pxPerM;
            k.axisY[3] = float(kWallH) * 0.5f / pxPerM;
            k.params[0] = 0;
            k.params[1] = 0;
            k.params[2] = 0;
            k.params[3] = float(kWallH) / kAtlasH;
            k.color[0] = float(kWallW) / kTexW;
            s.Upload(k);
            c->Draw(4, 0);
            s.Keep();
            continue;
        }
        // Sky and floor.
        c->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->VSSetShader(s.vsBackground.Get(), nullptr, 0);
        c->PSSetShader(s.psBackground.Get(), nullptr, 0);
        s.Upload(k);
        c->Draw(3, 0);
        c->OMSetBlendState(s.blend.Get(), nullptr, 0xffffffff);
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        c->VSSetShader(s.vsQuad.Get(), nullptr, 0);
        c->PSSetShader(s.psQuad.Get(), nullptr, 0);

    for (int window = 0; window < int(s.windows.size()); window++) {
    s.Use(window);
    // The wall at its width now (wider for a wide monitor) and its size.
    const float pxPerM = s.PxPerM();
    const float strip = float(window * kTexH);
    const float halfW = s.wallW * 0.5f / pxPerM, halfH = kWallH * 0.5f / pxPerM;
    const V3 wallNormal = Cross(s.wallX, s.wallY);
    // A quad over the wall at wall pixels `r`, `lift` metres in front of it.
    auto atWall = [&](SceneConstants& k, const Rect& r, float lift) {
        const float cx = (r.left + r.right) * 0.5f, cy = (r.top + r.bottom) * 0.5f;
        const V3 at = s.wallCenter + s.wallX * ((cx - s.wallW * 0.5f) / pxPerM) + s.wallY * ((kWallH * 0.5f - cy) / pxPerM) + wallNormal * lift;
        k.center[0] = at.x, k.center[1] = at.y, k.center[2] = at.z;
        k.axisX[3] = (r.right - r.left) * 0.5f / pxPerM;
        k.axisY[3] = (r.bottom - r.top) * 0.5f / pxPerM;
    };
        // The wall.
        c->PSSetShaderResources(0, 1, s.wallView.GetAddressOf());
        k.axisX[0] = s.wallX.x, k.axisX[1] = s.wallX.y, k.axisX[2] = s.wallX.z;
        k.axisY[0] = s.wallY.x, k.axisY[1] = s.wallY.y, k.axisY[2] = s.wallY.z;
        // With the handles' strip right of and below it.
        atWall(k, { 0, 0, float(s.wallW + kHandleExtent), float(kWallH + kHandleExtent) }, 0);
        k.params[0] = 0;
        k.params[1] = 0;
        k.params[2] = strip / kAtlasH;
        k.params[3] = float(kWallH + kHandleExtent) / kAtlasH;
        k.color[0] = float(s.wallW + kHandleExtent) / kTexW;
        s.Upload(k);
        c->Draw(4, 0);
        k.center[0] = s.wallCenter.x, k.center[1] = s.wallCenter.y, k.center[2] = s.wallCenter.z;
        k.axisX[3] = halfW;
        k.axisY[3] = halfH;
        k.color[0] = float(s.wallW) / kTexW;

        // The error line below it: as wide, the same pixels per metre.
        if (!s.error.empty() && window == 0) {
            const float errorHalfH = kErrorH * 0.5f / pxPerM;
            const V3 at = s.wallCenter - s.wallY * (halfH + kHandleExtent / pxPerM + kErrorGapM + errorHalfH);
            k.center[0] = at.x, k.center[1] = at.y, k.center[2] = at.z;
            k.axisY[3] = errorHalfH;
            k.params[2] = (strip + kErrorTop) / kAtlasH;
            k.params[3] = float(kErrorH) / kAtlasH;
            s.Upload(k);
            c->Draw(4, 0);
            k.center[0] = s.wallCenter.x, k.center[1] = s.wallCenter.y, k.center[2] = s.wallCenter.z;
            k.axisY[3] = halfH;
        }

        // The monitor's picture (opaque), and the mouse pointer over it.
        const HomeDesktop* capture = s.Capture();
        if (capture && capture->Picture()) {
            const Rect area = s.MonitorArea();
            ID3D11ShaderResourceView* picture = capture->Picture();
            c->PSSetShaderResources(0, 1, &picture);
            atWall(k, area, 0.001f);
            k.params[0] = 0, k.params[1] = 1, k.params[2] = 0, k.params[3] = 1;
            k.color[0] = 1;
            s.Upload(k);
            c->Draw(4, 0);
            if (capture->PointerVisible()) {
                const float scale = (area.right - area.left) / float(capture->Width());
                const float x = area.left + capture->PointerX() * scale, y = area.top + capture->PointerY() * scale;
                ID3D11ShaderResourceView* pointer = capture->Pointer();
                c->PSSetShaderResources(0, 1, &pointer);
                atWall(k, { x, y, x + capture->PointerWidth() * scale, y + capture->PointerHeight() * scale }, 0.002f);
                k.params[1] = 0; // premultiplied, as the wall
                s.Upload(k);
                c->Draw(4, 0);
            }
            k.params[1] = 0;
            k.axisX[3] = halfW;
            k.axisY[3] = halfH;
        }
    s.Keep();
    }

        // A window taken out: its frame where it will open.
        for (int hand = 0; hand < 2; hand++) {
            const Impl::DragOut& d = s.dragOut[hand];
            if (d.window < 0 || !d.outside) {
                continue;
            }
            const float pxPerM = kWallW / (kWallWidthM * d.scale);
            const float hw = d.wallW * 0.5f / pxPerM, hh = kWallH * 0.5f / pxPerM;
            const V3 corners[4] = { d.center - d.x * hw + d.y * hh, d.center + d.x * hw + d.y * hh, d.center + d.x * hw - d.y * hh,
                                    d.center - d.x * hw - d.y * hh };
            k.params[0] = 2, k.params[1] = 0.004f, k.params[2] = 1;
            k.color[0] = 0.35f, k.color[1] = 0.85f, k.color[2] = 1.0f, k.color[3] = 0.9f;
            for (int side = 0; side < 4; side++) {
                const V3& a = corners[side];
                const V3& b = corners[(side + 1) % 4];
                k.beamA[0] = a.x, k.beamA[1] = a.y, k.beamA[2] = a.z;
                k.beamB[0] = b.x, k.beamB[1] = b.y, k.beamB[2] = b.z;
                s.Upload(k);
                c->Draw(4, 0);
            }
            k.params[2] = 0;
        }

        // Beams and cursors.
        for (int hand = 0; hand < 2; hand++) {
            const HomeController& ctl = controllers[hand];
            if (!ctl.active) {
                continue;
            }
            V3 origin, dir, point;
            AimRay(ctl.raw, hand, origin, dir);
            float px, py;
            bool onWall = false;
            V3 normal = { 0, 0, 1 }, wx = { 1, 0, 0 }, wy = { 0, 1, 0 };
            if (s.pointing[hand] >= 0 && s.pointing[hand] < int(s.windows.size())) {
                s.Use(s.pointing[hand]);
                onWall = s.HitWall(ctl, hand, point, px, py);
                wx = s.wallX, wy = s.wallY;
                normal = Cross(wx, wy);
                s.Keep();
            }
            const V3 end = onWall ? point : origin + dir * 3.0f;
            k.params[0] = 2;
            k.params[1] = 0.0035f;
            k.params[2] = 0; // fading
            k.beamA[0] = origin.x, k.beamA[1] = origin.y, k.beamA[2] = origin.z;
            k.beamB[0] = end.x, k.beamB[1] = end.y, k.beamB[2] = end.z;
            k.color[0] = 0.35f, k.color[1] = 0.85f, k.color[2] = 1.0f, k.color[3] = 0.8f;
            s.Upload(k);
            c->Draw(4, 0);
            if (onWall) {
                const V3 at = point + normal * 0.003f;
                k.params[0] = 1;
                k.center[0] = at.x, k.center[1] = at.y, k.center[2] = at.z;
                k.axisX[0] = wx.x, k.axisX[1] = wx.y, k.axisX[2] = wx.z; // in the plane of the window pointed at
                k.axisY[0] = wy.x, k.axisY[1] = wy.y, k.axisY[2] = wy.z;
                k.axisX[3] = k.axisY[3] = 0.012f;
                k.color[0] = 0.75f, k.color[1] = 0.95f, k.color[2] = 1.0f, k.color[3] = 1.0f;
                s.Upload(k);
                c->Draw(4, 0);
            }
        }
    }
    ID3D11ShaderResourceView* none = nullptr;
    c->PSSetShaderResources(0, 1, &none);
    c->OMSetRenderTargets(0, nullptr, nullptr);
    c->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    c->RSSetState(nullptr);
}
