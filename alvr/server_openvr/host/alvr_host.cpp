// ALVR-Host: runs ALVR's SteamVR driver (driver_alvr_server.dll, unchanged) without SteamVR.
//
// The driver only talks to SteamVR through a small part of the OpenVR driver API: it registers its
// devices with IVRServerDriverHost, reports their poses, sets properties and settings, creates
// input components, and gets its frames from SteamVR's compositor through its direct mode
// component (CreateSwapTextureSet, SubmitLayer, Present, PostPresent). This program is that part
// of SteamVR: it loads the driver, gives it the interfaces it asks for, activates the devices it
// adds, calls RunFrame, and acts as the compositor.
//
// Phase 1 (2026-11-17): the frames are a test image made here (each eye its own colour, a grid
// and a bar moving across), so the headset can connect and show something without SteamVR.
// Phase 2: ALVR's OpenXR runtime (alvr-openxr-runtime, in the app's process) gets the headset's
// pose, field of view and vsync from here and sends its frames back (AlvrXrShared.h); while it
// does, they replace the test image.
//
// Started by the dashboard ("Launch ALVR-Host"); stops when the file alvr_host.stop appears next to
// session.json (the dashboard writes it), on Ctrl+C or when its console is closed. Logs to
// alvr_host.log next to session_log.txt.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <share.h>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "openvr_driver.h"

#include "AlvrXrShared.h"
#include "home.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

using Microsoft::WRL::ComPtr;

namespace {

// --- Log ---

std::mutex g_logMutex;
FILE* g_logFile = nullptr;

void Log(const char* format, ...) {
    char message[2048];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    SYSTEMTIME t;
    GetLocalTime(&t);
    std::lock_guard<std::mutex> lock(g_logMutex);
    char line[2200];
    snprintf(line, sizeof(line), "%02d:%02d:%02d.%03d %s%s", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, message,
             (message[0] && message[strlen(message) - 1] == '\n') ? "" : "\n");
    fputs(line, stdout);
    if (g_logFile != nullptr) {
        fputs(line, g_logFile);
        fflush(g_logFile);
    }
}

std::atomic<bool> g_exiting { false };

// --- The link to ALVR's OpenXR runtime (AlvrXrShared.h) ---

struct XrLink {
    HANDLE mapping = nullptr;
    AlvrXrShared* shared = nullptr;
    HANDLE vsyncEvent = nullptr; // set here after each PostPresent
    HANDLE frameEvent = nullptr; // set by the runtime after each frame
    std::mutex writeMutex;       // the driver's threads and the main loop write `host`
    double qpcFrequency = 1;
} g_xr;

double QpcSeconds() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return double(now.QuadPart) / g_xr.qpcFrequency;
}

template <typename F>
void WriteHost(F fill) {
    if (g_xr.shared == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_xr.writeMutex);
    AlvrXrHost& h = g_xr.shared->host;
    h.sequence = h.sequence + 1;
    MemoryBarrier();
    fill(h);
    MemoryBarrier();
    h.sequence = h.sequence + 1;
}

// A consistent copy of the runtime's last frame.
// The HUD key of the frame being submitted, for the driver in this process (GameHudShared.h in the
// streamer: ALVR_HOST_HUD_KEY_NAME, one uint64_t).
void SetFrameHudKey(uint64_t key) {
    static volatile uint64_t* view = [] {
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(uint64_t),
                                            L"Local\\ALVR_HostFrameHudKey");
        return mapping ? static_cast<volatile uint64_t*>(MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(uint64_t)))
                       : nullptr;
    }();
    if (view != nullptr) {
        *view = key;
    }
}

bool ReadFrame(AlvrXrFrame& out) {
    const AlvrXrFrame& f = g_xr.shared->frame;
    for (int attempt = 0; attempt < 100; attempt++) {
        const uint32_t before = f.sequence;
        if (before & 1) {
            YieldProcessor();
            continue;
        }
        MemoryBarrier();
        memcpy(&out, (const void*)&f, sizeof(out));
        MemoryBarrier();
        if (f.sequence == before) {
            return true;
        }
    }
    return false;
}

bool RuntimeConnected() {
    return g_xr.shared != nullptr && g_xr.shared->runtimeConnected != 0;
}

bool OpenXrLink(int64_t adapterLuid) {
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    g_xr.qpcFrequency = double(frequency.QuadPart);
    g_xr.mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(AlvrXrShared), ALVR_XR_MAPPING_NAME);
    if (g_xr.mapping == nullptr) {
        Log("OpenXR link: cannot make the shared memory (%lu)", GetLastError());
        return false;
    }
    auto* shared = static_cast<AlvrXrShared*>(MapViewOfFile(g_xr.mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(AlvrXrShared)));
    if (shared == nullptr) {
        Log("OpenXR link: cannot map the shared memory (%lu)", GetLastError());
        return false;
    }
    // A runtime may still hold the mapping of an earlier host: start clean, the magic last.
    memset(shared, 0, sizeof(*shared));
    g_xr.vsyncEvent = CreateEventW(nullptr, FALSE, FALSE, ALVR_XR_VSYNC_EVENT_NAME);
    g_xr.frameEvent = CreateEventW(nullptr, FALSE, FALSE, ALVR_XR_FRAME_EVENT_NAME);
    g_xr.shared = shared;
    WriteHost([&](AlvrXrHost& h) {
        h.processId = GetCurrentProcessId();
        h.adapterLuid = adapterLuid;
        h.displayRate = 90.0f;
        h.vsyncPeriod = 1.0 / 90.0;
    });
    shared->version = ALVR_XR_VERSION;
    MemoryBarrier();
    shared->magic = ALVR_XR_MAGIC;
    Log("OpenXR link ready: OpenXR apps can use ALVR's runtime while the host runs");
    return true;
}

void SignalVsync() {
    if (g_xr.shared == nullptr) {
        return;
    }
    const double now = QpcSeconds();
    WriteHost([&](AlvrXrHost& h) {
        h.vsyncTime = now;
        h.vsyncCount++;
    });
    SetEvent(g_xr.vsyncEvent);
}

// --- Devices ---

struct Device {
    std::string serial;
    vr::ETrackedDeviceClass deviceClass = vr::TrackedDeviceClass_Invalid;
    vr::ITrackedDeviceServerDriver* driver = nullptr;
    bool activated = false;
    vr::DriverPose_t pose = {};
    bool havePose = false;
    uint64_t poses = 0;
    int hand = -1; // the controller of the left (0) or right (1) hand; -1: no controller (HMD, hand tracker)
};

std::mutex g_devicesMutex;
std::vector<Device> g_devices; // index = tracked device index
std::deque<uint32_t> g_toActivate;

// --- Controllers for the OpenXR runtime (the driver's Quest 2 Touch emulation) ---

std::mutex g_controllersMutex;
AlvrXrController g_controllers[2] = {};

void PublishController(int hand) {
    // Called with g_controllersMutex held.
    const AlvrXrController state = g_controllers[hand];
    WriteHost([&](AlvrXrHost& h) { h.controllers[hand] = state; });
}

// An input the driver updates, by its SteamVR path, into the hand's controller state.
void ApplyInput(int hand, const std::string& path, float value) {
    struct Bit {
        const char* path;
        bool touch;
        uint32_t bit;
    };
    static const Bit bits[] = {
        { "/input/a/click", false, ALVR_XR_INPUT_A },           { "/input/x/click", false, ALVR_XR_INPUT_A },
        { "/input/b/click", false, ALVR_XR_INPUT_B },           { "/input/y/click", false, ALVR_XR_INPUT_B },
        { "/input/a/touch", true, ALVR_XR_INPUT_A },            { "/input/x/touch", true, ALVR_XR_INPUT_A },
        { "/input/b/touch", true, ALVR_XR_INPUT_B },            { "/input/y/touch", true, ALVR_XR_INPUT_B },
        { "/input/joystick/click", false, ALVR_XR_INPUT_THUMBSTICK }, { "/input/joystick/touch", true, ALVR_XR_INPUT_THUMBSTICK },
        { "/input/system/click", false, ALVR_XR_INPUT_MENU },   { "/input/trigger/touch", true, ALVR_XR_INPUT_TRIGGER },
        { "/input/thumbrest/touch", true, ALVR_XR_INPUT_THUMBREST },
    };
    std::lock_guard<std::mutex> lock(g_controllersMutex);
    AlvrXrController& c = g_controllers[hand];
    bool known = true;
    if (path == "/input/trigger/value") {
        c.trigger = value;
    } else if (path == "/input/grip/value") {
        c.grip = value;
    } else if (path == "/input/joystick/x") {
        c.thumbstick[0] = value;
    } else if (path == "/input/joystick/y") {
        c.thumbstick[1] = value;
    } else {
        known = false;
        for (const Bit& b : bits) {
            if (path == b.path) {
                uint32_t& set = b.touch ? c.touches : c.buttons;
                set = value != 0 ? (set | b.bit) : (set & ~b.bit);
                known = true;
                break;
            }
        }
    }
    if (known) {
        PublishController(hand);
    }
}

// Events for the driver (PollNextEvent): the app's vibration, and which app runs.
std::mutex g_eventsMutex;
std::deque<vr::VREvent_t> g_events;

// --- IVRDriverLog ---

class DriverLog : public vr::IVRDriverLog {
public:
    void Log(const char* message) override {
        ::Log("driver: %s", message);
    }
} g_driverLog;

// --- IVRSettings (kept in memory: what the driver sets it reads back) ---

class Settings : public vr::IVRSettings {
    struct Value {
        enum Type { Bool, Int32, Float, String } type;
        bool b = false;
        int32_t i = 0;
        float f = 0;
        std::string s;
    };
    std::mutex m_mutex;
    std::map<std::string, Value> m_values;

