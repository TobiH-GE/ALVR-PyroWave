#pragma once

#include "ALVR-common/packet_types.h"
#include "openvr_driver_wrap.h"

#include <list>
#include <mutex>
#include <optional>
#include <vector>

class PoseHistory {
public:
    struct TrackingHistoryFrame {
        uint64_t targetTimestampNs;
        FfiDeviceMotion motion;
        vr::HmdMatrix34_t rotationMatrix;
    };

    void OnPoseUpdated(uint64_t targetTimestampNs, FfiDeviceMotion motion);

    std::optional<TrackingHistoryFrame> GetBestPoseMatch(const vr::HmdMatrix34_t& pose) const;
    // Return the most recent pose known at the given timestamp
    std::optional<TrackingHistoryFrame> GetPoseAt(uint64_t timestampNs) const;
    // The time stamp of the received pose nearest to timestampNs, within maxDistanceNs (server frame
    // interpolation: the headset finds a frame's pose only by its exact time stamp).
    std::optional<uint64_t> NearestTimestamp(uint64_t timestampNs, uint64_t maxDistanceNs) const;
    // The time stamps of the received poses strictly between olderNs and newerNs, ascending (server
    // frame interpolation: one frame for each display the headset sent a pose for).
    std::vector<uint64_t> TimestampsBetween(uint64_t olderNs, uint64_t newerNs) const;

    void SetTransform(const vr::HmdMatrix34_t& transform);

private:
    mutable std::mutex m_mutex;
    std::list<TrackingHistoryFrame> m_poseBuffer;
    vr::HmdMatrix34_t m_transform
        = { { { 1.0, 0.0, 0.0, 0.0 }, { 0.0, 1.0, 0.0, 0.0 }, { 0.0, 0.0, 1.0, 0.0 } } };
    bool m_transformIdentity = true;
};
