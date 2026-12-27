// ALVR Home's game library (home_library.h): the database in our own folder, and the searches.
//
// Steam, all its own files: libraryfolders.vdf (the libraries), appmanifest_<id>.acf (installed
// games, their folder, LastPlayed), appcache/appinfo.vdf (binary: VR flags and launch options) and
// appcache/librarycache/<id>/.../library_600x900.jpg (the cover). GOG Galaxy: its registry entries
// per game. Epic Games Launcher: its manifests (JSON) in ProgramData. GOG and Epic do not mark VR
// games: a game counts when its folder has an OpenXR loader or openvr_api.dll.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "home_library.h"

#include "json/json.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>

namespace {

std::wstring Wide(const std::string& s) {
    if (s.empty()) {
        return {};
    }
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring out(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), out.data(), n);
    return out;
}

std::string Narrow(const std::wstring& s) {
    if (s.empty()) {
        return {};
    }
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0, nullptr, nullptr);
    std::string out(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring Backslashes(std::wstring path) {
    std::replace(path.begin(), path.end(), L'/', L'\\');
    while (path.size() > 3 && path.back() == L'\\') {
        path.pop_back();
    }
    return path;
}

bool Exists(const std::wstring& path) {
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::string ReadFile(const std::wstring& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

// --- Text VDF (libraryfolders.vdf, appmanifest_*.acf) ---

struct Vdf {
    std::map<std::string, std::string> values; // keys lower case
    std::map<std::string, Vdf> children;
};

void ParseVdf(const std::string& text, size_t& pos, Vdf& node) {
    auto skip = [&] {
        while (pos < text.size()) {
            if (isspace((unsigned char)text[pos])) {
                pos++;
            } else if (text.compare(pos, 2, "//") == 0) {
                pos = text.find('\n', pos);
                pos = pos == std::string::npos ? text.size() : pos;
            } else {
                break;
            }
        }
    };
    auto token = [&](std::string& out) -> bool {
        skip();
        if (pos >= text.size() || text[pos] != '"') {
            return false;
        }
        pos++;
        out.clear();
        while (pos < text.size() && text[pos] != '"') {
            if (text[pos] == '\\' && pos + 1 < text.size()) {
                pos++;
            }
            out += text[pos++];
        }
        pos++;
        return true;
    };
    std::string key, value;
    for (;;) {
        skip();
        if (pos >= text.size() || text[pos] == '}') {
            pos++;
            return;
        }
        if (!token(key)) {
            pos++;
            continue;
        }
        std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return char(tolower(c)); });
        skip();
        if (pos < text.size() && text[pos] == '{') {
            pos++;
            ParseVdf(text, pos, node.children[key]);
        } else if (token(value)) {
            node.values[key] = value;
        }
    }
}

Vdf ParseVdfFile(const std::wstring& path) {
    Vdf root;
    const std::string text = ReadFile(path);
    size_t pos = 0;
    ParseVdf(text, pos, root);
    return root;
}

// --- Binary VDF (appinfo.vdf, versions 28 and 29) ---

struct BinKv {
    std::map<std::string, std::string> strings;
    std::map<std::string, int64_t> numbers;
    std::map<std::string, std::unique_ptr<BinKv>> children;
    const BinKv* child(const char* key) const {
        auto it = children.find(key);
        return it == children.end() ? nullptr : it->second.get();
    }
    std::string str(const char* key) const {
        auto it = strings.find(key);
        return it == strings.end() ? std::string() : it->second;
    }
    int64_t num(const char* key) const {
        auto it = numbers.find(key);
        if (it != numbers.end()) {
            return it->second;
        }
        auto s = strings.find(key);
        return s == strings.end() ? 0 : _atoi64(s->second.c_str());
    }
};

class AppInfo {
    std::string m_data;
    std::vector<std::string> m_strings;
    bool m_v29 = false;

    template <typename T>
    bool Read(size_t& pos, T& out) const {
        if (pos + sizeof(T) > m_data.size()) {
            return false;
        }
        memcpy(&out, m_data.data() + pos, sizeof(T));
        pos += sizeof(T);
        return true;
    }
    bool ReadCString(size_t& pos, std::string& out) const {
        const size_t end = m_data.find('\0', pos);
        if (end == std::string::npos) {
            return false;
        }
        out.assign(m_data, pos, end - pos);
        pos = end + 1;
        return true;
    }
    bool ReadKv(size_t& pos, BinKv& node, int depth) const {
        if (depth > 32) {
            return false;
        }
        for (;;) {
            uint8_t type;
            if (!Read(pos, type)) {
                return false;
            }
            if (type == 8) {
                return true;
            }
            std::string key;
            if (m_v29) {
                uint32_t index;
                if (!Read(pos, index) || index >= m_strings.size()) {
                    return false;
                }
                key = m_strings[index];
            } else if (!ReadCString(pos, key)) {
                return false;
            }
            std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return char(tolower(c)); });
            if (type == 0) {
                auto child = std::make_unique<BinKv>();
                if (!ReadKv(pos, *child, depth + 1)) {
                    return false;
                }
                node.children[key] = std::move(child);
            } else if (type == 1) {
                std::string value;
                if (!ReadCString(pos, value)) {
                    return false;
                }
                node.strings[key] = value;
            } else if (type == 2) {
                int32_t value;
                if (!Read(pos, value)) {
                    return false;
                }
                node.numbers[key] = value;
            } else if (type == 7) {
                uint64_t value;
                if (!Read(pos, value)) {
                    return false;
                }
                node.numbers[key] = int64_t(value);
            } else if (type == 3) {
                float value;
                if (!Read(pos, value)) {
                    return false;
                }
            } else {
                return false;
            }
        }
    }

