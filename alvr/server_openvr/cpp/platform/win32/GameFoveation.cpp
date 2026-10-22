#include "GameFoveation.h"

#include "FFR.h"
#include "alvr_server/FoveatedRenderingShared.h"
#include "alvr_server/Logger.h"
#include "alvr_server/bindings.h"

#define PICOJSON_USE_INT64
#include "alvr_server/include/picojson.h"

#include <windows.h>

#include <tlhelp32.h>
#include <psapi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

const wchar_t kDllName[] = L"alvr_foveation.dll";
// The same for 32-bit games.
const wchar_t kDll32Name[] = L"alvr_foveation32.dll";

// One game's settings: a file in foveation_profiles next to session.json, which the dashboard
// writes; default.json there for every game without one.
struct Profile {
    std::string name;
    std::string executable;  // file name, lower case
    std::wstring path;       // the program's full path, lower case
    bool matchPath = false;  // known by its full path rather than its file name
    bool enabled = true;
    bool matchEncoding = false;
    float innerRadius = 0.3f, midRadius = 0.4f, outerRadius = 0.5f;
    bool favorHorizontal = true;
    float centerShiftX = 0.f, centerShiftY = 0.f;
    std::string eyeOrder;
    int maxRate = 4; // the coarsest shading, per axis: 4 (4x4) or 2 (2x2)
};

std::mutex g_mutex;
HANDLE g_mapping = nullptr;
AlvrFoveationShared* g_shared = nullptr;

// The dashboard's switch (rendering.json, written by server_io), the default profile and the
// games' profiles (foveation_profiles), and where the dashboard learns the last game started.
bool g_master = false;
Profile g_general;
std::vector<Profile> g_games;
std::wstring g_configPath;
std::wstring g_profilesDir;
std::wstring g_lastGamePath;
FILETIME g_configTime = {};
uint64_t g_profilesStamp = ~0ull;
// The dashboard's unsaved values, and what they stand in for: "default", "profile:<name>" or
// "new:<program>".
std::wstring g_previewPath;
FILETIME g_previewTime = {};
bool g_previewPresent = false;
Profile g_preview;
std::string g_previewFor;
std::chrono::steady_clock::time_point g_lastPoll;

float g_tangents[2][4] = { { 1, 1, 1, 1 }, { 1, 1, 1, 1 } };

uint32_t g_scenePid = 0;
std::wstring g_sceneExePath;
std::string g_sceneExe; // lower case file name
std::set<uint32_t> g_injected;
std::string g_lastDescription;

std::string Lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](char c) { return (char)tolower((unsigned char)c); });
    return s;
}

std::string Narrow(const std::wstring& s) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) {
        WideCharToMultiByte(CP_UTF8, 0, s.c_str(), -1, out.data(), n, nullptr, nullptr);
    }
    return out;
}

std::wstring Directory(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash);
}

std::wstring FileName(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

// The directory of this driver DLL, where the build puts alvr_foveation.dll too.
std::wstring DriverDirectory() {
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&DriverDirectory),
            &self
        )) {
        return {};
    }
    wchar_t path[MAX_PATH];
    const DWORD n = GetModuleFileNameW(self, path, MAX_PATH);
    return n == 0 || n >= MAX_PATH ? std::wstring() : Directory(path);
}

bool Exists(const std::wstring& pattern) {
    WIN32_FIND_DATAW data;
    HANDLE find = FindFirstFileW(pattern.c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        return false;
    }
    FindClose(find);
    return true;
}

// Anti-cheat systems take a DLL loaded from outside for a cheat, and may ban the account: their
// files next to the game's executable or up to three directories above it.
const char* AntiCheat(const std::wstring& exe) {
    static const struct {
        const wchar_t* pattern;
        const char* name;
    } kSigns[] = {
        { L"EasyAntiCheat*", "Easy Anti-Cheat" },
        { L"start_protected_game.exe", "Easy Anti-Cheat" },
        { L"BattlEye", "BattlEye" },
        { L"BEService*", "BattlEye" },
        { L"*_BE.exe", "BattlEye" },
    };
    std::wstring dir = Directory(exe);
    for (int level = 0; level < 4 && !dir.empty(); level++) {
        for (const auto& sign : kSigns) {
            if (Exists(dir + L"\\" + sign.pattern)) {
                return sign.name;
            }
        }
        dir = Directory(dir);
    }
    return nullptr;
}

// --- Settings: rendering.json and the profiles ---

std::wstring LowerW(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), towlower);
    return s;
}

std::wstring Widen(const std::string& s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring out(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1) {
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, out.data(), n);
    }
    return out;
}

