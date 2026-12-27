use alvr_common::{
    DebugGroupsConfig, DebugGroupsConfigDefault, LogSeverity, LogSeverityDefault,
    LogSeverityDefaultVariant, ALVR_VERSION,
};
use alvr_system_info::{ClientFlavor, ClientFlavorDefault, ClientFlavorDefaultVariant};
use bytemuck::{Pod, Zeroable};
use serde::{Deserialize, Serialize};
use settings_schema::{
    ArrayDefault, DictionaryDefault, OptionalDefault, SettingsSchema, Switch, SwitchDefault,
    VectorDefault,
};

include!(concat!(env!("OUT_DIR"), "/openvr_property_keys.rs"));

pub enum OpenvrPropType {
    Bool,
    Float,
    Int32,
    Uint64,
    Vector3,
    Double,
    String,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, Debug)]
pub struct OpenvrProperty {
    pub key: OpenvrPropKey,
    pub value: String,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
#[schema(gui = "button_group")]
pub enum FrameSize {
    Scale(#[schema(gui(slider(min = 0.25, max = 2.0, step = 0.01)))] f32),

    Absolute {
        #[schema(gui(slider(min = 32, max = 8192, step = 32)))]
        width: u32,
        #[schema(gui(slider(min = 32, max = 8192, step = 32)))]
        height: Option<u32>,
    },
}

#[repr(u32)]
#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
pub enum OpticalFlowPerfLevel {
    Slow = 5,
    Medium = 10,
    Fast = 20,
}

// Server frame interpolation: how many frames the streamer sends per frame the game renders.
#[derive(SettingsSchema, Serialize, Deserialize, Clone, Copy, PartialEq)]
pub enum ServerFrameGeneration {
    #[schema(strings(display_name = "Off"))]
    Off,
    #[schema(strings(display_name = "2x"))]
    X2,
    #[schema(strings(display_name = "3x"))]
    X3,
}

// How the streamer makes the frames in between.
#[derive(SettingsSchema, Serialize, Deserialize, Clone, Copy, PartialEq)]
#[schema(gui = "button_group")]
pub enum ServerFrameGenerationMethod {
    #[schema(strings(display_name = "Interpolation"))]
    Interpolation,
    #[schema(strings(display_name = "Extrapolation (faster)"))]
    Extrapolation,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
#[schema(collapsible)]
pub struct ServerFrameInterpolationConfig {
    #[schema(strings(
        display_name = "Frame generation",
        help = "Off: as before. 2x: the game at half of Preferred FPS (50 fps for 100 Hz), one frame sent in between each two. 3x: a third (33.3 fps for 100 Hz), two in between."
    ))]
    pub frame_generation: ServerFrameGeneration,

    #[schema(strings(
        help = r#"How the frames in between are made, from the game's last two frames and the optical flow this PC measures between them (NVIDIA Optical Flow, switched on with this):
Interpolation: frames between the game's last two; per pixel the motion is used only where it explains both frames better than no motion, and where they disagree the newer frame is taken alone. Smoothest; the game's frame goes out after its in-betweens: one display period (2x) or two (3x) more latency (head rotation stays instant, the headset reprojects every frame).
Extrapolation (faster): the game's frame goes out at once and the frames after it carry its motion on. No extra latency; guesses more where something comes out from behind an object."#
    ))]
    pub method: ServerFrameGenerationMethod,

    #[schema(strings(
        display_name = "Use motion choice",
        help = r#"Interpolation: the frames in between are made the way the headset makes its own (Client frame interpolation): from the checked motion field and the motion choice per 8x8 pixels (the field, head rotation only, or no motion, compared on edges), with the older frame where the newer one covers something. Text, logos and HUD stay steadier. Made on this PC independently of Client frame interpolation's "Send motion choice"; nothing extra is sent. Off: the optical flow is used directly (the method before)."#
    ))]
    pub motion_choice: bool,

    #[schema(strings(
        display_name = "In-betweens in the game frame's view",
        help = r#"With "Use motion choice": each frame in between is made in the view of the game frame before it and the headset reprojects it from that frame's pose, exactly as it does the game's frames and as Client frame interpolation does. Text and logos on still surfaces then stay as sharp and steady as on the game's frames. Off: the head rotation is estimated into each frame in between (its own display's pose). Needs a headset build from 2026-12-15 on: an older one draws these frames fixed to the head."#
    ))]
    pub game_frame_view: bool,
}

// How many frames the headset shows per frame the game renders (Video -> Frame interpolation).
#[derive(SettingsSchema, Serialize, Deserialize, Clone, Copy, PartialEq)]
pub enum FrameGeneration {
    #[schema(strings(display_name = "Off"))]
    Off,
    #[schema(strings(display_name = "2x"))]
    X2,
    #[schema(strings(display_name = "3x"))]
    X3,
}

#[repr(u32)]
#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
pub enum OpticalFlowGrid {
    #[schema(strings(display_name = "4 (one vector per 4x4 texels, recommended)"))]
    Texels4 = 4,
    #[schema(strings(display_name = "2 (one vector per 2x2 texels)"))]
    Texels2 = 2,
    #[schema(strings(display_name = "1 (one vector per texel)"))]
    Texels1 = 1,
}

#[repr(u32)]
#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
pub enum EncoderQualityPreset {
    Quality = 0,
    Balanced = 1,
    Speed = 2,
}

#[repr(u32)]
#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
pub enum EncoderQualityPresetNvidia {
    P1 = 1,
    P2 = 2,
    P3 = 3,
    P4 = 4,
    P5 = 5,
    P6 = 6,
    P7 = 7,
}

#[repr(u32)]
#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
pub enum NvencTuningPreset {
    HighQuality = 1,
    LowLatency = 2,
    UltraLowLatency = 3,
    Lossless = 4,
}

#[repr(u32)]
#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
pub enum NvencMultiPass {
    Disabled = 0,
    #[schema(strings(display_name = "1/4 resolution"))]
    QuarterResolution = 1,
    FullResolution = 2,
}

#[repr(u32)]
#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
pub enum NvencAdaptiveQuantizationMode {
    Disabled = 0,
    Spatial = 1,
    Temporal = 2,
}

#[repr(u8)]
#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
#[schema(gui = "button_group")]
pub enum RateControlMode {
    #[schema(strings(display_name = "CBR"))]
    Cbr = 0,
    #[schema(strings(display_name = "VBR"))]
    Vbr = 1,
}

#[repr(u8)]
#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
#[schema(gui = "button_group")]
pub enum EntropyCoding {
    #[schema(strings(display_name = "CAVLC"))]
    Cavlc = 1,
    #[schema(strings(display_name = "CABAC"))]
    Cabac = 0,
}

/// Except for preset, the value of these fields is not applied if == -1 (flag)
#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
#[schema(collapsible)]
pub struct NvencConfig {
    #[schema(strings(
        help = "P1 is the fastest preset and P7 is the preset that produces better quality. P6 and P7 are too slow to be usable."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub quality_preset: EncoderQualityPresetNvidia,
    #[schema(flag = "steamvr-restart")]
    pub tuning_preset: NvencTuningPreset,
    #[schema(strings(
        help = "Reduce compression artifacts at the cost of small performance penalty"
    ))]
    #[schema(flag = "steamvr-restart")]
    pub multi_pass: NvencMultiPass,
    #[schema(strings(
        help = r#"Spatial: Helps reduce color banding, but high-complexity scenes might look worse.
Temporal: Helps improve overall encoding quality, very small trade-off in speed."#
    ))]
    #[schema(flag = "steamvr-restart")]
    pub adaptive_quantization_mode: NvencAdaptiveQuantizationMode,
    #[schema(flag = "steamvr-restart")]
    pub low_delay_key_frame_scale: i64,
    #[schema(flag = "steamvr-restart")]
    pub refresh_rate: i64,
    #[schema(flag = "steamvr-restart")]
    pub enable_intra_refresh: bool,
    #[schema(flag = "steamvr-restart")]
    pub intra_refresh_period: i64,
    #[schema(flag = "steamvr-restart")]
    pub intra_refresh_count: i64,
    #[schema(flag = "steamvr-restart")]
    pub max_num_ref_frames: i64,
    #[schema(flag = "steamvr-restart")]
    pub gop_length: i64,
    #[schema(flag = "steamvr-restart")]
    pub p_frame_strategy: i64,
    #[schema(flag = "steamvr-restart")]
    pub rate_control_mode: i64,
    #[schema(flag = "steamvr-restart")]
    pub rc_buffer_size: i64,
    #[schema(flag = "steamvr-restart")]
    pub rc_initial_delay: i64,
    #[schema(flag = "steamvr-restart")]
    pub rc_max_bitrate: i64,
    #[schema(flag = "steamvr-restart")]
    pub rc_average_bitrate: i64,
    #[schema(flag = "steamvr-restart")]
    pub enable_weighted_prediction: bool,
    #[schema(strings(
        display_name = "Foveated QP map",
        help = r#"Only for NVENC with HEVC or AV1, and only with foveated encoding on (H.264, AMF and software encoding ignore it).
Moves bits from the compressed edge into the full resolution center of each eye, at the same bitrate: the center is quantized finer, the edge coarser."#
    ))]
    #[schema(flag = "steamvr-restart")]
    pub foveated_qp_map: Switch<FoveatedQpMapConfig>,
    #[schema(strings(
        display_name = "Encode eyes separately",
        help = r#"Only for NVENC with HEVC or H.264 (AV1 ignores it) and the visionOS client of this fork.
Encodes the left and the right eye's half with an encoder each, at the same time, and sends the left half first: the headset decodes each half as soon as it is in, so the left one decodes while the right one is still on the way. Each half gets half the bitrate."#
    ))]
    #[schema(flag = "steamvr-restart")]
    pub split_eyes: bool,
    #[schema(strings(
        display_name = "MV-HEVC (both eyes in one stream, experimental)",
        help = r#"Only for NVENC with HEVC, on GPUs whose driver offers it (Video Codec SDK 13: RTX 50, RTX 40), and the visionOS client of this fork.
Encodes the right eye's half as a second view that is predicted from the left one (multiview HEVC, as Apple's spatial videos): measured 10-19 % less data at the same quality on short sequences, likely 5-15 % in a game.
While on, "Encode eyes separately" has no effect (both views go through one encoder, one after the other, and arrive together), and NVENC uses its "High Quality" tuning instead of the one set here, without lookahead, 2-pass or split encoding (NVENC offers MV-HEVC only like that). The bitrate set above is the whole stream's, each view gets half of it (NVENC applies it per view). The foveated QP map is applied per view; the streamer logs whether NVENC accepts it. Off: everything as before."#
    ))]
    #[schema(flag = "steamvr-restart")]
    pub mv_hevc: bool,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
pub struct FoveatedQpMapConfig {
    #[schema(strings(
        display_name = "Center QP offset",
        help = "Added to the QP the rate control chooses, in the full resolution center. Negative: finer, more bits. In HEVC QP steps (6 steps halve the quantizer step); AV1 gets 5 times the value on its finer scale."
    ))]
    #[schema(gui(slider(min = -12, max = 0)))]
    pub center_qp_offset: i32,
    #[schema(strings(
        display_name = "Edge QP offset",
        help = "Added to the QP the rate control chooses, in the compressed edge. Positive: coarser, fewer bits."
    ))]
    #[schema(gui(slider(min = 0, max = 12)))]
    pub edge_qp_offset: i32,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
#[schema(collapsible)]
pub struct AmfConfig {
    #[schema(
        strings(
            display_name = "Enable High-Motion Quality Boost",
            help = r#"Enables high motion quality boost mode.
Allows the encoder to perform pre-analysis the motion of the video and use the information for better encoding"#
        ),
        flag = "steamvr-restart"
    )]
    pub enable_hmqb: bool,
    #[schema(flag = "steamvr-restart")]
    pub use_preproc: bool,
    #[schema(gui(slider(min = 0, max = 10)))]
    #[schema(flag = "steamvr-restart")]
    pub preproc_sigma: u32,
    #[schema(gui(slider(min = 0, max = 10)))]
    #[schema(flag = "steamvr-restart")]
    pub preproc_tor: u32,
    #[schema(
        strings(
            display_name = "Enable Pre-analysis",
            help = r#"Enables pre-analysis during encoding. This will likely result in reduced performance, but may increase quality.
Does not work with the "Reduce color banding" option, requires enabling "Use preproc""#
        ),
        flag = "steamvr-restart"
    )]
    pub enable_pre_analysis: bool,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
#[schema(collapsible)]
pub struct SoftwareEncodingConfig {
    #[schema(strings(
        display_name = "Force software encoding",
        help = "Forces the encoder to use CPU instead of GPU"
    ))]
    #[schema(flag = "steamvr-restart")]
    pub force_software_encoding: bool,

    #[schema(strings(display_name = "Encoder thread count"))]
    #[schema(flag = "steamvr-restart")]
    pub thread_count: u32,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
#[schema(collapsible)]
pub struct HDRConfig {
    #[schema(strings(
        display_name = "Enable HDR",
        help = "If the client has no preference, enables compositing VR layers to an RGBA float16 framebuffer, and doing sRGB/YUV conversions in shader code."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub enable_hdr: bool,

    #[schema(strings(
        display_name = "Override for HDR",
        help = "The server will override the headset client's preference for HDR."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub server_overrides_enable_hdr: bool,

    #[schema(strings(
        display_name = "Force HDR sRGB Correction",
        help = "Forces sRGB correction on all composited SteamVR layers. Useful if an HDR-injected game is too dark."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub force_hdr_srgb_correction: bool,