public:
    bool Open(const std::wstring& path) {
        m_data = ReadFile(path);
        size_t pos = 0;
        uint32_t magic = 0, universe = 0;
        if (!Read(pos, magic) || !Read(pos, universe)) {
            return false;
        }
        if (magic == 0x07564429) {
            m_v29 = true;
            int64_t table = 0;
            if (!Read(pos, table) || table <= 0 || size_t(table) >= m_data.size()) {
                return false;
            }
            size_t p = size_t(table);
            uint32_t count = 0;
            if (!Read(p, count)) {
                return false;
            }
            m_strings.reserve(count);
            for (uint32_t i = 0; i < count; i++) {
                std::string s;
                if (!ReadCString(p, s)) {
                    return false;
                }
                m_strings.push_back(std::move(s));
            }
        } else if (magic != 0x07564428) {
            return false;
        }
        return true;
    }

    // The entries of the given apps.
    std::map<uint32_t, std::unique_ptr<BinKv>> Read(const std::set<uint32_t>& apps) const {
        std::map<uint32_t, std::unique_ptr<BinKv>> out;
        size_t pos = m_v29 ? 16 : 8;
        for (;;) {
            uint32_t appId = 0, size = 0;
            if (!Read(pos, appId) || appId == 0 || !Read(pos, size)) {
                break;
            }
            const size_t next = pos + size;
            if (apps.count(appId)) {
                // info state, last updated, PICS token, SHA-1, change number, binary SHA-1
                size_t kv = pos + 4 + 4 + 8 + 20 + 4 + 20;
                auto root = std::make_unique<BinKv>();
                if (ReadKv(kv, *root, 0)) {
                    out[appId] = std::move(root);
                }
            }
            pos = next;
        }
        return out;
    }
};

// --- The game folders: which VR API the game brings ---

// The game's VR libraries: an OpenXR loader, and the folders with an openvr_api.dll (where
// OpenComposite would go).
void FindVrLibraries(const std::wstring& dir, int depth, bool& openxr, std::vector<std::wstring>& openvrDirs) {
    if (depth > 6) {
        return;
    }
    WIN32_FIND_DATAW f;
    HANDLE h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &f, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }
    std::vector<std::wstring> subdirs;
    do {
        const std::wstring name = f.cFileName;
        if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (name != L"." && name != L"..") {
                subdirs.push_back(name);
            }
        } else if (_wcsicmp(name.c_str(), L"openxr_loader.dll") == 0) {
            openxr = true;
        } else if (_wcsicmp(name.c_str(), L"openvr_api.dll") == 0) {
            openvrDirs.push_back(dir);
        }
    } while (FindNextFileW(h, &f));
    FindClose(h);
    for (const std::wstring& sub : subdirs) {
        FindVrLibraries(dir + L"\\" + sub, depth + 1, openxr, openvrDirs);
    }
}

// The portrait cover: library_600x900.jpg, or library_capsule.jpg as newer entries call it; in
// the app's folder or one of its hashed subfolders.
std::wstring FindCover(const std::wstring& steam, uint32_t appId) {
    const std::wstring base = steam + L"\\appcache\\librarycache\\" + std::to_wstring(appId);
    std::vector<std::wstring> dirs = { base };
    WIN32_FIND_DATAW f;
    HANDLE h = FindFirstFileW((base + L"\\*").c_str(), &f);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if ((f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && f.cFileName[0] != L'.') {
                dirs.push_back(base + L"\\" + f.cFileName);
            }
        } while (FindNextFileW(h, &f));
        FindClose(h);
    }
    for (const wchar_t* name : { L"library_600x900.jpg", L"library_capsule.jpg" }) {
        for (const std::wstring& dir : dirs) {
            if (Exists(dir + L"\\" + name)) {
                return dir + L"\\" + name;
            }
        }
    }
    return {};
}

// A DLL built for x64 (its PE header's machine).
bool Is64BitDll(const std::wstring& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    IMAGE_DOS_HEADER dos = {};
    in.read(reinterpret_cast<char*>(&dos), sizeof(dos));
    if (!in || dos.e_magic != IMAGE_DOS_SIGNATURE) {
        return false;
    }
    in.seekg(dos.e_lfanew);
    DWORD signature = 0;
    IMAGE_FILE_HEADER header = {};
    in.read(reinterpret_cast<char*>(&signature), sizeof(signature));
    in.read(reinterpret_cast<char*>(&header), sizeof(header));
    return in && signature == IMAGE_NT_SIGNATURE && header.Machine == IMAGE_FILE_MACHINE_AMD64;
}

// The same bytes (OpenComposite already in place).
bool SameFile(const std::wstring& a, const std::wstring& b) {
    const std::string x = ReadFile(a), y = ReadFile(b);
    return !x.empty() && x == y;
}

