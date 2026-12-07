#pragma once

// ALVR Home's view of the PC's monitors (home_desktop.cpp): Windows' Desktop Duplication of one
// monitor on the host's GPU into a texture (with mip levels, for the wall), and the mouse pointer
// as a texture of its own (Windows hands it over apart from the picture).

#include <d3d11.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "home_library.h"

struct HomeMonitor {
    int number = 0;        // Windows' number (\\.\DISPLAY<number>), as in its display settings
    std::wstring device;   // \\.\DISPLAY<number>
    uint32_t width = 0, height = 0;
};

class HomeDesktop {
public:
    HomeDesktop();
    ~HomeDesktop();

    // The monitors on `device`'s GPU that are part of the desktop, by number (looked at again at
    // most every 2 s). True when the list changed.
    bool UpdateMonitors(ID3D11Device* device);
    const std::vector<HomeMonitor>& Monitors() const;

    // Shows monitor `number` from now on (0: none; everything is released).
    void Show(ID3D11Device* device, int number, HomeLogFn log);
    int Shown() const;

    // The newest picture and pointer into the textures (Home's thread, once per frame). True when
    // anything changed.
    bool Update(ID3D11DeviceContext* context);

    // The picture (nullptr until the first one), its size, and why there is none (empty: none yet).
    ID3D11ShaderResourceView* Picture() const;
    uint32_t Width() const;
    uint32_t Height() const;
    const std::wstring& Problem() const;

    // The pointer: shown, its top left corner in the picture's pixels, its picture and size.
    bool PointerVisible() const;
    int PointerX() const;
    int PointerY() const;
    ID3D11ShaderResourceView* Pointer() const;
    uint32_t PointerWidth() const;
    uint32_t PointerHeight() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};