Profile ParseProfile(const picojson::value& v) {
    Profile p;
    auto number = [&](const char* key, float fallback) {
        const auto& x = v.get(key);
        return x.is<double>() ? float(x.get<double>()) : x.is<int64_t>() ? float(x.get<int64_t>()) : fallback;
    };
    auto boolean = [&](const char* key, bool fallback) {
        const auto& x = v.get(key);
        return x.is<bool>() ? x.get<bool>() : fallback;
    };
    auto text = [&](const char* key) { return v.get(key).is<std::string>() ? v.get(key).get<std::string>() : std::string(); };
    p.name = text("name");
    p.executable = Lower(text("executable"));
    p.path = LowerW(Widen(text("path")));
    p.matchPath = boolean("match_path", false);
    p.enabled = boolean("enabled", true);
    p.matchEncoding = text("mode") == "encoding";
    p.innerRadius = number("inner_radius", p.innerRadius);
    p.midRadius = number("mid_radius", p.midRadius);
    p.outerRadius = number("outer_radius", p.outerRadius);
    p.favorHorizontal = boolean("favor_horizontal", p.favorHorizontal);
    p.centerShiftX = number("center_shift_x", 0.f);
    p.centerShiftY = number("center_shift_y", 0.f);
    p.eyeOrder = text("eye_order");
    p.maxRate = number("max_rate", 4.f) < 3.f ? 2 : 4;
    return p;
}

bool ReadJson(const std::wstring& path, picojson::value& v) {
    std::ifstream file(path);
    if (!file) {
        return false;
    }
    std::stringstream text;
    text << file.rdbuf();
    // Possibly caught while the dashboard writes it: read again on the next poll.
    return picojson::parse(v, text.str()).empty();
}

// Names, sizes and times of the profile files: changes when any of them does.
uint64_t ProfilesStamp() {
    uint64_t stamp = 1469598103934665603ull;
    WIN32_FIND_DATAW data;
    HANDLE find = FindFirstFileW((g_profilesDir + L"\\*.json").c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        return stamp;
    }
    auto add = [&](const void* p, size_t n) {
        for (size_t i = 0; i < n; i++) {
            stamp = (stamp ^ static_cast<const uint8_t*>(p)[i]) * 1099511628211ull;
        }
    };
    do {
        add(data.cFileName, wcslen(data.cFileName) * sizeof(wchar_t));
        add(&data.ftLastWriteTime, sizeof(data.ftLastWriteTime));
        add(&data.nFileSizeLow, sizeof(data.nFileSizeLow));
    } while (FindNextFileW(find, &data));
    FindClose(find);
    return stamp;
}

// Reads rendering.json and the profiles when any changed since the last time. True when read.
bool LoadConfig() {
    if (g_configPath.empty()) {
        return false;
    }
    bool changed = false;
    WIN32_FILE_ATTRIBUTE_DATA attributes;
    if (GetFileAttributesExW(g_configPath.c_str(), GetFileExInfoStandard, &attributes)
        && CompareFileTime(&attributes.ftLastWriteTime, &g_configTime) != 0) {
        picojson::value v;
        if (ReadJson(g_configPath, v)) {
            g_configTime = attributes.ftLastWriteTime;
            const auto& fr = v.get("foveated_rendering");
            g_master = fr.get("enabled").is<bool>() && fr.get("enabled").get<bool>();
            changed = true;
        }
    }
    const uint64_t stamp = ProfilesStamp();
    if (stamp != g_profilesStamp) {
        Profile general;
        general.name = "Default";
        std::vector<Profile> games;
        bool complete = true;
        WIN32_FIND_DATAW data;
        HANDLE find = FindFirstFileW((g_profilesDir + L"\\*.json").c_str(), &data);
        if (find != INVALID_HANDLE_VALUE) {
            do {
                picojson::value v;
                if (!ReadJson(g_profilesDir + L"\\" + data.cFileName, v)) {
                    complete = false;
                    continue;
                }
                Profile p = ParseProfile(v);
                if (_wcsicmp(data.cFileName, L"default.json") == 0) {
                    p.name = "Default";
                    general = p;
                } else if (!p.executable.empty() || (p.matchPath && !p.path.empty())) {
                    games.push_back(p);
                }
            } while (FindNextFileW(find, &data));
            FindClose(find);
        }
        if (complete) {
            g_profilesStamp = stamp;
            g_general = general;
            g_games = games;
            changed = true;
        }
    }
    // The dashboard's unsaved values: there while a profile is being edited.
    WIN32_FILE_ATTRIBUTE_DATA preview;
    if (!g_previewPath.empty() && GetFileAttributesExW(g_previewPath.c_str(), GetFileExInfoStandard, &preview)) {
        if (!g_previewPresent || CompareFileTime(&preview.ftLastWriteTime, &g_previewTime) != 0) {
            picojson::value v;
            if (ReadJson(g_previewPath, v)) {
                g_previewTime = preview.ftLastWriteTime;
                g_preview = ParseProfile(v);
                g_previewFor = v.get("for").is<std::string>() ? Lower(v.get("for").get<std::string>()) : std::string();
                g_previewPresent = true;
                changed = true;
            }
        }
    } else if (g_previewPresent) {
        g_previewPresent = false;
        changed = true;
    }
    return changed;
}