// The launch options the user set per game in Steam (game properties, "Launch options"): from the
// newest userdata/<account>/config/localconfig.vdf. With %command% only what follows it are the
// game's arguments.
std::map<uint32_t, std::wstring> ReadUserLaunchOptions(const std::wstring& steam) {
    std::map<uint32_t, std::wstring> options;
    std::wstring newest;
    FILETIME newestTime = {};
    WIN32_FIND_DATAW f;
    HANDLE h = FindFirstFileW((steam + L"\\userdata\\*").c_str(), &f);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || f.cFileName[0] == L'.') {
                continue;
            }
            const std::wstring file = steam + L"\\userdata\\" + f.cFileName + L"\\config\\localconfig.vdf";
            WIN32_FILE_ATTRIBUTE_DATA attributes;
            if (GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &attributes)
                && CompareFileTime(&attributes.ftLastWriteTime, &newestTime) > 0) {
                newestTime = attributes.ftLastWriteTime;
                newest = file;
            }
        } while (FindNextFileW(h, &f));
        FindClose(h);
    }
    if (newest.empty()) {
        return options;
    }
    const Vdf config = ParseVdfFile(newest);
    const Vdf* node = &config;
    for (const char* key : { "userlocalconfigstore", "software", "valve", "steam", "apps" }) {
        auto it = node->children.find(key);
        if (it == node->children.end()) {
            return options;
        }
        node = &it->second;
    }
    for (const auto& [app, settings] : node->children) {
        auto it = settings.values.find("launchoptions");
        if (it == settings.values.end() || it->second.empty()) {
            continue;
        }
        std::string text = it->second;
        const size_t command = text.find("%command%");
        if (command != std::string::npos) {
            text = text.substr(command + 9);
        }
        const size_t first = text.find_first_not_of(" \t");
        if (first != std::string::npos) {
            options[uint32_t(strtoul(app.c_str(), nullptr, 10))] = Wide(text.substr(first));
        }
    }
    return options;
}

// Steam's folder: what Steam notes for the user (written at each start of Steam), else the
// machine's entry of its installer, else its default folder.
std::wstring SteamRoot(HomeLogFn log) {
    wchar_t path[MAX_PATH] = {};
    DWORD size = sizeof(path);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, path, &size) == ERROR_SUCCESS
        && Exists(Backslashes(path) + L"\\steamapps")) {
        return Backslashes(path);
    }
    size = sizeof(path);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath", RRF_RT_REG_SZ, nullptr, path, &size)
            == ERROR_SUCCESS
        && Exists(Backslashes(path) + L"\\steamapps")) {
        log("home: Steam found through the machine's registry entry");
        return Backslashes(path);
    }
    for (const wchar_t* dir : { L"C:\\Program Files (x86)\\Steam", L"C:\\Program Files\\Steam" }) {
        if (Exists(std::wstring(dir) + L"\\steamapps")) {
            log("home: Steam found in its default folder");
            return dir;
        }
    }
    return {};
}

// 64 bit when one of the game's openvr_api.dll is (the original if OpenComposite is in place).
bool AnyOpenVr64(const std::vector<std::wstring>& dirs) {
    for (const std::wstring& dir : dirs) {
        if (Is64BitDll(dir + L"\\openvr_api.dll.steamvr") || Is64BitDll(dir + L"\\openvr_api.dll")) {
            return true;
        }
    }
    return false;
}

// A game found outside Steam: its folder searched for VR libraries; false when it has none.
bool FillVrLibraries(HomeGame& game) {
    FindVrLibraries(game.installDir, 0, game.openxr, game.openvrDirs);
    game.openvr = !game.openvrDirs.empty();
    game.openvr64 = AnyOpenVr64(game.openvrDirs);
    return game.openxr || game.openvr;
}

std::string ReadText(const std::wstring& path) { return ReadFile(path); }

} // namespace

std::wstring HomeWide(const std::string& s) { return Wide(s); }
std::string HomeNarrow(const std::wstring& s) { return Narrow(s); }

