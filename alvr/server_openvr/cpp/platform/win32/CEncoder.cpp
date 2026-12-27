#include "CEncoder.h"
#include "alvr_server/Settings.h"
#include <algorithm>
#include <chrono>

#include <cstring>
#include <deque>
#include <string>
#include <vector>

namespace {

// Keeps the encoder thread on the fastest cores and out of power throttling (EcoQoS), like the
// video send thread (server_core machine.rs). On a hybrid CPU Windows moves threads between core
// classes on its own; measured in the JPEG XS streamer, the same work took ~3x as long on an
// efficiency core and ~7x on a throttled one. The functions are looked up at runtime, so older
// Windows versions just skip it. Returns what was done, for the log.
std::string KeepOnPerformanceCores() {
    typedef BOOL(WINAPI * GetCpuSetsFn)(PVOID, ULONG, PULONG, HANDLE, ULONG);
    typedef BOOL(WINAPI * SetThreadCpuSetsFn)(HANDLE, const ULONG*, ULONG);
    typedef BOOL(WINAPI * SetThreadInformationFn)(HANDLE, int, LPVOID, DWORD);
    struct PowerThrottlingState {
        ULONG version;
        ULONG controlMask;
        ULONG stateMask;
    };
    const int kThreadPowerThrottling = 3;
    const ULONG kExecutionSpeed = 1;

    std::string notes;
    HMODULE kernel32 = GetModuleHandleA("kernel32.dll");
    auto setInfo = kernel32
        ? reinterpret_cast<SetThreadInformationFn>(GetProcAddress(kernel32, "SetThreadInformation"))
        : nullptr;
    auto getSets = kernel32
        ? reinterpret_cast<GetCpuSetsFn>(GetProcAddress(kernel32, "GetSystemCpuSetInformation"))
        : nullptr;
    auto setSets = kernel32
        ? reinterpret_cast<SetThreadCpuSetsFn>(GetProcAddress(kernel32, "SetThreadSelectedCpuSets"))
        : nullptr;

    // Control bit set, state bit clear: this thread opts out of EcoQoS.
    PowerThrottlingState state = { 1, kExecutionSpeed, 0 };
    bool ok = setInfo && setInfo(GetCurrentThread(), kThreadPowerThrottling, &state, sizeof(state));
    notes += ok ? "power throttling off ok" : "power throttling off FAILED";

    if (!getSets || !setSets) {
        return notes + ", cpu sets unavailable";
    }
    // SYSTEM_CPU_SET_INFORMATION entries: Size u32 @0, Type u32 @4, Id u32 @8,
    // EfficiencyClass u8 @18. A higher class is a faster core.
    ULONG length = 0;
    getSets(nullptr, 0, &length, GetCurrentProcess(), 0);
    std::vector<unsigned char> buffer(length);
    if (length == 0 || !getSets(buffer.data(), length, &length, GetCurrentProcess(), 0)) {
        return notes + ", cpu sets unavailable";
    }
    std::vector<std::pair<ULONG, unsigned char>> sets;
    for (size_t offset = 0; offset + 20 <= length;) {
        ULONG size, kind, id;
        memcpy(&size, &buffer[offset], 4);
        memcpy(&kind, &buffer[offset + 4], 4);
        memcpy(&id, &buffer[offset + 8], 4);
        if (size < 20) {
            break;
        }
        if (kind == 0) {
            sets.push_back({ id, buffer[offset + 18] });
        }
        offset += size;
    }
    unsigned char fastest = 0, slowest = 255;
    for (auto& set : sets) {
        fastest = set.second > fastest ? set.second : fastest;
        slowest = set.second < slowest ? set.second : slowest;
    }
    if (sets.empty() || fastest == slowest) {
        return notes + ", " + std::to_string(sets.size())
            + " logical cpus, all one class: no pinning";
    }
    std::vector<ULONG> ids;
    for (auto& set : sets) {
        if (set.second == fastest) {
            ids.push_back(set.first);
        }
    }
    ok = setSets(GetCurrentThread(), ids.data(), (ULONG)ids.size());
    return notes + ", pinned to " + std::to_string(ids.size()) + " of "
        + std::to_string(sets.size()) + " logical cpus (efficiency class " + std::to_string(fastest)
        + ") " + (ok ? "ok" : "FAILED");
}

} // namespace

CEncoder::CEncoder()
    : m_bExiting(false)
    , m_targetTimestampNs(0) {
    m_encodeFinished.Set();
}

