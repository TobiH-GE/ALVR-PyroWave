#include "HudMaskMonitor.h"

#include "alvr_server/GameHudShared.h"
#include "alvr_server/Logger.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

const wchar_t kEnableFile[] = L"C:\\Temp\\inbetween_dump\\hudmask_live\\enable";
const char kDumpDir[] = "C:\\Temp\\inbetween_dump\\hudmask_live\\";
const size_t kKeysKept = 64;
const int kMaxDumps = 40;

double QpcToMs(int64_t ticks) {
    static const double perMs = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return double(f.QuadPart) / 1000.0;
    }();
    return double(ticks) / perMs;
}

} // namespace

HudMaskMonitor& HudMaskMonitor::Instance() {
    static HudMaskMonitor instance;
    return instance;
}

// Every 2 s: the switch file, the mapping made or taken back, the host's key mapping.
void HudMaskMonitor::Look() {
    const ULONGLONG now = GetTickCount64();
    if (now < m_nextLook) {
        return;
    }
    m_nextLook = now + 2000;
    const bool enabled = GetFileAttributesW(kEnableFile) != INVALID_FILE_ATTRIBUTES;
    if (enabled != m_enabled) {
        m_enabled = enabled;
        Info("HUD mask (DLSS): %s\n", enabled ? "on (switch file there), asking the game's DLL for it" : "off");
    }
    if (enabled && m_shared == nullptr) {
        m_mapping = CreateFileMappingW(
            INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, DWORD(sizeof(AlvrGameHudShared)), ALVR_GAME_HUD_MAPPING_NAME
        );
        if (m_mapping != nullptr) {
            m_shared = static_cast<AlvrGameHudShared*>(
                MapViewOfFile(m_mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(AlvrGameHudShared))
            );
        }
        if (m_shared == nullptr) {
            Info("HUD mask (DLSS): cannot make the mapping (%lu)\n", GetLastError());
        } else {
            m_shared->magic = ALVR_GAME_HUD_MAGIC;
            m_shared->version = ALVR_GAME_HUD_VERSION;
            m_shared->latest = 0;
            m_published = CreateEventW(nullptr, FALSE, FALSE, ALVR_GAME_HUD_EVENT_NAME);
        }
    }
    if (m_shared != nullptr) {
        m_shared->wanted = enabled ? 1 : 0;
    }
    if (m_hostKey == nullptr && !m_hostKeyTried) {
        m_hostKeyTried = true;
        if (HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, ALVR_HOST_HUD_KEY_NAME)) {
            m_hostKey = static_cast<volatile uint64_t*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(uint64_t)));
            CloseHandle(mapping);
        }
        if (m_hostKey == nullptr) {
            // ALVR-Host makes it at its first frame: look again later.
            m_hostKeyTried = false;
        }
    }
}

void HudMaskMonitor::NoteSubmit(uint64_t targetTimestampNs) {
    std::lock_guard<std::mutex> lock(m_mutex);
    Look();
    if (!m_enabled || targetTimestampNs == 0) {
        return;
    }
    const uint64_t key = m_hostKey != nullptr ? *m_hostKey : 0;
    m_keys.push_back({ targetTimestampNs, key });
    if (m_keys.size() > kKeysKept) {
        m_keys.erase(m_keys.begin());
    }
}