std::vector<HomeGame> FindSteamVrGames(const std::vector<HomeGame>& known, const HomeProgressFn& progress, HomeLogFn log) {
    std::vector<HomeGame> games;
    const std::wstring steam = SteamRoot(log);
    if (steam.empty()) {
        log("home: Steam is not installed");
        return games;
    }
    progress(steam, 0);

    // Libraries.
    std::vector<std::wstring> libraries;
    const Vdf folders = ParseVdfFile(steam + L"\\steamapps\\libraryfolders.vdf");
    if (auto it = folders.children.find("libraryfolders"); it != folders.children.end()) {
        for (const auto& [index, library] : it->second.children) {
            auto path = library.values.find("path");
            if (path != library.values.end()) {
                libraries.push_back(Backslashes(Wide(path->second)));
            }
        }
    }
    if (libraries.empty()) {
        libraries.push_back(steam);
    }

    // Installed games.
    struct Installed {
        std::wstring library, name, installDir;
        uint64_t lastPlayed = 0, lastUpdated = 0;
    };
    std::map<uint32_t, Installed> installed;
    for (const std::wstring& library : libraries) {
        progress(library, 0);
        WIN32_FIND_DATAW f;
        HANDLE h = FindFirstFileW((library + L"\\steamapps\\appmanifest_*.acf").c_str(), &f);
        if (h == INVALID_HANDLE_VALUE) {
            continue;
        }
        do {
            const Vdf manifest = ParseVdfFile(library + L"\\steamapps\\" + f.cFileName);
            auto state = manifest.children.find("appstate");
            if (state == manifest.children.end()) {
                continue;
            }
            const auto& v = state->second.values;
            auto get = [&](const char* key) {
                auto it = v.find(key);
                return it == v.end() ? std::string() : it->second;
            };
            const uint32_t appId = uint32_t(strtoul(get("appid").c_str(), nullptr, 10));
            if (appId == 0 || get("installdir").empty()) {
                continue;
            }
            Installed& g = installed[appId];
            g.library = library;
            g.name = Wide(get("name"));
            g.installDir = library + L"\\steamapps\\common\\" + Wide(get("installdir"));
            g.lastPlayed = _strtoui64(get("lastplayed").c_str(), nullptr, 10);
            g.lastUpdated = _strtoui64(get("lastupdated").c_str(), nullptr, 10);
        } while (FindNextFileW(h, &f));
        FindClose(h);
    }

    // VR flags and launch options.
    AppInfo appInfo;
    std::set<uint32_t> ids;
    for (const auto& [id, g] : installed) {
        ids.insert(id);
    }
    if (!appInfo.Open(steam + L"\\appcache\\appinfo.vdf")) {
        log("home: cannot read Steam's appinfo.vdf");
        return games;
    }
    const auto infos = appInfo.Read(ids);
    const auto userOptions = ReadUserLaunchOptions(steam);

    for (const auto& [id, g] : installed) {
        auto info = infos.find(id);
        if (info == infos.end()) {
            continue;
        }
        const BinKv* app = info->second->child("appinfo") ? info->second->child("appinfo") : info->second.get();
        const BinKv* common = app->child("common");
        const BinKv* config = app->child("config");
        if (common == nullptr || config == nullptr) {
            continue;
        }
        const std::string type = common->str("type");
        if (_stricmp(type.c_str(), "game") != 0 && _stricmp(type.c_str(), "demo") != 0) {
            continue;
        }
        // The launch option: a VR one for Windows first, else the default one.
        const BinKv* best = nullptr;
        int bestRank = 0;
        bool hasVrLaunch = false;
        if (const BinKv* launch = config->child("launch")) {
            for (const auto& [index, option] : launch->children) {
                const BinKv* optionConfig = option->child("config");
                const std::string os = optionConfig ? optionConfig->str("oslist") : std::string();
                const std::string arch = optionConfig ? optionConfig->str("osarch") : std::string();
                const bool beta = optionConfig && !optionConfig->str("betakey").empty();
                if ((!os.empty() && os.find("windows") == std::string::npos) || arch == "32" || beta) {
                    continue;
                }
                const std::string kind = option->str("type");
                const bool vr = kind == "vr" || kind == "openxr" || kind == "openvr";
                hasVrLaunch |= vr;
                // OpenXR's own option first (that is what runs on ALVR's runtime), then VR, then default.
                const int rank = kind == "openxr" ? 4 : vr ? 3 : (kind.empty() || kind == "default") ? 2 : 1;
                if (rank > bestRank && !option->str("executable").empty()) {
                    best = option.get();
                    bestRank = rank;
                }
            }
        }
        const bool vrFlag = common->num("openvrsupport") != 0 || common->num("onlyvrsupport") != 0 || common->num("openxrsupport") != 0
            || common->child("controllervr") != nullptr;
        if ((!vrFlag && !hasVrLaunch) || best == nullptr) {
            continue;
        }
        HomeGame game;
        game.source = "steam";
        game.sourceId = std::to_string(id);
        game.id = id;
        game.name = g.name.empty() ? Wide(common->str("name")) : g.name;
        game.installDir = g.installDir;
        game.executable = Backslashes(game.installDir + L"\\" + Wide(best->str("executable")));
        game.arguments = Wide(best->str("arguments"));
        if (auto o = userOptions.find(id); o != userOptions.end()) {
            // The user's own options from Steam come after the launch option's (as Steam does it).
            game.arguments += game.arguments.empty() ? o->second : L" " + o->second;
        }
        const std::string working = best->str("workingdir");
        game.workingDir = working.empty() ? game.executable.substr(0, game.executable.find_last_of(L'\\'))
                                          : Backslashes(game.installDir + L"\\" + Wide(working));
        game.coverSource = FindCover(steam, id);
        game.lastPlayed = g.lastPlayed;
        game.sourceUpdated = g.lastUpdated;
        // The folder search again only when Steam updated the game since.
        const HomeGame* before = nullptr;
        for (const HomeGame& k : known) {
            if (k.source == "steam" && k.sourceId == game.sourceId) {
                before = &k;
                break;
            }
        }
        if (before && before->sourceUpdated == g.lastUpdated && _wcsicmp(before->installDir.c_str(), game.installDir.c_str()) == 0) {
            game.openxr = before->openxr;
            game.openvrDirs = before->openvrDirs;
        } else {
            FindVrLibraries(game.installDir, 0, game.openxr, game.openvrDirs);
        }
        game.openvr = !game.openvrDirs.empty();
        game.openvr64 = AnyOpenVr64(game.openvrDirs);
        games.push_back(std::move(game));
        progress(g.library, int(games.size()));
    }
    log("home: Steam: %zu VR games in %zu libraries", games.size(), libraries.size());
    return games;
}

