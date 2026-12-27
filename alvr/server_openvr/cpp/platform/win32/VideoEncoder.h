#pragma once

#include "NvEncoderD3D11.h"
#include "shared/d3drender.h"
#include <chrono>
#include <functional>
#include <memory>
#include <vector>

class VideoEncoder {
public:
    virtual void Initialize() = 0;
    virtual void Shutdown() = 0;

    virtual void Transmit(
        ID3D11Texture2D* pTexture,
        uint64_t presentationTime,
        uint64_t targetTimestampNs,
        bool insertIDR
    ) = 0;

    // Server frame interpolation. Hold: the next Transmit takes the frame (history, optical flow)
    // but does not send it yet. SendServerFrame: a frame in between (generated, t as in
    // ServerFrameGen::Make) or the held game frame, encoded and sent with this time stamp (the
    // display it is for). False: this encoder cannot.
    virtual void SetHoldNextFrame(bool hold) { (void)hold; }
    // spanNs: the game frame interval t is measured in (the time stamp may move to a pose's).
    // slot: the history slot of the pair's newer game frame (LastCapturedSlot after its Transmit);
    // -1 the newest.
    virtual bool SendServerFrame(bool generated, float t, uint64_t targetTimestampNs, double spanNs, int slot = -1) {
        (void)generated; (void)t; (void)targetTimestampNs; (void)spanNs; (void)slot;
        return false;
    }
    // The game frames' time stamps of the pair the next SendServerFrame belongs to (its poses).
    virtual void SetServerFramePair(uint64_t olderNs, uint64_t newerNs) { (void)olderNs; (void)newerNs; }
    // Server frame interpolation: the field and choice of the last held game frame's pair. -1 none
    // pending, 0 not ready yet (wait false), 1 done (made or not: its in-betweens can go).
    virtual int PollServerField(bool wait) { (void)wait; return -1; }
    // The history slot the last game frame went to (server frame interpolation); -1 none.
    virtual int LastCapturedSlot() const { return -1; }

    // The time stamps of the displays the headset sent poses for strictly between two game frames'
    // (server frame interpolation's in-betweens). False: not known.
    virtual bool ServerFrameTimestamps(uint64_t olderNs, uint64_t newerNs, std::vector<uint64_t>& out) {
        (void)olderNs; (void)newerNs; (void)out;
        return false;
    }

    // When the frame handed to the next Transmit was composed (CEncoder::NewFrameReady), for
    // encoders that report their latency split. Called on the encoder thread before Transmit.
    virtual void SetFrameReadyTime(std::chrono::steady_clock::time_point) { }

    // Called on the present thread right before FrameRender records the composition of the next
    // frame, for encoders that time it on the GPU.
    virtual void BeforeFrameRender() { }

    // Set by CEncoder before the first Transmit.
    void SetInputReleasedCallback(std::function<void()> callback) {
        m_inputReleased = std::move(callback);
    }

protected:
    // An encoder may call this from Transmit once it no longer uses the composed texture or the
    // D3D11 context, so the present thread can compose the next frame while this one is still
    // encoded and sent. CEncoder releases the input after Transmit otherwise.
    void ReleaseInput() {
        if (m_inputReleased) {
            m_inputReleased();
        }
    }

private:
    std::function<void()> m_inputReleased;
};