// The profile for a program: by its full path where a profile asks so, else by its file name,
// else the default one.
// The profile for a program, as saved: by its full path where a profile asks so, else by its file
// name, else the default one.
const Profile& SavedProfileFor(const std::string& exe, const std::wstring& path, bool* fromGame) {
    const std::wstring lowerPath = LowerW(path);
    for (const Profile& p : g_games) {
        if (p.matchPath && !lowerPath.empty() && p.path == lowerPath) {
            *fromGame = true;
            return p;
        }
    }
    for (const Profile& p : g_games) {
        if (!p.matchPath && !exe.empty() && p.executable == exe) {
            *fromGame = true;
            return p;
        }
    }
    *fromGame = false;
    return g_general;
}

// The profile for a program, with the dashboard's unsaved values (foveation_preview.json) where
// they stand in for the profile it gets.
const Profile& ResolveFor(const std::string& exe, const std::wstring& path, bool* fromGame) {
    const Profile& saved = SavedProfileFor(exe, path, fromGame);
    if (g_previewPresent) {
        const bool matches = *fromGame ? g_previewFor == "profile:" + saved.name
                                       : g_previewFor == "default" || (!exe.empty() && g_previewFor == "new:" + exe);
        if (matches) {
            return g_preview;
        }
    }
    return saved;
}

const Profile& Resolve(bool* fromGame) {
    return ResolveFor(g_sceneExe, g_sceneExePath, fromGame);
}

std::string JsonString(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') {
            out += '\\';
        }
        if (static_cast<unsigned char>(c) >= 0x20) {
            out += c;
        }
    }
    return out + "\"";
}

// For the dashboard: the program started last, and the profile it got.
void WriteLastGame(const std::string& exe, const std::wstring& path) {
    if (g_lastGamePath.empty() || exe.empty()) {
        return;
    }
    bool fromGame = false;
    const Profile& p = ResolveFor(exe, path, &fromGame);
    const std::string text = "{\n  \"executable\": " + JsonString(exe) + ",\n  \"path\": " + JsonString(Narrow(path))
        + ",\n  \"profile\": " + JsonString(fromGame ? p.name : std::string()) + "\n}\n";
    const std::wstring temporary = g_lastGamePath + L".tmp";
    {
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        file << text;
    }
    MoveFileExW(temporary.c_str(), g_lastGamePath.c_str(), MOVEFILE_REPLACE_EXISTING);
}

// --- The block for the DLL ---

void FillRadial(const Profile& p, AlvrFoveationShared& block, char* description, size_t size) {
    float centers[2][2];
    for (int eye = 0; eye < 2; eye++) {
        const float* t = g_tangents[eye];
        // The view axis in the eye's view; the shift positive towards the nose.
        centers[eye][0] = t[0] / (t[0] + t[1]) + (eye == 0 ? p.centerShiftX : -p.centerShiftX);
        centers[eye][1] = t[2] / (t[2] + t[3]) + p.centerShiftY;
        const uint8_t ring1 = p.favorHorizontal ? ALVR_RATE_1X2 : ALVR_RATE_2X1;
        for (int y = 0; y < ALVR_FOVEATION_GRID; y++) {
            for (int x = 0; x < ALVR_FOVEATION_GRID; x++) {
                const float u = (x + 0.5f) / ALVR_FOVEATION_GRID - centers[eye][0];
                const float v = (y + 0.5f) / ALVR_FOVEATION_GRID - centers[eye][1];
                // As vrperfkit: 1 is half the eye's width (and height) from the center.
                const float d = 2.f * std::sqrt(u * u + v * v);
                block.rate[eye][y][x] = d < p.innerRadius ? ALVR_RATE_1X1
                    : d < p.midRadius                      ? ring1
                    : d < p.outerRadius                    ? ALVR_RATE_2X2
                                                           : ALVR_RATE_4X4;
            }
        }
    }
    snprintf(
        description,
        size,
        "radial, radii %.2f / %.2f / %.2f, first ring %s, center left eye %.3f %.3f, right eye %.3f %.3f",
        p.innerRadius,
        p.midRadius,
        p.outerRadius,
        p.favorHorizontal ? "1x2" : "2x1",
        centers[0][0],
        centers[0][1],
        centers[1][0],
        centers[1][1]
    );
}

