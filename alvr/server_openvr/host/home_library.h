#pragma once

// ALVR Home's game database and where its games come from (home_library.cpp): the VR games
// found in Steam, GOG Galaxy and the Epic Games Launcher, kept in our own folder
// (home\home.json with Home's own settings, the covers copied to home\covers). The games'
// resolutions are in the server's game profiles (home_profiles.h).

#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <vector>

struct HomeGame {
    uint32_t id = 0;          // in the database: a Steam game's app id, the others from 0x80000000 on
    std::string source;       // "steam", "gog", "epic" (later "manual")
    std::string sourceId;     // the id there (Steam app id, GOG game id, Epic app name)
    std::wstring name;
    std::wstring installDir;  // full path
    std::wstring executable;  // full path of the program started
    // The program that connected as the game when Home started it, where that is another one (a
    // launcher's game: Unreal's Midnight.exe starts Midnight\Binaries\Win64\Midnight-Win64-Shipping.exe).
    // The game profile goes by it: the driver sees that program.
    std::wstring gameProgram;
    std::wstring arguments;
    std::wstring workingDir;  // full path
    std::wstring cover;       // full path of our copy of its cover, empty if there is none
    uint64_t lastPlayed = 0;  // Unix time (the source's, or ALVR Home's own start if later)
    uint64_t sourceUpdated = 0; // Steam's LastUpdated: the folder scan below is done again when it changes
    bool openxr = false;      // has an OpenXR loader: starts on ALVR's runtime
    bool openvr = false;      // has openvr_api.dll
    bool openvr64 = false;    // ... a 64-bit one (else 32 bit: OpenComposite and the runtime in 32 bit)
    std::vector<std::wstring> openvrDirs; // the folders with its openvr_api.dll
    // An own render resolution from before the game profiles had it (a share of the Video
    // setting), until it is taken over into the game's profile.
    bool ownScale = false;
    float scale = 1.0f;
    // Fields the user set (in the dashboard's Games tab): "name", "executable", "arguments",
    // "working_dir", "cover"; a search leaves them as they are.
    std::set<std::string> userSet;
    // Not stored: set when loaded / found.
    bool present = false;       // its program is there (else: not installed any more)
    bool openComposite = false; // starts through OpenComposite (Home puts it in for the start): set by Home
    std::wstring coverSource;   // a search's find: the source's cover picture, copied when merged

    std::string Key() const { return source + ":" + sourceId; }
    // The program its game profile is for.
    const std::wstring& ProfileProgram() const { return gameProgram.empty() ? executable : gameProgram; }
    bool Startable() const { return present && (openxr || openComposite); }
};

using HomeLogFn = void (*)(const char* format, ...);
// A search's progress: where it looks now, and how many VR games it found so far.
using HomeProgressFn = std::function<void(const std::wstring& where, int found)>;

// --- Searches: the VR games a source has installed now (ids not set yet) ---

// Steam's libraries, manifests and appinfo.vdf: the installed games Steam marks as VR (or that
// have a VR launch option). Each game's folder is searched for its OpenXR loader /
// openvr_api.dll, unless `known` has the game with the same LastUpdated.
std::vector<HomeGame> FindSteamVrGames(const std::vector<HomeGame>& known, const HomeProgressFn& progress, HomeLogFn log);
// GOG Galaxy's games (its registry entries) that bring a VR library in their folder.
std::vector<HomeGame> FindGogVrGames(const HomeProgressFn& progress, HomeLogFn log);
// The Epic Games Launcher's games (its manifests) that bring a VR library in their folder.
std::vector<HomeGame> FindEpicVrGames(const HomeProgressFn& progress, HomeLogFn log);

// --- The database ---

struct HomeDb {
    std::vector<HomeGame> games;
    std::set<std::string> removed; // keys of games removed by the user: searches do not add them again
    uint32_t nextId = 0x80000000u;
    bool changed = false; // loading changed something (a VR folder search the dashboard asked for): save it
    bool fromOldFiles = false; // read from games.json / settings.json: saving writes home.json, the old ones are kept as *.migrated
    bool sortByName = false;   // Home's settings: the games' order
    float wallScale = 1.0f;    // ... and the wall's size (the handle at its corner)
    std::string language = "en"; // ... and its language (home_text.h codes)
};

// home\home.json (`dir` = the home folder; before it games.json + settings.json). False when there is none yet. A game marked
// "needs_scan" (added or its program changed in the dashboard) gets its folder searched for its
// VR libraries here (db.changed then).
bool LoadHomeDb(const std::wstring& dir, HomeDb& db, HomeLogFn log);
bool SaveHomeDb(const std::wstring& dir, const HomeDb& db, HomeLogFn log);

struct HomeMergeResult {
    int added = 0, known = 0, skipped = 0; // new, already in the database, removed by the user
};
// A search's finds into the database: new games added, known ones get the source's paths,
// launch, cover and VR libraries (their settings and id stay), removed ones are skipped. Covers
// are copied to `dir`\covers.
HomeMergeResult MergeHomeGames(const std::wstring& dir, HomeDb& db, std::vector<HomeGame> found, HomeLogFn log);

// A game out of the database (and its cover copy); a search does not add it again.
void RemoveHomeGame(const std::wstring& dir, HomeDb& db, uint32_t id, HomeLogFn log);

// Starts the game on ALVR's OpenXR runtime (`runtimeJson`): its program, with XR_RUNTIME_JSON
// (and for a Steam game SteamAppId, so Steam does not start it again through itself).
bool LaunchHomeGame(const HomeGame& game, const std::wstring& runtimeJson, HomeLogFn log, uint32_t* processId);

// OpenComposite for one start of an OpenVR game: each openvr_api.dll of the game is kept as
// openvr_api.dll.steamvr and OpenComposite of its bitness (`openComposite` 64 bit,
// `openComposite32` 32 bit) put in its place; the folders are noted in `stateFile`, so RestoreOpenComposite puts the originals back after
// the game (also after the host was ended while a game ran). Steam and SteamVR starts always find
// the game as it came.
bool InstallOpenComposite(const HomeGame& game, const std::wstring& openComposite, const std::wstring& openComposite32,
                          const std::wstring& stateFile, HomeLogFn log);

// The originals back for the folders in `stateFile`; those still in use (the game runs) stay
// noted for the next call. True when none is left.
bool RestoreOpenComposite(const std::wstring& stateFile, HomeLogFn log);

// UTF-8 <-> UTF-16.
std::wstring HomeWide(const std::string& s);
std::string HomeNarrow(const std::wstring& s);
