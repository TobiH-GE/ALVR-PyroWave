#pragma once

// Phase 1 of the HUD mask from DLSS (2026-12-11): the driver's side, diagnostics only. While the
// switch file C:\Temp\inbetween_dump\hudmask_live\enable exists, the driver makes the mapping
// alvr_foveation.dll in a DLSS game writes its HUD analysis to (GameHudShared.h) and asks for it.
// Every frame ALVR-Host submits carries the game's Submit number (the frame's HUD key, from the DLL
// through the OpenXR runtime and the host); for every stream frame this looks up the mask of exactly
// that game frame and logs per 5 s whether it was there, how long after the game's Submit, and how
// much of the picture it marks. Every 10 s one mask is written to that folder as a PGM picture. The
// stream itself is not changed.

#include <cstdint>
#include <mutex>
#include <vector>

#include <windows.h>

struct AlvrGameHudShared;

class HudMaskMonitor {
public:
    static HudMaskMonitor& Instance();

    // Render thread, in SubmitLayer once the frame's target timestamp is known: the frame's HUD key,
    // as ALVR-Host put it into its mapping right before.
    void NoteSubmit(uint64_t targetTimestampNs);
    // Encoder thread, per frame encoded: the mask for it.
    void OnStreamFrame(uint64_t targetTimestampNs);

private:
    HudMaskMonitor() = default;
    void Look();
    void Report();

    std::mutex m_mutex;
    // targetTimestampNs -> key, the last frames submitted.
    std::vector<std::pair<uint64_t, uint64_t>> m_keys;

    bool m_enabled = false;
    ULONGLONG m_nextLook = 0;
    HANDLE m_mapping = nullptr;
    HANDLE m_published = nullptr;
    AlvrGameHudShared* m_shared = nullptr;
    volatile uint64_t* m_hostKey = nullptr;
    bool m_hostKeyTried = false;

    // Per report.
    ULONGLONG m_reportAt = 0;
    uint64_t m_frames = 0, m_noKey = 0, m_found = 0, m_notYet = 0, m_missing = 0, m_torn = 0, m_unknownFrame = 0;
    double m_ageSum = 0, m_ageMin = 1e9, m_ageMax = 0;
    double m_coverageSum = 0;
    uint64_t m_coverageCount = 0;
    uint64_t m_lastKey = 0, m_keyRepeats = 0, m_keyJumps = 0;
    ULONGLONG m_nextDump = 0;
    int m_dumps = 0;
};