bool FillEncoding(AlvrFoveationShared& block, char* description, size_t size) {
    float fullLo[2], fullHi[2], halfLo[2], halfHi[2];
    if (!FFR::GetShadingSpans(fullLo, fullHi, halfLo, halfHi)) {
        snprintf(description, size, "match foveated encoding, but foveated encoding is off: full rate");
        return false;
    }
    for (int eye = 0; eye < 2; eye++) {
        // The right eye mirrored horizontally (FoveatedRendering.hlsli).
        auto mirror = [&](float& lo, float& hi) {
            if (eye == 1) {
                const float l = lo;
                lo = 1.f - hi;
                hi = 1.f - l;
            }
        };
        float fl = fullLo[0], fh = fullHi[0], hl = halfLo[0], hh = halfHi[0];
        mirror(fl, fh);
        mirror(hl, hh);
        auto rate = [](float c0, float c1, float full0, float full1, float half0, float half1) {
            if (c1 >= full0 && c0 <= full1) return 1;
            if (c1 >= half0 && c0 <= half1) return 2;
            return 4;
        };
        for (int y = 0; y < ALVR_FOVEATION_GRID; y++) {
            const float v0 = float(y) / ALVR_FOVEATION_GRID, v1 = float(y + 1) / ALVR_FOVEATION_GRID;
            const int ry = rate(v0, v1, fullLo[1], fullHi[1], halfLo[1], halfHi[1]);
            for (int x = 0; x < ALVR_FOVEATION_GRID; x++) {
                const float u0 = float(x) / ALVR_FOVEATION_GRID, u1 = float(x + 1) / ALVR_FOVEATION_GRID;
                block.rate[eye][y][x] = AlvrFoveationRateIndex(rate(u0, u1, fl, fh, hl, hh), ry);
            }
        }
    }
    snprintf(
        description,
        size,
        "match foveated encoding, left eye full rate x %.3f-%.3f y %.3f-%.3f, at most 2 x %.3f-%.3f y %.3f-%.3f",
        fullLo[0],
        fullHi[0],
        fullLo[1],
        fullHi[1],
        halfLo[0],
        halfHi[0],
        halfLo[1],
        halfHi[1]
    );
    return true;
}

// The zones' preview (Preview): the grid last written, until when it shows, and the values and the
// game it was made for (a change of values starts it, a change of game or of the view does not).
std::mutex g_previewMutex;
uint8_t g_previewRates[2][ALVR_FOVEATION_GRID][ALVR_FOVEATION_GRID] = {};
ULONGLONG g_previewUntil = 0;
std::string g_previewValues, g_previewGame;
constexpr ULONGLONG kPreviewMs = 2000;

void UpdatePreview(const AlvrFoveationShared& block, const Profile& p) {
    char values[256];
    snprintf(values, sizeof(values), "%d %d %d %.4f %.4f %.4f %d %.4f %.4f %d", int(g_master), int(p.enabled), int(p.matchEncoding),
             p.innerRadius, p.midRadius, p.outerRadius, int(p.favorHorizontal), p.centerShiftX, p.centerShiftY, p.maxRate);
    std::lock_guard<std::mutex> lock(g_previewMutex);
    static_assert(sizeof(g_previewRates) == sizeof(block.rate), "the preview holds the block's grid");
    std::memcpy(g_previewRates, block.rate, sizeof(g_previewRates));
    if (!g_previewValues.empty() && g_previewGame == g_sceneExe && values != g_previewValues && block.enabled) {
        g_previewUntil = GetTickCount64() + kPreviewMs;
    } else if (!block.enabled) {
        g_previewUntil = 0;
    }
    g_previewValues = values;
    g_previewGame = g_sceneExe;
}

// The block from the settings for the current scene application. Returns whether it is on.
bool Write() {
    if (g_shared == nullptr) {
        return false;
    }
    static AlvrFoveationShared block;
    std::memset(&block, 0, sizeof(block));
    bool fromGame = false;
    const Profile& p = Resolve(&fromGame);
    char description[256] = "off";
    bool on = g_master && p.enabled;
    if (on) {
        if (p.matchEncoding) {
            on = FillEncoding(block, description, sizeof(description));
        } else {
            FillRadial(p, block, description, sizeof(description));
        }
        strncpy_s(block.eyeOrder, p.eyeOrder.c_str(), _TRUNCATE);
        if (p.maxRate < 4) {
            // No coarser than 2x2: for games that draw nothing at 4x4 (DOOM VFR).
            for (auto& eye : block.rate) {
                for (auto& row : eye) {
                    for (uint8_t& r : row) {
                        r = AlvrFoveationRateIndex((std::min)(AlvrFoveationRateX(r), p.maxRate), (std::min)(AlvrFoveationRateY(r), p.maxRate));
                    }
                }
            }
            strncat_s(description, ", at most 2x2", _TRUNCATE);
        }
    }
    block.enabled = on;
    UpdatePreview(block, p);
    const std::string text =std::string(g_sceneExe.empty() ? "no game" : g_sceneExe) + (fromGame ? " (profile \"" + p.name + "\"): " : " (default profile): ")
        + description + (p.eyeOrder.empty() || !on ? "" : ", eye order " + p.eyeOrder);
    if (text != g_lastDescription) {
        g_lastDescription = text;
        Info("Foveated rendering in the game, %s", text.c_str());
    }

    // Games whose profile turns foveated rendering off: the DLL stays out of them.
    int excluded = 0;
    for (const Profile& profile : g_games) {
        if (!profile.enabled && !profile.executable.empty() && excluded < ALVR_FOVEATION_EXCLUDED) {
            strncpy_s(block.excluded[excluded++], profile.executable.c_str(), _TRUNCATE);
        }
    }
    // Nothing new (another scene application with the same settings): the DLL keeps its patterns.
    if (g_shared->enabled == block.enabled && std::memcmp(g_shared->eyeOrder, block.eyeOrder, sizeof(block.eyeOrder)) == 0
        && std::memcmp(g_shared->rate, block.rate, sizeof(block.rate)) == 0
        && std::memcmp(g_shared->excluded, block.excluded, sizeof(block.excluded)) == 0 && g_shared->sequence != 0) {
        return on;
    }
    // Seqlock: odd while writing, the DLL takes only a copy between two equal even values. Made odd
    // from whatever it was, so a block left odd (by a test tool) does not stay unreadable.
    const uint32_t writing = (g_shared->sequence + 1) | 1;
    g_shared->sequence = writing;
    MemoryBarrier();
    g_shared->enabled = block.enabled;
    std::memcpy(g_shared->eyeOrder, block.eyeOrder, sizeof(block.eyeOrder));
    std::memcpy(g_shared->rate, block.rate, sizeof(block.rate));
    std::memcpy(g_shared->excluded, block.excluded, sizeof(block.excluded));
    MemoryBarrier();
    g_shared->sequence = writing + 1;
    return on;
}