    #[schema(strings(
        display_name = "Clamp HDR extended range",
        help = "Clamps HDR extended range to 0.0~1.0, useful if you only want HDR to reduce banding."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub clamp_hdr_extended_range: bool,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
#[schema(collapsible)]
pub struct PyroWaveConfig {
    #[schema(strings(
        display_name = "Bits per pixel",
        help = "Upper bound for the size of each encoded frame, in bits per luma pixel. PyroWave's rate control never exceeds it, so this sets the bitrate: at 4288x1664 and 90 fps, 3.0 bpp is 2.7 MB per frame, about 1.9 Gbps. Only used when Video → Preferred codec is PyroWave."
    ))]
    #[schema(gui(slider(min = 0.5, max = 8.0, step = 0.1)))]
    #[schema(flag = "steamvr-restart")]
    pub bits_per_pixel: f32,

    #[schema(strings(
        display_name = "Stripe height",
        help = "The frame is sent as many small packets, in stripes of this many rows: once a stripe has arrived, the headset decodes it while the rest of the frame is still on the wire, and only the last stripe is left when the last packet arrives. Smaller stripes shorten that tail; larger ones cost the headset fewer GPU submissions per frame."
    ))]
    #[schema(gui(slider(min = 32, max = 256, step = 32)), suffix = " rows")]
    #[schema(flag = "steamvr-restart")]
    pub stripe_height: u32,

    #[schema(strings(
        display_name = "Full resolution chroma (4:4:4)",
        help = "Encodes chroma at full resolution instead of half resolution in both directions (4:2:0). Sharper colored edges, at about 1.5 times the data for the same quality. The client learns the layout from the stream, so both ends always agree."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub chroma_444: bool,

    #[schema(strings(
        display_name = "16-bit intermediate planes",
        help = "Converts RGB to YCbCr into 16-bit planes before the wavelet transform, instead of 8-bit planes with dithering. Avoids banding in dark gradients; the cost on the GPU is small."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub intermediate_16bit: bool,

    #[schema(strings(
        display_name = "High priority GPU queue",
        help = "Encodes on an async compute queue with high global priority, so a game that saturates the graphics queue does not delay the encode. Windows may refuse the priority; the encoder then runs at normal priority."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub high_priority_queue: bool,

    #[schema(strings(
        display_name = "Quality target",
        help = "Off: every frame is filled up to Bits per pixel. On: the rate control also leaves out the detail that costs more bytes than it adds quality at this threshold, even when the frame would fit, so frames that are easy to code (cockpit, space, menus) come out smaller; Bits per pixel stays the upper bound, so hard frames are coded as before. Higher = smaller frames, lower quality; each step is about 0.75 dB. Measured on No Man's Sky recordings at 2.0 bpp: at 52 ground scenes stayed at 2.0 bpp and 43.5-44.4 dB, cockpit scenes dropped from 2.0 to 1.2-1.3 bpp (49.5 -> 46 dB, still above the ground scenes); at 54 cockpit scenes 0.8-0.9 bpp (44 dB) and ground scenes 1.5-1.6 bpp (41-42 dB). Needs the PyroWave DLL with this extension (pyrowave-patches/0004); the headset needs nothing."
    ))]
    #[schema(gui(slider(min = 40, max = 64, step = 1)))]
    #[schema(flag = "steamvr-restart")]
    pub quality_target: Switch<u32>,

    #[schema(strings(
        display_name = "Weight detail for the headset",
        help = "Which detail the rate control leaves out first. Off: PyroWave's own weighting, made for a PC monitor at 1 m (65 pixels per degree), where fine detail is hard to see. On: weighted for the headset (about 39 pixels per degree in the middle of the picture), and color counts as much as brightness. Same size, better picture: measured on game recordings at 2.0 bpp about 2 dB more brightness detail with about the same color; or the same quality with a quarter to a third less data. Quality target keeps its meaning in frame size. Needs the PyroWave DLL with this extension (pyrowave-patches/0006); the headset needs nothing."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub headset_weights: bool,
}

// The motion vectors for the headset's frame interpolation (Video → Frame interpolation), made by
// PyroWave's motion code (PyroWaveMotion.cpp, NVIDIA Optical Flow) for PyroWave and, through
// FrameMotion.cpp, for NVENC's H.264, HEVC and AV1. They were PyroWave settings until 2026-11-10;
// SessionConfig::merge_from_json carries values over from there.
#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
#[schema(collapsible)]
pub struct FrameInterpolationConfig {
    #[schema(strings(
        display_name = "Frame generation",
        help = "How many frames the headset shows per frame the game renders. Off: SteamVR and the game render at Preferred FPS. 2x: at half of it (45 fps for 90 Hz), and the headset generates one frame between each two real ones. 3x: at a third (30 fps for 90 Hz), with two generated frames between each two; the game renders a third fewer frames than with 2x. Needs Send motion vectors below and Frame Interpolation in the headset (PyroWave client; a client that does not offer the rate gets the nearest one it has, and the log says so). What 3x costs against 2x: the motion between two frames is 1.5 times as large, so the vectors are less accurate (offline with twice the motion, a harder case: error along the vectors 5.5 -> 7.8 in 1/255, reliable cells 83 % -> 79 %), areas that come out from behind something are larger, two of three frames shown are generated, and interpolating waits 22 ms for the next frame instead of 11 ms (head rotation is not delayed)."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub frame_generation: FrameGeneration,

    #[schema(strings(
        display_name = "Send motion vectors",
        help = "Runs NVIDIA Optical Flow (the GPU's own optical flow unit, not the shader cores the game uses) on every frame against the previous one and sends the motion to the headset as a few extra packets per frame (about 130 KB at 4864x1728). The headset's Frame Interpolation (45 fps shown at 90 Hz) needs them. Needs an NVIDIA GPU; off leaves the stream exactly as before. Also for HEVC, AV1 and H.264 when NVENC encodes them (not AMF or software encoding): there the motion packets go out ahead of each frame. Mind the extra data on Wi-Fi: about 275 KB per frame at 7040x2496, 100 Mbit/s at 45 fps."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub motion_vectors: bool,

    #[schema(strings(
        display_name = "Send motion choice",
        help = "With Send motion vectors: also chooses, for every 8x8 pixels of each frame, which motion its in-between should follow (the motion vectors, head rotation only, or none for HUD elements fixed to the view), on the original frames, and sends the choice with the vectors (about 70 KB per frame). The headset's setting \"Interpolation: Motion Choice from Streamer\" uses it instead of choosing on its own GPU. Off: only the vectors go out, as before."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub motion_choice: bool,

    #[schema(strings(
        display_name = "Motion choice: compare edges (HUD and text)",
        help = "With Send motion choice: finds HUD elements and text fixed to the view more reliably. The choice then looks at the frames at half resolution instead of the optical flow's (a quarter with \"quarter resolution\"), compares the edges in each 8x8 pixels besides their brightness (brightness alone fails where the scene behind a HUD moves), and takes into account what the blocks around and the block itself one frame earlier chose. On 29 Subnautica frame pairs with HUD text it found 73 % of the HUD blocks instead of 48 %, and the error of the chosen motion fell from 6.76 to 6.16 (in 1/255). Costs about 0.1 ms of GPU time per frame at 6016x2144 on an RTX 5090. Off: the choice as before, on brightness only."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub motion_choice_edges: bool,

    #[schema(strings(
        display_name = "Motion choice: text with an unsure vector stays rigid",
        help = "With Motion choice: compare edges. A block with edges (text, thin lines) whose motion vector is unsure, because its cell has no reliable vector or because it is more than 1.5 pixels off the motion of the surface around it, takes head rotation only or no motion as soon as the two frames match better along that than along the vector, without the clear lead the choice otherwise asks for. Text that follows a wrong vector shows torn letters; a rigid choice at worst lags by a frame. Offline on 29 Subnautica frame pairs with today's vectors (Fast, quarter resolution): error of the chosen motion 6.16 -> 5.86, on blocks with fine edges 7.56 -> 7.11 (in 1/255); \"none\" where it is clearly wrong 0.17 % -> 0.26 % of those blocks. Costs about 0.08 ms of GPU time per frame on an RTX 5090. Off: the choice as with compare edges alone."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub motion_choice_rigid_text: bool,

    #[schema(strings(
        display_name = "Motion choice: one per generated frame (3x)",
        help = "With Frame generation 3x and Motion choice: compare edges. The headset shows two generated frames between each two real ones, a third and two thirds of the way; the motion choice is otherwise made once, for the middle, and both use it. With this on the streamer makes and sends one choice for each (about 70 KB more per frame; at 30 frames per second that is still less per second than one choice at 45), and a headset that knows them takes the one for the frame it shows. Offline with twice the motion between frames: error of the chosen motion at the first generated frame 9.10 -> 8.17 (in 1/255), HUD blocks found 61 % -> 69 %. Costs about 0.03 ms of GPU time per frame. Off, or without Frame generation 3x: one choice for the middle, as before."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub motion_choice_per_generated_frame: bool,

    #[schema(strings(
        display_name = "Motion vectors: optical flow level",
        help = "NVIDIA Optical Flow's own speed/quality level. Slow: the most accurate vectors, about 8-10 ms per frame at 7040x2496. Medium and Fast take less time, so the vectors reach the headset earlier (it holds a frame back when they come after it), with less accurate vectors. Measured at 7040x2496 on an RTX 5090: Medium at half resolution 4.1-5.4 ms, Fast at quarter resolution 1.5-1.9 ms. Recommended with the headset's \"Predict with Streamer Vectors\": Fast with quarter resolution, so the vectors reach it before their frame; for Blend Both Frames alone, Medium at half resolution gives more accurate vectors."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub motion_vectors_level: OpticalFlowPerfLevel,

    #[schema(strings(
        display_name = "Motion vectors: check both directions",
        help = "Computes the flow in both directions and sends a vector only where the flow back returns to its start (a line of text matches a few pixels off almost as well; those vectors fail the check and the headset fills them from their neighbours). Off: forward only, about half the optical flow time, unchecked vectors."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub motion_vectors_both_directions: bool,

    #[schema(strings(
        display_name = "Motion vectors: quarter resolution",
        help = "Runs the optical flow on the frame at a quarter of its resolution in each direction instead of half: about a third of the time (1.5-1.9 instead of 4.1-5.4 ms at 7040x2496), with coarser vectors. Recommended on when the headset predicts with the streamer's vectors."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub motion_vectors_quarter_resolution: bool,

    #[schema(strings(
        display_name = "Motion vectors: optical flow grid",
        help = "How finely NVIDIA Optical Flow returns vectors, in texels of its input (half or quarter resolution, see above); the headset still gets one vector per 16x16 pixels, made from the finer ones that pass the forward-backward check and agree with the majority of them (a cell on the edge between two motions without a clear majority is left to the headset to fill). Measured at 7040x2496, Fast, quarter resolution, RTX 5090: grid 4 1.65-1.97 ms, grid 2 1.84-2.32 ms (+0.3 ms, a vector every 8 picture pixels, more vectors pass the check), grid 1 4.1-5.6 ms (+3 ms, which costs most of the lead the vectors have over their frame). Recommended: 4; grid 2 looked worse in a first test (2026-10-16), when the finer vectors were still averaged."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub motion_vectors_grid: OpticalFlowGrid,

    #[schema(strings(
        display_name = "Motion vectors: check against the surroundings",
        help = "Sends a cell's vector as unreliable when it is more than 3 pixels off the median of the reliable cells around it (9x9 cells of the same eye, every second one), so the headset fills it from its neighbours instead. On repetitive patterns (grated floors, rows of slats, text) optical flow often matches one pattern period off, and the in-between then shows the pattern bent or shifted until the next real frame puts it back. Offline on a Subnautica grated floor (2026-10-16): +0.6 dB, most of the bent slats gone. Costs a fraction of a millisecond on the GPU. A small object that really moves on its own (smaller than about 64x64 pixels) may get the motion of its surroundings in the in-between. Recommended: on. Off: the vectors as before."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub motion_vectors_neighbourhood_check: bool,

    #[schema(strings(
        display_name = "Motion vectors: check repetitive patterns",
        help = "On grids, perforated plates and rows of slats optical flow often locks onto a match one or several pattern periods off, in whole groups of cells, and the in-between then shows the pattern torn or shifted until the next real frame puts it back (Subnautica's perforated floors, 2026-10-16). This takes the motion of each cell's surroundings (median of the reliable cells up to 8 away) and searches the frames again only close to it (+-6 pixels); where that matches about as well as the cell's own vector, which a repetitive pattern always does, the cell follows its surroundings, and cells without a reliable vector get the match when it is good. Four passes, so the right motion spreads from the pattern's edges inwards. An object that really moves on its own matches only its own vector and keeps it. Offline: a perforated floor from 34 % wrong cells to about 1 %, +1.9 dB on a grated floor. Costs well under a millisecond on the GPU. Recommended: on. Off: as before."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub motion_vectors_pattern_check: bool,