    static std::string Key(const char* section, const char* key) {
        return std::string(section ? section : "") + "/" + (key ? key : "");
    }
    template <typename F>
    void Set(const char* section, const char* key, vr::EVRSettingsError* error, F fill) {
        std::lock_guard<std::mutex> lock(m_mutex);
        fill(m_values[Key(section, key)]);
        if (error) *error = vr::VRSettingsError_None;
    }
    const Value* Get(const char* section, const char* key, vr::EVRSettingsError* error) {
        auto it = m_values.find(Key(section, key));
        if (error) *error = it == m_values.end() ? vr::VRSettingsError_UnsetSettingHasNoDefault : vr::VRSettingsError_None;
        return it == m_values.end() ? nullptr : &it->second;
    }

public:
    Settings() {
        // What SteamVR would answer: the driver reads the IPD before it sets its own.
        Value ipd;
        ipd.type = Value::Float;
        ipd.f = 0.063f;
        m_values[Key(vr::k_pch_SteamVR_Section, vr::k_pch_SteamVR_IPD_Float)] = ipd;
    }
    const char* GetSettingsErrorNameFromEnum(vr::EVRSettingsError error) override {
        return error == vr::VRSettingsError_None ? "None" : "Error";
    }
    void SetBool(const char* section, const char* key, bool value, vr::EVRSettingsError* error) override {
        Set(section, key, error, [&](Value& v) { v.type = Value::Bool; v.b = value; });
    }
    void SetInt32(const char* section, const char* key, int32_t value, vr::EVRSettingsError* error) override {
        Set(section, key, error, [&](Value& v) { v.type = Value::Int32; v.i = value; });
    }
    void SetFloat(const char* section, const char* key, float value, vr::EVRSettingsError* error) override {
        Set(section, key, error, [&](Value& v) { v.type = Value::Float; v.f = value; });
    }
    void SetString(const char* section, const char* key, const char* value, vr::EVRSettingsError* error) override {
        Set(section, key, error, [&](Value& v) { v.type = Value::String; v.s = value ? value : ""; });
    }
    bool GetBool(const char* section, const char* key, vr::EVRSettingsError* error) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        const Value* v = Get(section, key, error);
        return v ? (v->type == Value::Bool ? v->b : v->type == Value::Int32 ? v->i != 0 : false) : false;
    }
    int32_t GetInt32(const char* section, const char* key, vr::EVRSettingsError* error) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        const Value* v = Get(section, key, error);
        return v ? (v->type == Value::Int32 ? v->i : v->type == Value::Float ? int32_t(v->f) : int32_t(v->b)) : 0;
    }
    float GetFloat(const char* section, const char* key, vr::EVRSettingsError* error) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        const Value* v = Get(section, key, error);
        return v ? (v->type == Value::Float ? v->f : v->type == Value::Int32 ? float(v->i) : 0.0f) : 0.0f;
    }
    void GetString(const char* section, const char* key, char* value, uint32_t length, vr::EVRSettingsError* error) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        const Value* v = Get(section, key, error);
        if (value != nullptr && length > 0) {
            strncpy_s(value, length, v && v->type == Value::String ? v->s.c_str() : "", _TRUNCATE);
        }
    }
    void RemoveSection(const char* section, vr::EVRSettingsError* error) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        const std::string prefix = std::string(section ? section : "") + "/";
        for (auto it = m_values.begin(); it != m_values.end();) {
            it = it->first.compare(0, prefix.size(), prefix) == 0 ? m_values.erase(it) : std::next(it);
        }
        if (error) *error = vr::VRSettingsError_None;
    }
    void RemoveKeyInSection(const char* section, const char* key, vr::EVRSettingsError* error) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_values.erase(Key(section, key));
        if (error) *error = vr::VRSettingsError_None;
    }
} g_settings;

// --- IVRProperties (a store per container; container = device index + 1) ---

class Properties : public vr::IVRProperties {
    struct Value {
        vr::PropertyTypeTag_t tag = 0;
        std::vector<uint8_t> data;
        vr::ETrackedPropertyError error = vr::TrackedProp_Success;
    };
    std::mutex m_mutex;
    std::map<vr::PropertyContainerHandle_t, std::map<int, Value>> m_containers;

public:
    vr::ETrackedPropertyError ReadPropertyBatch(vr::PropertyContainerHandle_t container, vr::PropertyRead_t* batch,
                                                uint32_t count) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto& props = m_containers[container];
        for (uint32_t i = 0; i < count; i++) {
            vr::PropertyRead_t& r = batch[i];
            auto it = props.find(int(r.prop));
            if (it == props.end()) {
                r.eError = vr::TrackedProp_UnknownProperty;
                r.unTag = vr::k_unInvalidPropertyTag;
                r.unRequiredBufferSize = 0;
                continue;
            }
            if (it->second.error != vr::TrackedProp_Success) {
                r.eError = it->second.error;
                continue;
            }
            r.unTag = it->second.tag;
            r.unRequiredBufferSize = uint32_t(it->second.data.size());
            if (r.pvBuffer == nullptr || r.unBufferSize < it->second.data.size()) {
                r.eError = vr::TrackedProp_BufferTooSmall;
                continue;
            }
            memcpy(r.pvBuffer, it->second.data.data(), it->second.data.size());
            r.eError = vr::TrackedProp_Success;
        }
        return vr::TrackedProp_Success;
    }
    vr::ETrackedPropertyError WritePropertyBatch(vr::PropertyContainerHandle_t container, vr::PropertyWrite_t* batch,
                                                 uint32_t count) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto& props = m_containers[container];
        for (uint32_t i = 0; i < count; i++) {
            vr::PropertyWrite_t& w = batch[i];
            if (w.writeType == vr::PropertyWrite_Erase) {
                props.erase(int(w.prop));
            } else if (w.writeType == vr::PropertyWrite_SetError) {
                props[int(w.prop)].error = w.eSetError;
            } else {
                Value& v = props[int(w.prop)];
                v.tag = w.unTag;
                v.error = vr::TrackedProp_Success;
                v.data.assign(static_cast<const uint8_t*>(w.pvBuffer), static_cast<const uint8_t*>(w.pvBuffer) + w.unBufferSize);
            }
            w.eError = vr::TrackedProp_Success;
        }
        return vr::TrackedProp_Success;
    }
    const char* GetPropErrorNameFromEnum(vr::ETrackedPropertyError error) override {
        return error == vr::TrackedProp_Success ? "Success" : "Error";
    }
    vr::PropertyContainerHandle_t TrackedDeviceToPropertyContainer(vr::TrackedDeviceIndex_t device) override {
        return vr::PropertyContainerHandle_t(device) + 1;
    }
    std::string GetString(vr::PropertyContainerHandle_t container, int prop) {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto& props = m_containers[container];
        auto it = props.find(prop);
        return it == props.end() || it->second.data.empty() ? std::string() : std::string(reinterpret_cast<const char*>(it->second.data.data()));
    }
    int32_t GetInt32(vr::PropertyContainerHandle_t container, int prop, int32_t fallback) {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto& props = m_containers[container];
        auto it = props.find(prop);
        return it == props.end() || it->second.tag != vr::k_unInt32PropertyTag || it->second.data.size() < sizeof(int32_t)
            ? fallback
            : *reinterpret_cast<const int32_t*>(it->second.data.data());
    }
    float GetFloat(vr::PropertyContainerHandle_t container, int prop, float fallback) {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto& props = m_containers[container];
        auto it = props.find(prop);
        return it == props.end() || it->second.tag != vr::k_unFloatPropertyTag || it->second.data.size() < sizeof(float)
            ? fallback
            : *reinterpret_cast<const float*>(it->second.data.data());
    }
} g_properties;

// --- IVRDriverInput (components kept for later phases: the OpenXR runtime's controllers) ---

class DriverInput : public vr::IVRDriverInput {
    struct Component {
        vr::PropertyContainerHandle_t container = 0; // device index + 1
        std::string name;
    };
    std::mutex m_mutex;
    vr::VRInputComponentHandle_t m_next = 1;
    std::map<vr::VRInputComponentHandle_t, Component> m_components;

    vr::EVRInputError Create(vr::PropertyContainerHandle_t container, const char* name, vr::VRInputComponentHandle_t* handle) {
        std::lock_guard<std::mutex> lock(m_mutex);
        *handle = m_next++;
        m_components[*handle] = { container, name ? name : "" };
        return vr::VRInputError_None;
    }
    // A controller's input goes to its hand for the OpenXR runtime.
    void Update(vr::VRInputComponentHandle_t component, float value) {
        Component c;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_components.find(component);
            if (it == m_components.end()) {
                return;
            }
            c = it->second;
        }
        int hand = -1;
        {
            std::lock_guard<std::mutex> lock(g_devicesMutex);
            const size_t index = size_t(c.container) - 1;
            if (c.container != 0 && index < g_devices.size()) {
                hand = g_devices[index].hand;
            }
        }
        if (hand >= 0) {
            ApplyInput(hand, c.name, value);
        }
    }

public:
    vr::EVRInputError CreateBooleanComponent(vr::PropertyContainerHandle_t container, const char* name, vr::VRInputComponentHandle_t* handle) override {
        return Create(container, name, handle);
    }
    vr::EVRInputError UpdateBooleanComponent(vr::VRInputComponentHandle_t component, bool value, double) override {
        Update(component, value ? 1.0f : 0.0f);
        return vr::VRInputError_None;
    }
    vr::EVRInputError CreateScalarComponent(vr::PropertyContainerHandle_t container, const char* name, vr::VRInputComponentHandle_t* handle,
                                            vr::EVRScalarType, vr::EVRScalarUnits) override {
        return Create(container, name, handle);
    }
    vr::EVRInputError UpdateScalarComponent(vr::VRInputComponentHandle_t component, float value, double) override {
        Update(component, value);
        return vr::VRInputError_None;
    }
    vr::EVRInputError CreateHapticComponent(vr::PropertyContainerHandle_t container, const char* name, vr::VRInputComponentHandle_t* handle) override {
        return Create(container, name, handle);
    }
    vr::EVRInputError CreateSkeletonComponent(vr::PropertyContainerHandle_t container, const char* name, const char*, const char*,
                                              vr::EVRSkeletalTrackingLevel, const vr::VRBoneTransform_t*, uint32_t,
                                              vr::VRInputComponentHandle_t* handle) override {
        return Create(container, name, handle);
    }
    vr::EVRInputError UpdateSkeletonComponent(vr::VRInputComponentHandle_t, vr::EVRSkeletalMotionRange, const vr::VRBoneTransform_t*,
                                              uint32_t) override {
        return vr::VRInputError_None;
    }
    size_t Count() {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_components.size();
    }
    // The haptic component of a device (for its vibration event), 0 if it has none.
    vr::VRInputComponentHandle_t Haptic(vr::PropertyContainerHandle_t container) {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& [handle, c] : m_components) {
            if (c.container == container && c.name == "/output/haptic") {
                return handle;
            }
        }
        return 0;
    }
} g_driverInput;

// --- IVRResources, IVRDriverManager (nothing to give) ---

class Resources : public vr::IVRResources {
public:
    uint32_t LoadSharedResource(const char*, char*, uint32_t) override { return 0; }
    uint32_t GetResourceFullPath(const char*, const char*, char* buffer, uint32_t length) override {
        if (buffer && length) buffer[0] = 0;
        return 0;
    }
} g_resources;

class DriverManager : public vr::IVRDriverManager {
public:
    uint32_t GetDriverCount() const override { return 1; }
    uint32_t GetDriverName(vr::DriverId_t, char* value, uint32_t size) override {
        const char name[] = "alvr_server";
        if (value && size) strncpy_s(value, size, name, _TRUNCATE);
        return uint32_t(sizeof(name));
    }
    vr::DriverHandle_t GetDriverHandle(const char*) override { return 1; }
    bool IsEnabled(vr::DriverId_t) const override { return true; }
} g_driverManager;

// --- IVRServerDriverHost ---

class ServerDriverHost : public vr::IVRServerDriverHost {
public:
    std::atomic<uint64_t> vsyncEvents { 0 };
    std::mutex displayMutex;
    vr::HmdRect2_t projection[2] = {};
    bool haveProjection = false;