void HudMaskMonitor::OnStreamFrame(uint64_t targetTimestampNs) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_enabled || m_shared == nullptr) {
        return;
    }
    m_frames++;
    uint64_t key = 0;
    bool known = false;
    for (auto it = m_keys.rbegin(); it != m_keys.rend(); ++it) {
        if (it->first == targetTimestampNs) {
            key = it->second;
            known = true;
            break;
        }
    }
    if (!known) {
        m_unknownFrame++;
    } else if (key == 0) {
        m_noKey++;
    } else {
        if (m_lastKey != 0) {
            if (key == m_lastKey) {
                m_keyRepeats++;
            } else if (key > m_lastKey + 1) {
                m_keyJumps++;
            }
        }
        m_lastKey = key;
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        bool found = false, torn = false;
        uint64_t newest = 0;
        for (int i = 0; i < ALVR_GAME_HUD_SLOTS && !found; i++) {
            const AlvrGameHudSlot& slot = m_shared->slots[i];
            const uint32_t sequence = slot.sequence;
            if (sequence & 1) {
                continue;
            }
            const uint64_t frame = slot.frame;
            newest = std::max(newest, frame);
            if (frame != key) {
                continue;
            }
            const int64_t qpc = slot.qpc;
            const uint32_t w = slot.width, h = slot.height;
            const size_t cells = size_t(w / 2) * (h / 2);
            if (w == 0 || h == 0 || cells > ALVR_GAME_HUD_MAX_MASK) {
                continue;
            }
            // Coverage every frame (one pass over ~0.7 M bytes); a dump every 10 s.
            size_t marked = 0;
            for (size_t c = 0; c < cells; c++) {
                marked += slot.mask[c] != 0;
            }
            const ULONGLONG tick = GetTickCount64();
            const bool dump = tick >= m_nextDump && m_dumps < kMaxDumps;
            std::vector<uint8_t> copy;
            if (dump) {
                copy.assign(slot.mask, slot.mask + cells);
            }
            if (slot.sequence != sequence) {
                torn = true;
                continue;
            }
            found = true;
            const double age = QpcToMs(now.QuadPart - qpc);
            m_ageSum += age;
            m_ageMin = std::min(m_ageMin, age);
            m_ageMax = std::max(m_ageMax, age);
            m_coverageSum += double(marked) / double(cells);
            m_coverageCount++;
            if (dump) {
                m_nextDump = tick + 10000;
                m_dumps++;
                char path[512];
                snprintf(path, sizeof(path), "%smask_%06llu.pgm", kDumpDir, (unsigned long long)key);
                if (FILE* f = fopen(path, "wb")) {
                    fprintf(f, "P5\n%u %u\n255\n", w / 2, h / 2);
                    for (uint8_t& v : copy) {
                        v = v ? 255 : 0;
                    }
                    fwrite(copy.data(), 1, copy.size(), f);
                    fclose(f);
                }
                snprintf(path, sizeof(path), "%smask_%06llu.txt", kDumpDir, (unsigned long long)key);
                if (FILE* f = fopen(path, "w")) {
                    fprintf(f, "key %llu\ntarget_timestamp_ns %llu\nmask %u x %u (2x2 blocks of the quarter picture %u x %u, eye texture %u x %u)\n"
                            "marked %.3f %%\nready %.2f ms after the game's Submit\n",
                            (unsigned long long)key, (unsigned long long)targetTimestampNs, w / 2, h / 2, w, h,
                            slot.textureWidth, slot.textureHeight, 100.0 * double(marked) / double(cells), age);
                    fclose(f);
                }
            }
        }
        if (found) {
            m_found++;
        } else if (torn) {
            m_torn++;
        } else if (newest < key) {
            m_notYet++;
        } else {
            m_missing++;
        }
    }
    Report();
}

void HudMaskMonitor::Report() {
    const ULONGLONG now = GetTickCount64();
    if (m_reportAt == 0) {
        m_reportAt = now + 5000;
        return;
    }
    if (now < m_reportAt) {
        return;
    }
    m_reportAt = now + 5000;
    Info(
        "HUD mask (DLSS): %llu stream frames; %llu with the mask of their game frame (ready %.1f ms avg, %.1f min, %.1f max "
        "after the game's Submit), %llu not published yet, %llu missing (the DLL skipped the frame), %llu torn; %llu without "
        "a key, %llu not submitted through the host; keys repeated %llu, skipped %llu; marked %.2f %% of the picture\n",
        (unsigned long long)m_frames, (unsigned long long)m_found, m_found ? m_ageSum / double(m_found) : 0.0,
        m_found ? m_ageMin : 0.0, m_ageMax, (unsigned long long)m_notYet, (unsigned long long)m_missing,
        (unsigned long long)m_torn, (unsigned long long)m_noKey, (unsigned long long)m_unknownFrame,
        (unsigned long long)m_keyRepeats, (unsigned long long)m_keyJumps,
        m_coverageCount ? 100.0 * m_coverageSum / double(m_coverageCount) : 0.0
    );
    m_frames = m_noKey = m_found = m_notYet = m_missing = m_torn = m_unknownFrame = 0;
    m_ageSum = 0;
    m_ageMin = 1e9;
    m_ageMax = 0;
    m_coverageSum = 0;
    m_coverageCount = 0;
    m_keyRepeats = m_keyJumps = 0;
}