    #[schema(strings(
        display_name = "Motion vectors: cut below",
        help = "A frame where fewer than this share of the vectors (on cells with structure) pass the forward-backward check is taken as a cut (a snap turn, a teleport, a menu): all its vectors are dropped and the generated frames follow head rotation only. 30 % is the value from before this setting. With Frame generation 3x half of the value counts (15 % for 30 %): the motion between two frames is larger there, and in a 30 fps session eight of 19 cuts lay between 18 and 30 %, apart from the eleven at 0-13 %, and are presumably fast motion rather than cuts (not checked against a recording); a cut that is none makes everything stand still for two frames shown. 0 %: never a cut."
    ))]
    #[schema(gui(slider(min = 0, max = 50)), suffix = " %")]
    #[schema(flag = "steamvr-restart")]
    pub motion_vectors_cut_threshold: u32,

    #[schema(strings(
        display_name = "Motion vectors: cells follow their surroundings' surface",
        help = "With Send motion choice. After the other checks: for every cell, the motion of the surface around it is estimated from the reliable cells up to 2 away that agree with each other (a plane through their vectors, head rotation taken out). A cell whose own vector is more than 1.5 pixels off takes the surface's motion where the two frames match better along it. Meant for text on boards, menus at the hand and signs: optical flow finds every cell on its own, and one that locks onto the wrong letter tears the text, while the surface moves as one. An object that really moves on its own matches its own vector better and keeps it. Offline on 29 Subnautica frame pairs (Fast, quarter resolution) 2-3 % of the cells changed; the error of the chosen motion went down by about 1 % (5.86 -> 5.81 in 1/255, with the two motion choice settings above on). Costs about 0.05 ms of GPU time per frame on an RTX 5090 on top of the setting above. Off: the vectors as before."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub motion_vectors_follow_surroundings: bool,

    #[schema(strings(
        display_name = "Motion vectors: from the game when available (parked)",
        help = "PARKED (2026-11-17): without effect in this build. Sends the game's own motion vectors instead of the optical flow's, for games that hand them to NVIDIA DLSS through Streamline (No Man's Sky with DLSS on, Vulkan). alvr_foveation.dll takes them in the game, averages them over 16x16 pixels on the game's GPU and passes them to the streamer, which maps them into the stream frame. Each frame they are compared with the optical flow first (which still runs): only when they agree with it on most cells (they belong to this frame) do they replace it, otherwise the frame goes out with the optical flow's vectors as before. Offline on four No Man's Sky scenes the game's vectors mapped the frame before onto the next 17-26 % better than the optical flow on foot, and as well in the cockpit. For now the DLL only hands them over while the file alvr_guides_probe is in the temp directory (which pauses foveated rendering and upscaling in the game). Off: the optical flow's vectors, as before."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub motion_vectors_from_game: bool,

    #[schema(strings(
        display_name = "Motion vectors: take head rotation out first",
        help = "With Send motion choice. The optical flow compares each frame with the one before moved by the head rotation between the two (from the poses), so it only has to find what the rotation does not explain; the rotation is added to the vectors again. Offline on 29 Subnautica frame pairs (Fast, quarter resolution) this did NOT help: the error along the vectors rose from 5.62 to 5.84 (in 1/255) overall and fell only in fast turns, by 1 % (11.50 -> 11.41). The check of repetitive patterns already tries head rotation alone for every cell. Off by default; here to try in other games. Costs under 0.1 ms of GPU time per frame."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub motion_vectors_compensate_rotation: bool,

    #[schema(strings(
        display_name = "Motion vectors: head rotation as hint",
        help = "With Send motion choice. Gives the head rotation between the two frames to NVIDIA Optical Flow as external hints (a vector per 4 texels of its input), to search around. Offline on 29 Subnautica frame pairs (Fast, quarter resolution) this made the vectors WORSE in every kind of scene: error along the vectors 5.62 -> 6.19 (in 1/255), and fewer reliable cells while walking (90 % -> 79 %); with external hints the optical flow seems to rely less on its own vectors of the frame before. Off by default; here to try in other games. No measurable GPU cost."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub motion_vectors_rotation_hints: bool,

    #[schema(strings(
        display_name = "Motion vectors: planes from stereo depth",
        help = "With Send motion choice and Motion choice: compare edges. Content that stands still in the room (a panel, a wall with text, a cockpit) moves between two frames exactly by the head's motion at its depth. The streamer finds that depth from the frame's two eyes (block matching on the half resolution gray) and, for content nearer than 8 m, replaces a cell's motion vector by that motion where the two frames agree along it at least as well as along the optical flow's vector. Those blocks go out with choice 3, and the headset takes their vector as it is, without its median and dead zone. Offline with the real frames and poses: edge error of the in-between on ALVR Home's test picture 36.1 -> 15.1 (in 1/255), NMS cockpit 9.22 -> 7.57, landscape unchanged. NEEDS A HEADSET APP THAT KNOWS CHOICE 3 (an older one takes those blocks as no motion, which is wrong while the head moves). About 0.5 ms of GPU time per frame."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub motion_vectors_planes: bool,

    #[schema(strings(
        display_name = "HUD mask from the game",
        help = "With Send motion vectors, for games started through ALVR-Host. Some games (No Man's Sky) draw their HUD last, over the finished picture, and leave in its alpha channel exactly which pixels it covers. The streamer sends that mask and the HUD's own motion with each frame, and the headset (setting Interpolation: HUD Mask) keeps the reticle and texts in one piece on the in-betweens instead of guessing where they are. Sent only while the channel holds such a HUD; other games stay as they are. Not with color correction or a game picture that ALVR upscales. The picture itself is not changed."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub hud_mask_from_game: bool,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
#[schema(collapsible)]
pub struct EncoderConfig {
    #[schema(flag = "steamvr-restart")]
    #[schema(strings(
        display_name = "Quality preset",
        help = "Controls overall quality preset of the encoder. Works only on Windows AMD AMF, Linux VAAPI (AMD/Intel)."
    ))]
    pub quality_preset: EncoderQualityPreset,

    #[schema(
        strings(
            display_name = "Enable VBAQ/CAQ",
            help = "Enables Variance Based Adaptive Quantization on h264 and HEVC, and Content Adaptive Quantization on AV1"
        ),
        flag = "steamvr-restart"
    )]
    pub enable_vbaq: bool,

    #[cfg_attr(not(target_os = "windows"), schema(flag = "hidden"))]
    #[schema(strings(help = r#"CBR: Constant BitRate mode. This is recommended.
VBR: Variable BitRate mode. Not commended because it may throw off the adaptive bitrate algorithm. This is only supported on Windows and only with AMD/Nvidia GPUs"#))]
    #[schema(flag = "steamvr-restart")]
    pub rate_control_mode: RateControlMode,

    #[schema(strings(
        display_name = "h264: Profile",
        help = "Whenever possible, attempts to use this profile. May increase compatibility with varying mobile devices. Only has an effect for h264. Doesn't affect NVENC on Windows."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub h264_profile: H264Profile,

    #[schema(strings(help = r#"CAVLC algorithm is recommended.
CABAC produces better compression but it's significantly slower and may lead to runaway latency"#))]
    #[schema(flag = "steamvr-restart")]
    pub entropy_coding: EntropyCoding,

    #[schema(strings(
        help = r#"In CBR mode, this makes sure the bitrate does not fall below the assigned value. This is mostly useful for debugging."#
    ))]
    #[schema(flag = "steamvr-restart")]
    pub filler_data: bool,

    #[schema(strings(
        display_name = "10-bit encoding",
        help = "Sets the encoder to use 10 bits per channel instead of 8, if the client has no preference. Does not work on Linux with Nvidia"
    ))]
    #[schema(flag = "steamvr-restart")]
    pub use_10bit: bool,

    #[schema(strings(
        display_name = "Override for 10-bit encoding",
        help = "The server will override the headset client's preference for 10-bit encoding."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub server_overrides_use_10bit: bool,

    #[schema(strings(
        display_name = "Full range color",
        help = "Sets the encoder to encode full range RGB (0-255) instead of limited/video range RGB (16-235), if the client has no preference"
    ))]
    #[schema(flag = "steamvr-restart")]
    pub use_full_range: bool,

    #[schema(strings(
        display_name = "Override for full range color",
        help = "The server will override the headset client's preference for full range color."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub server_overrides_use_full_range: bool,

    #[schema(strings(
        display_name = "Encoding Gamma",
        help = "To prioritize darker pixels at the expense of potentially additional banding in midtones, set to 2.2. To allow the encoder to decide priority on its own, set to 1.0."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub encoding_gamma: f32,

    #[schema(strings(
        display_name = "Override for encoding gamma",
        help = "The server will override the headset client's preference for encoding gamma."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub server_overrides_encoding_gamma: bool,
    #[schema(strings(display_name = "HDR"))]
    #[schema(flag = "steamvr-restart")]
    pub hdr: HDRConfig,

    #[schema(strings(display_name = "NVENC"))]
    #[schema(flag = "steamvr-restart")]
    pub nvenc: NvencConfig,

    #[cfg_attr(not(target_os = "windows"), schema(flag = "hidden"))]
    #[schema(strings(display_name = "AMF"))]
    #[schema(flag = "steamvr-restart")]
    pub amf: AmfConfig,

    #[schema(strings(display_name = "Software (CPU) encoding"))]
    pub software: SoftwareEncodingConfig,

    #[cfg_attr(not(target_os = "windows"), schema(flag = "hidden"))]
    #[schema(strings(display_name = "PyroWave"))]
    pub pyrowave: PyroWaveConfig,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, Debug, PartialEq)]
pub enum MediacodecPropType {
    Float,
    Int32,
    Int64,
    String,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, Debug, PartialEq)]
pub struct MediacodecProperty {
    #[schema(strings(display_name = "Type"))]
    pub ty: MediacodecPropType,
    pub value: String,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
pub struct EncoderLatencyLimiter {
    #[schema(strings(
        help = "Allowed percentage of frame interval to allocate for video encoding"
    ))]
    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = 0.3, max = 1.0, step = 0.01)))]
    pub max_saturation_multiplier: f32,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
#[schema(collapsible)]
pub struct DecoderLatencyLimiter {
    #[schema(strings(
        display_name = "Maximum decoder latency",
        help = "When the decoder latency goes above this threshold, the bitrate will be reduced"
    ))]
    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = 1, max = 50)), suffix = "ms")]
    pub max_decoder_latency_ms: u64,

    #[schema(strings(
        display_name = "latency overstep",
        help = "Number of consecutive frames above the threshold to trigger a bitrate reduction"
    ))]
    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = 1, max = 100)), suffix = " frames")]
    pub latency_overstep_frames: usize,

    #[schema(strings(
        help = "Controls how much the bitrate is reduced when the decoder latency goes above the threshold"
    ))]
    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = 0.5, max = 1.0)))]
    pub latency_overstep_multiplier: f32,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
#[schema(gui = "button_group")]
pub enum BitrateMode {
    #[schema(strings(display_name = "Constant"))]
    ConstantMbps(#[schema(gui(slider(min = 5, max = 1000, logarithmic)), suffix = "Mbps")] u64),

    #[schema(collapsible)]
    Adaptive {
        #[schema(strings(
            help = "Percentage of network bandwidth to allocate for video transmission"
        ))]
        #[schema(flag = "real-time")]
        #[schema(gui(slider(min = 0.5, max = 5.0, step = 0.01)))]
        saturation_multiplier: f32,

        #[schema(strings(display_name = "Maximum bitrate"))]
        #[schema(flag = "real-time")]
        #[schema(gui(slider(min = 1, max = 1000, logarithmic)), suffix = "Mbps")]
        max_throughput_mbps: Switch<u64>,

        #[schema(strings(display_name = "Minimum bitrate"))]
        #[schema(flag = "real-time")]
        #[schema(gui(slider(min = 1, max = 100, logarithmic)), suffix = "Mbps")]
        min_throughput_mbps: Switch<u64>,

        #[schema(strings(display_name = "Maximum network latency"))]
        #[schema(flag = "real-time")]
        #[schema(gui(slider(min = 1, max = 50)), suffix = "ms")]
        max_network_latency_ms: Switch<u64>,

        #[schema(flag = "real-time")]
        encoder_latency_limiter: Switch<EncoderLatencyLimiter>,

        #[schema(strings(
            help = "Currently there is a bug where the decoder latency keeps rising when above a certain bitrate"
        ))]
        #[schema(flag = "real-time")]
        decoder_latency_limiter: Switch<DecoderLatencyLimiter>,
    },
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
pub struct BitrateAdaptiveFramerateConfig {
    #[schema(strings(
        display_name = "FPS reset threshold multiplier",
        help = "If the framerate changes more than this factor, trigger a parameters update",
    ))]
    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = 1.0, max = 3.0, step = 0.1)))]
    pub framerate_reset_threshold_multiplier: f32,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
#[schema(collapsible)]
pub struct BitrateConfig {
    #[schema(flag = "real-time")]
    pub mode: BitrateMode,

    #[schema(strings(
        help = "Ensure that the specified bitrate value is respected regardless of the framerate"
    ))]
    #[schema(flag = "real-time")]
    pub adapt_to_framerate: Switch<BitrateAdaptiveFramerateConfig>,

    #[schema(strings(help = "Controls the smoothness during calculations"))]
    pub history_size: usize,

    #[schema(strings(
        help = "When this is enabled, an IDR frame is requested after the bitrate is changed.
This has an effect only on AMD GPUs."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub image_corruption_fix: bool,
}

#[repr(u8)]
#[derive(SettingsSchema, Serialize, Deserialize, Copy, Clone, PartialEq)]
pub enum ClientsideFoveationLevel {
    Low = 1,
    Medium = 2,
    High = 3,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
pub enum ClientsideFoveationMode {
    Static { level: ClientsideFoveationLevel },
    Dynamic { max_level: ClientsideFoveationLevel },
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
pub struct ClientsideFoveationConfig {
    pub mode: ClientsideFoveationMode,