std::vector<HomeGame> FindGogVrGames(const HomeProgressFn& progress, HomeLogFn log) {
    std::vector<HomeGame> games;
    HKEY root;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\GOG.com\\Games", 0, KEY_READ, &root) != ERROR_SUCCESS) {
        log("home: GOG: no games registered (GOG Galaxy not installed?)");
        return games;
    }
    auto value = [](HKEY key, const wchar_t* name) {
        wchar_t text[1024] = {};
        DWORD size = sizeof(text);
        return RegGetValueW(key, nullptr, name, RRF_RT_REG_SZ, nullptr, text, &size) == ERROR_SUCCESS ? std::wstring(text) : std::wstring();
    };
    int seen = 0;
    for (DWORD index = 0;; index++) {
        wchar_t sub[256];
        DWORD subSize = 256;
        if (RegEnumKeyExW(root, index, sub, &subSize, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
            break;
        }
        HKEY key;
        if (RegOpenKeyExW(root, sub, 0, KEY_READ, &key) != ERROR_SUCCESS) {
            continue;
        }
        HomeGame game;
        game.source = "gog";
        game.sourceId = Narrow(sub);
        game.name = value(key, L"gameName");
        game.installDir = Backslashes(value(key, L"path"));
        game.executable = Backslashes(value(key, L"exe"));
        game.arguments = value(key, L"launchParam");
        game.workingDir = Backslashes(value(key, L"workingDir"));
        RegCloseKey(key);
        seen++;
        progress(game.installDir, int(games.size()));
        if (game.name.empty() || game.installDir.empty() || game.executable.empty()) {
            continue;
        }
        if (game.workingDir.empty()) {
            game.workingDir = game.executable.substr(0, game.executable.find_last_of(L'\\'));
        }
        if (FillVrLibraries(game)) {
            games.push_back(std::move(game));
            progress(games.back().installDir, int(games.size()));
        }
    }
    RegCloseKey(root);
    log("home: GOG: %zu VR games among %d", games.size(), seen);
    return games;
}

std::vector<HomeGame> FindEpicVrGames(const HomeProgressFn& progress, HomeLogFn log) {
    std::vector<HomeGame> games;
    wchar_t programData[MAX_PATH] = {};
    if (!GetEnvironmentVariableW(L"ProgramData", programData, MAX_PATH)) {
        wcscpy_s(programData, L"C:\\ProgramData");
    }
    const std::wstring dir = std::wstring(programData) + L"\\Epic\\EpicGamesLauncher\\Data\\Manifests";
    WIN32_FIND_DATAW f;
    HANDLE h = FindFirstFileW((dir + L"\\*.item").c_str(), &f);
    if (h == INVALID_HANDLE_VALUE) {
        log("home: Epic: no manifests (Epic Games Launcher not installed?)");
        return games;
    }
    int seen = 0;
    do {
        Json::Value item;
        Json::Reader reader;
        if (!reader.parse(ReadText(dir + L"\\" + f.cFileName), item) || !item.isObject()) {
            continue;
        }
        seen++;
        // Only games (the launcher also installs Unreal Engine and other tools).
        bool isGame = false;
        for (const Json::Value& category : item["AppCategories"]) {
            isGame |= category.isString() && category.asString() == "games";
        }
        if (!isGame || item["bIsIncompleteInstall"].asBool()) {
            continue;
        }
        HomeGame game;
        game.source = "epic";
        game.sourceId = item["AppName"].asString();
        game.name = Wide(item["DisplayName"].asString());
        game.installDir = Backslashes(Wide(item["InstallLocation"].asString()));
        game.executable = Backslashes(game.installDir + L"\\" + Wide(item["LaunchExecutable"].asString()));
        game.arguments = Wide(item["LaunchCommand"].asString());
        game.workingDir = game.executable.substr(0, game.executable.find_last_of(L'\\'));
        progress(game.installDir, int(games.size()));
        if (game.sourceId.empty() || game.name.empty() || item["LaunchExecutable"].asString().empty()) {
            continue;
        }
        if (FillVrLibraries(game)) {
            games.push_back(std::move(game));
            progress(games.back().installDir, int(games.size()));
        }
    } while (FindNextFileW(h, &f));
    FindClose(h);
    log("home: Epic: %zu VR games among %d installs", games.size(), seen);
    return games;
}

// --- The database: home\home.json ---

namespace {

Json::Value DirsToJson(const std::vector<std::wstring>& dirs) {
    Json::Value out(Json::arrayValue);
    for (const std::wstring& dir : dirs) {
        out.append(Narrow(dir));
    }
    return out;
}

std::wstring CoverFile(const std::wstring& dir, const HomeGame& game) {
    std::wstring id = Wide(game.sourceId);
    for (wchar_t& c : id) {
        if (!iswalnum(c) && c != L'-' && c != L'_') {
            c = L'_';
        }
    }
    return dir + L"\\covers\\" + Wide(game.source) + L"_" + id + L".jpg";
}

bool WriteFileAtomically(const std::wstring& path, const std::string& text) {
    const std::wstring temp = path + L".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out << text;
        if (!out) {
            return false;
        }
    }
    return MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

} // namespace

