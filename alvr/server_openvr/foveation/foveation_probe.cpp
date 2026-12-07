// The 4x4 check of alvr_foveation.dll: some games draw nothing where the shading is 4x4 (DOOM VFR on
// Vulkan: those areas come out black or stale, which flickers). A while after a game starts with
// foveated rendering on, its patterns switch a few times between as they are and 2x2 at the
// coarsest, a few frames each, and the left eye's brightness is sampled at points where the
// pattern has 4x4 and where it has full rate. Only the 4x4 points that are lit with 2x2 count (not
// the black outside the lenses, which games draw there always). When those go dark with 4x4 while
// the full-rate ones stay as they were, the game keeps 2x2.
//
// The result is kept per game in %TEMP%\alvr_foveation_probe\ (its program and path, and "fine",
// "draws_nothing_at_4x4" or "unknown"): a game checked before is not checked again, one drawing
// nothing at 4x4 gets 2x2 from its first frame.
//
// The graphics API (foveation_vulkan.cpp) samples the eye texture when asked (ProbeWanted), at the
// points ProbePoints gives, and hands the brightness back (ProbeSampled).

#include "foveation_internal.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>

namespace fov {
namespace {

constexpr int kPairs = 6;    // pattern as is, then 2x2, this many times
constexpr int kSettle = 6;   // frames after a switch until the new patterns are in use
constexpr int kGrid = 24;    // sample points per axis of the eye
constexpr int kAttempts = 24; // inconclusive checks (menus, dark scenes) before giving up
constexpr ULONGLONG kRetryMs = 5000;
constexpr float kLit = 0.03f; // a 4x4 point lit with 2x2

enum class Phase { Waiting, Running, Done };

struct Sample {
    bool valid = false;
    std::vector<float> coarse; // per 4x4 point
    float fine = 0;            // mean of the full-rate points
};

struct Probe {
    bool loaded = false;
    Phase phase = Phase::Waiting;
    uint64_t framesOn = 0;
    int step = 0; // even: patterns as they are, odd: 2x2 at the coarsest
    int settle = 0;
    bool sampleNext = false;
    Sample samples[2 * kPairs];
    int attempts = 0;
    ULONGLONG retryAt = 0;
    bool keep2x2 = false;
} g_probe;

// Frames with foveation on before the check: the game past its loading, the patterns in use.
uint64_t StartAfter() {
    static const uint64_t frames = [] {
        char value[32];
        const DWORD n = GetEnvironmentVariableA("ALVR_FOVEATION_PROBE_AFTER", value, sizeof(value));
        return n > 0 && n < sizeof(value) ? std::strtoull(value, nullptr, 10) : 450ull;
    }();
    return frames;
}

// Whether the driver's parameters have 4x4 anywhere in the left eye (not when the game's profile
// limits the shading to 2x2).
bool Has4x4() {
    for (const auto& row : g_params.rate[0]) {
        for (uint8_t r : row) {
            if (r != ALVR_RATE_CULL && AlvrFoveationRateX(r) >= 4 && AlvrFoveationRateY(r) >= 4) {
                return true;
            }
        }
    }
    return false;
}

// The game's program: its full path (UTF-8) and its file name in lower case.
void Program(std::string& path, std::string& name) {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    char utf8[MAX_PATH * 3] = {};
    WideCharToMultiByte(CP_UTF8, 0, exe, -1, utf8, sizeof(utf8), nullptr, nullptr);
    path = utf8;
    const size_t slash = path.find_last_of('\\');
    name = slash == std::string::npos ? path : path.substr(slash + 1);
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return char(tolower(c)); });
}

// %TEMP%\alvr_foveation_probe\<program>_<hash of its path>.json: games with the same program name
// apart.
std::string ResultFile(bool create) {
    char temp[MAX_PATH];
    if (GetTempPathA(MAX_PATH, temp) == 0) {
        return {};
    }
    const std::string dir = std::string(temp) + "alvr_foveation_probe";
    if (create) {
        CreateDirectoryA(dir.c_str(), nullptr);
    }
    std::string path, name;
    Program(path, name);
    uint32_t hash = 2166136261u;
    for (char c : path) hash = (hash ^ uint8_t(tolower((unsigned char)c))) * 16777619u;
    char file[MAX_PATH];
    snprintf(file, sizeof(file), "%s\\%s_%08x.json", dir.c_str(), name.c_str(), hash);
    return file;
}

