// The server's game profiles for ALVR-Host and ALVR Home (home_profiles.h). The same files the
// driver (GameFoveation.cpp) and the dashboard (game_profiles.rs) read; written here only for a
// game's resolution override, keeping every other field as it is.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "home_profiles.h"

#include "json/json.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <sstream>

namespace {

std::string ReadText(const std::wstring& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

std::wstring Lower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), towlower);
    return s;
}

std::wstring FileNameOf(const std::wstring& path) { return path.substr(path.find_last_of(L"\\/") + 1); }

uint32_t Align32(float value) { return uint32_t(std::floor(value / 32.0f) * 32.0f); }

// Profiles in format 2 (the dashboard writes it): a block per part ("resolution",
// "foveated_rendering", "upscaling", "lens_mask"), each with "override" and, once it had values
// of its own, its values; "program" is the file name. Format 1 (flat) is still read.
bool IsV2(const Json::Value& v) { return v.isObject() && v.get("format", 1).asInt() >= 2; }

// A part's block of a format-2 profile (null when missing).
const Json::Value& Part(const Json::Value& v, const char* name) {
    static const Json::Value none;
    return v.isObject() && v[name].isObject() ? v[name] : none;
}

// The resolution override: format 2 "resolution" {override, kind, percent, width, height},
// format 1 "resolution_override" {enabled, variant, ...}.
HomeResolutionOverride ParseOverride(const Json::Value& profile) {
    HomeResolutionOverride o;
    const bool v2 = IsV2(profile);
    const Json::Value& v = v2 ? Part(profile, "resolution") : Part(profile, "resolution_override");
    if (!v.isObject()) {
        return o;
    }
    o.enabled = v.get(v2 ? "override" : "enabled", false).asBool();
    o.absolute = v2 ? v.get("kind", "scale").asString() == "absolute" : v.get("variant", "Scale").asString() == "Absolute";
    o.scale = std::clamp(v.get("percent", 100).asFloat() / 100.0f, 0.1f, 4.0f);
    o.width = v.get("width", 0).asUInt();
    o.height = v.get("height", 0).asUInt();
    return o;
}

// The override into a profile (format 2's block; a format-1 profile keeps its own key).
void PutOverride(Json::Value& profile, const HomeResolutionOverride& o) {
    Json::Value v(Json::objectValue);
    const bool v2 = IsV2(profile);
    v[v2 ? "override" : "enabled"] = o.enabled;
    if (v2) {
        v["kind"] = o.absolute ? "absolute" : "scale";
    } else {
        v["variant"] = o.absolute ? "Absolute" : "Scale";
    }
    v["percent"] = int(std::lround(o.scale * 100)); // whole percent
    v["width"] = o.width;
    v["height"] = o.height;
    profile[v2 ? "resolution" : "resolution_override"] = v;
}

// jsoncpp writes fractions with 17 digits (0.29999999999999999): each number as short as it reads
// back the same (0.3).
std::string ShortNumbers(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    bool inString = false;
    for (size_t i = 0; i < text.size();) {
        const char c = text[i];
        if (c == '"' && (i == 0 || text[i - 1] != '\\')) {
            inString = !inString;
        }
        const bool numberStart = !inString && (isdigit((unsigned char)c) || (c == '-' && i + 1 < text.size() && isdigit((unsigned char)text[i + 1])));
        if (!numberStart) {
            out += c;
            i++;
            continue;
        }
        size_t end = i + 1;
        while (end < text.size() && (isdigit((unsigned char)text[end]) || strchr(".eE+-", text[end]))) {
            end++;
        }
        const std::string token = text.substr(i, end - i);
        if (token.find_first_of(".eE") != std::string::npos) {
            const double value = strtod(token.c_str(), nullptr);
            char buffer[32];
            const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
            std::string shortest(buffer, result.ptr);
            if (shortest.find_first_of(".e") == std::string::npos) {
                shortest += ".0"; // still a fraction to readers that care
            }
            out += shortest;
        } else {
            out += token;
        }
        i = end;
    }
    return out;
}

// A file name for a profile name, as the dashboard makes them (game_profiles.rs file_name).
std::wstring ProfileFileName(const std::wstring& name) {
    std::wstring stem;
    for (wchar_t c : name) {
        stem += iswalnum(c) || wcschr(L" -_.()", c) ? c : L'_';
    }
    while (!stem.empty() && stem.back() == L' ') {
        stem.pop_back();
    }
    while (!stem.empty() && stem.front() == L' ') {
        stem.erase(stem.begin());
    }
    if (stem.empty()) {
        stem = L"profile";
    }
    if (_wcsicmp(stem.c_str(), L"default") == 0) {
        stem += L"_game";
    }
    return stem + L".json";
}

} // namespace