    bool TrackedDeviceAdded(const char* serial, vr::ETrackedDeviceClass deviceClass, vr::ITrackedDeviceServerDriver* driver) override {
        std::lock_guard<std::mutex> lock(g_devicesMutex);
        // The HMD is device 0 for SteamVR; the others follow in the order they come.
        uint32_t index;
        if (deviceClass == vr::TrackedDeviceClass_HMD) {
            if (g_devices.empty()) g_devices.resize(1);
            index = 0;
        } else {
            if (g_devices.empty()) g_devices.resize(1);
            index = uint32_t(g_devices.size());
            g_devices.resize(index + 1);
        }
        Device& d = g_devices[index];
        d.serial = serial ? serial : "";
        d.deviceClass = deviceClass;
        d.driver = driver;
        d.activated = false;
        g_toActivate.push_back(index);
        Log("device added: %s, class %d, index %u", d.serial.c_str(), int(deviceClass), index);
        return true;
    }
    void TrackedDevicePoseUpdated(uint32_t which, const vr::DriverPose_t& pose, uint32_t size) override {
        std::lock_guard<std::mutex> lock(g_devicesMutex);
        if (which < g_devices.size() && size >= sizeof(vr::DriverPose_t)) {
            g_devices[which].pose = pose;
            g_devices[which].havePose = pose.poseIsValid;
            g_devices[which].poses++;
        }
        if (which == 0 && pose.poseIsValid) {
            // The head as the driver reports it (already predicted by the headset) for the runtime.
            const double now = QpcSeconds();
            WriteHost([&](AlvrXrHost& h) {
                h.head.orientation[0] = float(pose.qRotation.x);
                h.head.orientation[1] = float(pose.qRotation.y);
                h.head.orientation[2] = float(pose.qRotation.z);
                h.head.orientation[3] = float(pose.qRotation.w);
                for (int k = 0; k < 3; k++) {
                    h.head.position[k] = float(pose.vecPosition[k]);
                    h.head.linearVelocity[k] = float(pose.vecVelocity[k]);
                    h.head.angularVelocity[k] = float(pose.vecAngularVelocity[k]);
                }
                h.headTime = now;
                h.havePose = 1;
            });
        }
        const int hand = which < g_devices.size() ? g_devices[which].hand : -1;
        if (hand >= 0 && size >= sizeof(vr::DriverPose_t)) {
            // The controller in tracking space: world-from-driver applied (identity for ALVR's).
            const vr::HmdQuaternion_t& w = pose.qWorldFromDriverRotation;
            const vr::HmdQuaternion_t& q = pose.qRotation;
            const bool identity = w.w == 0 && w.x == 0 && w.y == 0 && w.z == 0; // unset counts as identity
            const double ww = identity ? 1 : w.w, wx = identity ? 0 : w.x, wy = identity ? 0 : w.y, wz = identity ? 0 : w.z;
            auto rotate = [&](const double v[3], double out[3]) {
                // v' = w * v * w^-1
                const double tx = 2 * (wy * v[2] - wz * v[1]), ty = 2 * (wz * v[0] - wx * v[2]), tz = 2 * (wx * v[1] - wy * v[0]);
                out[0] = v[0] + ww * tx + (wy * tz - wz * ty);
                out[1] = v[1] + ww * ty + (wz * tx - wx * tz);
                out[2] = v[2] + ww * tz + (wx * ty - wy * tx);
            };
            double position[3], velocity[3], angular[3];
            rotate(pose.vecPosition, position);
            rotate(pose.vecVelocity, velocity);
            rotate(pose.vecAngularVelocity, angular);
            const double ow = ww * q.w - wx * q.x - wy * q.y - wz * q.z, ox = ww * q.x + wx * q.w + wy * q.z - wz * q.y,
                         oy = ww * q.y - wx * q.z + wy * q.w + wz * q.x, oz = ww * q.z + wx * q.y - wy * q.x + wz * q.w;
            std::lock_guard<std::mutex> controllersLock(g_controllersMutex);
            AlvrXrController& c = g_controllers[hand];
            const uint32_t active = pose.poseIsValid && pose.deviceIsConnected ? 1 : 0;
            if (active != c.active) {
                Log("%s controller %s", hand == 0 ? "left" : "right", active ? "tracked" : "not tracked");
            }
            c.active = active;
            c.pose.orientation[0] = float(ox);
            c.pose.orientation[1] = float(oy);
            c.pose.orientation[2] = float(oz);
            c.pose.orientation[3] = float(ow);
            for (int k = 0; k < 3; k++) {
                c.pose.position[k] = float(position[k] + pose.vecWorldFromDriverTranslation[k]);
                c.pose.linearVelocity[k] = float(velocity[k]);
                c.pose.angularVelocity[k] = float(angular[k]);
            }
            PublishController(hand);
        }
    }
    void VsyncEvent(double) override { vsyncEvents++; }
    void VendorSpecificEvent(uint32_t, vr::EVREventType, const vr::VREvent_Data_t&, double) override {}
    bool IsExiting() override { return g_exiting.load(); }
    bool PollNextEvent(vr::VREvent_t* event, uint32_t size) override {
        std::lock_guard<std::mutex> lock(g_eventsMutex);
        if (g_events.empty() || event == nullptr || size < sizeof(vr::VREvent_t)) {
            return false;
        }
        *event = g_events.front();
        g_events.pop_front();
        return true;
    }
    void GetRawTrackedDevicePoses(float, vr::TrackedDevicePose_t* poses, uint32_t count) override {
        std::lock_guard<std::mutex> lock(g_devicesMutex);
        for (uint32_t i = 0; i < count; i++) {
            poses[i] = {};
            if (i >= g_devices.size() || !g_devices[i].havePose) {
                continue;
            }
            const vr::DriverPose_t& p = g_devices[i].pose;
            const double w = p.qRotation.w, x = p.qRotation.x, y = p.qRotation.y, z = p.qRotation.z;
            auto& m = poses[i].mDeviceToAbsoluteTracking.m;
            m[0][0] = float(1 - 2 * y * y - 2 * z * z); m[0][1] = float(2 * x * y - 2 * z * w); m[0][2] = float(2 * x * z + 2 * y * w);
            m[1][0] = float(2 * x * y + 2 * z * w); m[1][1] = float(1 - 2 * x * x - 2 * z * z); m[1][2] = float(2 * y * z - 2 * x * w);
            m[2][0] = float(2 * x * z - 2 * y * w); m[2][1] = float(2 * y * z + 2 * x * w); m[2][2] = float(1 - 2 * x * x - 2 * y * y);
            for (int k = 0; k < 3; k++) m[k][3] = float(p.vecPosition[k]);
            poses[i].bPoseIsValid = true;
            poses[i].bDeviceIsConnected = p.deviceIsConnected;
            poses[i].eTrackingResult = p.result;
        }
    }
    void RequestRestart(const char* reason, const char*, const char*, const char*) override {
        Log("the driver asks for a restart: %s", reason ? reason : "");
    }
    uint32_t GetFrameTimings(vr::Compositor_FrameTiming*, uint32_t) override { return 0; }
    void SetDisplayEyeToHead(uint32_t, const vr::HmdMatrix34_t& left, const vr::HmdMatrix34_t& right) override {
        WriteHost([&](AlvrXrHost& h) {
            for (int k = 0; k < 3; k++) {
                h.eyePosition[0][k] = left.m[k][3];
                h.eyePosition[1][k] = right.m[k][3];
            }
        });
    }
    void SetDisplayProjectionRaw(uint32_t, const vr::HmdRect2_t& left, const vr::HmdRect2_t& right) override {
        {
            std::lock_guard<std::mutex> lock(displayMutex);
            projection[0] = left;
            projection[1] = right;
            haveProjection = true;
        }
        // OpenVR's top and bottom are y-down: "bottom" holds tan(up) and "top" -tan(down), as
        // the driver's fov_to_projection writes them.
        WriteHost([&](AlvrXrHost& h) {
            const vr::HmdRect2_t* eyes[2] = { &left, &right };
            for (int eye = 0; eye < 2; eye++) {
                h.fov[eye][0] = -eyes[eye]->vTopLeft.v[0];
                h.fov[eye][1] = eyes[eye]->vBottomRight.v[0];
                h.fov[eye][2] = eyes[eye]->vBottomRight.v[1];
                h.fov[eye][3] = -eyes[eye]->vTopLeft.v[1];
            }
        });
        // The driver repeats it often: logged when it changes.
        static vr::HmdRect2_t logged[2] = {};
        if (memcmp(&logged[0], &left, sizeof(left)) != 0 || memcmp(&logged[1], &right, sizeof(right)) != 0) {
            logged[0] = left;
            logged[1] = right;
            Log("field of view (tangents l/r/u/d): left eye %.3f %.3f %.3f %.3f, right eye %.3f %.3f %.3f %.3f", -left.vTopLeft.v[0],
                left.vBottomRight.v[0], left.vBottomRight.v[1], -left.vTopLeft.v[1], -right.vTopLeft.v[0], right.vBottomRight.v[0],
                right.vBottomRight.v[1], -right.vTopLeft.v[1]);
        }
    }
    void SetRecommendedRenderTargetSize(uint32_t, uint32_t width, uint32_t height) override {
        Log("recommended render size now %ux%u", width, height);
    }
} g_host;

// --- IVRDriverContext ---

class DriverContext : public vr::IVRDriverContext {
public:
    void* GetGenericInterface(const char* version, vr::EVRInitError* error) override {
        if (error) *error = vr::VRInitError_None;
        const std::string v = version ? version : "";
        if (v == vr::IVRServerDriverHost_Version) return static_cast<vr::IVRServerDriverHost*>(&g_host);
        if (v == vr::IVRSettings_Version) return static_cast<vr::IVRSettings*>(&g_settings);
        if (v == vr::IVRProperties_Version) return static_cast<vr::IVRProperties*>(&g_properties);
        if (v == vr::IVRDriverLog_Version) return static_cast<vr::IVRDriverLog*>(&g_driverLog);
        if (v == vr::IVRDriverInput_Version) return static_cast<vr::IVRDriverInput*>(&g_driverInput);
        if (v == vr::IVRResources_Version) return static_cast<vr::IVRResources*>(&g_resources);
        if (v == vr::IVRDriverManager_Version) return static_cast<vr::IVRDriverManager*>(&g_driverManager);
        Log("the driver asked for %s: not given", v.c_str());
        if (error) *error = vr::VRInitError_Init_InterfaceNotFound;
        return nullptr;
    }
    vr::DriverHandle_t GetDriverHandle() override { return 1; }
} g_context;

// --- The compositor: the OpenXR runtime's frames, or a test image while none come ---

// Draws a rectangle of a source texture over a whole render target. When the sizes match, every
// target pixel samples a source texel centre, so the picture goes through unchanged. The app's alpha
// goes along: it may hold where the game's HUD is (the driver's HudMask); nothing is blended with it.
const char kBlitShader[] = R"(
cbuffer Rect : register(b0) { float2 offset; float2 scale; };
Texture2DArray source : register(t0);
SamplerState linearClamp : register(s0);
struct V { float4 position : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID) {
    V o;
    float2 q = float2((id << 1) & 2, id & 2);
    o.position = float4(q * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = offset + q * scale;
    return o;
}
float4 ps(V i) : SV_Target { return source.Sample(linearClamp, float3(i.uv, 0)); }
)";