    #[schema(strings(display_name = "Foveation offset"))]
    #[schema(gui(slider(min = -45.0, max = 45.0, step = 0.1)), suffix = "°")]
    pub vertical_offset_deg: f32,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
#[schema(collapsible)]
pub struct FoveatedEncodingConfig {
    #[schema(strings(help = "Force enable on smartphone clients"))]
    pub force_enable: bool,

    #[schema(strings(display_name = "Center region width"))]
    #[schema(gui(slider(min = 0.0, max = 1.0, step = 0.01)))]
    #[schema(flag = "steamvr-restart")]
    pub center_size_x: f32,

    #[schema(strings(display_name = "Center region height"))]
    #[schema(gui(slider(min = 0.0, max = 1.0, step = 0.01)))]
    #[schema(flag = "steamvr-restart")]
    pub center_size_y: f32,

    #[schema(strings(display_name = "Center shift X"))]
    #[schema(gui(slider(min = -1.0, max = 1.0, step = 0.01)))]
    #[schema(flag = "steamvr-restart")]
    pub center_shift_x: f32,

    #[schema(strings(display_name = "Center shift Y"))]
    #[schema(gui(slider(min = -1.0, max = 1.0, step = 0.01)))]
    #[schema(flag = "steamvr-restart")]
    pub center_shift_y: f32,

    #[schema(strings(display_name = "Horizontal edge ratio"))]
    #[schema(gui(slider(min = 1.0, max = 10.0, step = 1.0)))]
    #[schema(flag = "steamvr-restart")]
    pub edge_ratio_x: f32,

    #[schema(strings(display_name = "Vertical edge ratio"))]
    #[schema(gui(slider(min = 1.0, max = 10.0, step = 1.0)))]
    #[schema(flag = "steamvr-restart")]
    pub edge_ratio_y: f32,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
pub struct RenderingConfig {
    #[schema(strings(
        display_name = "Foveated rendering (global)",
        help = r#"Shades the game's image coarser towards the edges, where the lenses blur anyway (variable rate shading, NVIDIA GPUs). A small DLL that ALVR loads into SteamVR games does it (OpenVR and OpenXR, Direct3D 11/12 and Vulkan, 32 and 64 bit). Saves GPU time in the game; the center keeps its full resolution.
For every game without a Foveated rendering override in its profile (Profiles tab), with the defaults below; a game's override has its own on/off. Games with Easy Anti-Cheat or BattlEye are left alone entirely. Changes apply to a running game at once. What it does per game is logged in %TEMP%\alvr_foveation.log."#
    ))]
    #[schema(flag = "real-time")]
    pub foveated_rendering: bool,

    #[schema(strings(
        display_name = "Upscaling (global)",
        help = r#"The game renders at a lower resolution and the streamer scales its eyes back up when it composes the frame, sharpening as it goes (FSR, NIS or CAS, after vrperfkit), with sharper textures (MIP bias). The same DLL lowers the game's render size. Saves the game a lot of GPU time.
For every game without an Upscaling override in its profile (Profiles tab), with the defaults below; a game's override has its own on/off and values. The render scale takes effect when the game starts."#
    ))]
    #[schema(flag = "real-time")]
    pub upscaling: bool,

    #[schema(strings(
        display_name = "Lens mask",
        help = r#"Tells SteamVR which parts of each eye's image cannot be seen through the headset's lenses (its hidden area mesh): everything outside a circle around the eye's view axis. Games that use it (Unity, Unreal and Valve's games do) do not render those pixels at all. Saves GPU time in every game, without the DLL. Change the radius while a game runs: the hidden part shows magenta in the stream for 2 s, set it so that you just cannot see it. Games read it when they start. For every game without a Lens mask override in its profile (Profiles tab)."#
    ))]
    #[schema(flag = "real-time")]
    pub hidden_area: Switch<HiddenAreaConfig>,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
pub struct HiddenAreaConfig {
    #[schema(strings(
        help = r#"The circle around each eye's view axis that stays visible, in the measure of the foveated rendering radii: 1 is half the eye's width. The image's corners are at about 1.4 to 1.7."#
    ))]
    #[schema(gui(slider(min = 0.5, max = 2.0, step = 0.01)))]
    #[schema(flag = "real-time")]
    pub radius: f32,

    #[schema(strings(
        display_name = "Also through the DLL",
        help = r#"For games that ignore SteamVR's mask: the foveated rendering DLL leaves the same edges out (NVIDIA, Direct3D 11 and Vulkan; elsewhere they get the coarsest shading). Needs foveated rendering on for the game."#
    ))]
    #[schema(flag = "real-time")]
    pub via_dll: bool,
}

#[repr(C)]
#[derive(SettingsSchema, Clone, Copy, Serialize, Deserialize, Pod, Zeroable)]
pub struct ColorCorrectionConfig {
    #[schema(gui(slider(min = -1.0, max = 1.0, step = 0.001)))]
    #[schema(flag = "steamvr-restart")]
    pub brightness: f32,

    #[schema(gui(slider(min = -1.0, max = 1.0, step = 0.001)))]
    #[schema(flag = "steamvr-restart")]
    pub contrast: f32,

    #[schema(gui(slider(min = -1.0, max = 1.0, step = 0.01)))]
    #[schema(flag = "steamvr-restart")]
    pub saturation: f32,

    #[schema(gui(slider(min = 0.0, max = 5.0, step = 0.01)))]
    #[schema(flag = "steamvr-restart")]
    pub gamma: f32,

    #[schema(gui(slider(min = -1.0, max = 5.0, step = 0.01)))]
    #[schema(flag = "steamvr-restart")]
    pub sharpening: f32,
}

#[repr(u8)]
#[derive(SettingsSchema, Serialize, Deserialize, Debug, Copy, Clone, PartialEq, Eq, Default)]
#[schema(gui = "button_group")]
pub enum CodecType {
    #[default]
    #[schema(strings(display_name = "h264"))]
    H264 = 0,
    #[schema(strings(display_name = "HEVC"))]
    Hevc = 1,
    #[schema(strings(display_name = "AV1"))]
    AV1 = 2,
    #[schema(strings(display_name = "PyroWave"))]
    PyroWave = 3,
}

#[repr(u8)]
#[derive(SettingsSchema, Serialize, Deserialize, Debug, Copy, Clone, PartialEq, Eq)]
#[schema(gui = "button_group")]
pub enum H264Profile {
    #[schema(strings(display_name = "High"))]
    High = 0,
    #[schema(strings(display_name = "Main"))]
    Main = 1,
    #[schema(strings(display_name = "Baseline"))]
    Baseline = 2,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq, Debug)]
pub struct RgbChromaKeyConfig {
    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = 0, max = 255)))]
    pub red: u8,

    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = 0, max = 255)))]
    pub green: u8,

    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = 0, max = 255)))]
    pub blue: u8,

    #[schema(strings(help = "The threshold is applied per-channel"))]
    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = 1, max = 255)))]
    pub distance_threshold: u8,

    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = 0.01, max = 1.0, step = 0.01)))]
    pub feathering: f32,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq, Debug)]
pub struct HsvChromaKeyConfig {
    #[schema(strings(display_name = "Hue start max"), suffix = "°")]
    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = -179.0, max = 539.0, step = 1.0)))]
    pub hue_start_max_deg: f32,

    #[schema(strings(display_name = "Hue start min"), suffix = "°")]
    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = -179.0, max = 539.0, step = 1.0)))]
    pub hue_start_min_deg: f32,

    #[schema(strings(display_name = "Hue end min"), suffix = "°")]
    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = -179.0, max = 539.0, step = 1.0)))]
    pub hue_end_min_deg: f32,

    #[schema(strings(display_name = "Hue end max"), suffix = "°")]
    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = -179.0, max = 539.0, step = 1.0)))]
    pub hue_end_max_deg: f32,

    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = -0.5, max = 1.5, step = 0.01)))]
    pub saturation_start_max: f32,

    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = -0.5, max = 1.5, step = 0.01)))]
    pub saturation_start_min: f32,

    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = -0.5, max = 1.5, step = 0.01)))]
    pub saturation_end_min: f32,

    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = -0.5, max = 1.5,step = 0.01)))]
    pub saturation_end_max: f32,

    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = -0.5, max = 1.5, step = 0.01)))]
    pub value_start_max: f32,

    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = -0.5, max = 1.5, step = 0.01)))]
    pub value_start_min: f32,

    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = -0.5, max = 1.5, step = 0.01)))]
    pub value_end_min: f32,

    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = -0.5, max = 1.5, step = 0.01)))]
    pub value_end_max: f32,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq, Debug)]
#[schema(gui = "button_group")]
pub enum PassthroughMode {
    Blend {
        #[schema(strings(
            help = "Enabling this will adapt transparency based on the brightness of each pixel.
This is a similar effect to AR glasses."
        ))]
        #[schema(flag = "real-time")]
        premultiplied_alpha: bool,

        #[schema(flag = "real-time")]
        #[schema(gui(slider(min = 0.0, max = 1.0, step = 0.01)))]
        threshold: f32,
    },

    #[schema(strings(display_name = "RGB Chroma Key"))]
    RgbChromaKey(#[schema(flag = "real-time")] RgbChromaKeyConfig),

    #[schema(strings(display_name = "HSV Chroma Key"))]
    HsvChromaKey(#[schema(flag = "real-time")] HsvChromaKeyConfig),
}

#[repr(u8)]
#[derive(SettingsSchema, Serialize, Deserialize, Debug, Copy, Clone, PartialEq, Eq)]
#[schema(gui = "button_group")]
pub enum ClientsidePostProcessingSuperSamplingMode {
    Disabled = 0,
    Normal = 1 << 0,
    Quality = 1 << 1,
}

#[repr(u8)]
#[derive(SettingsSchema, Serialize, Deserialize, Debug, Copy, Clone, PartialEq, Eq)]
#[schema(gui = "button_group")]
pub enum ClientsidePostProcessingSharpeningMode {
    Disabled = 0,
    Normal = 1 << 2,
    Quality = 1 << 3,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq, Debug)]
pub struct ClientsidePostProcessingConfig {
    #[schema(strings(
        help = "Reduce flicker for high contrast edges.\nUseful when the input resolution is high compared to the headset display"
    ))]
    pub super_sampling: ClientsidePostProcessingSuperSamplingMode,
    #[schema(strings(
        help = "Improve clarity of high contrast edges and counteract blur.\nUseful when the input resolution is low compared to the headset display"
    ))]
    pub sharpening: ClientsidePostProcessingSharpeningMode,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq, Debug)]
pub struct UpscalingConfig {
    #[schema(strings(
        help = "Improves visual quality by using the edge direction to upscale at a slight performance loss"
    ))]
    pub edge_direction: bool,
    #[schema(gui(slider(min = 1.0, max = 16.0, step = 1.0)))]
    pub edge_threshold: f32,
    #[schema(gui(slider(min = 1.0, max = 2.0, step = 0.01)))]
    pub edge_sharpness: f32,
    #[schema(gui(slider(min = 1.0, max = 3.0, step = 0.01)))]
    #[schema(strings(
        help = "Dimensional resolution multiplier, high values will cause performance issues with weaker headset hardware or higher resolutions"
    ))]
    pub upscale_factor: f32,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
pub struct VideoConfig {
    #[schema(flag = "real-time")]
    pub passthrough: Switch<PassthroughMode>,

    pub bitrate: BitrateConfig,

    #[schema(strings(
        help = "HEVC may provide better visual fidelity at the cost of increased encoder latency"
    ))]
    #[schema(flag = "steamvr-restart")]
    pub preferred_codec: CodecType,

    #[schema(strings(
        notice = r"Disabling foveated encoding may result in significantly higher encode/decode times and stuttering, or even crashing.
