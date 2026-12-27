# PyroWave streaming for ALVR on Apple Vision Pro — project overview

This file is identical in all three repositories of the project, so that whoever lands in
one of them sees the whole picture first. State: 2026-12-27.

The settings in use, and recommended, are at the end:
[Recommended settings](#recommended-settings).

## What this is

[ALVR](https://github.com/alvr-org/ALVR) streams VR from a Windows PC to a headset. This
project adds [PyroWave](https://github.com/Themaister/pyrowave) as a video codec for the
Apple Vision Pro client on a wired LAN. PyroWave is an intra-only wavelet codec that runs
entirely on the GPU (Vulkan compute on the PC, Metal on the headset). It trades bandwidth for
latency: the encode takes about a millisecond of GPU time, at bitrates around a gigabit per
second and more.

Around the codec the project has grown to:

- **Client frame interpolation, 2x and 3x**: the game renders 50 or 33.3 frames per second, the
  headset shows 100. The motion comes from NVIDIA Optical Flow on the streamer.
- **Foveated rendering in the games** (variable rate shading), a lens mask and upscaling, through
  a DLL loaded into OpenVR and OpenXR games, with a profile per game.
- **ALVR-Host**: runs the streamer without SteamVR, with a game launcher ("ALVR Home") in the headset.
- Lower latency on both ends: stripe pipelining, late frame pickup, a controlled send time of the
  head pose.

Typical format today: 6240x4992 per eye rendered, 7040x2496 encoded for both eyes together
(foveated encoding), 4:2:0, at most 2 bits per pixel, 50 fps shown at 100 Hz (2x). That is
2.7-3.4 MB per frame and 1.1-1.4 Gbps.

## The three repositories

| Repository | Based on | What it holds |
|---|---|---|
| `ALVR-PyroWave` (streamer) | ALVR 20.14.1 | Windows streamer: encoder, motion vectors, foveation DLL, ALVR-Host, dashboard |
| `alvr-visionos-pyrowave` (client app) | alvr-visionos | visionOS app: vendored PyroWave Metal decoder, renderer, frame interpolation |
| `alvr-client-core-pyrowave` (client core) | ALVR 20.14.1 | ALVR's Rust client core, the `ALVR` submodule of the app |

Streamer and client core are both ALVR 20.14.1, so the protocol matches. The streamer and the
app must use PyroWave from the same upstream commit (the bitstream is still a draft upstream):
`89f7e47d4abbf650c91fae766728af866c5e32a0`. The patches in `pyrowave-patches/` only touch the
encoder, the bitstream stays the same.

ALVR-Host needs an OpenXR runtime of its own for the games (based on VirtualDesktop-OpenXR) and
OpenComposite for OpenVR games. Both are separate projects, not part of these three repositories.

## Data path

PyroWave upstream decodes a frame only once all of it has arrived. This project adds stripe
pipelining on both ends, so the headset decodes a frame while the rest of it is still on the
wire:

```
Game frame, from SteamVR or ALVR-Host (D3D11, RGBA8)
  -> FrameRender (composition, upscaling, color correction, foveated encoding)
  -> VideoEncoderPyroWave: CopyResource into a texture shared with Vulkan (NT handle),
     signal a shared D3D11 fence (odd values)
  -> PyroWave Vulkan: waits on the fence, RGB -> YCbCr BT.709 full range, DWT, rate control,
     packing; signals the fence (even values); D3D11 waits on it before the next copy
  -> PyroWaveMotion, submitted right after the encode: NVIDIA Optical Flow of this frame against
     the one before, checked and averaged to one vector per 16x16 pixels
  -> plan_packets (PyroWaveStripes.h): the coded 32x32 blocks, re-ordered by stripe, planned
     into packets of one UDP datagram each; every packet = prefix + frame header + whole blocks
  -> write_packets, in pieces of ~256 KB: each piece is written and queued to the send thread
     right away, so the first stripes are on the wire while the rest is still being written.
     Between the pieces the motion vectors go out as soon as they are ready, then the motion
     choice, then the HUD mask
  -> stream socket (Windows): many datagrams per send call via UDP segmentation offload
  -> client core: reassembles each datagram, hands it to the app without waiting for a frame
  -> PyroWave Metal decoder: uploads the packets, runs dequantisation and the iDWT for every
     stripe that is complete, the last step when the last packet is in
  -> renderer: a new frame, or an in-between made from it with the motion, reprojected to the
     current head pose
```

### Stripes

The picture is cut into stripes of `stripe_height` luma rows (default 64: 39 stripes at
7040x2496). One tile of the iDWT at level L turns 16 coefficient rows of each band into 32 rows
of the next finer level and reads 2 more rows on each side. From that, `PyroWaveStripes.h`
computes, for the first N rows of the picture, how many coefficient rows every level needs, and
assigns each block to the first stripe that needs it. Stripe 0 carries the coarse levels. The
same header, byte for byte, is `pyrowave_stripes.hpp` in the client.

### Wire format

- Codec: `CodecType::PyroWave = 3` (`ALVR_CODEC_PYROWAVE` in the streamer's C++,
  `ALVR_CODEC_PYRO_WAVE` in the client's C header). The streamer only picks it when the
  client sets the capability `encoder_pyrowave`; otherwise it falls back to HEVC.
- Decoder config (what SPS/PPS are for H.264): `PyroWaveStripes::StreamConfig`, 32 bytes little
  endian: magic `PYRW` (0x57525950), version 2, width, height, chroma (0 = 4:2:0,
  1 = 4:4:4), color (0 = BT.709 full range SDR), stripe height, frame size limit. Sent before
  the first frame and again with every IDR the streamer's scheduler asks for.
- Video packets: `PyroWaveStripes::PacketPrefix` (stripe, stripe count, packet index, packet
  count, data bytes; 16 bytes), then a PyroWave start-of-frame header, then whole coded blocks
  of that stripe. Packets are in stripe order and never span stripes. The packet size is
  Connection > Packet size minus the socket's shard prefix and the video header, so each is one
  datagram (a single coded block larger than that is still one packet, which the socket splits).
- Motion packets, extra packets of the frame, recognised by their magic: the vectors (version 2,
  steps of 1/8 pixel), the motion choice per 8x8 pixels (version 2, run-length coded) and the
  game's HUD mask with the HUD's own motion (version 1).
- Every frame is intra coded and reported as an IDR. A lost packet stops the stripe pipeline at
  that point; the frame is finished when its last packet or the next frame arrives, with the
  missing blocks decoded as zero (blurred). Frames missing more than 10% of their packets are
  dropped.

### Rate control

Bits per pixel is an upper bound for every frame, not a target. Two extensions of the encoder
(`pyrowave-patches/`) make better use of it:

- **Quality target** (0004): also leaves out detail that costs more bytes than it adds quality, so
  frames that are easy to code come out smaller. At 52, No Man's Sky cockpit scenes took 1.2-1.3
  instead of 2.0 bits per pixel; ground scenes were unchanged.
- **Weight detail for the headset** (0006, with upstream's fixes in 0005): the visibility of detail is
  weighted for the headset's pixels per degree instead of a PC monitor's. At the same size 2 to 3 dB
  more brightness detail, offline on game recordings.

## Frame interpolation

The streamer sends three things with every frame, all optional:

1. **Motion vectors**, one per 16x16 pixels, from NVIDIA Optical Flow at quarter resolution, checked
   forward and backward, against their surroundings and for repetitive patterns.
2. **The motion choice** per 8x8 pixels: follow the vector, the head rotation only, no motion (HUD
   fixed to the view), or the motion of the plane found from stereo depth.
3. **The HUD mask from the game**, where a game leaves its HUD in the picture's alpha channel (No
   Man's Sky under ALVR-Host does), with the HUD's own motion.

With "Predict with Streamer Vectors" the headset shows a new frame at once and moves it forward for
the displays until the next one, along the motion *to* the next frame, whose vectors arrive before
its picture. What keeps that even, each a switch in the app:

- the content moves on by exactly the time between two displays (Content Clock Follows the Displays),
- frames that are ready too early wait (Hold Early Frames),
- the head pose is sent early enough for the real motion to be there (Wait for the Real Motion),
- the time kept free for rendering stays below one display (2x/3x: Short Time Reserve).

Measured live on 2026-12-27, 100 Hz, while playing (without loading and leaving the game):

| | displays | stood still | jumped | in-betweens with the real motion | latency p50 |
|---|---|---|---|---|---|
| 2x, Aces of Thunder | 18450 | 0 | 0 | 89 % | 72 ms |
| 2x, No Man's Sky | 7200 | 2 | 15 | 78 % | 75 ms |
| 3x, No Man's Sky | 6750 | 0 | 8 | 98 % | 95 ms |

While a game loads or ends it delivers no frames for a while, and the picture then stands still.

"Server frame interpolation" (the streamer makes and sends the in-betweens itself) exists as an
alternative, but costs bandwidth and latency; it is off here.

## Building

### Streamer (Windows)

`build_windows.ps1` in the streamer repository does all of it, by default under `C:\Temp`:

```
powershell -ExecutionPolicy Bypass -File build_windows.ps1
```

It clones or updates the streamer and PyroWave (at the pinned commit), applies
`pyrowave-patches/`, builds PyroWave's DLL with Visual Studio 2022, fills `deps\windows\pyrowave`
(see `deps/windows/pyrowave/README.md`) and runs
`cargo xtask build-streamer --release --keep-config`. Needs Git for Windows, Visual Studio 2022
with C++, CMake 3.27+ and Rust. On a machine that never built ALVR add `-PrepareDeps` (installs
LLVM for bindgen via Chocolatey; it wipes `deps\windows`, so the script runs it before filling the
PyroWave folder).

Always build with `--keep-config`: without it the build deletes `session.json`, i.e. all settings
and the headset's pairing. The build log must contain `Building with the PyroWave encoder`; the
streamer is in `build\alvr_streamer_windows` of the repository.

The build includes the foveation DLL and ALVR-Host; `alvr/server_openvr/foveation/build.bat` and
`alvr/server_openvr/host/build.bat` build just those.

### Client (macOS, for Apple Vision Pro)

`deploy_pyrowave.sh` in the app repository, in a GUI Terminal window (code signing needs the
unlocked login keychain):

```
bash deploy_pyrowave.sh
```

It clones or updates the app with its `ALVR` submodule (the client core repository), rebuilds the
client core framework with `build_and_repack.sh` (`SKIP_CORE=1` reuses the last one), builds the app
for visionOS, installs and launches it. DEVICE_UDID and BUNDLE_ID have to fit the headset and the
signing team.

## Latency

`Latency, ms p50/p95 ...` in the streamer's log splits the total every 5 s. Medians of the runs above
(p50, ms):

| | total | game | encoding | network | decode | frame buffering | client compositor | vsync queue |
|---|---|---|---|---|---|---|---|---|
| 2x, Aces of Thunder | 72 | 27 | 6 | 4 | 5 | 4 | 3 | 23 |
| 2x, No Man's Sky | 75 | 27 | 6 | 3 | 5 | 8 | 3 | 23 |
| 3x, No Man's Sky | 95 | 37 | 8 | 3 | 5 | 16 | 3 | 22 |

- **game** contains a whole frame period of the game (20 ms at 2x, 30 ms at 3x).
- **frame buffering** (decoded, waiting for the pickup) is partly intended with frame interpolation:
  "Wait for the Real Motion" and "Head Room" keep that much in hand.
- **vsync queue** contains visionOS's fixed 17.7 ms from the rendering deadline to the display.
- **network** is not measured but the total minus every measured stage, so it also holds any queue
  nothing else counts.

Without frame interpolation, at 90 fps, the total was 40-42 ms under light and 47-51 ms under game load
(September 2026, 4288x1664, 4 bits per pixel).

What the settings do:

- **Single Frame Buffer** (app): always the newest decoded frame. PyroWave frames are all intra
  coded, so dropping one is harmless.
- **Late Frame Pickup** (app): picks the video frame just before visionOS's rendering deadline, with a
  margin that adjusts itself.
- **Tracking Send Phase** (app): sends the head pose as late in the display cycle as the stream
  allows. Needs "Phase-lock frame pacing to headset" on and "aim frames at the headset pickup" off in the
  streamer; both would steer the same thing.
- **Phase-lock frame pacing to headset** (streamer): aligns the virtual vsync with the arrival of the
  head poses, so the phase between the two clocks does not vary by session.

## Logs

- Streamer, `session_log.txt`: lines starting with `PyroWave` (frame rate, bitrate, timing of every stage,
  GPU passes, motion vectors), `Latency`, `Frame pacing`, `Machine load` (CPU, GPU and GPU ms per
  frame) and `Video send`, every 5 s. ALVR-Host writes `alvr_host.log` next to it.
- App, `Documents/pyrowave_debug.log`, every 450 displays: `smoothness` (how far the content moved with
  each display, and why it stood still or jumped), `real motion`, `late frame pickup`, `GPU split`,
  `frame timing`. It starts anew with every start of the app; the run before is kept in
  `pyrowave_debug.prev.log`, older ones are gone.

Tests that need no GPU: `alvr/server_openvr/cpp/tools/pyrowave_stripes_test` (stripe schedule and
packet path against PyroWave's own parser) and `cargo test -p alvr_sockets`.

## Known limits

- **100 Hz.** visionOS switches the display to 100 Hz, whatever the app asks for, when the cameras
  detect 50 Hz flicker from artificial light. A 90 fps stream then drifts through the display cycle.
  Streaming for 100 Hz (Preferred FPS 100) avoids that; daylight or flicker-free lamps do too. The app logs
  the switch ("Frame rate: ...").
- **Bandwidth.** Bits per pixel times the encoded size has to fit the link. A USB 5GbE adapter manages
  roughly 3.2-3.5 Gbps. Above that a queue builds up in the network stack, without any lost frame, and
  the latency grows. A bounded "Streamer send buffer size" (Custom) makes an overload drop frames instead.
- **The game's GPU time.** The GPU has 20 ms per frame at 2x and 30 ms at 3x at 100 Hz. `Machine load` shows
  what is used of it; No Man's Sky takes 15-17 ms at the settings below.
- **HUD and text.** Areas that only the next frame shows cannot be filled in an in-between, and a HUD drawn
  over a moving background is hard to separate where the game gives no mask.
- PyroWave has no HDR here, and there is no Linux streamer.
- NVIDIA only for the motion vectors (optical flow unit) and foveated rendering.

## Recommended settings

These are the values in use on 2026-12-27, read from the streamer's `session.json` and the app's
settings file, and those of the measurements above. The setup: Vision Pro at 100 Hz, wired LAN, RTX 5090. On
a slower GPU start with a lower resolution. **Bold** values differ from the default.

The tables hold the settings this project adds. The original ALVR settings they rely on are in tables of
their own.

### Streamer: Video

**Encoder > PyroWave** (with Video > Preferred codec: **PyroWave**, a choice this project adds)

| Setting | Value | Default |
|---|---|---|
| Bits per pixel | **2.0** | 3.0 |
| Stripe height | 64 | 64 |
| Full resolution chroma (4:4:4) | off | off |
| 16-bit intermediate planes | on | on |
| High priority GPU queue | on | on |
| Quality target | **on, 52** | off (52) |
| Weight detail for the headset | on | on |

**Client frame interpolation**

| Setting | Value | Default |
|---|---|---|
| Frame generation | **2x** (or 3x, nothing else changes) | Off |
| Send motion vectors | **on** | off |
| Send motion choice | on | on |
| Motion choice: compare edges (HUD and text) | on | on |
| Motion choice: text with an unsure vector stays rigid | **off** | on |
| Motion choice: one per generated frame (3x) | on | on |
| Motion vectors: optical flow level | **Fast** | Slow |
| Motion vectors: check both directions | on | on |
| Motion vectors: quarter resolution | **on** | off |
| Motion vectors: optical flow grid | 4 | 4 |
| Motion vectors: check against the surroundings | on | on |
| Motion vectors: check repetitive patterns | on | on |
| Motion vectors: cut below | 30 % | 30 % |
| Motion vectors: cells follow their surroundings' surface | **off** | on |
| Motion vectors: from the game when available (parked) | **on**, without effect in this build | off |
| Motion vectors: take head rotation out first | off | off |
| Motion vectors: head rotation as hint | off | off |
| Motion vectors: planes from stereo depth | **on** | off |
| HUD mask from the game | on | on |

**Server frame interpolation**: Frame generation Off (default). Without effect then: Method Interpolation, Use
motion choice on, In-betweens in the game frame's view on (all default).

**Frame pacing**

| Setting | Value | Default |
|---|---|---|
| Phase-lock frame pacing to headset | on | on |
| Phase-lock: aim frames at the headset pickup (experimental) | off | off |

**Encoder > NVENC**, only for HEVC, H.264 and AV1, without effect with PyroWave

| Setting | Value | Default |
|---|---|---|
| Foveated QP map | **on**, center **-6**, edge **+4** | off (-4, +3) |
| Encode eyes separately | off | off |
| MV-HEVC (both eyes in one stream, experimental) | off | off |

**Original ALVR settings these values rely on**

| Setting | Value |
|---|---|
| Preferred FPS | 100 (the rate the headset shows; the game renders a half of it at 2x, a third at 3x) |
| Transcoding and emulated headset view resolution | Absolute, 6262x5020 (6240x4992 after rounding), both the same |
| Foveated encoding | on: center size 0.45 x 0.40, center shift 0.40 / 0.10, edge ratio 5 / 6 |
| HDR, 10 bit | off |
| Connection > Packet size | 32768 (default 1400) |
| Connection > Streamer send buffer size | Custom, 8000000 bytes (about two to three frames) |
| UDP: hand Windows many packets per send call (this project's, Connection) | on (default) |
| Color correction, client-side foveation, client-side post-processing, client upscaling | off |

### Streamer: Rendering

The whole tab is this project's. Its values apply to every game without a profile of its own (tab
"Profiles").

| Setting | Value | Default |
|---|---|---|
| Foveated rendering (global) | **on** | off |
| Area | Radial | Radial |
| Inner / middle / outer radius | 0.30 / 0.40 / 0.50 | 0.30 / 0.40 / 0.50 |
| Keep horizontal resolution in the first ring | on | on |
| Center shift X / Y | 0 / 0 | 0 / 0 |
| Coarsest shading | 4x4 | 4x4 |
| Eye order override | empty (guessed) | empty |
| Upscaling (global) | **off** | on |
| Lens mask | **on**, radius **1.25** | off (1.30) |
| Lens mask: also through the DLL | on | on |

- Upscaling's values wait unused at their defaults: FSR, render scale 0.80, sharpness 0.70, radius 0.60, sharper
  textures on at strength 1.00.
- Games that draw nothing or flicker at 4x4 need a profile with Coarsest shading 2x2 (DOOM VFR).

### App: Advanced Settings

| Setting | Value | Default |
|---|---|---|
| Single Frame Buffer | on | on |
| Late Frame Pickup | on | on |
| Late Frame Pickup: In-Betweens Start Early | on | on |
| Tracking Send Phase | on | on |
| Tracking Send Phase: Head Room | **2.50 ms** | 0.25 ms |
| Smooth Head Prediction | on | on |
| Frame Interpolation | **on** | off |
| Interpolation: Use Server Motion Vectors | on | on |
| Interpolation: Predict with Streamer Vectors | **on** | off |
| Predict: Content Clock Follows the Displays | on | on |
| Predict: Wait for the Real Motion | on | on |
| 2x/3x: Short Time Reserve | on | on |
| Predict: Hold Early Frames | **on** | off |
| Interpolation: Motion of the Previous Frame When Late | on | on |
| Interpolation: Decode After the In-Between (Test) | off | off |
| Interpolation: Blend Both Frames | off | off |
| Interpolation: Motion Choice from Streamer | on | on |
| Interpolation: Fill Covered Areas from the Previous Frame | **off** | on |
| Interpolation: HUD Mask (Test) | **on** | off |
| HUD Mask: Show (Debug) | off | off |
| Late Frames: Carry Motion Forward | **2.00** | 0.50 |
| Interpolation Buffer | **Auto** (without effect while Predict is on) | Off |
| Interpolation: Choose Motion per Pixel | off (Candidates 3, Samples 2x2) | off (3, 2x2) |
| Max Render Quality | **on** | off |
| Video Filter | Bilinear | Bilinear |
| Sharpen | off (Strength **0.30**) | off (0.50) |

**Original settings of the app on the same page**

| Setting | Value | Default |
|---|---|---|
| RealityKit renderer | off (needed: everything above is for the Metal renderer) | off |
| Enable Chroma Keyed Passthrough | off (its color and distances are unused) | off |
| Force visionOS 1.x eye tracking | off | off |
| Use Spatial Persona for Face Tracking (Beta) | off | off |
| Show Face Tracking Debug View (Beta) | off | off |
| Enable progressive mode | off | off |
| Dismiss this window on entry | on | on |
| FoV Scale | **0.97** (a little sharper, at the cost of some field of view; a matter of taste) | 1.00 |
| Target hand prediction at round-trip latency | off | off |
| Proximity Chaperone | off | off |
| Performance HUD | off | off |

"Stream refresh rate" on the app's main page stays at "Default", so the streamer's Preferred FPS decides.