CEncoder::~CEncoder() {
    if (m_videoEncoder) {
        m_videoEncoder->Shutdown();
        m_videoEncoder.reset();
    }
}

void CEncoder::Initialize(std::shared_ptr<CD3DRender> d3dRender) {
    m_FrameRender = std::make_shared<FrameRender>(d3dRender);
    m_FrameRender->Startup();
    uint32_t encoderWidth, encoderHeight;
    m_FrameRender->GetEncodingResolution(&encoderWidth, &encoderHeight);

    // The client was told the codec during connection negotiation, so PyroWave cannot fall back
    // to another encoder: the headset would get a stream it does not expect.
    if (Settings::Instance().m_codec == ALVR_CODEC_PYROWAVE) {
#ifdef ALVR_PYROWAVE
        Debug("Try to use VideoEncoderPyroWave.\n");
        m_videoEncoder
            = std::make_shared<VideoEncoderPyroWave>(d3dRender, encoderWidth, encoderHeight);
        m_videoEncoder->Initialize();
        return;
#else
        throw MakeException("PyroWave was selected, but this streamer was built without it. See "
                            "deps/windows/pyrowave/README.md.");
#endif
    }

    Exception vceException;
    Exception nvencException;
#ifdef ALVR_GPL
    Exception swException;
    if (Settings::Instance().m_force_sw_encoding) {
        try {
            Debug("Try to use VideoEncoderSW.\n");
            m_videoEncoder
                = std::make_shared<VideoEncoderSW>(d3dRender, encoderWidth, encoderHeight);
            m_videoEncoder->Initialize();
            return;
        } catch (Exception e) {
            swException = e;
        }
    }
#endif

    try {
        Debug("Try to use VideoEncoderAMF.\n");
        m_videoEncoder = std::make_shared<VideoEncoderAMF>(d3dRender, encoderWidth, encoderHeight);
        m_videoEncoder->Initialize();
        return;
    } catch (Exception e) {
        vceException = e;
    }
    try {
        Debug("Try to use VideoEncoderNVENC.\n");
        m_videoEncoder
            = std::make_shared<VideoEncoderNVENC>(d3dRender, encoderWidth, encoderHeight);
        m_videoEncoder->Initialize();
        return;
    } catch (Exception e) {
        nvencException = e;
    }
#ifdef ALVR_GPL
    try {
        Debug("Try to use VideoEncoderSW.\n");
        m_videoEncoder = std::make_shared<VideoEncoderSW>(d3dRender, encoderWidth, encoderHeight);
        m_videoEncoder->Initialize();
        return;
    } catch (Exception e) {
        swException = e;
    }
    throw MakeException(
        "All VideoEncoder are not available. VCE: %s, NVENC: %s, SW: %s",
        vceException.what(),
        nvencException.what(),
        swException.what()
    );
#else
    throw MakeException(
        "All VideoEncoder are not available. VCE: %s, NVENC: %s",
        vceException.what(),
        nvencException.what()
    );
#endif
}

void CEncoder::SetViewsConfig(
    vr::HmdRect2_t projLeft,
    vr::HmdMatrix34_t eyeToHeadLeft,
    vr::HmdRect2_t projRight,
    vr::HmdMatrix34_t eyeToHeadRight
) {
    m_FrameRender->SetViewsConfig(projLeft, eyeToHeadLeft, projRight, eyeToHeadRight);
}

bool CEncoder::CopyToStaging(
    ID3D11Texture2D* pTexture[][2],
    vr::VRTextureBounds_t bounds[][2],
    vr::HmdMatrix34_t poses[],
    int layerCount,
    bool recentering,
    uint64_t presentationTime,
    uint64_t targetTimestampNs,
    const std::string& message,
    const std::string& debugText
) {
    m_presentationTime = presentationTime;
    m_targetTimestampNs = targetTimestampNs;
    m_FrameRender->Startup();

    if (m_videoEncoder) {
        m_videoEncoder->BeforeFrameRender();
    }
    m_FrameRender->RenderFrame(
        pTexture, bounds, poses, layerCount, recentering, message, debugText
    );
    return true;
}