If you want to reduce the amount of pixelation on the edges, increase the center region width and height"
    ))]
    #[schema(flag = "steamvr-restart")]
    pub foveated_encoding: Switch<FoveatedEncodingConfig>,

    #[schema(flag = "steamvr-restart")]
    pub color_correction: Switch<ColorCorrectionConfig>,

    #[schema(
        strings(
            display_name = "Maximum buffering",
            help = "Increasing this value will help reduce stutter but it will increase latency"
        ),
        gui(slider(min = 1.0, max = 10.0, step = 0.1, logarithmic)),
        suffix = " frames"
    )]
    pub max_buffering_frames: f32,

    #[schema(gui(slider(min = 0.50, max = 0.99, step = 0.01)))]
    pub buffering_history_weight: f32,

    #[cfg_attr(not(target_os = "windows"), schema(flag = "hidden"))]
    #[schema(strings(
        help = r"This works only on Windows. It shouldn't be disabled except in certain circumstances when you know the VR game will not meet the target framerate."
    ))]
    #[schema(flag = "real-time")]
    pub enforce_server_frame_pacing: bool,

    #[cfg_attr(not(target_os = "windows"), schema(flag = "hidden"))]
    #[schema(strings(
        display_name = "Phase-lock frame pacing to headset",
        help = r"Aligns the virtual vsync that paces SteamVR with the arrival of the headset's tracking, so SteamVR starts each frame right after the newest head pose arrived. Without it the alignment is random per session, which can cost a whole frame of latency (measured: 50.5 vs 61.6 ms total). Adjusts gradually, so network jitter does not disturb the frame pacing. Only has an effect with server frame pacing enforced."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub phase_lock_frame_pacing: bool,

    #[cfg_attr(not(target_os = "windows"), schema(flag = "hidden"))]
    #[schema(strings(
        display_name = "Phase-lock: aim frames at the headset pickup (experimental)",
        help = r"Adjusts the virtual vsync so a decoded frame reaches the headset renderer just before it picks one up, instead of wherever the two 90 Hz clocks happen to sit. Total latency is a step function of that wait: land just before the pickup and the frame is shown in the next display cycle, land just after and it waits a full display period (Frame Buffering ~11 ms). Uses the headset reported Frame Buffering time as the control variable and corrects continuously, which also absorbs the drift between the two clocks. Needs Phase-lock frame pacing above, and the client's Single Frame Buffer. Logs each correction to C:\Templvr_phase_lock.log."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub phase_lock_track_pickup: bool,

    #[schema(flag = "steamvr-restart")]
    pub encoder_config: EncoderConfig,

    #[cfg_attr(not(target_os = "windows"), schema(flag = "hidden"))]
    #[schema(strings(
        display_name = "Client frame interpolation",
        help = r#"Motion vectors for the headset's frame interpolation (a 45 fps stream shown at 90 Hz with in-between frames), made on this PC by NVIDIA Optical Flow. Uses the motion code of PyroWave in the background, also for H.264, HEVC and AV1 when NVENC encodes them (not with AMF or software encoding). The interpolation itself is switched on in the headset app."#
    ))]
    pub frame_interpolation: FrameInterpolationConfig,

    #[cfg_attr(not(target_os = "windows"), schema(flag = "hidden"))]
    #[schema(strings(
        display_name = "Server frame interpolation",
        help = r#"Frame generation on this PC: the game renders at a half or a third of Preferred FPS, and the streamer sends the frames in between itself, one display period apart, so the headset receives and shows the full rate (it does no frame interpolation of its own then). Every frame is encoded, sent and decoded: two or three times the network bandwidth and the headset's decoding of a stream at the game's rate. PyroWave only. Takes precedence over Client frame interpolation's Frame generation."#
    ))]
    #[schema(flag = "steamvr-restart")]
    pub server_frame_interpolation: ServerFrameInterpolationConfig,

    #[schema(strings(
        help = "Attempts to use a software decoder on the device. Slow, but may work around broken codecs."
    ))]
    pub force_software_decoder: bool,

    pub mediacodec_extra_options: Vec<(String, MediacodecProperty)>,

    #[schema(strings(
        help = "Resolution used for encoding and decoding. Relative to a single eye view."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub transcoding_view_resolution: FrameSize,

    #[schema(strings(
        help = "This is the resolution that SteamVR will use as default for the game rendering. Relative to a single eye view."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub emulated_headset_view_resolution: FrameSize,

    #[schema(strings(
        display_name = "Preferred FPS",
        help = "The rate the headset shows. Without frame generation SteamVR and the game render at this rate; with Frame interpolation -> \"Frame generation\" at half (2x) or a third (3x) of it, and the headset generates the frames in between."
    ))]
    #[schema(gui(slider(min = 60.0, max = 120.0)), suffix = "Hz")]
    #[schema(flag = "steamvr-restart")]
    pub preferred_fps: f32,

    #[cfg_attr(not(target_os = "windows"), schema(flag = "hidden"))]
    #[schema(strings(
        help = "You probably don't want to change this. Allows for changing adapter for ALVR compositor."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub adapter_index: u32,

    pub clientside_foveation: Switch<ClientsideFoveationConfig>,

    #[schema(strings(
        display_name = "Client-side post-processing",
        help = "Hardware optimized algorithms, available on Quest and Pico headsets"
    ))]
    #[schema(flag = "real-time")]
    pub clientside_post_processing: Switch<ClientsidePostProcessingConfig>,

    #[schema(strings(help = "Snapdragon Game Super Resolution client-side upscaling"))]
    pub upscaling: Switch<UpscalingConfig>,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
#[schema(gui = "button_group")]
pub enum CustomAudioDeviceConfig {
    #[schema(strings(display_name = "By name (substring)"))]
    NameSubstring(String),
    #[schema(strings(display_name = "By index"))]
    Index(usize),
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
#[schema(collapsible)]
pub struct AudioBufferingConfig {
    #[schema(strings(display_name = "Average buffering"))]
    #[schema(gui(slider(min = 0, max = 200)), suffix = "ms")]
    pub average_buffering_ms: u64,

    #[schema(strings(display_name = "Batch size"))]
    #[schema(gui(slider(min = 1, max = 20)), suffix = "ms")]
    pub batch_ms: u64,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
#[schema(collapsible)]
pub struct GameAudioConfig {
    #[cfg_attr(target_os = "linux", schema(flag = "hidden"))]
    pub device: Option<CustomAudioDeviceConfig>,

    #[cfg_attr(target_os = "linux", schema(flag = "hidden"))]
    #[schema(strings(display_name = "Mute desktop audio when streaming"))]
    pub mute_when_streaming: bool,

    pub buffering: AudioBufferingConfig,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
pub enum MicrophoneDevicesConfig {
    Automatic,
    #[schema(strings(display_name = "Virtual Audio Cable"))]
    VAC,
    #[schema(strings(display_name = "VB Cable"))]
    VBCable,
    #[schema(strings(display_name = "VoiceMeeter"))]
    VoiceMeeter,
    #[schema(strings(display_name = "VoiceMeeter Aux"))]
    VoiceMeeterAux,
    #[schema(strings(display_name = "VoiceMeeter VAIO3"))]
    VoiceMeeterVaio3,
    Custom {
        #[schema(strings(help = "This device is used by ALVR to output microphone audio"))]
        sink: CustomAudioDeviceConfig,
        #[schema(strings(help = "This device is set in SteamVR as the default microphone"))]
        source: CustomAudioDeviceConfig,
    },
}

// Note: sample rate is a free parameter for microphone, because both server and client supports
// resampling. In contrary, for game audio, the server does not support resampling.
#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
#[schema(collapsible)]
pub struct MicrophoneConfig {
    #[cfg_attr(target_os = "linux", schema(flag = "hidden"))]
    pub devices: MicrophoneDevicesConfig,

    pub buffering: AudioBufferingConfig,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
pub struct AudioConfig {
    #[schema(strings(display_name = "Headset speaker"))]
    pub game_audio: Switch<GameAudioConfig>,

    #[cfg_attr(
        windows,
        schema(strings(
            display_name = "Headset microphone",
            notice = r"To be able to use the microphone on Windows, you need to install Virtual Audio Cable"
        ))
    )]
    #[cfg_attr(not(windows), schema(strings(display_name = "Headset microphone")))]
    pub microphone: Switch<MicrophoneConfig>,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
pub enum HeadsetEmulationMode {
    #[schema(strings(display_name = "Rift S"))]
    RiftS,
    #[schema(strings(display_name = "Quest 2"))]
    Quest2,
    #[schema(strings(display_name = "Quest Pro"))]
    QuestPro,
    Vive,
    Custom {
        serial_number: String,
    },
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
pub struct FaceTrackingSourcesConfig {
    pub eye_tracking_fb: bool,
    pub face_tracking_fb: bool,
    pub eye_expressions_htc: bool,
    pub lip_expressions_htc: bool,
    pub face_tracking_pico: bool,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
pub enum FaceTrackingSinkConfig {
    #[schema(strings(display_name = "VRChat Eye OSC"))]
    VrchatEyeOsc { port: u16 },
    #[schema(strings(display_name = "VRCFaceTracking"))]
    VrcFaceTracking,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
#[schema(collapsible)]
pub struct FaceTrackingConfig {
    pub sources: FaceTrackingSourcesConfig,
    pub sink: FaceTrackingSinkConfig,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
pub struct BodyTrackingSourcesConfig {
    pub body_tracking_fb: Switch<BodyTrackingFBConfig>,
    #[schema(strings(
        help = "It's recommended to set Tracking Mode to Full-Body Tracking in Motion Tracker app settings on your Pico headset."
    ))]
    pub body_tracking_bd: Switch<BodyTrackingBDConfig>,
    // todo:
    // pub detached_controllers_as_feet: bool,
    // unfortunately multimodal is incompatible with body tracking. To make this usable we need to
    // at least add support for an android client as 3dof waist tracker.
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
pub struct BodyTrackingFBConfig {
    pub full_body: bool,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq)]
#[schema(gui = "button_group")]
pub enum BodyTrackingBDConfig {
    #[schema(strings(display_name = "Body Tracking"))]
    BodyTracking {
        #[schema(strings(
            help = "Improves accuracy of the tracking at the cost of higher latency."
        ))]
        high_accuracy: bool,
        #[schema(strings(
            help = "If trackers have not been calibrated before, the calibration process will start after you connect to the streamer."
        ))]
        prompt_calibration_on_start: bool,
    },
    #[schema(strings(display_name = "Object Tracking"))]
    ObjectTracking,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
pub enum BodyTrackingSinkConfig {
    #[schema(strings(display_name = "Fake Vive Trackers"))]
    FakeViveTracker,
    #[schema(strings(display_name = "VRChat Body OSC"))]
    VrchatBodyOsc { port: u16 },
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
#[schema(collapsible)]
pub struct BodyTrackingConfig {
    pub sources: BodyTrackingSourcesConfig,
    pub sink: BodyTrackingSinkConfig,
    #[schema(strings(help = "Turn this off to temporarily pause tracking."))]
    #[schema(flag = "real-time")]
    pub tracked: bool,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
#[schema(collapsible)]
pub struct VMCConfig {
    pub host: String,
    pub port: u16,
    #[schema(strings(help = "Turn this off to temporarily pause sending data."))]
    #[schema(flag = "real-time")]
    pub publish: bool,
    #[schema(flag = "real-time")]
    pub orientation_correction: bool,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, PartialEq, Eq)]
pub enum ControllersEmulationMode {
    #[schema(strings(display_name = "Rift S Touch"))]
    RiftSTouch,
    #[schema(strings(display_name = "Quest 2 Touch"))]
    Quest2Touch,
    #[schema(strings(display_name = "Quest 3 Touch Plus"))]
    Quest3Plus,
    #[schema(strings(display_name = "Quest Pro"))]
    QuestPro,
    #[schema(strings(display_name = "Pico 4"))]
    Pico4,
    #[schema(strings(display_name = "Valve Index"))]
    ValveIndex,
    #[schema(strings(display_name = "Vive Wand"))]
    ViveWand,
    #[schema(strings(display_name = "Vive Tracker"))]
    ViveTracker,
    Custom {
        serial_number: String,
        button_set: Vec<String>,
    },
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, Copy)]
pub struct HysteresisThreshold {
    #[schema(gui(slider(min = 0.0, max = 1.0, step = 0.01)))]
    pub value: f32,
    #[schema(gui(slider(min = 0.0, max = 1.0, step = 0.01)))]
    pub deviation: f32,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, Copy)]
pub struct BinaryToScalarStates {
    #[schema(gui(slider(min = 0.0, max = 1.0, step = 0.01)))]
    pub off: f32,
    #[schema(gui(slider(min = 0.0, max = 1.0, step = 0.01)))]
    pub on: f32,
}

// Remaps 0..1 to custom range
#[derive(SettingsSchema, Serialize, Deserialize, Clone, Copy)]
pub struct Range {
    #[schema(gui(slider(min = 0.0, max = 1.0, step = 0.01)))]
    pub min: f32,
    #[schema(gui(slider(min = 0.0, max = 1.0, step = 0.01)))]
    pub max: f32,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
pub enum ButtonMappingType {
    Passthrough,
    HysteresisThreshold(HysteresisThreshold),
    BinaryToScalar(BinaryToScalarStates),
    Remap(Range),
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
pub struct ButtonBindingTarget {
    pub destination: String,
    pub mapping_type: ButtonMappingType,
    pub binary_conditions: Vec<String>,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
#[schema(collapsible)]
pub struct AutomaticButtonMappingConfig {
    pub click_threshold: HysteresisThreshold,
    pub touch_threshold: HysteresisThreshold,
    pub force_threshold: f32,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
pub struct HandTrackingInteractionConfig {
    #[schema(flag = "real-time")]
    pub only_touch: bool,

    #[schema(flag = "real-time")]
    #[schema(strings(
        help = "How close the tips of your fingers need to be to register a pinch click."
    ))]
    #[schema(gui(slider(min = 0.0, max = 1.0, step = 0.01)), suffix = "cm")]
    pub pinch_touch_distance: f32,

    #[schema(flag = "real-time")]
    #[schema(strings(
        help = "How close together the tips of your fingers need to be to start registering a pinch trigger pull."
    ))]
    #[schema(gui(slider(min = 0.0, max = 2.5, step = 0.025)), suffix = "cm")]
    pub pinch_trigger_distance: f32,

    #[schema(flag = "real-time")]
    #[schema(strings(
        help = "How close to your palm the tips of your fingers need to be to register a curl click."
    ))]
    #[schema(gui(slider(min = 0.0, max = 5.0)), suffix = "cm")]
    pub curl_touch_distance: f32,

    #[schema(flag = "real-time")]
    #[schema(strings(
        help = "How close to your palm the tips of your fingers need to be to start registering a trigger pull."
    ))]
    #[schema(gui(slider(min = 0.0, max = 10.0)), suffix = "cm")]
    pub curl_trigger_distance: f32,

    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = 0.0, max = 100.0)), suffix = "%")]
    pub joystick_deadzone: f32,

    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = -5.0, max = 5.0)), suffix = "cm")]
    pub joystick_offset_horizontal: f32,

    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = -5.0, max = 5.0)), suffix = "cm")]
    pub joystick_offset_vertical: f32,

    #[schema(flag = "real-time")]
    #[schema(strings(
        help = "The radius of motion of the joystick. The joystick can be controlled if the thumb is within 2x this range."
    ))]
    #[schema(gui(slider(min = 0.0, max = 5.0)), suffix = "cm")]
    pub joystick_range: f32,

    #[schema(flag = "real-time")]
    #[schema(strings(
        help = "How long the gesture must be continuously held before it is activated."
    ))]
    #[schema(gui(slider(min = 0, max = 1000)), suffix = "ms")]
    pub activation_delay: u32,

    #[schema(flag = "real-time")]
    #[schema(strings(
        help = "How long the gesture must be continuously released before it is deactivated."
    ))]
    #[schema(gui(slider(min = 0, max = 1000)), suffix = "ms")]
    pub deactivation_delay: u32,

    #[schema(flag = "real-time")]
    #[schema(strings(
        help = "How long the after the gesture has been deactivated before it can be activated again."
    ))]
    #[schema(gui(slider(min = 0, max = 1000)), suffix = "ms")]
    pub repeat_delay: u32,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