bool LoadHomeDb(const std::wstring& dir, HomeDb& db, HomeLogFn log) {
    // home.json; before it, games.json with Home's settings in settings.json (taken over once).
    std::string text = ReadFile(dir + L"\\home.json");
    const bool old = text.empty();
    if (old) {
        text = ReadFile(dir + L"\\games.json");
    }
    if (text.empty()) {
        return false;
    }
    Json::Value root;
    Json::Reader reader;
    if (!reader.parse(text, root) || !root.isObject()) {
        log("home: %s cannot be read: %s", old ? "games.json" : "home.json", reader.getFormattedErrorMessages().c_str());
        return false;
    }
    db = {};
    Json::Value settings = root["settings"];
    if (old) {
        Json::Value oldSettings;
        Json::Reader settingsReader;
        if (settingsReader.parse(ReadFile(dir + L"\\settings.json"), oldSettings) && oldSettings.isObject()) {
            settings = oldSettings;
        }
        db.fromOldFiles = true;
        db.changed = true;
    }
    db.sortByName = settings.get("sort", "recent").asString() == "name";
    db.wallScale = std::clamp(settings.get("wall_size_percent", 100).asFloat() / 100.0f, 0.4f, 3.0f);
    db.language = settings.get("language", "en").asString();
    for (const Json::Value& g : root["games"]) {
        HomeGame game;
        game.id = g["id"].asUInt();
        game.source = g["source"].asString();
        game.sourceId = g["source_id"].asString();
        game.name = Wide(g["name"].asString());
        game.installDir = Wide(g["install_dir"].asString());
        game.executable = Wide(g["executable"].asString());
        game.gameProgram = Wide(g["game_program"].asString());
        game.arguments = Wide(g["arguments"].asString());
        game.workingDir = Wide(g["working_dir"].asString());
        const std::string cover = g["cover"].asString();
        game.cover = cover.empty() ? std::wstring() : dir + L"\\" + Backslashes(Wide(cover));
        game.lastPlayed = g["last_played"].asUInt64();
        game.sourceUpdated = g["source_updated"].asUInt64();
        game.openxr = g["openxr"].asBool();
        for (const Json::Value& d : g["openvr_dirs"]) {
            game.openvrDirs.push_back(Wide(d.asString()));
        }
        game.openvr = !game.openvrDirs.empty();
        game.openvr64 = g["openvr64"].asBool();
        // An own resolution from before the game profiles had it (taken over into the profile).
        const Json::Value& settings = g["settings"];
        game.ownScale = settings["own_resolution"].asBool();
        // In whole percent (jsoncpp writes fractions with 17 digits).
        game.scale = settings.isMember("resolution_percent") ? std::clamp(settings["resolution_percent"].asFloat() / 100.0f, 0.4f, 1.0f)
                     : settings.isMember("render_scale")     ? std::clamp(settings["render_scale"].asFloat(), 0.4f, 1.0f)
                                                             : 1.0f;
        for (const Json::Value& field : g["user_set"]) {
            game.userSet.insert(field.asString());
        }
        game.present = Exists(game.executable);
        if (g["needs_scan"].asBool()) {
            // New or changed in the dashboard: which VR libraries its folder brings.
            if (game.installDir.empty()) {
                game.installDir = game.executable.substr(0, game.executable.find_last_of(L'\\'));
            }
            game.openxr = false;
            game.openvrDirs.clear();
            FillVrLibraries(game);
            db.changed = true;
            log("home: %s searched for VR libraries: %s", Narrow(game.name).c_str(),
                game.openxr ? "OpenXR" : game.openvr ? (game.openvr64 ? "OpenVR 64 bit" : "OpenVR 32 bit") : "none");
        }
        if (game.id == 0 || game.source.empty()) {
            continue;
        }
        db.nextId = std::max(db.nextId, game.id >= 0x80000000u ? game.id + 1 : db.nextId);
        db.games.push_back(std::move(game));
    }
    for (const Json::Value& key : root["removed"]) {
        db.removed.insert(key.asString());
    }
    return true;
}

bool SaveHomeDb(const std::wstring& dir, const HomeDb& db, HomeLogFn log) {
    CreateDirectoryW(dir.c_str(), nullptr);
    Json::Value root(Json::objectValue);
    root["version"] = 2;
    // ALVR Home's own settings (the games' resolutions are in the server's game profiles).
    Json::Value settings(Json::objectValue);
    settings["sort"] = db.sortByName ? "name" : "recent";
    settings["wall_size_percent"] = int(std::lround(db.wallScale * 100));
    settings["language"] = db.language;
    root["settings"] = settings;
    Json::Value games(Json::arrayValue);
    for (const HomeGame& game : db.games) {
        Json::Value g(Json::objectValue);
        g["id"] = game.id;
        g["source"] = game.source;
        g["source_id"] = game.sourceId;
        g["name"] = Narrow(game.name);
        g["install_dir"] = Narrow(game.installDir);
        g["executable"] = Narrow(game.executable);
        if (!game.gameProgram.empty()) {
            g["game_program"] = Narrow(game.gameProgram);
        }
        g["arguments"] = Narrow(game.arguments);
        g["working_dir"] = Narrow(game.workingDir);
        // The cover relative to the home folder (it moves with it).
        std::wstring cover = game.cover;
        if (cover.size() > dir.size() && _wcsnicmp(cover.c_str(), dir.c_str(), dir.size()) == 0) {
            cover = cover.substr(dir.size() + 1);
            std::replace(cover.begin(), cover.end(), L'\\', L'/');
        }
        g["cover"] = Narrow(cover);
        g["last_played"] = Json::UInt64(game.lastPlayed);
        g["source_updated"] = Json::UInt64(game.sourceUpdated);
        g["openxr"] = game.openxr;
        g["openvr_dirs"] = DirsToJson(game.openvrDirs);
        g["openvr64"] = game.openvr64;
        if (game.ownScale) {
            // Not yet in the game's profile (the headset's size was not known yet).
            Json::Value own(Json::objectValue);
            own["own_resolution"] = true;
            own["resolution_percent"] = int(std::lround(game.scale * 100));
            g["settings"] = own;
        }
        if (!game.userSet.empty()) {
            Json::Value userSet(Json::arrayValue);
            for (const std::string& field : game.userSet) {
                userSet.append(field);
            }
            g["user_set"] = userSet;
        }
        games.append(g);
    }
    root["games"] = games;
    Json::Value removed(Json::arrayValue);
    for (const std::string& key : db.removed) {
        removed.append(key);
    }
    root["removed"] = removed;
    if (!WriteFileAtomically(dir + L"\\home.json", Json::StyledWriter().write(root))) {
        log("home: cannot write home.json (%lu)", GetLastError());
        return false;
    }
    if (db.fromOldFiles) {
        // Taken over: the old files stay as *.migrated.
        for (const wchar_t* name : { L"games.json", L"settings.json" }) {
            const std::wstring file = dir + L"\\" + name;
            if (Exists(file)) {
                MoveFileExW(file.c_str(), (file + L".migrated").c_str(), MOVEFILE_REPLACE_EXISTING);
            }
        }
        log("home: games.json and settings.json taken over into home.json (kept as *.migrated)");
    }
    return true;
}

