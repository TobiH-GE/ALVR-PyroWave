#pragma once

// ALVR Home: what the ALVR-Host shows while no OpenXR app sends frames (home.cpp). A floor grid
// under a sky, and a wall of the installed VR games (home_library.h) to start with a controller's
// pointer; also the render resolution OpenXR apps get.

#include <d3d11.h>

#include <cstdint>
#include <memory>
#include <string>

#include "home_library.h"

struct HomePose {
    float orientation[4] = { 0, 0, 0, 1 }; // x, y, z, w
    float position[3] = {};
};

// A controller as the driver reports it (its raw pose: the grip 11 cm forward).
struct HomeController {
    bool active = false;
    HomePose raw;
    float trigger = 0;
    float grip = 0;
    float thumbstick[2] = {};
    bool thumbstickClick = false;
};

struct HomeView {
    HomePose head;
    float eyePosition[2][3] = {}; // eye in head space
    float fov[2][4] = {};         // tangents: left, right, up, down
};

// What the host does for Home after a frame.
struct HomeRequests {
    bool pulse[2] = {}; // a short vibration of that hand's controller (hovering something new)
    bool exit = false;  // "Beenden" on the wall: the host stops
};

class Home {
public:
    Home();
    ~Home();

    // `root`: the streamer's folder (settings, the game list's cache, the runtime's manifest).
    bool Init(ID3D11Device* device, ID3D11DeviceContext* context, const std::wstring& root, HomeLogFn log);

    // Draws Home into the two eyes' render targets (sRGB views of the driver's textures).
    void Draw(const HomeView& view, const HomeController controllers[2], ID3D11RenderTargetView* targets[2], uint32_t width,
              uint32_t height, HomeRequests& requests);

    // The host tells Home whether an OpenXR app sends frames (Home is not drawn then) and when
    // one went away (the game list is read again: its order may have changed).
    void SetAppRunning(bool running);

    // The process of an OpenXR app that connected: if Home put OpenComposite in for a game, the
    // originals go back only once all of the game's processes have ended.
    void SetAppProcess(uint32_t processId);

    // The factor on the driver's size per eye (`eyeWidth`) the runtime recommends to the OpenXR
    // app in `processId` (0: none connected): its game profile's resolution override (or that of
    // the game started from Home), 1 without one (the Video setting). Called once per loop.
    float RenderFactor(uint32_t processId, uint32_t eyeWidth);

    // The lens mask the runtime gives that app's game (after RenderFactor in the same loop): its
    // profile's when it overrides it, else the Rendering tab's. True when on, with the radius.
    bool LensMask(float& radius);

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};