// Where an exported function of a 32-bit DLL file sits in it (its RVA), 0 when it is not there or
// forwarded to another DLL.
DWORD ExportRva32(const std::wstring& file, const char* function) {
    std::ifstream in(file, std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const auto* data = reinterpret_cast<const uint8_t*>(bytes.data());
    auto at = [&](size_t offset, size_t size) { return offset + size <= bytes.size() ? data + offset : nullptr; };
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(at(0, sizeof(IMAGE_DOS_HEADER)));
    if (dos == nullptr || dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return 0;
    }
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(at(dos->e_lfanew, sizeof(IMAGE_NT_HEADERS32)));
    if (nt == nullptr || nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
        return 0;
    }
    const IMAGE_DATA_DIRECTORY exports = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    auto* sections = reinterpret_cast<const IMAGE_SECTION_HEADER*>(
        at(dos->e_lfanew + offsetof(IMAGE_NT_HEADERS32, OptionalHeader) + nt->FileHeader.SizeOfOptionalHeader,
           sizeof(IMAGE_SECTION_HEADER) * nt->FileHeader.NumberOfSections)
    );
    if (sections == nullptr) {
        return 0;
    }
    // An address in the loaded DLL -> its place in the file.
    auto fileAt = [&](DWORD rva, size_t size) -> const uint8_t* {
        for (WORD i = 0; i < nt->FileHeader.NumberOfSections; i++) {
            const IMAGE_SECTION_HEADER& s = sections[i];
            if (rva >= s.VirtualAddress && rva < s.VirtualAddress + std::max(s.SizeOfRawData, s.Misc.VirtualSize)) {
                return at(size_t(s.PointerToRawData) + (rva - s.VirtualAddress), size);
            }
        }
        return nullptr;
    };
    auto* directory = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(fileAt(exports.VirtualAddress, sizeof(IMAGE_EXPORT_DIRECTORY)));
    if (directory == nullptr) {
        return 0;
    }
    auto* names = reinterpret_cast<const DWORD*>(fileAt(directory->AddressOfNames, directory->NumberOfNames * sizeof(DWORD)));
    auto* ordinals = reinterpret_cast<const WORD*>(fileAt(directory->AddressOfNameOrdinals, directory->NumberOfNames * sizeof(WORD)));
    auto* functions = reinterpret_cast<const DWORD*>(fileAt(directory->AddressOfFunctions, directory->NumberOfFunctions * sizeof(DWORD)));
    if (names == nullptr || ordinals == nullptr || functions == nullptr) {
        return 0;
    }
    const size_t length = strlen(function) + 1;
    for (DWORD i = 0; i < directory->NumberOfNames; i++) {
        auto* candidate = reinterpret_cast<const char*>(fileAt(names[i], length));
        if (candidate == nullptr || std::memcmp(candidate, function, length) != 0 || ordinals[i] >= directory->NumberOfFunctions) {
            continue;
        }
        const DWORD rva = functions[ordinals[i]];
        const bool forwarded = rva >= exports.VirtualAddress && rva < exports.VirtualAddress + exports.Size;
        return forwarded ? 0 : rva;
    }
    return 0;
}

// LoadLibraryW in a 32-bit game: its own kernel32 (SysWOW64's), wherever that sits in the game.
// Null while the game has none loaded yet.
LPTHREAD_START_ROUTINE LoadLibraryW32(HANDLE process) {
    static const DWORD rva = [] {
        wchar_t system[MAX_PATH];
        const UINT n = GetSystemWow64DirectoryW(system, MAX_PATH);
        return n == 0 || n >= MAX_PATH ? 0 : ExportRva32(std::wstring(system, n) + L"\\kernel32.dll", "LoadLibraryW");
    }();
    if (rva == 0) {
        return nullptr;
    }
    HMODULE modules[1024];
    DWORD bytes = 0;
    if (!K32EnumProcessModulesEx(process, modules, sizeof(modules), &bytes, LIST_MODULES_32BIT)) {
        return nullptr;
    }
    for (DWORD i = 0; i < std::min<DWORD>(bytes / sizeof(HMODULE), 1024); i++) {
        wchar_t base[MAX_PATH];
        if (K32GetModuleBaseNameW(process, modules[i], base, MAX_PATH) != 0 && _wcsicmp(base, L"kernel32.dll") == 0) {
            return reinterpret_cast<LPTHREAD_START_ROUTINE>(reinterpret_cast<uintptr_t>(modules[i]) + rva);
        }
    }
    return nullptr;
}

// LoadLibraryW in the game, on a thread of its own: kernel32 sits at the same address in every
// 64-bit process of a session, so this process's LoadLibraryW is the game's too. A 32-bit game
// gets the 32-bit DLL, through its own kernel32's LoadLibraryW.
void Inject(uint32_t pid, std::wstring exe) {
    const std::string name = Narrow(FileName(exe));
    HANDLE process = OpenProcess(
        PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION | PROCESS_VM_WRITE
            | PROCESS_VM_READ,
        FALSE,
        pid
    );
    if (process == nullptr) {
        Info("Foveated rendering in the game: cannot open %s (%lu)", name.c_str(), GetLastError());
        return;
    }
    BOOL wow64 = FALSE;
    IsWow64Process(process, &wow64);
    const std::wstring dll = DriverDirectory() + L"\\" + (wow64 ? kDll32Name : kDllName);
    LPTHREAD_START_ROUTINE loadLibrary = nullptr;
    if (wow64) {
        // Started a moment ago, the game may not have its kernel32 yet.
        for (int i = 0; i < 40 && (loadLibrary = LoadLibraryW32(process)) == nullptr; i++) {
            Sleep(50);
        }
    } else {
        loadLibrary = reinterpret_cast<LPTHREAD_START_ROUTINE>(
            GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW")
        );
    }
    const char* antiCheat = AntiCheat(exe);
    if (loadLibrary == nullptr) {
        Info("Foveated rendering in the game: no LoadLibraryW found in %s (32 bit), left as it is", name.c_str());
    } else if (antiCheat != nullptr) {
        Info(
            "Foveated rendering in the game: %s uses %s, left as it is (it would take our DLL for a cheat)",
            name.c_str(),
            antiCheat
        );
    } else if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) {
        Warn("Foveated rendering in the game: %s not found next to the driver", Narrow(FileName(dll)).c_str());
    } else {
        const SIZE_T bytes = (dll.size() + 1) * sizeof(wchar_t);
        void* remote = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        HANDLE thread = nullptr;
        bool loadFinished = false;
        if (remote != nullptr && WriteProcessMemory(process, remote, dll.c_str(), bytes, nullptr)) {
            thread = CreateRemoteThread(process, nullptr, 0, loadLibrary, remote, 0, nullptr);
        }
        if (thread == nullptr) {
            Info("Foveated rendering in the game: cannot load the DLL into %s (%lu)", name.c_str(), GetLastError());
        } else {
            DWORD loaded = 0;
            loadFinished = WaitForSingleObject(thread, 10000) == WAIT_OBJECT_0;
            GetExitCodeThread(thread, &loaded);
            CloseHandle(thread);
            if (loadFinished) {
                Info(
                    "Foveated rendering in the game: %sDLL %s into %s (details in %%TEMP%%\\alvr_foveation.log)",
                    wow64 ? "32-bit " : "",
                    loaded != 0 ? "loaded" : "NOT loaded",
                    name.c_str()
                );
            } else {
                Info("Foveated rendering in the game: loading the DLL into %s takes long", name.c_str());
            }
        }
        // Left allocated while the thread might still read the path.
        if (remote != nullptr && (thread == nullptr || loadFinished)) {
            VirtualFreeEx(process, remote, 0, MEM_RELEASE);
        }
    }
    CloseHandle(process);
}