bool ReadHomeHeadsetView(const std::wstring& file, HomeHeadsetView& view) {
    Json::Value v;
    Json::Reader reader;
    const std::string text = ReadText(file);
    if (text.empty() || !reader.parse(text, v) || !v.isObject()) {
        return false;
    }
    view.nativeWidth = v.get("native_width", 0).asUInt();
    view.nativeHeight = v.get("native_height", 0).asUInt();
    view.emulatedWidth = v.get("emulated_width", 0).asUInt();
    view.emulatedHeight = v.get("emulated_height", 0).asUInt();
    return view.Known();
}

bool HomeOverridePixels(const HomeResolutionOverride& o, const HomeHeadsetView& view, uint32_t& width, uint32_t& height) {
    if (!view.Known()) {
        return false;
    }
    if (!o.enabled) {
        width = view.emulatedWidth;
        height = view.emulatedHeight;
        return true;
    }
    if (o.absolute && o.width > 0) {
        width = Align32(float(o.width));
        height = Align32(o.height > 0 ? float(o.height) : float(o.width) * view.nativeHeight / view.nativeWidth);
    } else {
        width = Align32(view.nativeWidth * o.scale);
        height = Align32(view.nativeHeight * o.scale);
    }
    return width > 0 && height > 0;
}

struct HomeProfiles::Impl {
    struct Entry {
        std::wstring file; // file name in the folder
        Json::Value value;
        std::wstring executable; // lower case
        std::wstring path;       // lower case
        bool pathGone = false;   // no path, or its program is not there any more
    };
    std::wstring dir;
    std::vector<Entry> entries;
    Json::Value general; // default.json
    uint64_t stamp = 0;
    ULONGLONG lastCheck = 0;
    // rendering.json (the Rendering tab's switches), read again when it changed (looked at once a second).
    mutable Json::Value rendering;
    mutable FILETIME renderingTime = {};
    mutable ULONGLONG renderingCheck = 0;

    const Json::Value& Rendering() const {
        if (renderingCheck == 0 || GetTickCount64() - renderingCheck >= 1000) {
            renderingCheck = GetTickCount64();
            const std::wstring file = dir.substr(0, dir.find_last_of(L'\\')) + L"\\rendering.json";
            WIN32_FILE_ATTRIBUTE_DATA a;
            if (GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &a) && CompareFileTime(&a.ftLastWriteTime, &renderingTime) != 0) {
                Json::Value value;
                Json::Reader reader;
                if (reader.parse(ReadText(file), value) && value.isObject()) {
                    rendering = value;
                    renderingTime = a.ftLastWriteTime;
                }
            }
        }
        return rendering;
    }

    // Names, sizes and times of the files (as the driver's ProfilesStamp).
    uint64_t Stamp() const {
        uint64_t s = 1469598103934665603ull;
        WIN32_FIND_DATAW data;
        HANDLE find = FindFirstFileW((dir + L"\\*.json").c_str(), &data);
        if (find == INVALID_HANDLE_VALUE) {
            return s;
        }
        auto add = [&](const void* p, size_t n) {
            for (size_t i = 0; i < n; i++) {
                s = (s ^ static_cast<const uint8_t*>(p)[i]) * 1099511628211ull;
            }
        };
        do {
            add(data.cFileName, wcslen(data.cFileName) * sizeof(wchar_t));
            add(&data.ftLastWriteTime, sizeof(data.ftLastWriteTime));
            add(&data.nFileSizeLow, sizeof(data.nFileSizeLow));
        } while (FindNextFileW(find, &data));
        FindClose(find);
        return s;
    }

    // As the driver (GameFoveation.cpp SavedProfileFor): by the program's full path; by its file
    // name only where the profile has no path or its program is not there any more.
    Entry* Find(const std::wstring& exePath) {
        const std::wstring path = Lower(exePath), exe = Lower(FileNameOf(exePath));
        for (Entry& e : entries) {
            if (!e.path.empty() && !path.empty() && e.path == path) {
                return &e;
            }
        }
        for (Entry& e : entries) {
            if (e.pathGone && !exe.empty() && e.executable == exe) {
                return &e;
            }
        }
        return nullptr;
    }

    bool Write(const std::wstring& file, const Json::Value& value, HomeLogFn log) {
        CreateDirectoryW(dir.c_str(), nullptr);
        const std::wstring path = dir + L"\\" + file, temp = path + L".home";
        {
            std::ofstream out(temp, std::ios::binary | std::ios::trunc);
            out << ShortNumbers(Json::StyledWriter().write(value));
            if (!out) {
                log("home: cannot write the profile %s", HomeNarrow(file).c_str());
                return false;
            }
        }
        if (!MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            log("home: cannot write the profile %s (%lu)", HomeNarrow(file).c_str(), GetLastError());
            return false;
        }
        return true;
    }
};