HomeMergeResult MergeHomeGames(const std::wstring& dir, HomeDb& db, std::vector<HomeGame> found, HomeLogFn log) {
    HomeMergeResult result;
    CreateDirectoryW(dir.c_str(), nullptr);
    CreateDirectoryW((dir + L"\\covers").c_str(), nullptr);
    for (HomeGame& f : found) {
        if (db.removed.count(f.Key())) {
            result.skipped++;
            continue;
        }
        HomeGame* game = nullptr;
        for (HomeGame& g : db.games) {
            if (g.source == f.source && g.sourceId == f.sourceId) {
                game = &g;
                break;
            }
        }
        if (game) {
            result.known++;
            // What the source says about it now; its id, settings and Home's last start stay.
            // What the user set in the dashboard stays.
            const auto keep = [&](const char* field) { return game->userSet.count(field) != 0; };
            if (!keep("name")) {
                game->name = f.name;
            }
            game->installDir = f.installDir;
            if (!keep("executable")) {
                if (_wcsicmp(game->executable.c_str(), f.executable.c_str()) != 0) {
                    game->gameProgram.clear(); // learned again at the next start
                }
                game->executable = f.executable;
            }
            if (!keep("arguments")) {
                game->arguments = f.arguments;
            }
            if (!keep("working_dir")) {
                game->workingDir = f.workingDir;
            }
            if (keep("cover")) {
                f.coverSource.clear();
            }
            game->lastPlayed = std::max(game->lastPlayed, f.lastPlayed);
            game->sourceUpdated = f.sourceUpdated;
            game->openxr = f.openxr;
            game->openvr = f.openvr;
            game->openvr64 = f.openvr64;
            game->openvrDirs = f.openvrDirs;
            game->coverSource = f.coverSource;
        } else {
            result.added++;
            if (f.source != "steam" || f.id == 0) {
                f.id = db.nextId++;
            }
            log("home: new in the database: %s (%s)", Narrow(f.name).c_str(), f.Key().c_str());
            db.games.push_back(std::move(f));
            game = &db.games.back();
        }
        game->present = Exists(game->executable);
        // Our copy of the cover (again when the source's picture is newer).
        if (!game->coverSource.empty()) {
            const std::wstring copy = CoverFile(dir, *game);
            WIN32_FILE_ATTRIBUTE_DATA a, b;
            const bool have = GetFileAttributesExW(copy.c_str(), GetFileExInfoStandard, &b);
            if (GetFileAttributesExW(game->coverSource.c_str(), GetFileExInfoStandard, &a)
                && (!have || CompareFileTime(&a.ftLastWriteTime, &b.ftLastWriteTime) > 0)) {
                if (!CopyFileW(game->coverSource.c_str(), copy.c_str(), FALSE)) {
                    log("home: cannot copy the cover of %s (%lu)", Narrow(game->name).c_str(), GetLastError());
                }
            }
            if (Exists(copy)) {
                game->cover = copy;
            }
            game->coverSource.clear();
        }
    }
    return result;
}

void RemoveHomeGame(const std::wstring& dir, HomeDb& db, uint32_t id, HomeLogFn log) {
    for (auto it = db.games.begin(); it != db.games.end(); ++it) {
        if (it->id != id) {
            continue;
        }
        db.removed.insert(it->Key());
        if (!it->cover.empty() && _wcsnicmp(it->cover.c_str(), dir.c_str(), dir.size()) == 0) {
            DeleteFileW(it->cover.c_str());
        }
        log("home: removed from the database: %s (%s)", Narrow(it->name).c_str(), it->Key().c_str());
        db.games.erase(it);
        return;
    }
}