// --- OpenXR games: the DLL as an implicit API layer ---

const wchar_t kLayerKey[] = L"Software\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit";
bool g_layerRegistered = false;

std::wstring LayerManifest() {
    return DriverDirectory() + L"\\alvr_foveation_layer.json";
}

// The OpenXR loader loads implicit layers named under HKEY_CURRENT_USER into every game it starts
// (one not running elevated): listed while the driver runs and foveated rendering is on for any
// game, removed otherwise. In a game without foveated rendering, or with an anti-cheat, the layer
// only passes the calls on.
void RegisterLayer(bool on) {
    const std::wstring manifest = LayerManifest();
    on = on && GetFileAttributesW(manifest.c_str()) != INVALID_FILE_ATTRIBUTES;
    if (on == g_layerRegistered) {
        return;
    }
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kLayerKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        Warn("Foveated rendering in the game: cannot open the OpenXR layer registry key");
        return;
    }
    if (on) {
        const DWORD enabled = 0; // 0: the loader uses the layer
        if (RegSetValueExW(key, manifest.c_str(), 0, REG_DWORD, reinterpret_cast<const BYTE*>(&enabled), sizeof(enabled)) == ERROR_SUCCESS) {
            g_layerRegistered = true;
            Info("Foveated rendering in the game: OpenXR layer registered for OpenXR games");
        }
    } else {
        RegDeleteValueW(key, manifest.c_str());
        g_layerRegistered = false;
        Info("Foveated rendering in the game: OpenXR layer removed");
    }
    RegCloseKey(key);
}