HomeProfiles::HomeProfiles(std::wstring dir) : m(std::make_unique<Impl>()) { m->dir = std::move(dir); }
HomeProfiles::~HomeProfiles() = default;

bool HomeProfiles::Reload(HomeLogFn log) {
    if (m->lastCheck != 0 && GetTickCount64() - m->lastCheck < 1000) {
        return false;
    }
    m->lastCheck = GetTickCount64();
    const uint64_t stamp = m->Stamp();
    if (stamp == m->stamp) {
        return false;
    }
    std::vector<Impl::Entry> entries;
    Json::Value general(Json::objectValue);
    WIN32_FIND_DATAW data;
    HANDLE find = FindFirstFileW((m->dir + L"\\*.json").c_str(), &data);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            Json::Value v;
            Json::Reader reader;
            if (!reader.parse(ReadText(m->dir + L"\\" + data.cFileName), v) || !v.isObject()) {
                return false; // caught while being written: again on the next check
            }
            if (_wcsicmp(data.cFileName, L"default.json") == 0) {
                general = v;
                continue;
            }
            Impl::Entry e;
            e.file = data.cFileName;
            e.value = v;
            e.executable = Lower(HomeWide(v.get(IsV2(v) ? "program" : "executable", "").asString()));
            e.path = Lower(HomeWide(v.get("path", "").asString()));
            if (e.executable.empty() && !e.path.empty()) {
                e.executable = Lower(FileNameOf(e.path));
            }
            e.pathGone = e.path.empty() || GetFileAttributesW(e.path.c_str()) == INVALID_FILE_ATTRIBUTES;
            if (!e.executable.empty() || !e.path.empty()) {
                entries.push_back(std::move(e));
            }
        } while (FindNextFileW(find, &data));
        FindClose(find);
    }
    m->entries = std::move(entries);
    m->general = general;
    m->stamp = stamp;
    log("home: %zu game profiles read", m->entries.size());
    return true;
}

std::wstring HomeProfiles::ProfileName(const std::wstring& exePath) const {
    const Impl::Entry* e = m->Find(exePath);
    return e ? HomeWide(e->value.get("name", "").asString()) : std::wstring();
}

HomeResolutionOverride HomeProfiles::OverrideFor(const std::wstring& exePath) const {
    const Impl::Entry* e = m->Find(exePath);
    return e ? ParseOverride(e->value) : HomeResolutionOverride {};
}

float HomeProfiles::UpscaleFor(const std::wstring& exePath) const {
    const Impl::Entry* e = m->Find(exePath);
    // The game's own upscaling when its profile overrides it (profiles from before: when they have
    // upscaling values, unless made only for a resolution override), else the global one: the
    // Rendering tab's switch (rendering.json) with the default values.
    bool own = false;
    if (e && IsV2(e->value)) {
        own = Part(e->value, "upscaling").get("override", false).asBool();
    } else if (e) {
        const Json::Value& v = e->value;
        own = v.isMember("upscaling_override") ? v["upscaling_override"].asBool()
                                               : !v.get("rendering_from_default", false).asBool() && v.isMember("upscaling");
    }
    bool on;
    float scale;
    if (own && IsV2(e->value)) {
        const Json::Value& u = Part(e->value, "upscaling");
        on = u.get("on", false).asBool();
        scale = u.get("render_scale", 0.8).asFloat();
    } else if (own) {
        on = e->value.get("upscaling", false).asBool();
        scale = e->value.get("render_scale", 0.8).asFloat();
    } else {
        on = m->Rendering()["upscaling"].get("enabled", false).asBool();
        scale = IsV2(m->general) ? Part(m->general, "upscaling").get("render_scale", 0.8).asFloat() : m->general.get("render_scale", 0.8).asFloat();
    }
    return on ? std::clamp(scale, 0.3f, 1.0f) : 1.0f;
}

void HomeProfiles::FillPaths(const std::vector<std::wstring>& programs, HomeLogFn log) {
    for (Impl::Entry& e : m->entries) {
        if (!e.path.empty() || e.executable.empty()) {
            continue;
        }
        for (const std::wstring& program : programs) {
            if (Lower(FileNameOf(program)) != e.executable || GetFileAttributesW(program.c_str()) == INVALID_FILE_ATTRIBUTES) {
                continue;
            }
            Json::Value value = e.value;
            value["path"] = HomeNarrow(program);
            if (m->Write(e.file, value, log)) {
                e.value = value;
                e.path = Lower(program);
                e.pathGone = false;
                m->stamp = 0;
                log("home: game profile %s got its program's path %s", HomeNarrow(e.file).c_str(), HomeNarrow(program).c_str());
            }
            break;
        }
    }
}