// The app's quad and cylinder layers (menus, loading screens), drawn per eye with the pose and
// field of view the eye was rendered with. A strip of segments: 1 for a quad, 64 for a cylinder.
const char kLayerShader[] = R"(
cbuffer Layer : register(b0) {
    float4 view0, view1, view2; // rows: the eye's axes in the world
    float4 eyePos;
    float4 tangents;            // left, right, up, down
    float4 axis0, axis1, axis2; // the layer's axes in the world; axis0.w: quad width or cylinder radius
    float4 center;              // xyz; w: quad height or cylinder height
    float4 uvRect;              // x, y, width, height in texture coordinates
    float4 params;              // x: 0 quad, 1 cylinder; y: segments; z: central angle; w: 1 opaque
};
Texture2DArray source : register(t0);
SamplerState linearClamp : register(s0);
struct V { float4 position : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID) {
    float u = float(id >> 1) / params.y, v = float(id & 1);
    float3 local;
    if (params.x < 0.5) {
        local = float3((u - 0.5) * axis0.w, (0.5 - v) * center.w, 0);
    } else {
        float a = (u - 0.5) * params.z;
        local = float3(sin(a) * axis0.w, (0.5 - v) * center.w, -cos(a) * axis0.w);
    }
    float3 world = center.xyz + axis0.xyz * local.x + axis1.xyz * local.y + axis2.xyz * local.z;
    float3 d = world - eyePos.xyz;
    float3 e = float3(dot(view0.xyz, d), dot(view1.xyz, d), dot(view2.xyz, d));
    float l = tangents.x, r = tangents.y, up = tangents.z, dn = tangents.w;
    V o;
    o.position = float4((2 * e.x + (r - l) * e.z) / (l + r), (2 * e.y + (up - dn) * e.z) / (up + dn), -e.z * 0.5, -e.z);
    o.uv = uvRect.xy + float2(u, v) * uvRect.zw;
    return o;
}
float4 ps(V i) : SV_Target {
    float4 c = source.Sample(linearClamp, float3(i.uv, 0));
    return params.w > 0.5 ? float4(c.rgb, 1) : c;
}
)";

struct Compositor {
    vr::IVRDisplayComponent* display = nullptr;
    vr::IVRDriverDirectModeComponent* direct = nullptr;
    bool ready = false, failed = false;
    uint32_t width = 0, height = 0;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext1> context;
    vr::SharedTextureHandle_t handles[2][3] = {};
    ComPtr<ID3D11Texture2D> textures[2][3];
    ComPtr<ID3D11RenderTargetView> views[2][3];
    ComPtr<ID3D11Texture2D> sync;
    ComPtr<IDXGIKeyedMutex> syncMutex;
    vr::SharedTextureHandle_t syncHandle = 0;
    uint32_t index = 0;
    uint64_t frames = 0;
    std::chrono::steady_clock::time_point start;

    // The runtime's frames.
    ComPtr<ID3D11Device5> device5;
    ComPtr<ID3D11DeviceContext4> context4;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11Buffer> rect;
    ComPtr<ID3D11VertexShader> layerVs;
    ComPtr<ID3D11PixelShader> layerPs;
    ComPtr<ID3D11Buffer> layerConstants;
    ComPtr<ID3D11BlendState> premultiplied;
    ComPtr<ID3D11RasterizerState> noCull;
    struct Source {
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11ShaderResourceView> view;
    };
    std::map<uint64_t, Source> sources; // by the runtime's shared handle
    uint32_t sourceProcess = 0;         // the runtime process the handles are from
    uint64_t fenceHandle = 0;           // the runtime's fence, its handle duplicated into this process
    ComPtr<ID3D11Fence> fence;
    AlvrXrFrame frame = {};
    bool haveFrame = false;
    uint32_t frameSequence = 0;
    uint64_t runtimeFrames = 0, runtimeFramesShown = 0;
    uint32_t framesWithoutNew = 0; // composed frames in a row without a new one from the runtime
    uint64_t framesSkipped = 0;    // periods without a new frame, nothing handed to the driver
    bool loggedFov = false;
};
Compositor g_compositor;

// ALVR Home (home.h): shown while no OpenXR app sends frames; ALVR_HOST_TEST_IMAGE=1 shows the
// test image instead.
std::wstring g_root; // the streamer's folder
Home g_home;
bool g_homeReady = false;

// A vibration of a hand's controller, as the driver takes it: VREvent_Input_HapticVibration for
// the controller's container, handed over through PollNextEvent.
void QueueHapticPulse(int hand, float seconds, float frequency, float amplitude) {
    uint32_t index = vr::k_unTrackedDeviceIndexInvalid;
    {
        std::lock_guard<std::mutex> lock(g_devicesMutex);
        for (uint32_t i = 0; i < g_devices.size(); i++) {
            if (g_devices[i].hand == hand) {
                index = i;
                break;
            }
        }
    }
    if (index == vr::k_unTrackedDeviceIndexInvalid) {
        return;
    }
    vr::VREvent_t event = {};
    event.eventType = vr::VREvent_Input_HapticVibration;
    event.trackedDeviceIndex = index;
    event.data.hapticVibration.containerHandle = g_properties.TrackedDeviceToPropertyContainer(index);
    event.data.hapticVibration.componentHandle = g_driverInput.Haptic(event.data.hapticVibration.containerHandle);
    event.data.hapticVibration.fDurationSeconds = seconds;
    event.data.hapticVibration.fFrequency = frequency;
    event.data.hapticVibration.fAmplitude = std::min(1.0f, amplitude);
    std::lock_guard<std::mutex> lock(g_eventsMutex);
    g_events.push_back(event);
}

void ForgetRuntime(Compositor& c) {
    c.sources.clear();
    c.fence.Reset();
    if (c.fenceHandle != 0) {
        CloseHandle(reinterpret_cast<HANDLE>(c.fenceHandle));
        c.fenceHandle = 0;
    }
    c.haveFrame = false;
    c.sourceProcess = 0;
    c.loggedFov = false;
}

bool MakeBlit(Compositor& c) {
    if (FAILED(c.device.As(&c.device5)) || FAILED(c.context.As(&c.context4))) {
        Log("compositor: no D3D11.4 (fences): the runtime's frames cannot be waited for");
        return false;
    }
    ComPtr<ID3DBlob> vsCode, psCode, errors;
    if (FAILED(D3DCompile(kBlitShader, sizeof(kBlitShader) - 1, "blit", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsCode, &errors))
        || FAILED(D3DCompile(kBlitShader, sizeof(kBlitShader) - 1, "blit", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psCode, &errors))) {
        Log("compositor: blit shader: %s", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "no compiler");
        return false;
    }
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = 16;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(c.device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &c.vs))
        || FAILED(c.device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &c.ps))
        || FAILED(c.device->CreateSamplerState(&sd, &c.sampler)) || FAILED(c.device->CreateBuffer(&bd, nullptr, &c.rect))) {
        Log("compositor: cannot make the blit");
        return false;
    }
    // The layers' pipeline.
    ComPtr<ID3DBlob> layerVsCode, layerPsCode;
    if (FAILED(D3DCompile(kLayerShader, sizeof(kLayerShader) - 1, "layer", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &layerVsCode, &errors))
        || FAILED(D3DCompile(kLayerShader, sizeof(kLayerShader) - 1, "layer", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &layerPsCode, &errors))) {
        Log("compositor: layer shader: %s", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "no compiler");
        return false;
    }
    D3D11_BUFFER_DESC lb = {};
    lb.ByteWidth = 13 * 16;
    lb.Usage = D3D11_USAGE_DEFAULT;
    lb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_BLEND_DESC blend = {};
    blend.RenderTarget[0].BlendEnable = TRUE;
    blend.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE; // VDXR premultiplies the layers
    blend.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    blend.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    blend.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    blend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    blend.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    if (FAILED(c.device->CreateVertexShader(layerVsCode->GetBufferPointer(), layerVsCode->GetBufferSize(), nullptr, &c.layerVs))
        || FAILED(c.device->CreatePixelShader(layerPsCode->GetBufferPointer(), layerPsCode->GetBufferSize(), nullptr, &c.layerPs))
        || FAILED(c.device->CreateBuffer(&lb, nullptr, &c.layerConstants)) || FAILED(c.device->CreateBlendState(&blend, &c.premultiplied))
        || FAILED(c.device->CreateRasterizerState(&rd, &c.noCull))) {
        Log("compositor: cannot make the layers' pipeline");
        return false;
    }
    return true;
}

bool MakeCompositor(Compositor& c) {
    c.display->GetRecommendedRenderTargetSize(&c.width, &c.height);
    if (c.width == 0 || c.height == 0) {
        Log("compositor: no render size from the driver yet");
        return false;
    }
    // The driver's textures are made on DXGI adapter 0 (its default); the same adapter opens them.
    ComPtr<IDXGIFactory1> factory;
    ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumAdapters1(0, &adapter))) {
        Log("compositor: no DXGI adapter");
        return false;
    }
    DXGI_ADAPTER_DESC1 desc = {};
    adapter->GetDesc1(&desc);
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2, D3D11_SDK_VERSION,
                                 &device, nullptr, &context))
        || FAILED(device.As(&c.device)) || FAILED(context.As(&c.context))) {
        Log("compositor: cannot make a D3D11 device");
        return false;
    }
    char adapterName[128];
    WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, adapterName, sizeof(adapterName), nullptr, nullptr);
    for (int eye = 0; eye < 2; eye++) {
        vr::IVRDriverDirectModeComponent::SwapTextureSetDesc_t set = { c.width, c.height, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 1 };
        vr::IVRDriverDirectModeComponent::SwapTextureSet_t out = {};
        c.direct->CreateSwapTextureSet(GetCurrentProcessId(), &set, &out);
        for (int i = 0; i < 3; i++) {
            c.handles[eye][i] = out.rSharedTextureHandles[i];
            if (c.handles[eye][i] == 0
                || FAILED(c.device->OpenSharedResource(reinterpret_cast<HANDLE>(c.handles[eye][i]), IID_PPV_ARGS(&c.textures[eye][i])))) {
                Log("compositor: cannot open the driver's swap texture %d of eye %d", i, eye);
                return false;
            }
            D3D11_RENDER_TARGET_VIEW_DESC rtv = {};
            rtv.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            rtv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            if (FAILED(c.device->CreateRenderTargetView(c.textures[eye][i].Get(), &rtv, &c.views[eye][i]))) {
                Log("compositor: cannot make a render target of the swap texture");
                return false;
            }
        }
    }
    // The sync texture: the driver acquires its keyed mutex (key 0) in Present, after this side
    // released it once the frame is drawn.
    D3D11_TEXTURE2D_DESC sd = {};
    sd.Width = sd.Height = 16;
    sd.MipLevels = sd.ArraySize = 1;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    sd.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    ComPtr<IDXGIResource> resource;
    HANDLE shared = nullptr;
    if (FAILED(c.device->CreateTexture2D(&sd, nullptr, &c.sync)) || FAILED(c.sync.As(&c.syncMutex)) || FAILED(c.sync.As(&resource))
        || FAILED(resource->GetSharedHandle(&shared))) {
        Log("compositor: cannot make the sync texture");
        return false;
    }
    c.syncHandle = vr::SharedTextureHandle_t(shared);
    const bool blit = MakeBlit(c);
    c.start = std::chrono::steady_clock::now();
    WriteHost([&](AlvrXrHost& h) {
        h.eyeWidth = c.width;
        h.eyeHeight = c.height;
    });
    char testImage[8] = {};
    if (!(GetEnvironmentVariableA("ALVR_HOST_TEST_IMAGE", testImage, sizeof(testImage)) > 0 && testImage[0] == '1')) {
        g_homeReady = g_home.Init(c.device.Get(), c.context.Get(), g_root, Log);
    }
    Log("compositor ready: %ux%u per eye on %s, %s", c.width, c.height, adapterName,
        blit ? (g_homeReady ? "OpenXR frames when a runtime sends them, else ALVR Home" : "OpenXR frames when a runtime sends them, else the test image")
             : "test image only");
    return true;
}