void CEncoder::Run() {
    Debug("CEncoder: Start thread. Id=%d\n", GetCurrentThreadId());
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_MOST_URGENT);
    Info("CEncoder: encoder thread %s\n", KeepOnPerformanceCores().c_str());
    if (m_videoEncoder) {
        m_videoEncoder->SetInputReleasedCallback([this] { ReleaseInput(); });
    }
    {
        const Settings& s = Settings::Instance();
        if (m_videoEncoder && s.m_serverFrameGeneration > 1 && s.m_serverFrameGenerationRate > 1.0f
            && s.m_serverFrameGenerationMethod == 0) {
            RunServerInterpolation();
            return;
        }
    }

    // Server frame interpolation: a new frame came while the frames in between were waiting; the
    // time stamp of the last game frame (interpolation's older one).
    bool frameWaiting = false;
    uint64_t lastGameTimestamp = 0;
    // When the last frame went to the encoder: the next one at least a display period later, so
    // two never reach the headset within one display (it would show only the newer).
    std::chrono::steady_clock::time_point lastSend;
    // Server frame interpolation sends on a ~1 ms clock: without it Windows wakes the thread in
    // steps of up to 15.6 ms, and frames meant to be a display apart reached the headset in pairs
    // (2026-12-13: 30-70 of 450 displays standing, as many jumping).
    bool timerRaised = false;
    while (!m_bExiting) {
        if (!frameWaiting) {
            m_newFrameReady.Wait();
        }
        frameWaiting = false;
        if (m_bExiting)
            break;

        m_inputReleased = false;
        const Settings& sfg = Settings::Instance();
        const bool serverFrames = sfg.m_serverFrameGeneration > 1 && sfg.m_serverFrameGenerationRate > 1.0f;
        // Interpolation holds the game frame back until its in-betweens are out (needs the one before).
        const bool hold = serverFrames && sfg.m_serverFrameGenerationMethod == 0 && lastGameTimestamp != 0
            && m_targetTimestampNs > lastGameTimestamp;
        m_videoEncoder->SetHoldNextFrame(hold);
        if (!hold) {
            lastSend = std::chrono::steady_clock::now();
        }
        if (m_FrameRender->GetTexture()) {
            m_videoEncoder->SetFrameReadyTime(m_frameReadyTime);
            m_videoEncoder->Transmit(
                m_FrameRender->GetTexture().Get(),
                m_presentationTime,
                m_targetTimestampNs,
                m_scheduler.CheckIDRInsertion()
            );
        }

        m_videoEncoder->SetHoldNextFrame(false);
        ReleaseInput();

        // Server frame interpolation: frames one display period apart from when this game frame
        // was composed, each with its display's time stamp (the headset sent a pose for each
        // display). A new game frame ends them early.
        if (serverFrames && m_FrameRender->GetTexture()) {
            const uint32_t multiplier = sfg.m_serverFrameGeneration;
            const double period = 1.0 / sfg.m_serverFrameGenerationRate;
            const uint64_t periodNs = (uint64_t)(period * 1e9);
            const auto base = m_frameReadyTime;
            const uint64_t timestamp = m_targetTimestampNs;
            if (!timerRaised) {
                timerRaised = true;
                if (HMODULE winmm = LoadLibraryW(L"winmm.dll")) {
                    using TimePeriodFn = UINT(WINAPI*)(UINT);
                    if (auto begin = reinterpret_cast<TimePeriodFn>(GetProcAddress(winmm, "timeBeginPeriod"))) {
                        begin(1);
                    }
                }
            }
            // Waits until `periods` display periods after this game frame was composed, and at least
            // one after the last frame went out; true when a new game frame came first. Then marks
            // the send. Sleeps until 1.5 ms before, then waits the rest out in short steps.
            auto waitFor = [&](uint32_t periods) {
                const auto displayPeriod = std::chrono::nanoseconds(periodNs);
                const auto due = std::max(base + std::chrono::nanoseconds((uint64_t)(periods * period * 1e9)), lastSend + displayPeriod);
                for (;;) {
                    const auto now = std::chrono::steady_clock::now();
                    if (now >= due) {
                        break;
                    }
                    const auto left = std::chrono::duration_cast<std::chrono::microseconds>(due - now).count();
                    const uint32_t ms = left > 1500 ? (uint32_t)((left - 1500) / 1000) : 0;
                    if (m_newFrameReady.Wait(ms)) {
                        return true;
                    }
                    if (ms == 0) {
                        YieldProcessor();
                    }
                }
                lastSend = std::chrono::steady_clock::now();
                return false;
            };
            if (hold) {
                // Interpolation: the in-betweens of the last two game frames at once and one period
                // apart, then the held game frame.
                const double span = double(timestamp - lastGameTimestamp);
                for (uint32_t k = 1; k < multiplier && !frameWaiting; ++k) {
                    if (waitFor(k - 1)) {
                        frameWaiting = true;
                        break;
                    }
                    const uint64_t at = lastGameTimestamp + k * periodNs;
                    const float t = (float)std::clamp((at - lastGameTimestamp) / span, 0.05, 0.95);
                    m_videoEncoder->SendServerFrame(true, t, at < timestamp ? at : timestamp - periodNs / 2, span);
                }
                if (!frameWaiting && waitFor(multiplier - 1)) {
                    frameWaiting = true;
                }
                // Out also when the next game frame is already there.
                if (frameWaiting) {
                    lastSend = std::chrono::steady_clock::now();
                }
                m_videoEncoder->SendServerFrame(false, 1.0f, timestamp, span);
            } else if (lastGameTimestamp != 0 && timestamp > lastGameTimestamp) {
                // Extrapolation: the game frame went out; the next ones carry it on.
                const double span = double(timestamp - lastGameTimestamp);
                for (uint32_t k = 1; k < multiplier && !m_bExiting; ++k) {
                    if (waitFor(k)) {
                        frameWaiting = true;
                        break;
                    }
                    m_videoEncoder->SendServerFrame(true, (float)std::min(k * periodNs / span, 1.0), timestamp + k * periodNs, span);
                }
            }
            lastGameTimestamp = timestamp;
        } else {
            lastGameTimestamp = m_targetTimestampNs;
        }
    }
}