bool AnyEnabled() {
    bool any = g_general.enabled;
    for (const Profile& profile : g_games) {
        any |= profile.enabled;
    }
    return g_master && any;
}

// Loads the DLL into the current scene application if it is on for it and not loaded yet.
void InjectIfOn(bool on) {
    if (!on || g_scenePid == 0 || g_sceneExePath.empty() || !g_injected.insert(g_scenePid).second) {
        return;
    }
    std::thread(Inject, g_scenePid, g_sceneExePath).detach();
}

// --- Games as they start ---

// Whether a program is an OpenVR game: openvr_api.dll next to it, in bin (Source engine games,
// HL2 VR), in an Unreal game's engine (<root>\<project>\Binaries\Win64\<game>.exe, the DLL under
// <root>\Engine\Binaries\ThirdParty\OpenVR), or in a Unity game's plugins.
bool IsOpenVrGame(const std::wstring& exe) {
    const std::wstring dir = Directory(exe);
    if (Exists(dir + L"\\openvr_api.dll") || Exists(dir + L"\\bin\\openvr_api.dll")) {
        return true;
    }
    // (Not the engine's own programs, CrashReportClient.exe in <root>\Engine\Binaries\Win64.)
    const std::wstring project = Directory(Directory(dir));
    const std::wstring unrealRoot = Directory(project);
    if (!unrealRoot.empty() && _wcsicmp(FileName(project).c_str(), L"Engine") != 0
        && Exists(unrealRoot + L"\\Engine\\Binaries\\ThirdParty\\OpenVR\\*")) {
        return true;
    }
    WIN32_FIND_DATAW data;
    HANDLE find = FindFirstFileW((dir + L"\\*_Data").c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        return false;
    }
    bool found = false;
    do {
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            found = Exists(dir + L"\\" + data.cFileName + L"\\Plugins\\x86_64\\openvr_api.dll")
                || Exists(dir + L"\\" + data.cFileName + L"\\Plugins\\x86\\openvr_api.dll")
                || Exists(dir + L"\\" + data.cFileName + L"\\Plugins\\openvr_api.dll");
        }
    } while (!found && FindNextFileW(find, &data));
    FindClose(find);
    return found;
}

// A program that just started: an OpenVR game (or one with a game profile) with foveated rendering
// on gets the DLL now. The scene application change comes when the game shows its first frame,
// too late for a Vulkan game, whose device the DLL has to see being created.
void OnProcessStarted(DWORD pid) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (process == nullptr) {
        return;
    }
    wchar_t path[MAX_PATH];
    DWORD length = MAX_PATH;
    const bool named = QueryFullProcessImageNameW(process, 0, path, &length) != 0;
    CloseHandle(process);
    if (!named) {
        return;
    }
    const std::wstring exe(path, length);
    std::wstring lower = exe;
    std::transform(lower.begin(), lower.end(), lower.begin(), towlower);
    wchar_t windows[MAX_PATH];
    const UINT windowsLength = GetWindowsDirectoryW(windows, MAX_PATH);
    std::wstring windowsDir(windows, windowsLength);
    std::transform(windowsDir.begin(), windowsDir.end(), windowsDir.begin(), towlower);
    // Windows', SteamVR's and the Steam client's own programs (the overlay has an openvr_api.dll).
    if (lower.rfind(windowsDir, 0) == 0 || lower.find(L"\\steamvr\\") != std::wstring::npos
        || Exists(Directory(exe) + L"\\steam.exe")) {
        return;
    }
    const std::string name = Lower(Narrow(FileName(exe)));
    std::lock_guard<std::mutex> lock(g_mutex);
    bool fromGame = false;
    const Profile& p = ResolveFor(name, exe, &fromGame);
    if (!fromGame && !IsOpenVrGame(exe)) {
        return;
    }
    WriteLastGame(name, exe);
    if (!g_master || !p.enabled || !g_injected.insert(pid).second) {
        return;
    }
    Info("Foveated rendering in the game: %s started, loading the DLL now", name.c_str());
    std::thread(Inject, pid, exe).detach();
}