bool HomeProfiles::LensFor(const std::wstring& exePath, float& radius) const {
    const Impl::Entry* e = exePath.empty() ? nullptr : m->Find(exePath);
    if (e && IsV2(e->value) && Part(e->value, "lens_mask").get("override", false).asBool()) {
        const Json::Value& lens = Part(e->value, "lens_mask");
        radius = std::clamp(lens.get("radius", 1.3).asFloat(), 0.5f, 3.0f);
        return lens.get("on", false).asBool();
    }
    if (e && !IsV2(e->value) && e->value.get("lens_mask_override", false).asBool()) {
        const Json::Value& lens = e->value["lens_mask"];
        radius = std::clamp(lens.get("radius", 1.3).asFloat(), 0.5f, 3.0f);
        return lens.get("enabled", false).asBool();
    }
    const Json::Value& hidden = m->Rendering()["hidden_area"];
    radius = std::clamp(hidden.get("radius", 1.3).asFloat(), 0.5f, 3.0f);
    return hidden.get("enabled", false).asBool();
}

bool HomeProfiles::SetOverride(const std::wstring& exePath, const std::wstring& gameName, const HomeResolutionOverride& o, HomeLogFn log) {
    m->stamp = 0; // read again on the next check (with this file)
    if (Impl::Entry* e = m->Find(exePath)) {
        Json::Value value = e->value;
        PutOverride(value, o);
        const bool written = m->Write(e->file, value, log);
        if (written) {
            e->value = value;
        }
        return written;
    }
    // A new profile: only the override of its own.
    // Named after the game (the file name as the dashboard makes it from the name).
    std::wstring name = gameName, file = ProfileFileName(name);
    for (int n = 2; GetFileAttributesW((m->dir + L"\\" + file).c_str()) != INVALID_FILE_ATTRIBUTES; n++) {
        name = gameName + L" (" + std::to_wstring(n) + L")";
        file = ProfileFileName(name);
    }
    Json::Value value(Json::objectValue);
    value["format"] = 2;
    value["name"] = HomeNarrow(name);
    value["path"] = HomeNarrow(exePath);
    value["program"] = HomeNarrow(FileNameOf(exePath));
    PutOverride(value, o);
    // Foveated rendering, upscaling and the lens mask: the global ones (overrides off; turned on
    // in the dashboard's Profiles tab, they start from the global values).
    for (const char* part : { "foveated_rendering", "upscaling", "lens_mask" }) {
        Json::Value block(Json::objectValue);
        block["override"] = false;
        value[part] = block;
    }
    if (!m->Write(file, value, log)) {
        return false;
    }
    Impl::Entry e;
    e.file = file;
    e.value = value;
    e.executable = Lower(FileNameOf(exePath));
    e.path = Lower(exePath);
    e.pathGone = GetFileAttributesW(exePath.c_str()) == INVALID_FILE_ATTRIBUTES;
    m->entries.push_back(std::move(e));
    log("home: new game profile %s for %s", HomeNarrow(file).c_str(), HomeNarrow(FileNameOf(exePath)).c_str());
    return true;
}

bool HomeProfiles::MoveToProgram(const std::wstring& from, const std::wstring& to, HomeLogFn log) {
    if (from.empty() || to.empty() || m->Find(to)) {
        return false;
    }
    const std::wstring path = Lower(from);
    for (Impl::Entry& e : m->entries) {
        if (e.path != path) {
            continue;
        }
        Json::Value value = e.value;
        value["path"] = HomeNarrow(to);
        value[IsV2(value) ? "program" : "executable"] = HomeNarrow(FileNameOf(to));
        if (!m->Write(e.file, value, log)) {
            return false;
        }
        e.value = value;
        e.path = Lower(to);
        e.executable = Lower(FileNameOf(to));
        e.pathGone = GetFileAttributesW(to.c_str()) == INVALID_FILE_ATTRIBUTES;
        m->stamp = 0;
        log("home: game profile %s moved from the launcher %s to the game's program %s", HomeNarrow(e.file).c_str(),
            HomeNarrow(FileNameOf(from)).c_str(), HomeNarrow(to).c_str());
        return true;
    }
    return false;
}

std::vector<std::pair<std::wstring, HomeResolutionOverride>> HomeProfiles::Overrides() const {
    std::vector<std::pair<std::wstring, HomeResolutionOverride>> out;
    for (const Impl::Entry& e : m->entries) {
        const HomeResolutionOverride o = ParseOverride(e.value);
        if (o.enabled) {
            out.emplace_back(HomeWide(e.value.get("name", "").asString()), o);
        }
    }
    return out;
}
