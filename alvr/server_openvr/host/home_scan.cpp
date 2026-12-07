// alvr_home_scan.exe: one of ALVR Home's searches for the dashboard's Games tab, with the same
// code as Home (home_library.cpp): the VR games Steam, GOG Galaxy or the Epic Games Launcher has
// installed, merged into home\home.json (known games keep their settings, removed ones stay out,
// covers copied). Home reads the file again when it changes.
//
//   alvr_home_scan.exe <home folder> steam|gog|epic
//
// Prints a line per step for the dashboard (UTF-8, tab-separated):
//   progress <where> <found so far>
//   result <new> <known> <skipped because removed>
//   failed <reason>
// and Home's log lines on stderr.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <string>

#include "home_library.h"

static void Log(const char* format, ...) {
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fprintf(stderr, "\n");
    fflush(stderr);
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) {
        printf("failed\tusage: alvr_home_scan.exe <home folder> steam|gog|epic\n");
        return 2;
    }
    const std::wstring dir = argv[1], source = argv[2];
    // A database that cannot be read is not overwritten (it may be in the middle of a write).
    HomeDb db;
    const bool exists = GetFileAttributesW((dir + L"\\home.json").c_str()) != INVALID_FILE_ATTRIBUTES;
    if (!LoadHomeDb(dir, db, Log) && exists) {
        printf("failed\thome.json cannot be read\n");
        return 1;
    }
    const HomeProgressFn progress = [](const std::wstring& where, int found) {
        printf("progress\t%s\t%d\n", HomeNarrow(where).c_str(), found);
        fflush(stdout);
    };
    std::vector<HomeGame> found;
    if (source == L"steam") {
        found = FindSteamVrGames(db.games, progress, Log);
    } else if (source == L"gog") {
        found = FindGogVrGames(progress, Log);
    } else if (source == L"epic") {
        found = FindEpicVrGames(progress, Log);
    } else {
        printf("failed\tunknown source %s\n", HomeNarrow(source).c_str());
        return 2;
    }
    // Merged into what is there now (Home may have written meanwhile).
    HomeDb fresh;
    if (LoadHomeDb(dir, fresh, Log)) {
        db = std::move(fresh);
    }
    const HomeMergeResult result = MergeHomeGames(dir, db, std::move(found), Log);
    if (!SaveHomeDb(dir, db, Log)) {
        printf("failed\thome.json cannot be written\n");
        return 1;
    }
    printf("result\t%d\t%d\t%d\n", result.added, result.known, result.skipped);
    return 0;
}