#[schema(collapsible)]
pub struct HapticsConfig {
    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = 0.0, max = 5.0, step = 0.1)))]
    pub intensity_multiplier: f32,

    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = 0.0, max = 1.0, step = 0.01)))]
    pub amplitude_curve: f32,

    #[schema(strings(display_name = "Minimum duration"))]
    #[schema(flag = "real-time")]
    #[schema(gui(slider(min = 0.0, max = 0.1, step = 0.001)), suffix = "s")]
    pub min_duration_s: f32,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
pub struct HandSkeletonConfig {
    #[schema(flag = "steamvr-restart")]
    #[schema(strings(
        help = r"Enabling this will use separate tracker objects with the full skeletal tracking level when hand tracking is detected. This is required for VRChat hand tracking."
    ))]
    pub steamvr_input_2_0: bool,

    #[schema(flag = "real-time")]
    #[schema(strings(
        help = r"Predict hand skeleton to make it less floaty. It may make hands too jittery."
    ))]
    pub predict: bool,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
#[schema(collapsible)]
pub struct ControllersConfig {
    #[schema(strings(help = "Turning this off will make the controllers appear powered off."))]
    #[schema(flag = "real-time")]
    pub tracked: bool,

    #[schema(flag = "steamvr-restart")]
    #[schema(strings(
        help = "Enabling this passes skeletal hand data (finger tracking) to SteamVR."
    ))]
    pub hand_skeleton: Switch<HandSkeletonConfig>,

    #[schema(strings(
        help = r"Track hand skeleton while holding controllers. This will reduce hand tracking frequency to 30Hz.
Because of runtime limitations, this option is ignored when body tracking is active."
    ))]
    pub multimodal_tracking: bool,

    #[schema(flag = "real-time")]
    #[schema(strings(
        help = "Enabling this allows using hand gestures to emulate controller inputs."
    ))]
    pub hand_tracking_interaction: Switch<HandTrackingInteractionConfig>,

    #[schema(strings(
        display_name = "Prediction",
        help = r"Higher values make the controllers track smoother.
Technically, this is the time (counted in frames) between pose submitted to SteamVR and the corresponding virtual vsync happens.
Currently this cannot be reliably estimated automatically. The correct value should be 2 but 3 is default for smoother tracking at the cost of slight lag."
    ))]
    #[schema(gui(slider(min = 1.0, max = 10.0, logarithmic)), suffix = "frames")]
    pub steamvr_pipeline_frames: f32,

    #[schema(flag = "real-time")]
    pub haptics: Switch<HapticsConfig>,

    #[schema(flag = "steamvr-restart")]
    pub emulation_mode: ControllersEmulationMode,

    #[schema(flag = "steamvr-restart")]
    pub extra_openvr_props: Vec<OpenvrProperty>,

    #[schema(flag = "real-time")]
    // note: logarithmic scale seems to be glitchy for this control
    #[schema(gui(slider(min = 0.0, max = 1.0, step = 0.01)), suffix = "m/s")]
    pub linear_velocity_cutoff: f32,

    #[schema(flag = "real-time")]
    // note: logarithmic scale seems to be glitchy for this control
    #[schema(gui(slider(min = 0.0, max = 100.0, step = 1.0)), suffix = "°/s")]
    pub angular_velocity_cutoff: f32,

    #[schema(flag = "real-time")]
    #[schema(strings(help = "Right controller offset is mirrored horizontally"))]
    // note: logarithmic scale seems to be glitchy for this control
    #[schema(gui(slider(min = -0.5, max = 0.5, step = 0.001)), suffix = "m")]
    pub left_controller_position_offset: [f32; 3],

    #[schema(flag = "real-time")]
    #[schema(strings(help = "Right controller offset is mirrored horizontally"))]
    #[schema(gui(slider(min = -180.0, max = 180.0, step = 1.0)), suffix = "°")]
    pub left_controller_rotation_offset: [f32; 3],

    #[schema(flag = "real-time")]
    #[schema(strings(help = "Right controller offset is mirrored horizontally"))]
    // note: logarithmic scale seems to be glitchy for this control
    #[schema(gui(slider(min = -0.5, max = 0.5, step = 0.001)), suffix = "m")]
    pub left_hand_tracking_position_offset: [f32; 3],

    #[schema(flag = "real-time")]
    #[schema(strings(help = "Right controller offset is mirrored horizontally"))]
    #[schema(gui(slider(min = -180.0, max = 180.0, step = 1.0)), suffix = "°")]
    pub left_hand_tracking_rotation_offset: [f32; 3],

    #[schema(strings(help = "List of OpenXR-syle paths"))]
    pub button_mappings: Option<Vec<(String, Vec<ButtonBindingTarget>)>>,

    pub button_mapping_config: AutomaticButtonMappingConfig,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, Copy)]
pub enum PositionRecenteringMode {
    Disabled,
    LocalFloor,
    Local {
        #[schema(gui(slider(min = 0.0, max = 3.0)), suffix = "m")]
        view_height: f32,
    },
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, Copy)]
pub enum RotationRecenteringMode {
    Disabled,
    Yaw,
    Tilted,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
pub struct HeadsetConfig {
    #[schema(strings(
        help = r#"Disabled: the playspace origin is determined by the room-scale guardian setup.
Local floor: the origin is on the floor and resets when long pressing the oculus button.
Local: the origin resets when long pressing the oculus button, and is calculated as an offset from the current head position."#
    ))]
    #[schema(flag = "real-time")]
    pub position_recentering_mode: PositionRecenteringMode,

    #[schema(strings(
        help = r#"Disabled: the playspace orientation is determined by the room-scale guardian setup.
Yaw: the forward direction is reset when long pressing the oculus button.
Tilted: the world gets tilted when long pressing the oculus button. This is useful for using VR while laying down."#
    ))]
    #[schema(flag = "real-time")]
    pub rotation_recentering_mode: RotationRecenteringMode,

    #[schema(flag = "steamvr-restart")]
    pub controllers: Switch<ControllersConfig>,

    #[schema(flag = "steamvr-restart")]
    pub emulation_mode: HeadsetEmulationMode,

    #[schema(flag = "steamvr-restart")]
    pub extra_openvr_props: Vec<OpenvrProperty>,

    #[schema(flag = "steamvr-restart")]
    pub tracking_ref_only: bool,

    #[schema(flag = "steamvr-restart")]
    pub enable_vive_tracker_proxy: bool,

    pub face_tracking: Switch<FaceTrackingConfig>,

    #[schema(flag = "steamvr-restart")]
    pub body_tracking: Switch<BodyTrackingConfig>,

    #[schema(flag = "steamvr-restart")]
    #[schema(strings(display_name = "VMC"))]
    pub vmc: Switch<VMCConfig>,

    #[schema(strings(
        help = "Maximum prediction for head and controllers. Used to avoid too much jitter during loading."
    ))]
    #[schema(gui(slider(min = 0, max = 200, step = 5)), suffix = "ms")]
    pub max_prediction_ms: u64,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, Copy)]
#[schema(gui = "button_group")]
pub enum SocketProtocol {
    #[schema(strings(display_name = "UDP"))]
    Udp,
    #[schema(strings(display_name = "TCP"))]
    Tcp,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
pub struct DiscoveryConfig {
    #[cfg_attr(target_os = "linux", schema(flag = "hidden"))]
    #[schema(strings(
        help = "Allow untrusted clients to connect without confirmation. This is not recommended for security reasons."
    ))]
    pub auto_trust_clients: bool,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, Copy)]
pub enum SocketBufferSize {
    Default,
    Maximum,
    Custom(#[schema(suffix = "B")] u32),
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
pub struct ConnectionConfig {
    #[schema(strings(
        help = r#"UDP: Faster, but less stable than TCP. Try this if your network is well optimized and free of interference.
TCP: Slower than UDP, but more stable. Pick this if you experience video or audio stutters with UDP."#
    ))]
    pub stream_protocol: SocketProtocol,

    pub client_discovery: Switch<DiscoveryConfig>,

    #[schema(strings(
        help = r#"Which release type of client should ALVR look for when establishing a wired connection."#
    ))]
    pub wired_client_type: ClientFlavor,

    #[schema(strings(
        help = r#"Wether ALVR should try to automatically launch the client when establishing a wired connection."#
    ))]
    pub wired_client_autolaunch: bool,

    #[cfg_attr(
        windows,
        schema(strings(
            help = "If on_connect.bat exists alongside session.json, it will be run on headset connect. Env var ACTION will be set to `connect`."
        ))
    )]
    #[cfg_attr(
        not(windows),
        schema(strings(
            help = "If on_connect.sh exists alongside session.json, it will be run on headset connect. Env var ACTION will be set to `connect`."
        ))
    )]
    pub enable_on_connect_script: bool,

    #[cfg_attr(
        windows,
        schema(strings(
            help = "If on_disconnect.bat exists alongside session.json, it will be run on headset disconnect. Env var ACTION will be set to `disconnect`."
        ))
    )]
    #[cfg_attr(
        not(windows),
        schema(strings(
            help = "If on_disconnect.sh exists alongside session.json, it will be run on headset disconnect. Env var ACTION will be set to `disconnect`."
        ))
    )]
    #[schema(flag = "real-time")]
    pub enable_on_disconnect_script: bool,

    #[schema(strings(
        help = "Allow cross-origin browser requests to control ALVR settings remotely."
    ))]
    #[schema(flag = "real-time")]
    pub allow_untrusted_http: bool,

    #[schema(strings(
        help = r#"If the client, server or the network discarded one packet, discard packets until a IDR packet is found."#
    ))]
    pub avoid_video_glitching: bool,

    #[schema(gui(slider(min = 1024, max = 65507, logarithmic)), suffix = "B")]
    pub packet_size: i32,

    #[cfg_attr(not(target_os = "windows"), schema(flag = "hidden"))]
    #[schema(strings(
        display_name = "UDP: hand Windows many packets per send call",
        help = "Streamer on Windows, UDP only. Gives the network stack up to ~64 KB at once and lets it cut them into packets of the size above (UDP segmentation offload; done in software when the network adapter cannot). The packets on the wire stay the same, only the number of send calls drops, about 46 times at 1400 B. One call per packet capped the streamer at 0.4-2.7 Gbit/s. For PyroWave the packets are padded to full size so that consecutive ones can share a call (about 1% more data). If Windows refuses it, the streamer falls back to one call per packet on its own."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub udp_send_segmentation: bool,

    pub stream_port: u16,
    pub web_server_port: u16,
    pub osc_local_port: u16,

    #[schema(strings(display_name = "Streamer send buffer size"))]
    pub server_send_buffer_bytes: SocketBufferSize,

    #[schema(strings(display_name = "Streamer receive buffer size"))]
    pub server_recv_buffer_bytes: SocketBufferSize,

    #[schema(strings(display_name = "Client send buffer size"))]
    pub client_send_buffer_bytes: SocketBufferSize,

    #[schema(strings(display_name = "Client receive buffer size"))]
    pub client_recv_buffer_bytes: SocketBufferSize,

    #[schema(strings(
        help = r#"The server discards video packets if it can't push them to the network.
This could happen on TCP. A IDR frame is requested in this case."#
    ))]
    pub max_queued_server_video_frames: usize,

    #[schema(suffix = " frames")]
    pub statistics_history_size: usize,

    #[schema(strings(display_name = "Minimum IDR interval"))]
    #[schema(flag = "steamvr-restart")]
    #[schema(gui(slider(min = 5, max = 1000, step = 5)), suffix = "ms")]
    pub minimum_idr_interval_ms: u64,

    pub dscp: Option<DscpTos>,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, Copy)]
#[repr(u8)]
#[schema(gui = "button_group")]
pub enum DropProbability {
    Low = 0x01,
    Medium = 0x10,
    High = 0x11,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone, Copy)]
pub enum DscpTos {
    BestEffort,