void WriteResult(const char* result) {
    std::string path, name;
    Program(path, name);
    std::string escaped;
    for (char c : path) {
        if (c == '\\' || c == '"') {
            escaped += '\\';
        }
        escaped += c;
    }
    FILE* file = nullptr;
    if (fopen_s(&file, ResultFile(true).c_str(), "w") == 0 && file != nullptr) {
        fprintf(file, "{\n  \"executable\": \"%s\",\n  \"path\": \"%s\",\n  \"result\": \"%s\"\n}\n", name.c_str(), escaped.c_str(), result);
        fclose(file);
    }
}

// A result from an earlier run of this game: no check again.
void LoadResult() {
    std::ifstream in(ResultFile(false));
    if (!in) {
        return;
    }
    std::stringstream text;
    text << in.rdbuf();
    const std::string s = text.str();
    if (s.find("\"draws_nothing_at_4x4\"") != std::string::npos) {
        g_probe.keep2x2 = true;
        g_probe.phase = Phase::Done;
        Log("4x4 check: known from an earlier run, the game draws nothing at 4x4: 2x2 at the coarsest\n");
    } else if (s.find("\"fine\"") != std::string::npos) {
        g_probe.phase = Phase::Done;
        Log("4x4 check: known from an earlier run, the game draws at 4x4 as it should\n");
    }
}

void Decide() {
    int conclusive = 0, drops = 0;
    std::string details;
    for (int i = 0; i < kPairs; i++) {
        const Sample& a = g_probe.samples[2 * i];
        const Sample& b = g_probe.samples[2 * i + 1];
        // The 4x4 points lit with 2x2: their brightness with 4x4 and with 2x2.
        float sumA = 0, sumB = 0;
        int lit = 0;
        if (a.valid && b.valid && a.coarse.size() == b.coarse.size()) {
            for (size_t p = 0; p < b.coarse.size(); p++) {
                if (b.coarse[p] >= kLit) {
                    sumA += a.coarse[p];
                    sumB += b.coarse[p];
                    lit++;
                }
            }
        }
        const float meanA = lit > 0 ? sumA / lit : 0, meanB = lit > 0 ? sumB / lit : 0;
        char pair[112];
        snprintf(pair, sizeof(pair), " %.3f/%.3f at %d points (center %.3f/%.3f)", meanA, meanB, lit, a.fine, b.fine);
        details += pair;
        // Too few lit points to tell, or the whole view changed between the two (a cut, a fade).
        if (lit < 8 || b.fine < 0.01f || a.fine < 0.6f * b.fine || a.fine > 1.6f * b.fine) {
            continue;
        }
        conclusive++;
        drops += meanA < 0.35f * meanB;
    }
    Log("4x4 check, brightness where the pattern has 4x4 and 2x2 lights it, with 4x4 / with 2x2:%s\n", details.c_str());
    if (conclusive >= 3) {
        g_probe.keep2x2 = drops >= 2;
        g_probe.phase = Phase::Done;
        Log(g_probe.keep2x2 ? "4x4 check: the game draws nothing where the shading is 4x4 (%d of %d), 2x2 at the coarsest from now on\n"
                            : "4x4 check: the game draws at 4x4 as it should (%d of %d dark)\n",
            drops, conclusive);
        WriteResult(g_probe.keep2x2 ? "draws_nothing_at_4x4" : "fine");
        return;
    }
    if (++g_probe.attempts >= kAttempts) {
        g_probe.phase = Phase::Done;
        Log("4x4 check: no conclusive result after %d tries, left as it is\n", kAttempts);
        WriteResult("unknown");
        return;
    }
    Log("4x4 check: too little lit or too much change to tell (%d conclusive), again in %llu s\n", conclusive,
        (unsigned long long)(kRetryMs / 1000));
    g_probe.phase = Phase::Waiting;
    g_probe.retryAt = GetTickCount64() + kRetryMs;
}

} // namespace