// Server frame interpolation, method Interpolation, on the headset's display clock (2026-12-14).
// Between two game frames one frame goes out for each display the headset sent a pose for (as many
// as fit: the game's frames are not always m displays apart), with that pose's time stamp, then the
// game frame. Each leaves at its time stamp plus one offset (the headset's clock to this PC's), so
// they go a display period apart whatever the game's pacing. A new game frame is taken at once
// (three history slots: the last pair's in-betweens still go out meanwhile), so the game never
// waits for them; the first version held it back, which fed back into the offset (Subnautica
// went from 33 to 20 fps, the offset up by 120 ms).
// Before: in-betweens at fixed steps after the older frame met the newer one or left a display
// empty when the game's frames came 2 or 4 displays apart (Subnautica 3x: 32-39 of 450 displays
// standing).
void CEncoder::RunServerInterpolation() {
    const Settings& settings = Settings::Instance();
    const uint32_t multiplier = settings.m_serverFrameGeneration;
    const uint64_t periodNs = (uint64_t)(1e9 / settings.m_serverFrameGenerationRate);
    const auto period = std::chrono::nanoseconds(periodNs);
    // ~1 ms sleeps: without it Windows wakes the thread in steps of up to 15.6 ms.
    if (HMODULE winmm = LoadLibraryW(L"winmm.dll")) {
        using TimePeriodFn = UINT(WINAPI*)(UINT);
        if (auto begin = reinterpret_cast<TimePeriodFn>(GetProcAddress(winmm, "timeBeginPeriod"))) {
            begin(1);
        }
    }
    Info("Server frame interpolation: in-betweens on the headset's display clock (%u x, %.1f ms a display)\n",
         multiplier, double(periodNs) / 1e6);

    struct Item {
        uint64_t stamp;      // the headset's display time stamp
        uint64_t older;      // the pair's older game frame's time stamp
        double span;         // newer - older
        int slot;            // the newer game frame's history slot
        bool real;           // the game frame itself
    };
    std::deque<Item> queue;
    uint64_t lastGameTimestamp = 0;
    int64_t offsetNs = 0;
    bool haveOffset = false;
    auto lastSend = std::chrono::steady_clock::now();
    uint32_t nGame = 0, nFromPoses = 0, nFixed = 0, nInBetweens = 0, nSkipped = 0, nLate = 0, nStalls = 0, nDropped = 0;
    auto reportAt = std::chrono::steady_clock::now();
    auto toSteady = [](int64_t ns) {
        return std::chrono::steady_clock::time_point(
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds(ns)));
    };

    // A held game frame whose field and choice are not made yet: its in-betweens go into the queue
    // once they are (polled while the frames due go out).
    struct Pending {
        bool active = false;
        std::vector<uint64_t> stamps;
        uint64_t older = 0, timestamp = 0;
        double span = 0;
        int slot = -1;
        bool stall = false;
    } pending;
    // How long after its first in-between's time stamp each pair was ready (the last ~1.5 s); the
    // offset is the second largest: one outlier costs its pair a display, the game's usual
    // unevenness (NMS: 10-37 of 167 frames over 5 ms later than the offset, 2026-12-15) none.
    std::deque<int64_t> needs;
    const size_t kNeedWindow = 48;
    auto enqueue = [&](std::chrono::steady_clock::time_point readyAt) {
        const int64_t readyNs = std::chrono::duration_cast<std::chrono::nanoseconds>(readyAt.time_since_epoch()).count();
        const int64_t need = readyNs - int64_t(pending.stamps.empty() ? pending.timestamp : pending.stamps.front());
        if (!pending.stall) {
            if (haveOffset && need > offsetNs + int64_t(periodNs / 2)) {
                ++nLate;
            }
            needs.push_back(need);
            if (needs.size() > kNeedWindow) {
                needs.pop_front();
            }
            std::vector<int64_t> sorted(needs.begin(), needs.end());
            std::sort(sorted.begin(), sorted.end());
            offsetNs = sorted.size() >= 4 ? sorted[sorted.size() - 2] : sorted.back();
            haveOffset = true;
        } else if (!haveOffset) {
            offsetNs = need;
            haveOffset = true;
        }
        for (uint64_t stamp : pending.stamps) {
            queue.push_back({ stamp, pending.older, pending.span, pending.slot, false });
        }
        queue.push_back({ pending.timestamp, pending.older, pending.span, pending.slot, true });
        if (pending.stall) {
            // Out now (its time stamp plus the offset has passed: it came late).
            lastSend = std::chrono::steady_clock::now() - period;
        }
        pending.active = false;
    };

    while (!m_bExiting) {
        bool newFrame = false;
        if (queue.empty() && !pending.active) {
            m_newFrameReady.Wait();
            newFrame = true;
        } else {
            for (;;) {
                const auto now = std::chrono::steady_clock::now();
                if (pending.active && m_videoEncoder->PollServerField(false) != 0) {
                    enqueue(now);
                }
                std::chrono::steady_clock::time_point due = now + std::chrono::seconds(1);
                if (!queue.empty()) {
                    due = std::max(toSteady(int64_t(queue.front().stamp) + offsetNs), lastSend + period * 6 / 10);
                    if (now >= due) {
                        break;
                    }
                }
                const auto left = std::chrono::duration_cast<std::chrono::microseconds>(due - now).count();
                // While the field is being made: polled about every 0.1 ms.
                const uint32_t ms = pending.active || left <= 1500 ? 0 : (uint32_t)((left - 1500) / 1000);
                if (m_newFrameReady.Wait(ms)) {
                    newFrame = true;
                    break;
                }
                if (ms == 0) {
                    YieldProcessor();
                }
            }
        }
        if (m_bExiting) {
            break;
        }

        if (!newFrame) {
            if (queue.empty()) {
                continue;
            }
            // The next frame is due.
            const Item item = queue.front();
            queue.pop_front();
            const auto now = std::chrono::steady_clock::now();
            if (!item.real && now > toSteady(int64_t(item.stamp) + offsetNs) + period / 2) {
                // Its display has passed (the game frame came late): left out.
                ++nSkipped;
                continue;
            }
            lastSend = now;
            m_videoEncoder->SetServerFramePair(item.older, item.older + (uint64_t)item.span);
            if (item.real) {
                m_videoEncoder->SendServerFrame(false, 1.0f, item.stamp, item.span, item.slot);
            } else {
                const float t = (float)std::clamp(double(item.stamp - item.older) / item.span, 0.02, 0.98);
                m_videoEncoder->SendServerFrame(true, t, item.stamp, item.span, item.slot);
                ++nInBetweens;
            }
            continue;
        }

        // A new game frame: the last one's field first (its flow is replaced now), then taken
        // (history, optical flow); sent now only without one before.
        if (pending.active) {
            m_videoEncoder->PollServerField(true);
            enqueue(std::chrono::steady_clock::now());
        }
        m_inputReleased = false;
        if (!m_FrameRender->GetTexture()) {
            ReleaseInput();
            continue;
        }
        const uint64_t timestamp = m_targetTimestampNs;
        const auto arrival = m_frameReadyTime;
        const bool hold = lastGameTimestamp != 0 && timestamp > lastGameTimestamp;
        m_videoEncoder->SetHoldNextFrame(hold);
        m_videoEncoder->SetFrameReadyTime(arrival);
        m_videoEncoder->Transmit(m_FrameRender->GetTexture().Get(), m_presentationTime, timestamp, m_scheduler.CheckIDRInsertion());
        m_videoEncoder->SetHoldNextFrame(false);
        ReleaseInput();
        const int slot = m_videoEncoder->LastCapturedSlot();
        // Frames that need the slot just overwritten (its game frame, or it as the older one) are gone.
        if (slot >= 0) {
            const int slots = 3;
            for (auto it = queue.begin(); it != queue.end();) {
                if (it->slot == slot || (it->slot + slots - 1) % slots == slot) {
                    it = queue.erase(it);
                    ++nDropped;
                } else {
                    ++it;
                }
            }
        }
        if (!hold) {
            lastSend = std::chrono::steady_clock::now();
            if (lastGameTimestamp == 0 || timestamp > lastGameTimestamp) {
                lastGameTimestamp = timestamp;
            }
            continue;
        }
        ++nGame;
        const double span = double(timestamp - lastGameTimestamp);
        std::vector<uint64_t> stamps;
        if (m_videoEncoder->ServerFrameTimestamps(lastGameTimestamp, timestamp, stamps)) {
            // Poses closer together than a display (sent twice) count once, none right at the game frames.
            std::vector<uint64_t> kept;
            uint64_t previous = lastGameTimestamp;
            for (uint64_t stamp : stamps) {
                if (stamp >= previous + periodNs * 6 / 10 && stamp + periodNs * 6 / 10 <= timestamp) {
                    kept.push_back(stamp);
                    previous = stamp;
                }
            }
            stamps.swap(kept);
            ++nFromPoses;
        } else {
            stamps.clear();
            for (uint32_t k = 1; k < multiplier; ++k) {
                const uint64_t at = lastGameTimestamp + k * periodNs;
                if (at + periodNs / 2 <= timestamp) {
                    stamps.push_back(at);
                }
            }
            ++nFixed;
        }
        // A stall (loading, a hitch of the game): no in-betweens, the frame goes out now.
        const bool stall = span > 4.0 * multiplier * double(periodNs) || stamps.size() > 4 * multiplier;
        if (stall) {
            stamps.clear();
            ++nStalls;
        }
        pending.active = true;
        pending.stamps = std::move(stamps);
        pending.older = lastGameTimestamp;
        pending.timestamp = timestamp;
        pending.span = span;
        pending.slot = slot;
        pending.stall = stall;
        // Without a field to make (none pending: the D3D11 path, or no flow) at once.
        if (m_videoEncoder->PollServerField(false) != 0) {
            enqueue(std::chrono::steady_clock::now());
        }
        lastGameTimestamp = timestamp;

        const auto now = std::chrono::steady_clock::now();
        if (now - reportAt >= std::chrono::seconds(5)) {
            reportAt = now;
            Info(
                "Server frame interpolation clock: %u game frames (%u with the in-betweens from the poses, %u at fixed steps), %u in-betweens sent, %u left out (display passed), %u dropped (slot reused), %u late game frames, %u stalls, offset %.1f ms\n",
                nGame, nFromPoses, nFixed, nInBetweens, nSkipped, nDropped, nLate, nStalls, double(offsetNs) / 1e6
            );
            nGame = nFromPoses = nFixed = nInBetweens = nSkipped = nDropped = nLate = nStalls = 0;
        }
    }
}

void CEncoder::ReleaseInput() {
    // Once per frame: m_encodeFinished is an auto-reset event, so a second Set would let the
    // present thread compose over a frame this thread has not copied yet.
    if (!m_inputReleased) {
        m_inputReleased = true;
        m_encodeFinished.Set();
    }
}

void CEncoder::Stop() {
    m_bExiting = true;
    m_newFrameReady.Set();
    Join();
    m_FrameRender.reset();
}

void CEncoder::NewFrameReady() {
    m_frameReadyTime = std::chrono::steady_clock::now();
    m_encodeFinished.Reset();
    m_newFrameReady.Set();
}

void CEncoder::WaitForEncode() { m_encodeFinished.Wait(); }

void CEncoder::OnStreamStart() { m_scheduler.OnStreamStart(); }

void CEncoder::OnPacketLoss() { m_scheduler.OnPacketLoss(); }

void CEncoder::InsertIDR() { m_scheduler.InsertIDR(); }

void CEncoder::CaptureFrame() { }
