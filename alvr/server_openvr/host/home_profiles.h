#pragma once

// The server's game profiles (foveation_profiles\*.json next to session.json, the dashboard's
// Settings -> Rendering) as far as ALVR-Host and ALVR Home use them: each game's "Emulated
// headset view resolution override", which stands in for the Video setting while that game runs
// on ALVR-Host (home_profiles.cpp).

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "home_library.h"

// A game's override, as the Video setting: a factor of the headset's own view size, or pixels.
struct HomeResolutionOverride {
    bool enabled = false;
    bool absolute = false;
    float scale = 1.0f;           // factor of the headset's own size per side
    uint32_t width = 0, height = 0; // pixels per eye; height 0: from the headset's aspect
};

// headset_view.json, written by the server when a headset connects: its own view size and the
// emulated one (the Video setting).
struct HomeHeadsetView {
    uint32_t nativeWidth = 0, nativeHeight = 0, emulatedWidth = 0, emulatedHeight = 0;
    bool Known() const { return nativeWidth && nativeHeight && emulatedWidth && emulatedHeight; }
};
bool ReadHomeHeadsetView(const std::wstring& file, HomeHeadsetView& view);

// The pixels per eye an override (or, disabled, the Video setting) gives, as the server works
// them out (rounded down to 32). False when the headset's size is not known yet.
bool HomeOverridePixels(const HomeResolutionOverride& o, const HomeHeadsetView& view, uint32_t& width, uint32_t& height);

class HomeProfiles {
public:
    explicit HomeProfiles(std::wstring dir); // the foveation_profiles folder
    ~HomeProfiles();

    // Reads the folder again when a file in it changed (checked at most every second). True when read.
    bool Reload(HomeLogFn log);

    // The profile a program gets (the driver's rule: by full path where a profile asks so, else
    // by file name); empty name when only the default one.
    std::wstring ProfileName(const std::wstring& exePath) const;
    HomeResolutionOverride OverrideFor(const std::wstring& exePath) const;
    // The upscaling's render factor for the program (its profile's, or the default's when it takes
    // its rendering from there), 1 when upscaling is off there.
    float UpscaleFor(const std::wstring& exePath) const;
    // The lens mask for the program: its profile's when it overrides it, else the Rendering tab's
    // (rendering.json). True when on, with the visible circle's radius.
    bool LensFor(const std::wstring& exePath, float& radius) const;

    // Profiles without a path (from before, known by the file name only) get the full path of
    // the program of that name among `programs` (Home's games).
    void FillPaths(const std::vector<std::wstring>& programs, HomeLogFn log);

    // The override into the program's profile; without one, a new profile (named after the game,
    // known by the program's file name) that takes foveation and upscaling from the default one.
    bool SetOverride(const std::wstring& exePath, const std::wstring& gameName, const HomeResolutionOverride& o, HomeLogFn log);

    // A launcher's game: the profile made for the launcher (`from`, by its full path) moves to the
    // program that really runs (`to`), unless that has one already. True when moved.
    bool MoveToProgram(const std::wstring& from, const std::wstring& to, HomeLogFn log);

    // The games' overrides that are on: profile name, override.
    std::vector<std::pair<std::wstring, HomeResolutionOverride>> Overrides() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};