void WatchProcesses() {
    std::set<DWORD> known;
    bool first = true;
    for (;;) {
        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snapshot != INVALID_HANDLE_VALUE) {
            std::set<DWORD> now;
            PROCESSENTRY32W entry = { sizeof(entry) };
            for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry)) {
                now.insert(entry.th32ProcessID);
                // Programs running before the driver came up are left to the scene change.
                if (!first && known.count(entry.th32ProcessID) == 0) {
                    OnProcessStarted(entry.th32ProcessID);
                }
            }
            CloseHandle(snapshot);
            known.swap(now);
            first = false;
        }
        Sleep(100);
    }
}

} // namespace

void GameFoveation::Init() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_shared != nullptr) {
        return;
    }
    if (g_sessionPath != nullptr) {
        const int n = MultiByteToWideChar(CP_UTF8, 0, g_sessionPath, -1, nullptr, 0);
        std::wstring session(n > 0 ? n - 1 : 0, L'\0');
        if (n > 1) {
            MultiByteToWideChar(CP_UTF8, 0, g_sessionPath, -1, session.data(), n);
        }
        g_configPath = Directory(session) + L"\\rendering.json";
        g_profilesDir = Directory(session) + L"\\foveation_profiles";
        CreateDirectoryW(g_profilesDir.c_str(), nullptr);
        g_lastGamePath = Directory(session) + L"\\foveation_last_game.json";
        g_previewPath = Directory(session) + L"\\foveation_preview.json";
    }
    LoadConfig();
    g_mapping = CreateFileMappingW(
        INVALID_HANDLE_VALUE,
        nullptr,
        PAGE_READWRITE,
        0,
        sizeof(AlvrFoveationShared),
        ALVR_FOVEATION_MAPPING_NAME
    );
    if (g_mapping == nullptr) {
        Warn("Foveated rendering in the game: cannot create the shared memory (%lu)", GetLastError());
        return;
    }
    g_shared = static_cast<AlvrFoveationShared*>(
        MapViewOfFile(g_mapping, FILE_MAP_WRITE, 0, 0, sizeof(AlvrFoveationShared))
    );
    if (g_shared == nullptr) {
        CloseHandle(g_mapping);
        g_mapping = nullptr;
        return;
    }
    std::memset(g_shared, 0, sizeof(AlvrFoveationShared));
    g_shared->magic = ALVR_FOVEATION_MAGIC;
    g_shared->version = ALVR_FOVEATION_VERSION;
    Write();
    std::thread(WatchProcesses).detach();
    RegisterLayer(AnyEnabled());
}

void GameFoveation::Update() {
    std::lock_guard<std::mutex> lock(g_mutex);
    Write();
}

void GameFoveation::SetViewTangents(const float left[4], const float right[4]) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (std::memcmp(g_tangents[0], left, sizeof(g_tangents[0])) == 0
        && std::memcmp(g_tangents[1], right, sizeof(g_tangents[1])) == 0) {
        return;
    }
    std::memcpy(g_tangents[0], left, sizeof(g_tangents[0]));
    std::memcpy(g_tangents[1], right, sizeof(g_tangents[1]));
    Write();
}

bool GameFoveation::Preview(uint8_t (&rates)[2][128][128]) {
    static_assert(ALVR_FOVEATION_GRID == 128, "Preview's grid");
    std::lock_guard<std::mutex> lock(g_previewMutex);
    if (GetTickCount64() >= g_previewUntil) {
        return false;
    }
    std::memcpy(rates, g_previewRates, sizeof(rates));
    return true;
}

void GameFoveation::OnSceneApplication(uint32_t pid) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_scenePid = 0;
    g_sceneExePath.clear();
    g_sceneExe.clear();
    if (pid != 0 && pid != GetCurrentProcessId()) {
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (process != nullptr) {
            wchar_t path[MAX_PATH];
            DWORD length = MAX_PATH;
            if (QueryFullProcessImageNameW(process, 0, path, &length)) {
                const std::wstring exe(path, length);
                // SteamVR's own (dashboard, Home, tools) is not a game.
                std::wstring lower = exe;
                std::transform(lower.begin(), lower.end(), lower.begin(), towlower);
                if (lower.find(L"\\steamvr\\") == std::wstring::npos) {
                    g_scenePid = pid;
                    g_sceneExePath = exe;
                    g_sceneExe = Lower(Narrow(FileName(exe)));
                    WriteLastGame(g_sceneExe, g_sceneExePath);
                }
            }
            CloseHandle(process);
        }
    }
    InjectIfOn(Write());
}

void GameFoveation::Poll() {
    const auto now = std::chrono::steady_clock::now();
    if (now - g_lastPoll < std::chrono::milliseconds(500)) {
        return;
    }
    g_lastPoll = now;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (LoadConfig()) {
        RegisterLayer(AnyEnabled());
        InjectIfOn(Write());
    }
}

void GameFoveation::Shutdown() {
    std::lock_guard<std::mutex> lock(g_mutex);
    RegisterLayer(false);
}