int CoarsestRate() {
    if (!g_probe.loaded) {
        g_probe.loaded = true;
        LoadResult();
    }
    return g_probe.keep2x2 || (g_probe.phase == Phase::Running && (g_probe.step & 1)) ? 2 : 4;
}

void ProbeFrameEnd(bool patternsUsed) {
    if (!g_params.enabled) {
        return;
    }
    CoarsestRate(); // an earlier result first
    if (g_probe.phase == Phase::Waiting) {
        if (!patternsUsed || !Has4x4() || ++g_probe.framesOn < StartAfter() || GetTickCount64() < g_probe.retryAt) {
            return;
        }
        g_probe.phase = Phase::Running;
        g_probe.step = 0;
        g_probe.settle = kSettle;
        g_probe.sampleNext = false;
        for (auto& s : g_probe.samples) s = {};
        if (g_probe.attempts == 0) {
            Log("4x4 check: switching the patterns between 4x4 and 2x2 for a moment\n");
        }
        return;
    }
    if (g_probe.phase == Phase::Running && !g_probe.sampleNext && --g_probe.settle <= 0) {
        g_probe.sampleNext = true;
    }
}

bool ProbeWanted() {
    return g_probe.phase == Phase::Running && g_probe.sampleNext;
}

void ProbePoints(uint32_t width, uint32_t height, std::vector<ProbePoint>& points) {
    points.clear();
    const vr::VRTextureBounds_t& b = g_eyes[0].bounds;
    for (int gy = 0; gy < kGrid; gy++) {
        for (int gx = 0; gx < kGrid; gx++) {
            // Eye UV, then the driver's cell and the texture's pixel there.
            const float u = (gx + 0.5f) / kGrid, v = (gy + 0.5f) / kGrid;
            const int cx = std::clamp(int(u * ALVR_FOVEATION_GRID), 0, ALVR_FOVEATION_GRID - 1);
            const int cy = std::clamp(int(v * ALVR_FOVEATION_GRID), 0, ALVR_FOVEATION_GRID - 1);
            const uint8_t rate = g_params.rate[0][cy][cx];
            ProbePoint p;
            // (Not on the edges left out entirely: nothing to compare there.)
            p.coarse = rate != ALVR_RATE_CULL && AlvrFoveationRateX(rate) >= 4 && AlvrFoveationRateY(rate) >= 4;
            p.fine = rate == ALVR_RATE_1X1;
            if (!p.coarse && !p.fine) {
                continue;
            }
            const float tu = b.uMin + u * (b.uMax - b.uMin), tv = b.vMin + v * (b.vMax - b.vMin);
            p.x = std::min(uint32_t(std::max(tu, 0.f) * width) & ~3u, width >= 4 ? width - 4 : 0);
            p.y = std::min(uint32_t(std::max(tv, 0.f) * height) & ~3u, height >= 4 ? height - 4 : 0);
            points.push_back(p);
        }
    }
}

void ProbeSampled(const std::vector<ProbePoint>& points, const std::vector<float>& luma) {
    if (!ProbeWanted()) {
        return;
    }
    Sample s;
    int fine = 0;
    for (size_t i = 0; i < points.size() && i < luma.size(); i++) {
        if (points[i].coarse) {
            s.coarse.push_back(luma[i]);
        } else {
            s.fine += luma[i];
            fine++;
        }
    }
    s.valid = s.coarse.size() >= 8 && fine >= 4;
    s.fine = fine > 0 ? s.fine / fine : 0;
    g_probe.samples[g_probe.step] = std::move(s);
    g_probe.sampleNext = false;
    g_probe.settle = kSettle;
    if (++g_probe.step == 2 * kPairs) {
        Decide();
    }
}

void ProbeUnavailable(const char* why) {
    if (g_probe.phase != Phase::Done) {
        g_probe.phase = Phase::Done;
        g_probe.keep2x2 = false;
        Log("4x4 check not possible: %s\n", why);
    }
}

} // namespace fov