bool LaunchHomeGame(const HomeGame& game, const std::wstring& runtimeJson, HomeLogFn log, uint32_t* processId) {
    // This process's environment with the runtime (and a Steam game's app) set.
    // DISABLE_KRVR_LAYER: KRVR's implicit OpenXR layer (Vision Pro controllers for SteamVR) is not
    // needed here (the driver brings the controllers) and breaks OpenComposite's input setup.
    std::map<std::wstring, std::wstring> set = { { L"XR_RUNTIME_JSON", runtimeJson }, { L"DISABLE_KRVR_LAYER", L"1" } };
    if (game.source == "steam") {
        const std::wstring appId = Wide(game.sourceId);
        set[L"SteamAppId"] = appId;
        set[L"SteamGameId"] = appId;
        set[L"SteamOverlayGameId"] = appId;
    }
    // A 32-bit game (the 32-bit runtime): our foveation layer's manifest names the 64-bit DLL,
    // which its OpenXR loader cannot load.
    if (runtimeJson.size() > 8 && runtimeJson.compare(runtimeJson.size() - 8, 8, L"-32.json") == 0) {
        set[L"DISABLE_XR_APILAYER_ALVR_foveation"] = L"1";
    }
    std::wstring block;
    if (wchar_t* env = GetEnvironmentStringsW()) {
        for (const wchar_t* p = env; *p; p += wcslen(p) + 1) {
            const std::wstring entry = p;
            const std::wstring name = entry.substr(0, entry.find(L'=', 1));
            bool replaced = false;
            for (const auto& [key, value] : set) {
                replaced |= _wcsicmp(name.c_str(), key.c_str()) == 0;
            }
            if (!replaced) {
                block += entry;
                block += L'\0';
            }
        }
        FreeEnvironmentStringsW(env);
    }
    for (const auto& [key, value] : set) {
        block += key + L"=" + value;
        block += L'\0';
    }
    block += L'\0';

    std::wstring commandLine = L"\"" + game.executable + L"\"";
    if (!game.arguments.empty()) {
        commandLine += L" " + game.arguments;
    }
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = {};
    // The host's DLL directory (SetDllDirectoryW in alvr_host.cpp, for the driver's DLLs) is
    // inherited by the processes it starts, and it takes the current directory out of their DLL
    // search: Aces of Thunder loads "win64\steam_api64.dll" relative to it and then said Steam was
    // not running ("Running NOT from steam - couldn't load library", 2026-12-17). The game starts
    // with the default search, as from Steam; the host's own setting comes back right after.
    wchar_t dllDirectory[MAX_PATH] = {};
    const DWORD dllDirectoryLength = GetDllDirectoryW(MAX_PATH, dllDirectory);
    SetDllDirectoryW(nullptr);
    const BOOL started = CreateProcessW(game.executable.c_str(), commandLine.data(), nullptr, nullptr, FALSE, CREATE_UNICODE_ENVIRONMENT,
                                        block.data(), game.workingDir.c_str(), &si, &pi);
    const DWORD startError = GetLastError();
    if (dllDirectoryLength > 0 && dllDirectoryLength < MAX_PATH) {
        SetDllDirectoryW(dllDirectory);
    }
    if (!started) {
        log("home: cannot start %s (%lu)", Narrow(game.executable).c_str(), startError);
        return false;
    }
    if (processId) {
        *processId = pi.dwProcessId;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    log("home: started %s (%s %s), process %lu", Narrow(game.name).c_str(), Narrow(game.executable).c_str(), Narrow(game.arguments).c_str(),
        pi.dwProcessId);
    return true;
}

namespace {

std::vector<std::wstring> ReadStateDirs(const std::wstring& stateFile) {
    std::vector<std::wstring> dirs;
    std::ifstream in(stateFile);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (!line.empty()) {
            const std::wstring dir = Wide(line);
            if (std::find(dirs.begin(), dirs.end(), dir) == dirs.end()) {
                dirs.push_back(dir);
            }
        }
    }
    return dirs;
}

void WriteStateDirs(const std::wstring& stateFile, const std::vector<std::wstring>& dirs) {
    if (dirs.empty()) {
        DeleteFileW(stateFile.c_str());
        return;
    }
    std::ofstream out(stateFile, std::ios::trunc);
    for (const std::wstring& dir : dirs) {
        out << Narrow(dir) << '\n';
    }
}

} // namespace

bool InstallOpenComposite(const HomeGame& game, const std::wstring& openComposite64, const std::wstring& openComposite32,
                          const std::wstring& stateFile, HomeLogFn log) {
    std::vector<std::wstring> noted = ReadStateDirs(stateFile);
    for (const std::wstring& dir : game.openvrDirs) {
        const std::wstring dll = dir + L"\\openvr_api.dll", original = dir + L"\\openvr_api.dll.steamvr";
        // OpenComposite of the bitness of the game's own openvr_api.dll in this folder.
        const std::wstring& openComposite = Is64BitDll(Exists(original) ? original : dll) ? openComposite64 : openComposite32;
        if (!Exists(openComposite)) {
            log("home: OpenComposite is missing (%s)", Narrow(openComposite).c_str());
            return false;
        }
        // Noted first: if anything below goes wrong half way, the restore still finds the folder.
        if (std::find(noted.begin(), noted.end(), dir) == noted.end()) {
            noted.push_back(dir);
            WriteStateDirs(stateFile, noted);
        }
        if (!Exists(original) && !CopyFileW(dll.c_str(), original.c_str(), TRUE)) {
            log("home: cannot keep %s (%lu)", Narrow(dll).c_str(), GetLastError());
            return false;
        }
        if (!SameFile(dll, openComposite) && !CopyFileW(openComposite.c_str(), dll.c_str(), FALSE)) {
            log("home: cannot put OpenComposite in %s (%lu)", Narrow(dir).c_str(), GetLastError());
            return false;
        }
        log("home: OpenComposite in %s for this start (original kept as openvr_api.dll.steamvr)", Narrow(dir).c_str());
    }
    return true;
}

bool RestoreOpenComposite(const std::wstring& stateFile, HomeLogFn log) {
    std::vector<std::wstring> left;
    for (const std::wstring& dir : ReadStateDirs(stateFile)) {
        const std::wstring dll = dir + L"\\openvr_api.dll", original = dir + L"\\openvr_api.dll.steamvr";
        if (!Exists(original)) {
            continue; // nothing to put back (removed by hand, or the folder is gone)
        }
        // Fails while the game still has the DLL loaded: tried again later.
        if (!CopyFileW(original.c_str(), dll.c_str(), FALSE)) {
            left.push_back(dir);
            continue;
        }
        DeleteFileW(original.c_str());
        log("home: original openvr_api.dll back in %s", Narrow(dir).c_str());
    }
    WriteStateDirs(stateFile, left);
    return left.empty();
}