// A texture of the runtime (an eye's or a layer's), opened once per shared handle.
Compositor::Source* OpenSource(Compositor& c, uint64_t texture, uint32_t viewFormat) {
    auto it = c.sources.find(texture);
    if (it != c.sources.end()) {
        return it->second.view ? &it->second : nullptr;
    }
    Compositor::Source& s = c.sources[texture]; // a failure is remembered as an empty entry
    if (FAILED(c.device->OpenSharedResource(reinterpret_cast<HANDLE>(texture), IID_PPV_ARGS(&s.texture)))) {
        Log("compositor: cannot open the runtime's texture %llx", (unsigned long long)texture);
        return nullptr;
    }
    D3D11_TEXTURE2D_DESC td = {};
    s.texture->GetDesc(&td);
    if (td.SampleDesc.Count > 1) {
        Log("compositor: the runtime's texture is multisampled (%u): not shown yet", td.SampleDesc.Count);
        s.texture.Reset();
        return nullptr;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC vd = {};
    vd.Format = DXGI_FORMAT(viewFormat);
    // Slice 0 as an array of one, also for plain 2D textures: one shader for both.
    vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    vd.Texture2DArray.MipLevels = 1;
    vd.Texture2DArray.ArraySize = 1;
    if (FAILED(c.device->CreateShaderResourceView(s.texture.Get(), &vd, &s.view))) {
        Log("compositor: cannot read the runtime's texture (format %u, texture format %u)", viewFormat, unsigned(td.Format));
        s.texture.Reset();
        return nullptr;
    }
    Log("compositor: runtime texture %ux%u, format %u, array %u", td.Width, td.Height, viewFormat, td.ArraySize);
    return &s;
}

// Takes the runtime's newest frame, if one came (true then). Waits up to `waitSeconds` for it first.
bool TakeRuntimeFrame(Compositor& c, double waitSeconds) {
    if (!RuntimeConnected()) {
        if (c.sourceProcess != 0 || c.haveFrame) {
            ForgetRuntime(c);
        }
        return false;
    }
    // An app that sent nothing for a few frames (loading, paused, hanging) is not waited for
    // until it sends again: the driver keeps its pace with the last frame meanwhile.
    if (c.framesWithoutNew >= 3) {
        waitSeconds = 0;
    }
    const double deadline = QpcSeconds() + waitSeconds;
    for (;;) {
        if (g_xr.shared->frame.sequence != c.frameSequence) {
            break;
        }
        const double left = deadline - QpcSeconds();
        if (left <= 0) {
            c.framesWithoutNew++;
            return false;
        }
        WaitForSingleObject(g_xr.frameEvent, DWORD(left * 1000.0) + 1);
    }
    c.framesWithoutNew = 0;
    AlvrXrFrame f;
    if (!ReadFrame(f)) {
        return false;
    }
    c.frameSequence = f.sequence;
    if (f.processId != c.sourceProcess) {
        ForgetRuntime(c);
        c.sourceProcess = f.processId;
        Log("compositor: frames from the OpenXR runtime in process %u", f.processId);
    }
    if (f.fence != c.fenceHandle) {
        // A new fence (a new session of the runtime): the old handle was this process's to close.
        c.fence.Reset();
        if (c.fenceHandle != 0) {
            CloseHandle(reinterpret_cast<HANDLE>(c.fenceHandle));
        }
        c.fenceHandle = f.fence;
        if (f.fence != 0 && c.device5
            && FAILED(c.device5->OpenSharedFence(reinterpret_cast<HANDLE>(f.fence), IID_PPV_ARGS(&c.fence)))) {
            Log("compositor: cannot open the runtime's fence");
        }
    }
    if (!(f.hasProjection && f.eyes[0].texture != 0) && f.layerCount == 0) {
        return false;
    }
    if (f.layerCount != c.frame.layerCount || f.hasProjection != c.frame.hasProjection) {
        Log("compositor: the app sends %s with %u layer(s) over it", f.hasProjection ? "its scene" : "no scene", f.layerCount);
    }
    c.frame = f;
    c.haveFrame = true;
    c.runtimeFrames++;
    if (!c.loggedFov) {
        c.loggedFov = true;
        Log("compositor: the app renders %dx%d per eye, fov left eye %.3f %.3f %.3f %.3f", f.eyes[0].width, f.eyes[0].height,
            f.eyes[0].fov[0], f.eyes[0].fov[1], f.eyes[0].fov[2], f.eyes[0].fov[3]);
    }
    return true;
}

// The app's quad and cylinder layers over the scene, per eye with the pose and field of view the
// eye was rendered with (head-locked ones relative to the head between the eyes).
void DrawLayers(Compositor& c) {
    if (c.frame.layerCount == 0 || !c.layerVs) {
        return;
    }
    struct Q {
        double x, y, z, w;
    };
    auto rotate = [](const Q& q, const double v[3], double out[3]) {
        const double tx = 2 * (q.y * v[2] - q.z * v[1]), ty = 2 * (q.z * v[0] - q.x * v[2]), tz = 2 * (q.x * v[1] - q.y * v[0]);
        out[0] = v[0] + q.w * tx + (q.y * tz - q.z * ty);
        out[1] = v[1] + q.w * ty + (q.z * tx - q.x * tz);
        out[2] = v[2] + q.w * tz + (q.x * ty - q.y * tx);
    };
    auto mul = [](const Q& a, const Q& b) {
        return Q { a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
                   a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z };
    };
    auto toQ = [](const float o[4]) { return Q { o[0], o[1], o[2], o[3] }; };
    const AlvrXrPose& left = c.frame.eyes[0].pose;
    const AlvrXrPose& right = c.frame.eyes[1].pose;
    const Q head = toQ(left.orientation);
    const double headPos[3] = { 0.5 * (left.position[0] + right.position[0]), 0.5 * (left.position[1] + right.position[1]),
                                0.5 * (left.position[2] + right.position[2]) };

    c.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    c.context->IASetInputLayout(nullptr);
    c.context->VSSetShader(c.layerVs.Get(), nullptr, 0);
    c.context->PSSetShader(c.layerPs.Get(), nullptr, 0);
    c.context->VSSetConstantBuffers(0, 1, c.layerConstants.GetAddressOf());
    c.context->PSSetConstantBuffers(0, 1, c.layerConstants.GetAddressOf());
    c.context->PSSetSamplers(0, 1, c.sampler.GetAddressOf());
    c.context->RSSetState(c.noCull.Get());
    for (uint32_t i = 0; i < c.frame.layerCount && i < ALVR_XR_MAX_LAYERS; i++) {
        const AlvrXrLayer& layer = c.frame.layers[i];
        Compositor::Source* source = OpenSource(c, layer.texture, layer.viewFormat);
        if (source == nullptr || layer.textureWidth == 0 || layer.textureHeight == 0) {
            continue;
        }
        // The layer's pose in the world.
        Q orientation = toQ(layer.pose.orientation);
        double center[3] = { layer.pose.position[0], layer.pose.position[1], layer.pose.position[2] };
        if (layer.flags & ALVR_XR_LAYER_HEAD_LOCKED) {
            double rotated[3];
            rotate(head, center, rotated);
            for (int k = 0; k < 3; k++) center[k] = headPos[k] + rotated[k];
            orientation = mul(head, orientation);
        }
        const double ux[3] = { 1, 0, 0 }, uy[3] = { 0, 1, 0 }, uz[3] = { 0, 0, 1 };
        double ax[3], ay[3], az[3];
        rotate(orientation, ux, ax);
        rotate(orientation, uy, ay);
        rotate(orientation, uz, az);
        const bool cylinder = layer.type == ALVR_XR_LAYER_CYLINDER;
        const float radiusOrWidth = layer.size[0];
        const float height = cylinder ? (layer.aspectRatio > 0 ? layer.size[0] * layer.size[1] / layer.aspectRatio : 1.0f) : layer.size[1];
        struct alignas(16) Constants {
            float view0[4], view1[4], view2[4], eyePos[4], tangents[4];
            float axis0[4], axis1[4], axis2[4], center[4], uvRect[4], params[4];
            float pad[2][4];
        } k = {};
        for (int a = 0; a < 3; a++) {
            k.axis0[a] = float(ax[a]);
            k.axis1[a] = float(ay[a]);
            k.axis2[a] = float(az[a]);
            k.center[a] = float(center[a]);
        }
        k.axis0[3] = radiusOrWidth;
        k.center[3] = height;
        k.uvRect[0] = float(layer.x) / layer.textureWidth;
        k.uvRect[1] = float(layer.y) / layer.textureHeight;
        k.uvRect[2] = float(layer.width ? layer.width : int32_t(layer.textureWidth)) / layer.textureWidth;
        k.uvRect[3] = float(layer.height ? layer.height : int32_t(layer.textureHeight)) / layer.textureHeight;
        const uint32_t segments = cylinder ? 64 : 1;
        k.params[0] = cylinder ? 1.0f : 0.0f;
        k.params[1] = float(segments);
        k.params[2] = layer.size[1];
        k.params[3] = (layer.flags & ALVR_XR_LAYER_OPAQUE) ? 1.0f : 0.0f;
        c.context->OMSetBlendState((layer.flags & ALVR_XR_LAYER_OPAQUE) ? nullptr : c.premultiplied.Get(), nullptr, 0xffffffff);
        c.context->PSSetShaderResources(0, 1, source->view.GetAddressOf());
        for (int eye = 0; eye < 2; eye++) {
            if ((eye == 0 && (layer.flags & ALVR_XR_LAYER_RIGHT_ONLY)) || (eye == 1 && (layer.flags & ALVR_XR_LAYER_LEFT_ONLY))) {
                continue;
            }
            const AlvrXrEye& e = c.frame.eyes[eye];
            const Q eyeQ = toQ(e.pose.orientation);
            double ex[3], ey[3], ez[3];
            rotate(eyeQ, ux, ex);
            rotate(eyeQ, uy, ey);
            rotate(eyeQ, uz, ez);
            for (int a = 0; a < 3; a++) {
                k.view0[a] = float(ex[a]);
                k.view1[a] = float(ey[a]);
                k.view2[a] = float(ez[a]);
                k.eyePos[a] = e.pose.position[a];
            }
            for (int t = 0; t < 4; t++) {
                k.tangents[t] = e.fov[t] > 0 ? e.fov[t] : 1.0f;
            }
            c.context->UpdateSubresource(c.layerConstants.Get(), 0, nullptr, &k, 0, 0);
            ID3D11RenderTargetView* target = c.views[eye][c.index].Get();
            c.context->OMSetRenderTargets(1, &target, nullptr);
            c.context->Draw(2 * (segments + 1), 0);
        }
    }
}

// The runtime's frame into the eyes' next swap textures; false when it cannot be shown.
bool DrawRuntimeFrame(Compositor& c) {
    if (!c.haveFrame || !c.vs) {
        return false;
    }
    const bool scene = c.frame.hasProjection && c.frame.eyes[0].texture != 0;
    Compositor::Source* sources[2] = {};
    for (int eye = 0; eye < 2 && scene; eye++) {
        const AlvrXrEye& e = c.frame.eyes[eye].texture != 0 ? c.frame.eyes[eye] : c.frame.eyes[0];
        sources[eye] = OpenSource(c, e.texture, e.viewFormat);
        if (sources[eye] == nullptr) {
            return false;
        }
    }
    if (c.fence) {
        // The GPU waits until the app's rendering of the frame is done.
        c.context4->Wait(c.fence.Get(), c.frame.fenceValue);
    }
    c.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c.context->IASetInputLayout(nullptr);
    c.context->VSSetShader(c.vs.Get(), nullptr, 0);
    c.context->PSSetShader(c.ps.Get(), nullptr, 0);
    c.context->PSSetSamplers(0, 1, c.sampler.GetAddressOf());
    c.context->VSSetConstantBuffers(0, 1, c.rect.GetAddressOf());
    c.context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    c.context->RSSetState(nullptr);
    const D3D11_VIEWPORT viewport = { 0, 0, float(c.width), float(c.height), 0, 1 };
    c.context->RSSetViewports(1, &viewport);
    for (int eye = 0; eye < 2; eye++) {
        if (!scene) {
            // Only layers (a loading screen): on black.
            const float black[4] = { 0, 0, 0, 1 };
            c.context->ClearRenderTargetView(c.views[eye][c.index].Get(), black);
            continue;
        }
        const AlvrXrEye& e = c.frame.eyes[eye].texture != 0 ? c.frame.eyes[eye] : c.frame.eyes[0];
        const float w = float(e.textureWidth ? e.textureWidth : 1), h = float(e.textureHeight ? e.textureHeight : 1);
        const float rect[4] = { e.x / w, e.y / h, (e.width ? e.width : e.textureWidth) / w, (e.height ? e.height : e.textureHeight) / h };
        c.context->UpdateSubresource(c.rect.Get(), 0, nullptr, rect, 0, 0);
        ID3D11RenderTargetView* target = c.views[eye][c.index].Get();
        c.context->OMSetRenderTargets(1, &target, nullptr);
        c.context->PSSetShaderResources(0, 1, sources[eye]->view.GetAddressOf());
        c.context->Draw(3, 0);
    }
    DrawLayers(c);
    ID3D11ShaderResourceView* none = nullptr;
    c.context->PSSetShaderResources(0, 1, &none);
    c.context->OMSetRenderTargets(0, nullptr, nullptr);
    c.context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    c.context->RSSetState(nullptr);
    return true;
}

void DrawTestImage(Compositor& c) {
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - c.start).count();
    const float pulse = 0.5f + 0.5f * float(std::sin(t * 2.0));
    for (int eye = 0; eye < 2; eye++) {
        ID3D11RenderTargetView* view = c.views[eye][c.index].Get();
        const float background[4] = { eye == 0 ? 0.05f + 0.25f * pulse : 0.05f, 0.08f, eye == 1 ? 0.05f + 0.25f * pulse : 0.05f, 1.0f };
        c.context->ClearView(view, background, nullptr, 0);
        // A grid every 16th of the eye, and a bar sweeping across once every two seconds.
        const float line[4] = { 0.8f, 0.8f, 0.8f, 1.0f };
        std::vector<D3D11_RECT> rects;
        for (uint32_t k = 1; k < 16; k++) {
            const LONG x = LONG(c.width * k / 16), y = LONG(c.height * k / 16);
            rects.push_back({ x - 2, 0, x + 2, LONG(c.height) });
            rects.push_back({ 0, y - 2, LONG(c.width), y + 2 });
        }
        c.context->ClearView(view, line, rects.data(), UINT(rects.size()));
        const float bar[4] = { 1.0f, 0.85f, 0.1f, 1.0f };
        const LONG x = LONG(std::fmod(t * 0.5, 1.0) * c.width);
        const D3D11_RECT barRect = { x, LONG(c.height / 3), x + LONG(c.width / 40) + 1, LONG(c.height * 2 / 3) };
        c.context->ClearView(view, bar, &barRect, 1);
    }
}