    ClassSelector(#[schema(gui(slider(min = 1, max = 7)))] u8),

    AssuredForwarding {
        #[schema(gui(slider(min = 1, max = 4)))]
        class: u8,
        drop_probability: DropProbability,
    },

    ExpeditedForwarding,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
pub struct RawEventsConfig {
    #[schema(flag = "real-time")]
    pub hide_spammy_events: bool,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
pub struct LoggingConfig {
    #[schema(strings(help = "Notification tips teach you how to use ALVR"))]
    pub show_notification_tip: bool,

    #[schema(strings(help = "This applies only to certain error or warning messages."))]
    #[schema(flag = "steamvr-restart")]
    pub prefer_backtrace: bool,

    #[schema(flag = "real-time")]
    pub notification_level: LogSeverity,

    pub client_log_report_level: Switch<LogSeverity>,

    #[schema(flag = "real-time")]
    pub show_raw_events: Switch<RawEventsConfig>,

    #[schema(strings(help = "Write logs into the session_log.txt file."))]
    pub log_to_disk: bool,

    #[schema(flag = "real-time")]
    pub log_tracking: bool,

    #[schema(flag = "real-time")]
    pub log_button_presses: bool,

    #[schema(flag = "real-time")]
    pub log_haptics: bool,

    #[cfg_attr(not(debug_assertions), schema(flag = "hidden"))]
    #[schema(strings(help = "These settings enable extra spammy logs for debugging purposes."))]
    pub debug_groups: DebugGroupsConfig,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
pub struct SteamvrLauncher {
    #[schema(strings(display_name = "Open and close SteamVR with dashboard"))]
    pub open_close_steamvr_with_dashboard: bool,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
pub struct RollingVideoFilesConfig {
    #[schema(strings(display_name = "Duration"))]
    #[schema(suffix = "s")]
    pub duration_s: u64,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
pub struct CaptureConfig {
    #[schema(strings(display_name = "Start video recording at client connection"))]
    pub startup_video_recording: bool,

    pub rolling_video_files: Switch<RollingVideoFilesConfig>,

    #[schema(flag = "steamvr-restart")]
    pub capture_frame_dir: String,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
pub struct Patches {
    #[schema(strings(
        help = "Async Compute is currently broken in SteamVR, keep disabled. ONLY FOR TESTING."
    ))]
    #[schema(flag = "steamvr-restart")]
    pub linux_async_compute: bool,
    #[schema(strings(
        help = "Async reprojection only works if you can always hit at least half of your refresh rate.",
    ))]
    #[schema(flag = "steamvr-restart")]
    pub linux_async_reprojection: bool,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
pub struct NewVersionPopupConfig {
    pub hide_while_version: String,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
pub struct ExtraConfig {
    pub steamvr_launcher: SteamvrLauncher,
    pub capture: CaptureConfig,
    pub logging: LoggingConfig,
    #[cfg_attr(not(target_os = "linux"), schema(flag = "hidden"))]
    pub patches: Patches,

    #[schema(
        strings(help = "Linear and angular velocity multiplier for debug purposes.
It does not update in real time.")
    )]
    pub velocities_multiplier: f32,

    pub open_setup_wizard: bool,
    pub new_version_popup: Switch<NewVersionPopupConfig>,
}

#[derive(SettingsSchema, Serialize, Deserialize, Clone)]
pub struct Settings {
    pub video: VideoConfig,
    pub rendering: RenderingConfig,
    pub audio: AudioConfig,
    pub headset: HeadsetConfig,
    pub connection: ConnectionConfig,
    pub extra: ExtraConfig,
}

pub fn session_settings_default() -> SettingsDefault {
    let view_resolution = FrameSizeDefault {
        variant: FrameSizeDefaultVariant::Absolute,
        Scale: 1.0,
        Absolute: FrameSizeAbsoluteDefault {
            width: 2144,
            height: OptionalDefault {
                set: false,
                content: 1072,
            },
        },
    };
    let default_custom_audio_device = CustomAudioDeviceConfigDefault {
        NameSubstring: "".into(),
        Index: 0,
        variant: CustomAudioDeviceConfigDefaultVariant::NameSubstring,
    };
    let default_custom_openvr_props = VectorDefault {
        gui_collapsed: true,
        element: OpenvrPropertyDefault {
            key: OpenvrPropKeyDefault {
                variant: OpenvrPropKeyDefaultVariant::TrackingSystemNameString,
            },
            value: "".into(),
        },
        content: vec![],
    };
    let socket_buffer = SocketBufferSizeDefault {
        Custom: 100000,
        variant: SocketBufferSizeDefaultVariant::Maximum,
    };

    SettingsDefault {
        video: VideoConfigDefault {
            passthrough: SwitchDefault {
                enabled: false,
                content: PassthroughModeDefault {
                    variant: PassthroughModeDefaultVariant::Blend,
                    Blend: PassthroughModeBlendDefault {
                        premultiplied_alpha: true,
                        threshold: 0.5,
                    },
                    RgbChromaKey: RgbChromaKeyConfigDefault {
                        red: 0,
                        green: 255,
                        blue: 0,
                        distance_threshold: 85,
                        feathering: 0.05,
                    },
                    HsvChromaKey: HsvChromaKeyConfigDefault {
                        hue_start_max_deg: 70.0,
                        hue_start_min_deg: 80.0,
                        hue_end_min_deg: 160.0,
                        hue_end_max_deg: 170.0,
                        saturation_start_max: 0.2,
                        saturation_start_min: 0.3,
                        saturation_end_min: 1.0,
                        saturation_end_max: 1.1,
                        value_start_max: 0.0,
                        value_start_min: 0.1,
                        value_end_min: 1.0,
                        value_end_max: 1.1,
                    },
                },
            },
            clientside_post_processing: SwitchDefault {
                enabled: false,
                content: ClientsidePostProcessingConfigDefault {
                    super_sampling: ClientsidePostProcessingSuperSamplingModeDefault {
                        variant: ClientsidePostProcessingSuperSamplingModeDefaultVariant::Quality,
                    },
                    sharpening: ClientsidePostProcessingSharpeningModeDefault {
                        variant: ClientsidePostProcessingSharpeningModeDefaultVariant::Quality,
                    },
                },
            },
            upscaling: SwitchDefault {
                enabled: false,
                content: UpscalingConfigDefault {
                    edge_direction: true,
                    edge_threshold: 4.0,
                    edge_sharpness: 2.0,
                    upscale_factor: 1.5,
                },
            },
            adapter_index: 0,
            transcoding_view_resolution: view_resolution.clone(),
            emulated_headset_view_resolution: view_resolution,
            preferred_fps: 72.,
            max_buffering_frames: 2.0,
            buffering_history_weight: 0.90,
            enforce_server_frame_pacing: true,
            // On by default: A/B with JPEG XS (2026-09-13) kept game_time low in 3 of 3 sessions
            // (1 of 3 without) and did no harm. See StatisticsManager::phase_lock_vsync_to_tracking.
            phase_lock_frame_pacing: true,
            phase_lock_track_pickup: false,
            bitrate: BitrateConfigDefault {
                gui_collapsed: false,
                mode: BitrateModeDefault {
                    ConstantMbps: 30,
                    Adaptive: BitrateModeAdaptiveDefault {
                        gui_collapsed: true,
                        saturation_multiplier: 0.95,
                        max_throughput_mbps: SwitchDefault {
                            enabled: false,
                            content: 100,
                        },
                        min_throughput_mbps: SwitchDefault {
                            enabled: false,
                            content: 5,
                        },
                        max_network_latency_ms: SwitchDefault {
                            enabled: false,
                            content: 8,
                        },
                        encoder_latency_limiter: SwitchDefault {
                            enabled: true,
                            content: EncoderLatencyLimiterDefault {
                                max_saturation_multiplier: 0.9,
                            },
                        },
                        decoder_latency_limiter: SwitchDefault {
                            enabled: true,
                            content: DecoderLatencyLimiterDefault {
                                gui_collapsed: false,
                                max_decoder_latency_ms: 30,
                                latency_overstep_frames: 90,
                                latency_overstep_multiplier: 0.99,
                            },
                        },
                    },
                    variant: BitrateModeDefaultVariant::ConstantMbps,
                },
                adapt_to_framerate: SwitchDefault {
                    enabled: false,
                    content: BitrateAdaptiveFramerateConfigDefault {
                        framerate_reset_threshold_multiplier: 2.0,
                    },
                },
                history_size: 256,
                image_corruption_fix: false,
            },
            preferred_codec: CodecTypeDefault {
                variant: CodecTypeDefaultVariant::H264,
            },
            encoder_config: EncoderConfigDefault {
                gui_collapsed: true,
                rate_control_mode: RateControlModeDefault {
                    variant: RateControlModeDefaultVariant::Cbr,
                },
                filler_data: false,
                h264_profile: H264ProfileDefault {
                    variant: H264ProfileDefaultVariant::High,
                },
                entropy_coding: EntropyCodingDefault {
                    variant: EntropyCodingDefaultVariant::Cavlc,
                },
                use_10bit: false,
                server_overrides_use_10bit: false,
                use_full_range: true,
                server_overrides_use_full_range: false,
                encoding_gamma: 1.0,
                server_overrides_encoding_gamma: false,
                hdr: HDRConfigDefault {
                    gui_collapsed: true,
                    enable_hdr: false,
                    server_overrides_enable_hdr: false,
                    force_hdr_srgb_correction: false,
                    clamp_hdr_extended_range: false,
                },
                nvenc: NvencConfigDefault {
                    gui_collapsed: true,
                    quality_preset: EncoderQualityPresetNvidiaDefault {
                        variant: EncoderQualityPresetNvidiaDefaultVariant::P1,
                    },
                    tuning_preset: NvencTuningPresetDefault {
                        variant: NvencTuningPresetDefaultVariant::LowLatency,
                    },
                    multi_pass: NvencMultiPassDefault {
                        variant: NvencMultiPassDefaultVariant::QuarterResolution,
                    },
                    adaptive_quantization_mode: NvencAdaptiveQuantizationModeDefault {
                        variant: NvencAdaptiveQuantizationModeDefaultVariant::Spatial,
                    },
                    low_delay_key_frame_scale: -1,
                    refresh_rate: -1,
                    enable_intra_refresh: false,
                    intra_refresh_period: -1,
                    intra_refresh_count: -1,
                    max_num_ref_frames: -1,
                    gop_length: -1,
                    p_frame_strategy: -1,
                    rate_control_mode: -1,
                    rc_buffer_size: -1,
                    rc_initial_delay: -1,
                    rc_max_bitrate: -1,
                    rc_average_bitrate: -1,
                    enable_weighted_prediction: false,
                    foveated_qp_map: SwitchDefault {
                        enabled: false,
                        content: FoveatedQpMapConfigDefault {
                            center_qp_offset: -4,
                            edge_qp_offset: 3,
                        },
                    },
                    split_eyes: false,
                    mv_hevc: false,
                },
                quality_preset: EncoderQualityPresetDefault {
                    variant: EncoderQualityPresetDefaultVariant::Speed,
                },
                enable_vbaq: false,
                amf: AmfConfigDefault {
                    gui_collapsed: true,
                    enable_pre_analysis: false,
                    enable_hmqb: false,
                    use_preproc: false,
                    preproc_sigma: 4,
                    preproc_tor: 7,
                },
                software: SoftwareEncodingConfigDefault {
                    gui_collapsed: true,
                    force_software_encoding: false,
                    thread_count: 0,
                },
                pyrowave: PyroWaveConfigDefault {
                    gui_collapsed: true,
                    bits_per_pixel: 3.0,
                    stripe_height: 64,
                    chroma_444: false,
                    intermediate_16bit: true,
                    high_priority_queue: true,
                    quality_target: SwitchDefault {
                        enabled: false,
                        content: 52,
                    },
                    headset_weights: true,
                },
            },
            server_frame_interpolation: ServerFrameInterpolationConfigDefault {
                gui_collapsed: true,
                frame_generation: ServerFrameGenerationDefault {
                    variant: ServerFrameGenerationDefaultVariant::Off,
                },
                method: ServerFrameGenerationMethodDefault {
                    variant: ServerFrameGenerationMethodDefaultVariant::Interpolation,
                },
                motion_choice: true,
                game_frame_view: true,
            },
            frame_interpolation: FrameInterpolationConfigDefault {
                gui_collapsed: true,
                frame_generation: FrameGenerationDefault {
                    variant: FrameGenerationDefaultVariant::Off,
                },
                motion_vectors: false,
                motion_choice: true,
                motion_choice_edges: true,
                motion_choice_rigid_text: true,
                motion_choice_per_generated_frame: true,
                motion_vectors_level: OpticalFlowPerfLevelDefault {
                    variant: OpticalFlowPerfLevelDefaultVariant::Slow,
                },
                motion_vectors_both_directions: true,
                motion_vectors_quarter_resolution: false,
                motion_vectors_grid: OpticalFlowGridDefault {
                    variant: OpticalFlowGridDefaultVariant::Texels4,
                },
                motion_vectors_neighbourhood_check: true,
                motion_vectors_pattern_check: true,
                motion_vectors_cut_threshold: 30,
                motion_vectors_follow_surroundings: true,
                motion_vectors_from_game: false,
                motion_vectors_compensate_rotation: false,
                motion_vectors_rotation_hints: false,
                motion_vectors_planes: false,
                hud_mask_from_game: true,
            },
            mediacodec_extra_options: {
                fn int32_default(int32: i32) -> MediacodecPropertyDefault {
                    MediacodecPropertyDefault {
                        ty: MediacodecPropTypeDefault {
                            variant: MediacodecPropTypeDefaultVariant::Int32,
                        },
                        value: int32.to_string(),
                    }
                }
                DictionaryDefault {
                    gui_collapsed: true,
                    key: "".into(),
                    value: int32_default(0),
                    content: vec![
                        ("operating-rate".into(), int32_default(i32::MAX)),
                        ("priority".into(), int32_default(0)),
                        // low-latency: only applicable on API level 30. Quest 1 and 2 might not be
                        // cabable, since they are on level 29.
                        // ("low-latency".into(), int32_default(1)), // Android smartphones crashes enabling this feature (https://github.com/PhoneVR-Developers/alvr-cardboard/issues/5)
                        (
                            "vendor.qti-ext-dec-low-latency.enable".into(),
                            int32_default(1),
                        ),
                    ],
                }
            },
            foveated_encoding: SwitchDefault {
                enabled: true,
                content: FoveatedEncodingConfigDefault {
                    gui_collapsed: true,
                    force_enable: false,
                    center_size_x: 0.45,
                    center_size_y: 0.4,
                    center_shift_x: 0.4,
                    center_shift_y: 0.1,
                    edge_ratio_x: 4.,
                    edge_ratio_y: 5.,
                },
            },
            clientside_foveation: SwitchDefault {
                enabled: false,
                content: ClientsideFoveationConfigDefault {
                    mode: ClientsideFoveationModeDefault {
                        Static: ClientsideFoveationModeStaticDefault {
                            level: ClientsideFoveationLevelDefault {
                                variant: ClientsideFoveationLevelDefaultVariant::High,
                            },
                        },
                        Dynamic: ClientsideFoveationModeDynamicDefault {
                            max_level: ClientsideFoveationLevelDefault {
                                variant: ClientsideFoveationLevelDefaultVariant::High,
                            },
                        },
                        variant: ClientsideFoveationModeDefaultVariant::Dynamic,
                    },
                    vertical_offset_deg: 0.0,
                },
            },
            force_software_decoder: false,
            color_correction: SwitchDefault {
                enabled: false,
                content: ColorCorrectionConfigDefault {
                    brightness: 0.,
                    contrast: 0.,
                    saturation: 0.5,
                    gamma: 1.,
                    sharpening: 0.5,
                },
            },
        },
        rendering: RenderingConfigDefault {
            foveated_rendering: false,
            upscaling: true,
            hidden_area: SwitchDefault {
                enabled: false,
                content: HiddenAreaConfigDefault {
                    radius: 1.3,
                    via_dll: true,
                },
            },
        },
        audio: AudioConfigDefault {
            game_audio: SwitchDefault {
                enabled: true,
                content: GameAudioConfigDefault {
                    gui_collapsed: true,
                    device: OptionalDefault {
                        set: false,
                        content: default_custom_audio_device.clone(),
                    },
                    mute_when_streaming: true,
                    buffering: AudioBufferingConfigDefault {
                        gui_collapsed: true,
                        average_buffering_ms: 50,
                        batch_ms: 10,
                    },
                },
            },
            microphone: SwitchDefault {
                enabled: cfg!(target_os = "linux"),
                content: MicrophoneConfigDefault {
                    gui_collapsed: true,
                    devices: MicrophoneDevicesConfigDefault {
                        Custom: MicrophoneDevicesConfigCustomDefault {
                            source: default_custom_audio_device.clone(),
                            sink: default_custom_audio_device,
                        },
                        variant: MicrophoneDevicesConfigDefaultVariant::Automatic,
                    },
                    buffering: AudioBufferingConfigDefault {
                        gui_collapsed: true,
                        average_buffering_ms: 50,
                        batch_ms: 10,
                    },
                },
            },
        },
        headset: HeadsetConfigDefault {
            emulation_mode: HeadsetEmulationModeDefault {
                Custom: HeadsetEmulationModeCustomDefault {
                    serial_number: "Unknown".into(),
                },
                variant: HeadsetEmulationModeDefaultVariant::Quest2,
            },
            extra_openvr_props: default_custom_openvr_props.clone(),
            tracking_ref_only: false,
            enable_vive_tracker_proxy: false,
            face_tracking: SwitchDefault {
                enabled: false,
                content: FaceTrackingConfigDefault {
                    gui_collapsed: true,
                    sources: FaceTrackingSourcesConfigDefault {
                        eye_tracking_fb: true,
                        face_tracking_fb: true,
                        eye_expressions_htc: true,
                        lip_expressions_htc: true,
                        face_tracking_pico: true,
                    },
                    sink: FaceTrackingSinkConfigDefault {
                        VrchatEyeOsc: FaceTrackingSinkConfigVrchatEyeOscDefault { port: 9000 },
                        variant: FaceTrackingSinkConfigDefaultVariant::VrchatEyeOsc,
                    },
                },
            },
            body_tracking: SwitchDefault {
                enabled: false,
                content: BodyTrackingConfigDefault {
                    gui_collapsed: true,
                    sources: BodyTrackingSourcesConfigDefault {
                        body_tracking_fb: SwitchDefault {
                            enabled: true,
                            content: BodyTrackingFBConfigDefault { full_body: true },
                        },
                        body_tracking_bd: SwitchDefault {
                            enabled: true,
                            content: BodyTrackingBDConfigDefault {
                                BodyTracking: BodyTrackingBDConfigBodyTrackingDefault {
                                    high_accuracy: true,
                                    prompt_calibration_on_start: true,
                                },
                                variant: BodyTrackingBDConfigDefaultVariant::BodyTracking,
                            },
                        },
                    },
                    sink: BodyTrackingSinkConfigDefault {
                        VrchatBodyOsc: BodyTrackingSinkConfigVrchatBodyOscDefault { port: 9000 },
                        variant: BodyTrackingSinkConfigDefaultVariant::FakeViveTracker,
                    },
                    tracked: true,
                },
            },
            vmc: SwitchDefault {
                enabled: false,
                content: VMCConfigDefault {
                    gui_collapsed: true,
                    host: "127.0.0.1".into(),
                    port: 39539,
                    publish: true,
                    orientation_correction: true,
                },
            },
            controllers: SwitchDefault {
                enabled: true,
                content: ControllersConfigDefault {
                    gui_collapsed: false,
                    tracked: true,
                    hand_skeleton: SwitchDefault {
                        enabled: true,
                        content: HandSkeletonConfigDefault {
                            steamvr_input_2_0: true,
                            predict: false,
                        },
                    },
                    multimodal_tracking: false,
                    emulation_mode: ControllersEmulationModeDefault {
                        Custom: ControllersEmulationModeCustomDefault {
                            serial_number: "ALVR Controller".into(),
                            button_set: VectorDefault {
                                gui_collapsed: false,
                                element: "/user/hand/left/input/a/click".into(),
                                content: vec![],
                            },
                        },
                        variant: ControllersEmulationModeDefaultVariant::Quest2Touch,
                    },
                    extra_openvr_props: default_custom_openvr_props,
                    button_mappings: OptionalDefault {
                        set: false,
                        content: DictionaryDefault {
                            gui_collapsed: false,
                            key: "/user/hand/left/input/a/click".into(),
                            value: VectorDefault {
                                gui_collapsed: false,
                                element: ButtonBindingTargetDefault {
                                    destination: "/user/hand/left/input/a/click".into(),
                                    mapping_type: ButtonMappingTypeDefault {
                                        HysteresisThreshold: HysteresisThresholdDefault {
                                            value: 0.5,
                                            deviation: 0.05,
                                        },
                                        BinaryToScalar: BinaryToScalarStatesDefault {
                                            off: 0.0,
                                            on: 1.0,
                                        },
                                        Remap: RangeDefault { min: 0.0, max: 1.0 },
                                        variant: ButtonMappingTypeDefaultVariant::Passthrough,
                                    },
                                    binary_conditions: VectorDefault {
                                        gui_collapsed: true,
                                        element: "/user/hand/left/input/trigger/touch".into(),
                                        content: vec![],
                                    },
                                },
                                content: vec![],
                            },
                            content: vec![],
                        },
                    },
                    button_mapping_config: AutomaticButtonMappingConfigDefault {
                        gui_collapsed: true,
                        click_threshold: HysteresisThresholdDefault {
                            value: 0.5,
                            deviation: 0.05,
                        },
                        touch_threshold: HysteresisThresholdDefault {
                            value: 0.1,
                            deviation: 0.05,
                        },
                        force_threshold: 0.8,
                    },
                    hand_tracking_interaction: SwitchDefault {
                        enabled: false,
                        content: HandTrackingInteractionConfigDefault {
                            only_touch: false,
                            pinch_touch_distance: 0.0,
                            pinch_trigger_distance: 0.25,
                            curl_touch_distance: 2.0,
                            curl_trigger_distance: 2.5,
                            joystick_deadzone: 40.0,
                            joystick_offset_horizontal: 0.0,
                            joystick_offset_vertical: 0.0,
                            joystick_range: 1.0,
                            repeat_delay: 100,
                            activation_delay: 50,
                            deactivation_delay: 100,
                        },
                    },
                    steamvr_pipeline_frames: 2.1,
                    linear_velocity_cutoff: 0.05,
                    angular_velocity_cutoff: 10.0,
                    left_controller_position_offset: ArrayDefault {
                        gui_collapsed: true,
                        content: [0.0, 0.0, -0.11],
                    },
                    left_controller_rotation_offset: ArrayDefault {
                        gui_collapsed: true,
                        content: [0.0; 3],
                    },
                    left_hand_tracking_position_offset: ArrayDefault {
                        gui_collapsed: true,
                        content: [0.04, -0.02, -0.13],
                    },
                    left_hand_tracking_rotation_offset: ArrayDefault {
                        gui_collapsed: true,
                        content: [0.0, -45.0, -90.0],
                    },
                    haptics: SwitchDefault {
                        enabled: true,
                        content: HapticsConfigDefault {
                            gui_collapsed: true,
                            intensity_multiplier: 1.0,
                            amplitude_curve: 1.0,
                            min_duration_s: 0.01,
                        },
                    },
                },
            },
            position_recentering_mode: PositionRecenteringModeDefault {
                Local: PositionRecenteringModeLocalDefault { view_height: 1.5 },
                variant: PositionRecenteringModeDefaultVariant::LocalFloor,
            },
            rotation_recentering_mode: RotationRecenteringModeDefault {
                variant: RotationRecenteringModeDefaultVariant::Yaw,
            },
            max_prediction_ms: 100,
        },
        connection: ConnectionConfigDefault {
            stream_protocol: SocketProtocolDefault {
                variant: SocketProtocolDefaultVariant::Udp,
            },
            client_discovery: SwitchDefault {
                enabled: true,
                content: DiscoveryConfigDefault {
                    auto_trust_clients: cfg!(debug_assertions),
                },
            },
            wired_client_type: ClientFlavorDefault {
                Custom: "alvr.client".to_owned(),
                variant: if alvr_common::is_stable() {
                    ClientFlavorDefaultVariant::Store
                } else {
                    ClientFlavorDefaultVariant::Github
                },
            },
            wired_client_autolaunch: true,
            web_server_port: 8082,
            stream_port: 9944,
            osc_local_port: 9942,
            dscp: OptionalDefault {
                set: false,
                content: DscpTosDefault {
                    ClassSelector: 7,
                    AssuredForwarding: DscpTosAssuredForwardingDefault {
                        class: 4,
                        drop_probability: DropProbabilityDefault {
                            variant: DropProbabilityDefaultVariant::Low,
                        },
                    },
                    variant: DscpTosDefaultVariant::ExpeditedForwarding,
                },
            },
            server_send_buffer_bytes: socket_buffer.clone(),
            server_recv_buffer_bytes: socket_buffer.clone(),
            client_send_buffer_bytes: socket_buffer.clone(),
            client_recv_buffer_bytes: socket_buffer,
            max_queued_server_video_frames: 1024,
            avoid_video_glitching: false,
            minimum_idr_interval_ms: 100,
            enable_on_connect_script: false,
            enable_on_disconnect_script: false,
            allow_untrusted_http: false,
            packet_size: 1400,
            udp_send_segmentation: true,
            statistics_history_size: 256,
        },
        extra: ExtraConfigDefault {
            logging: LoggingConfigDefault {
                client_log_report_level: SwitchDefault {
                    enabled: true,
                    content: LogSeverityDefault {
                        variant: LogSeverityDefaultVariant::Error,
                    },
                },
                log_to_disk: cfg!(debug_assertions),
                log_button_presses: false,
                log_tracking: false,
                log_haptics: false,
                notification_level: LogSeverityDefault {
                    variant: if cfg!(debug_assertions) {
                        LogSeverityDefaultVariant::Info
                    } else {
                        LogSeverityDefaultVariant::Warning
                    },
                },
                show_raw_events: SwitchDefault {
                    enabled: false,
                    content: RawEventsConfigDefault {
                        hide_spammy_events: false,
                    },
                },
                prefer_backtrace: false,
                show_notification_tip: true,
                debug_groups: DebugGroupsConfigDefault {
                    server_impl: false,
                    client_impl: false,
                    server_core: false,
                    client_core: false,
                    connection: false,
                    sockets: false,
                    server_gfx: false,
                    client_gfx: false,
                    encoder: false,
                    decoder: false,
                },
            },
            steamvr_launcher: SteamvrLauncherDefault {
                open_close_steamvr_with_dashboard: false,
            },
            capture: CaptureConfigDefault {
                startup_video_recording: false,
                rolling_video_files: SwitchDefault {
                    enabled: false,
                    content: RollingVideoFilesConfigDefault { duration_s: 5 },
                },
                capture_frame_dir: if !cfg!(target_os = "linux") {
                    "/tmp".into()
                } else {
                    "".into()
                },
            },
            patches: PatchesDefault {
                linux_async_compute: false,
                linux_async_reprojection: false,
            },
            velocities_multiplier: 1.0,
            open_setup_wizard: alvr_common::is_stable() || alvr_common::is_nightly(),
            new_version_popup: SwitchDefault {
                enabled: alvr_common::is_stable(),
                content: NewVersionPopupConfigDefault {
                    hide_while_version: ALVR_VERSION.to_string(),
                },
            },
        },
    }
}