vr::HmdMatrix34_t PoseMatrix(double x, double y, double z, double w, const double position[3]) {
    vr::HmdMatrix34_t m = {};
    m.m[0][0] = float(1 - 2 * y * y - 2 * z * z); m.m[0][1] = float(2 * x * y - 2 * z * w); m.m[0][2] = float(2 * x * z + 2 * y * w);
    m.m[1][0] = float(2 * x * y + 2 * z * w); m.m[1][1] = float(1 - 2 * x * x - 2 * z * z); m.m[1][2] = float(2 * y * z - 2 * x * w);
    m.m[2][0] = float(2 * x * z - 2 * y * w); m.m[2][1] = float(2 * y * z + 2 * x * w); m.m[2][2] = float(1 - 2 * x * x - 2 * y * y);
    for (int k = 0; k < 3; k++) m.m[k][3] = float(position[k]);
    return m;
}

// ALVR Home into the eyes' next swap textures, from the head pose the frame is submitted with.
void DrawHome(Compositor& c, const vr::DriverPose_t& pose) {
    HomeView view;
    view.head.orientation[0] = float(pose.qRotation.x);
    view.head.orientation[1] = float(pose.qRotation.y);
    view.head.orientation[2] = float(pose.qRotation.z);
    view.head.orientation[3] = float(pose.qRotation.w);
    for (int k = 0; k < 3; k++) view.head.position[k] = float(pose.vecPosition[k]);
    if (g_xr.shared) {
        const AlvrXrHost& h = g_xr.shared->host;
        memcpy(view.eyePosition, h.eyePosition, sizeof(view.eyePosition));
        memcpy(view.fov, h.fov, sizeof(view.fov));
    }
    HomeController controllers[2];
    {
        std::lock_guard<std::mutex> lock(g_controllersMutex);
        for (int hand = 0; hand < 2; hand++) {
            const AlvrXrController& s = g_controllers[hand];
            HomeController& d = controllers[hand];
            d.active = s.active != 0;
            memcpy(d.raw.orientation, s.pose.orientation, sizeof(d.raw.orientation));
            memcpy(d.raw.position, s.pose.position, sizeof(d.raw.position));
            d.trigger = s.trigger;
            d.grip = s.grip;
            d.thumbstick[0] = s.thumbstick[0];
            d.thumbstick[1] = s.thumbstick[1];
            d.thumbstickClick = (s.buttons & ALVR_XR_INPUT_THUMBSTICK) != 0;
        }
    }
    ID3D11RenderTargetView* targets[2] = { c.views[0][c.index].Get(), c.views[1][c.index].Get() };
    HomeRequests requests;
    g_home.Draw(view, controllers, targets, c.width, c.height, requests);
    for (int hand = 0; hand < 2; hand++) {
        if (requests.pulse[hand]) {
            QueueHapticPulse(hand, 0.02f, 160.0f, 0.25f);
        }
    }
    if (requests.exit && !g_exiting.load()) {
        Log("\"Beenden\" in ALVR Home");
        g_exiting = true; // the main loop ends, as with the dashboard's stop file
    }
}

// One frame: the runtime's newest frame (or the test image) into the eyes' next swap textures,
// submitted with the pose it was rendered with; then the vsync for the runtime.
bool CompositeFrame(Compositor& c) {
    vr::DriverPose_t pose;
    {
        std::lock_guard<std::mutex> lock(g_devicesMutex);
        // ALVR_HOST_FAKE_POSE=1: compose without a headset too (an identity pose), to check the
        // compositor's output with the snapshot.
        static const bool fakePose = [] {
            char value[8] = {};
            return GetEnvironmentVariableA("ALVR_HOST_FAKE_POSE", value, sizeof(value)) > 0 && value[0] == '1';
        }();
        if (!g_devices.empty() && g_devices[0].havePose) {
            pose = g_devices[0].pose;
        } else if (fakePose) {
            pose = {};
            pose.qRotation.w = 1;
            pose.vecPosition[1] = 1.6; // standing eye height
            pose.poseIsValid = true;
        } else {
            return false;
        }
    }
    // The runtime renders after the last vsync; its frame is waited for up to most of a period.
    double period = 1.0 / 90.0;
    if (g_xr.shared) {
        period = g_xr.shared->host.vsyncPeriod > 0 ? g_xr.shared->host.vsyncPeriod : period;
    }
    const bool newFrame = TakeRuntimeFrame(c, c.frames > 0 ? period * 0.8 : 0.0);

    // No new frame from the app this period: nothing for the driver (the headset keeps showing
    // the last one, reprojected to its head pose), only the pace. A repeat would carry an old
    // pose (a long "game render" in ALVR's statistics) and cost a whole encode and its bitrate.
    // ALVR_HOST_REPEAT_FRAMES=1: repeat the last frame instead, as before.
    static const bool repeatFrames = [] {
        char value[8] = {};
        return GetEnvironmentVariableA("ALVR_HOST_REPEAT_FRAMES", value, sizeof(value)) > 0 && value[0] == '1';
    }();
    if (c.haveFrame && !newFrame && !repeatFrames) {
        c.direct->PostPresent();
        SignalVsync();
        c.framesSkipped++;
        return true;
    }

    if (FAILED(c.syncMutex->AcquireSync(0, 100))) {
        Log("compositor: the sync texture stays taken");
        return false;
    }
    const bool runtime = DrawRuntimeFrame(c);
    if (g_homeReady) {
        g_home.SetAppRunning(runtime);
    }
    if (!runtime && g_homeReady) {
        DrawHome(c, pose);
    } else if (!runtime) {
        DrawTestImage(c);
    }
    c.context->Flush();
    c.syncMutex->ReleaseSync(0);

    // The driver finds the head pose the frame was rendered for by its rotation: the runtime's
    // left eye has the head's rotation (the eyes are not canted), its position is between the eyes.
    vr::HmdMatrix34_t m;
    if (runtime) {
        const AlvrXrPose& l = c.frame.eyes[0].pose;
        const AlvrXrPose& r = c.frame.eyes[1].texture != 0 ? c.frame.eyes[1].pose : l;
        const double position[3] = { 0.5 * (l.position[0] + r.position[0]), 0.5 * (l.position[1] + r.position[1]),
                                     0.5 * (l.position[2] + r.position[2]) };
        m = PoseMatrix(l.orientation[0], l.orientation[1], l.orientation[2], l.orientation[3], position);
        c.runtimeFramesShown++;
    } else {
        m = PoseMatrix(pose.qRotation.x, pose.qRotation.y, pose.qRotation.z, pose.qRotation.w, pose.vecPosition);
    }
    vr::IVRDriverDirectModeComponent::SubmitLayerPerEye_t layer[2] = {};
    for (int eye = 0; eye < 2; eye++) {
        layer[eye].hTexture = c.handles[eye][c.index];
        layer[eye].bounds = { 0.0f, 0.0f, 1.0f, 1.0f };
        layer[eye].mHmdPose = m;
        for (int k = 0; k < 4; k++) layer[eye].mProjection.m[k][k] = 1.0f;
    }
    // The frame's HUD key for the driver (it reads it in SubmitLayer, on this thread): the game's
    // Submit number alvr_foveation.dll gave the frame, handed on by the runtime; 0 for the host's
    // own pictures.
    SetFrameHudKey(runtime ? c.frame.hudKey : 0);
    c.direct->SubmitLayer(layer);
    c.direct->Present(c.syncHandle);
    c.direct->PostPresent();
    SignalVsync();
    c.index = (c.index + 1) % 3;
    c.frames++;
    return true;
}

// Diagnosis, written when the file alvr_host.snapshot appears next to session.json: the runtime's
// newest frame (alvr_host_snapshot.bmp) and what the host last handed to the driver
// (alvr_host_snapshot_driver.bmp), every 8th pixel, both eyes side by side, plus the poses.
struct Picture {
    std::vector<uint8_t> bgr;
    uint32_t width = 0, height = 0;
};

bool ReadPicture(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* source, Picture& out, const char* what, int step = 8) {
    D3D11_TEXTURE2D_DESC td = {};
    source->GetDesc(&td);
    D3D11_TEXTURE2D_DESC sd = td;
    sd.ArraySize = 1;
    sd.MipLevels = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&sd, nullptr, &staging))) {
        Log("snapshot %s: no staging texture (format %u)", what, unsigned(td.Format));
        return false;
    }
    context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, source, D3D11CalcSubresource(0, 0, td.MipLevels), nullptr);
    D3D11_MAPPED_SUBRESOURCE m = {};
    if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
        Log("snapshot %s: cannot map", what);
        return false;
    }
    out.width = td.Width / step;
    out.height = td.Height / step;
    out.bgr.resize(size_t(out.width) * out.height * 3);
    const bool bgra = td.Format == DXGI_FORMAT_B8G8R8A8_UNORM || td.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
        || td.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS;
    for (uint32_t y = 0; y < out.height; y++) {
        const uint8_t* row = static_cast<const uint8_t*>(m.pData) + size_t(y * step) * m.RowPitch;
        for (uint32_t x = 0; x < out.width; x++) {
            const uint8_t* p = row + size_t(x * step) * 4;
            uint8_t* o = &out.bgr[(size_t(y) * out.width + x) * 3];
            o[0] = bgra ? p[0] : p[2];
            o[1] = p[1];
            o[2] = bgra ? p[2] : p[0];
        }
    }
    const uint8_t* c = static_cast<const uint8_t*>(m.pData) + size_t(td.Height / 2) * m.RowPitch + size_t(td.Width / 2) * 4;
    Log("snapshot %s: %ux%u format %u array %u, centre pixel %u %u %u %u", what, td.Width, td.Height, unsigned(td.Format), td.ArraySize, c[0],
        c[1], c[2], c[3]);
    context->Unmap(staging.Get(), 0);
    return true;
}

void WriteBmp(const std::wstring& path, const Picture eyes[2]) {
    const uint32_t w = eyes[0].width + eyes[1].width, hgt = std::max(eyes[0].height, eyes[1].height);
    const uint32_t rowBytes = (w * 3 + 3) & ~3u;
    std::vector<uint8_t> file(54 + size_t(rowBytes) * hgt, 0);
    auto put32 = [&](size_t at, uint32_t v) { memcpy(&file[at], &v, 4); };
    file[0] = 'B';
    file[1] = 'M';
    put32(2, uint32_t(file.size()));
    put32(10, 54);
    put32(14, 40);
    put32(18, w);
    put32(22, hgt);
    file[26] = 1;
    file[28] = 24;
    put32(34, uint32_t(file.size() - 54));
    for (uint32_t y = 0; y < hgt; y++) {
        uint8_t* row = &file[54 + size_t(hgt - 1 - y) * rowBytes];
        for (int eye = 0; eye < 2; eye++) {
            if (y < eyes[eye].height) {
                memcpy(row + (eye ? eyes[0].width * 3 : 0), &eyes[eye].bgr[size_t(y) * eyes[eye].width * 3], size_t(eyes[eye].width) * 3);
            }
        }
    }
    FILE* out = nullptr;
    if (_wfopen_s(&out, path.c_str(), L"wb") == 0 && out) {
        fwrite(file.data(), 1, file.size(), out);
        fclose(out);
        Log("snapshot written: %ls", path.c_str());
    }
}

void WriteSnapshot(const std::wstring& root) {
    const AlvrXrHost& h = g_xr.shared->host;
    Log("snapshot: host head position %.3f %.3f %.3f, orientation %.3f %.3f %.3f %.3f, have pose %u", h.head.position[0], h.head.position[1],
        h.head.position[2], h.head.orientation[0], h.head.orientation[1], h.head.orientation[2], h.head.orientation[3], h.havePose);
    // What the driver got last (the compositor's device, this thread).
    Compositor& c = g_compositor;
    if (c.ready && c.frames > 0) {
        Picture eyes[2];
        const uint32_t last = (c.index + 2) % 3;
        if (ReadPicture(c.device.Get(), c.context.Get(), c.textures[0][last].Get(), eyes[0], "driver eye 0", 2)
            && ReadPicture(c.device.Get(), c.context.Get(), c.textures[1][last].Get(), eyes[1], "driver eye 1", 2)) {
            WriteBmp(root + L"\\alvr_host_snapshot_driver.bmp", eyes);
        }
        if (c.haveFrame) {
            for (int eye = 0; eye < 2; eye++) {
                const AlvrXrPose& p = c.frame.eyes[eye].pose;
                Log("snapshot: last shown frame eye %d pose position %.3f %.3f %.3f, orientation %.3f %.3f %.3f %.3f", eye, p.position[0],
                    p.position[1], p.position[2], p.orientation[0], p.orientation[1], p.orientation[2], p.orientation[3]);
            }
        }
    } else {
        Log("snapshot: the driver got no frame yet");
    }
    if (!RuntimeConnected()) {
        Log("snapshot: no OpenXR app connected");
        return;
    }
    AlvrXrFrame f;
    if (!ReadFrame(f) || f.eyes[0].texture == 0) {
        Log("snapshot: no frame from the app yet");
        return;
    }
    static ComPtr<ID3D11Device> device;
    static ComPtr<ID3D11DeviceContext> context;
    if (!device) {
        ComPtr<IDXGIFactory1> factory;
        ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumAdapters1(0, &adapter))
            || FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr,
                                        &context))) {
            Log("snapshot: no D3D11 device");
            return;
        }
    }
    Picture eyes[2];
    for (int eye = 0; eye < 2; eye++) {
        const AlvrXrEye& e = f.eyes[eye].texture != 0 ? f.eyes[eye] : f.eyes[0];
        ComPtr<ID3D11Texture2D> source;
        if (FAILED(device->OpenSharedResource(reinterpret_cast<HANDLE>(e.texture), IID_PPV_ARGS(&source)))) {
            Log("snapshot: cannot open eye %d", eye);
            return;
        }
        if (!ReadPicture(device.Get(), context.Get(), source.Get(), eyes[eye], eye ? "app eye 1" : "app eye 0")) {
            return;
        }
        Log("snapshot app eye %d: rect %d,%d %dx%d, pose position %.3f %.3f %.3f, orientation %.3f %.3f %.3f %.3f, fov %.3f %.3f %.3f %.3f", eye,
            e.x, e.y, e.width, e.height, e.pose.position[0], e.pose.position[1], e.pose.position[2], e.pose.orientation[0], e.pose.orientation[1],
            e.pose.orientation[2], e.pose.orientation[3], e.fov[0], e.fov[1], e.fov[2], e.fov[3]);
    }
    WriteBmp(root + L"\\alvr_host_snapshot.bmp", eyes);
}

// Each loop: the app's vibration as the driver takes it, as pulses (VREvent_Input_HapticVibration
// for the controller's container): 50 ms each, a new one every 40 ms while the app vibrates.
void ForwardHaptics() {
    struct State {
        uint32_t sequence = 0;
        float frequency = 0, amplitude = 0;
        double nextPulse = 0;
    };
    static State states[2];
    if (g_xr.shared == nullptr) {
        return;
    }
    const bool connected = RuntimeConnected();
    const double now = QpcSeconds();
    for (int hand = 0; hand < 2; hand++) {
        State& s = states[hand];
        const AlvrXrHaptics& shared = g_xr.shared->haptics[hand];
        if (shared.sequence != s.sequence) {
            s.sequence = shared.sequence;
            MemoryBarrier();
            s.frequency = shared.frequency;
            s.amplitude = shared.amplitude;
            s.nextPulse = now;
        }
        if (!connected || s.amplitude <= 0 || now < s.nextPulse) {
            continue;
        }
        s.nextPulse = now + 0.04;
        QueueHapticPulse(hand, 0.05f, s.frequency, s.amplitude);
    }
}

// Each loop: logs when an app connects or leaves, and lets go of one whose process ended without
// saying so (a crashed or killed app), so the compositor stops waiting for its frames at once.
void CheckRuntimeProcess() {
    static uint32_t processId = 0;
    static HANDLE process = nullptr;
    const uint32_t now = RuntimeConnected() ? g_xr.shared->runtimeProcessId : 0;
    if (now != processId) {
        if (process) {
            CloseHandle(process);
            process = nullptr;
        }
        Log(now ? "an OpenXR app connected (process %u)" : "the OpenXR app disconnected", now);
        // For the driver as SteamVR says it (its game profiles, foveation_last_game.json for the
        // dashboard's "Last game started"): else an OpenXR game without a profile is not known.
        {
            vr::VREvent_t event = {};
            event.eventType = vr::VREvent_SceneApplicationChanged;
            event.trackedDeviceIndex = vr::k_unTrackedDeviceIndex_Hmd;
            event.data.process.pid = now;
            event.data.process.oldPid = processId;
            std::lock_guard<std::mutex> lock(g_eventsMutex);
            g_events.push_back(event);
        }
        processId = now;
        if (now && g_homeReady) {
            g_home.SetAppProcess(now);
        }
        if (now) {
            // Not allowed for an app running with more rights: then it is trusted to say goodbye.
            process = OpenProcess(SYNCHRONIZE, FALSE, now);
            if (process == nullptr) {
                Log("cannot watch the OpenXR app's process (%lu)", GetLastError());
            }
        }
    }
    if (now && process != nullptr && WaitForSingleObject(process, 0) != WAIT_TIMEOUT) {
        Log("the OpenXR app (process %u) is gone", now);
        g_xr.shared->runtimeConnected = 0;
    }
}

BOOL WINAPI OnConsole(DWORD) {
    g_exiting = true;
    return TRUE;
}

std::wstring ExeDir() {
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring dir = path;
    return dir.substr(0, dir.find_last_of(L"\\/"));
}

} // namespace

int wmain() {
    const std::wstring dir = ExeDir(); // ...\bin\win64
    const std::wstring root = dir.substr(0, dir.find_last_of(L"\\/", dir.find_last_of(L"\\/") - 1)); // the streamer's root
    g_root = root;
    // Readable while the host runs.
    g_logFile = _wfsopen((root + L"\\alvr_host.log").c_str(), L"w", _SH_DENYNO);
    SetConsoleCtrlHandler(OnConsole, TRUE);
    const std::wstring stopFile = root + L"\\alvr_host.stop";
    DeleteFileW(stopFile.c_str());
    // One host at a time.
    HANDLE single = CreateMutexW(nullptr, TRUE, L"Local\\ALVR_Host_Running");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        Log("ALVR-Host runs already");
        return 1;
    }
    Log("ALVR-Host starting in %ls", dir.c_str());
    // The driver starts a new session_log.txt: the one before (a SteamVR run's, or the last
    // host's) is kept as session_log.previous.txt for comparing.
    CopyFileW((root + L"\\session_log.txt").c_str(), (root + L"\\session_log.previous.txt").c_str(), FALSE);
    {
        // The runtime's swapchains must be on the GPU the driver encodes on: its adapter 0.
        int64_t luid = 0;
        ComPtr<IDXGIFactory1> factory;
        ComPtr<IDXGIAdapter1> adapter;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->EnumAdapters1(0, &adapter))) {
            DXGI_ADAPTER_DESC1 desc = {};
            adapter->GetDesc1(&desc);
            luid = (int64_t(desc.AdapterLuid.HighPart) << 32) | int64_t(desc.AdapterLuid.LowPart);
        }
        OpenXrLink(luid);
    }

    SetDllDirectoryW(dir.c_str());
    HMODULE driver = LoadLibraryW((dir + L"\\driver_alvr_server.dll").c_str());
    if (driver == nullptr) {
        Log("cannot load driver_alvr_server.dll (%lu)", GetLastError());
        return 1;
    }
    using FactoryFn = void* (*)(const char*, int*);
    auto factory = reinterpret_cast<FactoryFn>(GetProcAddress(driver, "HmdDriverFactory"));
    int code = 0;
    auto* provider = factory ? static_cast<vr::IServerTrackedDeviceProvider*>(factory(vr::IServerTrackedDeviceProvider_Version, &code)) : nullptr;
    if (provider == nullptr) {
        Log("the driver gives no device provider (%d): is it registered with SteamVR, and is no other ALVR dashboard running?", code);
        return 1;
    }
    const vr::EVRInitError init = provider->Init(&g_context);
    if (init != vr::VRInitError_None) {
        Log("the driver's Init failed (%d)", int(init));
        return 1;
    }
    Log("driver initialized; waiting for the headset (the dashboard shows it as connected once it streams)");

    auto lastReport = std::chrono::steady_clock::now();
    uint64_t lastFrames = 0, lastPoses = 0, lastRuntimeFrames = 0, lastRuntimeShown = 0, lastSkipped = 0;
    auto lastStopCheck = std::chrono::steady_clock::now();
    while (!g_exiting.load()) {
        if (std::chrono::steady_clock::now() - lastStopCheck > std::chrono::milliseconds(500)) {
            lastStopCheck = std::chrono::steady_clock::now();
            if (GetFileAttributesW(stopFile.c_str()) != INVALID_FILE_ATTRIBUTES) {
                DeleteFileW(stopFile.c_str());
                Log("the dashboard asks to stop");
                break;
            }
            if (GetFileAttributesW((root + L"\\alvr_host.snapshot").c_str()) != INVALID_FILE_ATTRIBUTES) {
                DeleteFileW((root + L"\\alvr_host.snapshot").c_str());
                if (g_xr.shared) WriteSnapshot(root);
            }
        }
        CheckRuntimeProcess();
        // The game's resolution override (its profile) for the runtime's recommended size.
        if (g_homeReady && g_xr.shared) {
            const float factor = g_home.RenderFactor(RuntimeConnected() ? g_xr.shared->runtimeProcessId : 0, g_compositor.width);
            if (g_xr.shared->host.renderScale != factor) {
                WriteHost([&](AlvrXrHost& h) { h.renderScale = factor; });
            }
            // The lens mask the runtime hands the game (its OpenXR visibility mask).
            float radius = 0;
            const uint32_t lens = g_home.LensMask(radius) ? 1u : 0u;
            if (g_xr.shared->host.lensMask != lens || g_xr.shared->host.lensRadius != radius) {
                WriteHost([&](AlvrXrHost& h) {
                    h.lensMask = lens;
                    h.lensRadius = radius;
                });
            }
        }
        // The headset's rate can change after its activation: the driver starts with the rate of the
        // stream before and learns the new one when the headset connects. With the old one the runtime
        // told the game a display time two wrong periods ahead (20 ms too far in the first 2x stream
        // after a 3x one), and the wait for its frame was as wrong (2026-12-26).
        if (g_compositor.display && g_xr.shared) {
            const float rate = g_properties.GetFloat(g_properties.TrackedDeviceToPropertyContainer(0), vr::Prop_DisplayFrequency_Float, 0.0f);
            const float before = g_xr.shared->host.displayRate;
            if (rate > 0 && rate != before) {
                WriteHost([&](AlvrXrHost& h) {
                    h.displayRate = rate;
                    h.vsyncPeriod = 1.0 / rate;
                });
                Log("headset for OpenXR: now %.1f Hz (was %.1f Hz)", rate, before);
            }
        }
        ForwardHaptics();
        provider->RunFrame();
        // Activate what the driver added (SteamVR does this from its own thread too).
        for (;;) {
            uint32_t index;
            vr::ITrackedDeviceServerDriver* device;
            {
                std::lock_guard<std::mutex> lock(g_devicesMutex);
                if (g_toActivate.empty()) break;
                index = g_toActivate.front();
                g_toActivate.pop_front();
                device = g_devices[index].driver;
            }
            const vr::EVRInitError result = device->Activate(index);
            Log("device %u activated: %d", index, int(result));
            std::lock_guard<std::mutex> lock(g_devicesMutex);
            g_devices[index].activated = result == vr::VRInitError_None;
            if (g_devices[index].activated && g_devices[index].deviceClass == vr::TrackedDeviceClass_Controller
                && g_devices[index].serial.find("Full_Skeletal") == std::string::npos) {
                // A controller (the hand trackers have their own devices): its hand from its role.
                const int32_t role = g_properties.GetInt32(g_properties.TrackedDeviceToPropertyContainer(index), vr::Prop_ControllerRoleHint_Int32, 0);
                g_devices[index].hand = role == vr::TrackedControllerRole_LeftHand ? 0 : role == vr::TrackedControllerRole_RightHand ? 1 : -1;
                Log("device %u (%s) is the %s controller for OpenXR", index, g_devices[index].serial.c_str(),
                    g_devices[index].hand == 0 ? "left" : g_devices[index].hand == 1 ? "right" : "(no hand)");
            }
            if (index == 0 && g_devices[index].activated) {
                g_compositor.display = static_cast<vr::IVRDisplayComponent*>(device->GetComponent(vr::IVRDisplayComponent_Version));
                g_compositor.direct
                    = static_cast<vr::IVRDriverDirectModeComponent*>(device->GetComponent(vr::IVRDriverDirectModeComponent_Version));
                Log("HMD components: display %s, direct mode %s", g_compositor.display ? "yes" : "no", g_compositor.direct ? "yes" : "no");
                const float rate = g_properties.GetFloat(g_properties.TrackedDeviceToPropertyContainer(0), vr::Prop_DisplayFrequency_Float, 90.0f);
                uint32_t eyeWidth = 0, eyeHeight = 0;
                if (g_compositor.display) {
                    g_compositor.display->GetRecommendedRenderTargetSize(&eyeWidth, &eyeHeight);
                }
                WriteHost([&](AlvrXrHost& h) {
                    h.headsetActive = 1;
                    h.displayRate = rate > 0 ? rate : 90.0f;
                    h.vsyncPeriod = 1.0 / h.displayRate;
                    h.eyeWidth = eyeWidth;
                    h.eyeHeight = eyeHeight;
                });
                Log("headset for OpenXR: %ux%u per eye, %.1f Hz", eyeWidth, eyeHeight, rate);
            }
        }
        bool composed = false;
        if (g_compositor.direct && g_compositor.display && !g_compositor.failed) {
            if (!g_compositor.ready) {
                g_compositor.ready = MakeCompositor(g_compositor);
                g_compositor.failed = !g_compositor.ready;
            }
            if (g_compositor.ready) {
                composed = CompositeFrame(g_compositor);
            }
        }
        if (!composed) {
            // Without frames to hand over the driver sets no pace: about SteamVR's idle rate, and
            // the runtime gets that as its vsync.
            Sleep(10);
            SignalVsync();
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - lastReport > std::chrono::seconds(5)) {
            uint64_t poses = 0;
            {
                std::lock_guard<std::mutex> lock(g_devicesMutex);
                for (const Device& d : g_devices) poses += d.poses;
            }
            const double seconds = std::chrono::duration<double>(now - lastReport).count();
            if (g_compositor.frames != lastFrames || poses != lastPoses) {
                Log("last %.0f s: %.1f frames/s handed to the driver (%.1f/s new from OpenXR, %.1f/s shown from OpenXR, %.1f/s periods "
                    "without a new one), %.1f poses/s, %zu devices, %zu input components",
                    seconds, (g_compositor.frames - lastFrames) / seconds, (g_compositor.runtimeFrames - lastRuntimeFrames) / seconds,
                    (g_compositor.runtimeFramesShown - lastRuntimeShown) / seconds, (g_compositor.framesSkipped - lastSkipped) / seconds,
                    (poses - lastPoses) / seconds, g_devices.size(), g_driverInput.Count());
            }
            lastSkipped = g_compositor.framesSkipped;
            lastRuntimeFrames = g_compositor.runtimeFrames;
            lastRuntimeShown = g_compositor.runtimeFramesShown;
            lastFrames = g_compositor.frames;
            lastPoses = poses;
            lastReport = now;
        }
    }
    Log("ALVR-Host stopping");
    g_exiting = true;
    // SteamVR's order: RunFrame sees IsExiting, the devices are deactivated, then Cleanup.
    provider->RunFrame();
    {
        std::lock_guard<std::mutex> lock(g_devicesMutex);
        for (Device& d : g_devices) {
            if (d.activated && d.driver) d.driver->Deactivate();
        }
    }
    provider->Cleanup();
    Log("ALVR-Host stopped");
    if (g_logFile) fclose(g_logFile);
    // The driver's own threads (the server's) may still run: end the process here.
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}
