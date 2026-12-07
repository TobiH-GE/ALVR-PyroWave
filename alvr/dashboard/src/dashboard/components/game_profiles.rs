// The game profiles: one file per profile in foveation_profiles next to session.json, and
// default.json there with the default values.
//
// Settings -> Rendering: the three switches (session) for foveated rendering, upscaling and the
// lens mask, and below them the default values of foveated rendering and upscaling (default.json;
// the lens mask's are the session's own). They are for every game that does not override them.
// Settings -> Profiles: a profile per game, each part (foveated rendering, upscaling, lens mask)
// overridden or not; a part turned on that never had values of its own starts from the global
// ones. Also the game's emulated headset view resolution override, which ALVR-Host gives the
// game instead of the Video setting (ALVR Home changes it too, home_profiles.cpp).
//
// The driver reads all of it while games run (GameFoveation.cpp; it writes
// foveation_last_game.json when a game starts, which the Profiles tab shows and selects).

use super::settings_controls::{reset::reset_button, INDENTATION_STEP};
use alvr_gui_common::theme::{log_colors::INFO_LIGHT, OK_GREEN};
use eframe::{
    egui::{self, ComboBox, Grid, Layout, RichText, Slider, TextEdit, Ui},
    emath::Align,
};
use serde::{Deserialize, Serialize};
use std::{
    fs,
    path::{Path, PathBuf},
    time::{Duration, Instant},
};

const POLL_INTERVAL: Duration = Duration::from_secs(1);
const DEFAULT_FILE: &str = "default.json";
// As the settings grids (settings.rs).
const MIN_COLUMN_SIZE: f32 = 300.0;

#[derive(Serialize, Deserialize, Clone, PartialEq)]
#[serde(default)]
struct GameProfile {
    name: String,
    // The game's program: known by its full path (`path`); its file name (`executable`, kept from
    // the path) only where the profile has no path or its program is not there any more.
    executable: String,
    path: String,
    match_path: bool, // from before: the path counts always now
    // Foveated rendering: on, and its zones.
    enabled: bool,
    // "radial", or "encoding": coarser only where the foveated encoding drops the detail anyway.
    mode: String,
    inner_radius: f32,
    mid_radius: f32,
    outer_radius: f32,
    favor_horizontal: bool,
    center_shift_x: f32,
    center_shift_y: f32,
    eye_order: String,
    // The coarsest shading, per axis: 4 (4x4) or 2 (2x2, for games that draw nothing at 4x4).
    max_rate: u32,
    // Upscaling (after vrperfkit): the game renders at render_scale per axis (the DLL lowers its
    // render size as it starts), the streamer scales the eyes back up with upscale_method ("fsr",
    // "nis" or "cas"), sharpening by sharpness (0..1), within upscale_radius (parts of the eye's
    // height) of the centre, bilinear beyond. mip_bias: the game's textures as detailed as at the
    // full render size (bias log2(render_scale) times mip_bias_strength).
    upscaling: bool,
    upscale_method: String,
    render_scale: f32,
    sharpness: f32,
    upscale_radius: f32,
    mip_bias: bool,
    mip_bias_strength: f32,
    // A game's profile: which parts it sets itself (the others are the global ones), and whether
    // a part ever had values of its own (else turning it on starts from the global ones).
    foveation_override: bool,
    upscaling_override: bool,
    lens_mask_override: bool,
    foveation_set: bool,
    upscaling_set: bool,
    lens_mask_set: bool,
    lens_mask: LensMask,
    // Before the overrides: a profile ALVR Home made only for a resolution override (read, then
    // turned into the overrides above).
    rendering_from_default: bool,
    resolution_override: ResolutionOverride,
}

// A game's own lens mask (as Rendering -> Lens mask).
#[derive(Serialize, Deserialize, Clone, PartialEq)]
#[serde(default)]
struct LensMask {
    enabled: bool,
    radius: f32,
    via_dll: bool,
}

impl Default for LensMask {
    fn default() -> Self {
        Self { enabled: false, radius: 1.3, via_dll: true }
    }
}

// Video -> Emulated headset view resolution for this game: a share of the headset's own view
// size ("Scale", in whole percent), or pixels ("Absolute", height 0: from the headset's aspect).
#[derive(Serialize, Deserialize, Clone, PartialEq)]
#[serde(default)]
struct ResolutionOverride {
    enabled: bool,
    variant: String,
    percent: u32,
    width: u32,
    height: u32,
}

impl Default for ResolutionOverride {
    fn default() -> Self {
        Self { enabled: false, variant: "Scale".into(), percent: 100, width: 2048, height: 0 }
    }
}

// headset_view.json, which the server writes when a headset connects.
#[derive(Deserialize, Clone, Copy, PartialEq, Default)]
#[serde(default)]
struct HeadsetView {
    native_width: u32,
    native_height: u32,
    emulated_width: u32,
    emulated_height: u32,
}

impl HeadsetView {
    fn known(&self) -> bool {
        self.native_width > 0 && self.native_height > 0 && self.emulated_width > 0
    }

    // The pixels per eye an override gives, as the server works them out (rounded down to 32).
    fn pixels(&self, o: &ResolutionOverride) -> Option<(u32, u32)> {
        if !self.known() {
            return None;
        }
        let align = |v: f32| ((v / 32.0).floor() * 32.0) as u32;
        let (w, h) = if o.variant == "Absolute" {
            let height = if o.height > 0 { o.height as f32 } else { o.width as f32 * self.native_height as f32 / self.native_width as f32 };
            (o.width as f32, height)
        } else {
            let scale = o.percent as f32 / 100.0;
            (self.native_width as f32 * scale, self.native_height as f32 * scale)
        };
        Some((align(w), align(h)))
    }
}

impl Default for GameProfile {
    fn default() -> Self {
        Self {
            name: "Default".into(),
            executable: String::new(),
            path: String::new(),
            match_path: false,
            enabled: true,
            mode: "radial".into(),
            inner_radius: 0.3,
            mid_radius: 0.4,
            outer_radius: 0.5,
            favor_horizontal: true,
            center_shift_x: 0.0,
            center_shift_y: 0.0,
            eye_order: String::new(),
            max_rate: 4,
            upscaling: false,
            upscale_method: "fsr".into(),
            render_scale: 0.8,
            sharpness: 0.7,
            upscale_radius: 0.6,
            mip_bias: true,
            mip_bias_strength: 1.0,
            foveation_override: false,
            upscaling_override: false,
            lens_mask_override: false,
            foveation_set: false,
            upscaling_set: false,
            lens_mask_set: false,
            lens_mask: LensMask::default(),
            rendering_from_default: false,
            resolution_override: ResolutionOverride::default(),
        }
    }
}

// The Rendering tab's switches and lens mask (the session's), handed in by the settings tab.
#[derive(Clone, Copy, Default)]
pub struct RenderingGlobals {
    pub foveation: bool,
    pub upscaling: bool,
    pub lens_mask: bool,
    pub lens_radius: f32,
    pub lens_via_dll: bool,
}

impl GameProfile {
    fn take_foveation(&mut self, from: &GameProfile) {
        self.mode = from.mode.clone();
        self.inner_radius = from.inner_radius;
        self.mid_radius = from.mid_radius;
        self.outer_radius = from.outer_radius;
        self.favor_horizontal = from.favor_horizontal;
        self.center_shift_x = from.center_shift_x;
        self.center_shift_y = from.center_shift_y;
        self.eye_order = from.eye_order.clone();
        self.max_rate = from.max_rate;
    }

    fn take_upscaling(&mut self, from: &GameProfile) {
        self.upscale_method = from.upscale_method.clone();
        self.render_scale = from.render_scale;
        self.sharpness = from.sharpness;
        self.upscale_radius = from.upscale_radius;
        self.mip_bias = from.mip_bias;
        self.mip_bias_strength = from.mip_bias_strength;
    }

    // No path, or its program is not there any more (the game moved or was installed anew).
    fn path_gone(&self) -> bool {
        self.path.is_empty() || !Path::new(&self.path).is_file()
    }

    // The program's file name from the path.
    fn executable_from_path(&mut self) {
        if let Some(name) = Path::new(self.path.trim()).file_name() {
            self.executable = name.to_string_lossy().to_string();
        }
        self.path = self.path.trim().to_string();
    }
}

#[derive(Deserialize, Clone, PartialEq, Default)]
#[serde(default)]
struct LastGame {
    executable: String,
    path: String,
    profile: String,
}

#[derive(Clone, PartialEq)]
enum Choice {
    None,
    // A saved profile, by its file name.
    Saved(String),
    // A new profile for a program (full path, game name): the last game started's, or one the
    // Games tab's "Profile" asked for.
    New(String, String),
}

pub struct GameProfilesEditor {
    dir: PathBuf,
    last_game_file: PathBuf,
    // The defaults (Rendering tab), as saved and as edited.
    default: GameProfile,
    default_edit: GameProfile,
    default_status: String,
    saved: Vec<(String, GameProfile)>,
    last_game: LastGame,
    choice: Choice,
    // What is shown and edited, saved only with Save. Until then the driver takes it from the
    // preview file for the game the profile is for, so changes show at once.
    edit: GameProfile,
    status: String,
    last_poll: Option<Instant>,
    preview_file: PathBuf,
    previewed: Option<(String, GameProfile)>,
    last_preview: Option<Instant>,
    headset_view_file: PathBuf,
    headset_view: HeadsetView,
}

// A file name for a profile name: letters, digits and a few more, the rest as "_".
fn file_name(name: &str) -> String {
    let mut stem: String = name
        .trim()
        .chars()
        .map(|c| if c.is_alphanumeric() || " -_.()".contains(c) { c } else { '_' })
        .collect();
    if stem.is_empty() {
        stem = "profile".into();
    }
    if stem.eq_ignore_ascii_case("default") {
        stem.push_str("_game");
    }
    format!("{stem}.json")
}

fn read<T: for<'a> Deserialize<'a>>(path: &Path) -> Option<T> {
    serde_json::from_str(&fs::read_to_string(path).ok()?).ok()
}

// A game's profile; one from before the overrides gets them from what it has values for (as the
// driver reads it).
// The profile files' format 2: a block per part, named as in the dashboard ("resolution",
// "foveated_rendering", "upscaling", "lens_mask"), each with "override" and, once it had values
// of its own, its values; "program" is the path's file name. default.json: the two parts' values
// only (on/off comes from Rendering's switches). Format 1 (flat, before 2026-11-30) is still
// read; everything is written in format 2. The driver (GameFoveation.cpp ParseProfileV2) and ALVR
// Home (home_profiles.cpp) read the same.
const FORMAT: u64 = 2;

fn number(v: &serde_json::Value, default: f32) -> f32 {
    v.as_f64().map_or(default, |x| x as f32)
}

fn profile_from_value(value: &serde_json::Value, is_default: bool) -> Option<GameProfile> {
    if !value.is_object() {
        return None;
    }
    if value["format"].as_u64().unwrap_or(1) < FORMAT {
        return profile_from_format1(value, is_default);
    }
    let mut p = GameProfile::default();
    let text = |v: &serde_json::Value| v.as_str().unwrap_or_default().to_string();
    if !is_default {
        p.name = text(&value["name"]);
        p.path = text(&value["path"]);
        p.executable = text(&value["program"]);
        let r = &value["resolution"];
        p.resolution_override.enabled = r["override"].as_bool().unwrap_or(false);
        p.resolution_override.variant = if r["kind"] == "absolute" { "Absolute".into() } else { "Scale".into() };
        p.resolution_override.percent = r["percent"].as_u64().map_or(100, |x| x as u32);
        p.resolution_override.width = r["width"].as_u64().map_or(2048, |x| x as u32);
        p.resolution_override.height = r["height"].as_u64().map_or(0, |x| x as u32);
    }
    let f = &value["foveated_rendering"];
    p.foveation_override = f["override"].as_bool().unwrap_or(false);
    p.foveation_set = is_default || f.get("area").is_some();
    p.enabled = f["on"].as_bool().unwrap_or(true);
    p.mode = if f["area"] == "encoding" { "encoding".into() } else { "radial".into() };
    p.inner_radius = number(&f["inner_radius"], p.inner_radius);
    p.mid_radius = number(&f["middle_radius"], p.mid_radius);
    p.outer_radius = number(&f["outer_radius"], p.outer_radius);
    p.favor_horizontal = f["keep_horizontal"].as_bool().unwrap_or(p.favor_horizontal);
    p.center_shift_x = number(&f["center_shift_x"], 0.0);
    p.center_shift_y = number(&f["center_shift_y"], 0.0);
    p.max_rate = if f["coarsest_shading"] == "2x2" { 2 } else { 4 };
    p.eye_order = text(&f["eye_order"]);
    let u = &value["upscaling"];
    p.upscaling_override = u["override"].as_bool().unwrap_or(false);
    p.upscaling_set = is_default || u.get("method").is_some();
    p.upscaling = u["on"].as_bool().unwrap_or(false);
    if let Some(method) = u["method"].as_str() {
        p.upscale_method = method.to_string();
    }
    p.render_scale = number(&u["render_scale"], p.render_scale);
    p.sharpness = number(&u["sharpness"], p.sharpness);
    p.upscale_radius = number(&u["radius"], p.upscale_radius);
    p.mip_bias = u["mip_bias"].as_bool().unwrap_or(p.mip_bias);
    p.mip_bias_strength = number(&u["mip_bias_strength"], p.mip_bias_strength);
    let l = &value["lens_mask"];
    p.lens_mask_override = l["override"].as_bool().unwrap_or(false);
    p.lens_mask_set = l.get("on").is_some();
    p.lens_mask.enabled = l["on"].as_bool().unwrap_or(false);
    p.lens_mask.radius = number(&l["radius"], p.lens_mask.radius);
    p.lens_mask.via_dll = l["through_dll"].as_bool().unwrap_or(true);
    Some(p)
}

// Format 1: which parts it overrides from what it has values for (as the driver reads it).
fn profile_from_format1(value: &serde_json::Value, is_default: bool) -> Option<GameProfile> {
    let mut profile: GameProfile = serde_json::from_value(value.clone()).ok()?;
    if is_default {
        profile.foveation_set = true;
        profile.upscaling_set = true;
        return Some(profile);
    }
    let has = |key: &str| value.get(key).is_some();
    let from_default = profile.rendering_from_default;
    if !has("foveation_override") {
        profile.foveation_override = !from_default && (has("enabled") || has("inner_radius"));
        profile.foveation_set = profile.foveation_override;
    }
    if !has("upscaling_override") {
        profile.upscaling_override = !from_default && has("upscaling");
        profile.upscaling_set = profile.upscaling_override;
    }
    if !has("lens_mask_override") {
        profile.lens_mask_override = false;
        profile.lens_mask_set = has("lens_mask");
    }
    profile.rendering_from_default = false; // the overrides say it now
    Some(profile)
}

// An f32 as JSON as short as it reads (json!(0.3f32) would write 0.30000001192092896).
fn short(x: f32) -> serde_json::Value {
    serde_json::json!(x.to_string().parse::<f64>().unwrap_or(x as f64))
}

fn profile_to_value(p: &GameProfile, is_default: bool) -> serde_json::Value {
    use serde_json::{json, Map, Value};
    let mut root = Map::new();
    root.insert("format".into(), json!(FORMAT));
    if !is_default {
        root.insert("name".into(), json!(p.name));
        root.insert("path".into(), json!(p.path));
        root.insert("program".into(), json!(p.executable));
        let r = &p.resolution_override;
        let mut resolution = Map::new();
        resolution.insert("override".into(), json!(r.enabled));
        if r.enabled || *r != ResolutionOverride::default() {
            resolution.insert("kind".into(), json!(if r.variant == "Absolute" { "absolute" } else { "scale" }));
            resolution.insert("percent".into(), json!(r.percent));
            resolution.insert("width".into(), json!(r.width));
            resolution.insert("height".into(), json!(r.height));
        }
        root.insert("resolution".into(), Value::Object(resolution));
    }
    // A part: "override" (a game's profile), and its values once it has some of its own.
    let block = |overridden: bool, set: bool, on: bool, values: Vec<(&str, Value)>| {
        let mut m = Map::new();
        if !is_default {
            m.insert("override".into(), json!(overridden));
        }
        if is_default || overridden || set {
            if !is_default {
                m.insert("on".into(), json!(on));
            }
            for (key, value) in values {
                m.insert(key.into(), value);
            }
        }
        Value::Object(m)
    };
    root.insert(
        "foveated_rendering".into(),
        block(p.foveation_override, p.foveation_set, p.enabled, vec![
            ("area", json!(if p.mode == "encoding" { "encoding" } else { "radial" })),
            ("inner_radius", short(p.inner_radius)),
            ("middle_radius", short(p.mid_radius)),
            ("outer_radius", short(p.outer_radius)),
            ("keep_horizontal", json!(p.favor_horizontal)),
            ("center_shift_x", short(p.center_shift_x)),
            ("center_shift_y", short(p.center_shift_y)),
            ("coarsest_shading", json!(if p.max_rate < 3 { "2x2" } else { "4x4" })),
            ("eye_order", json!(p.eye_order)),
        ]),
    );
    root.insert(
        "upscaling".into(),
        block(p.upscaling_override, p.upscaling_set, p.upscaling, vec![
            ("method", json!(p.upscale_method)),
            ("render_scale", short(p.render_scale)),
            ("sharpness", short(p.sharpness)),
            ("radius", short(p.upscale_radius)),
            ("mip_bias", json!(p.mip_bias)),
            ("mip_bias_strength", short(p.mip_bias_strength)),
        ]),
    );
    if !is_default {
        root.insert(
            "lens_mask".into(),
            block(p.lens_mask_override, p.lens_mask_set, p.lens_mask.enabled, vec![
                ("radius", short(p.lens_mask.radius)),
                ("through_dll", json!(p.lens_mask.via_dll)),
            ]),
        );
    }
    Value::Object(root)
}

fn read_profile(path: &Path, is_default: bool) -> Option<GameProfile> {
    let value: serde_json::Value = serde_json::from_str(&fs::read_to_string(path).ok()?).ok()?;
    profile_from_value(&value, is_default)
}

impl GameProfilesEditor {
    pub fn new(session_path: &Path) -> Self {
        let base = session_path.parent().unwrap_or(Path::new(".")).to_owned();
        // A preview left from before (the dashboard closed with unsaved changes) no longer counts.
        fs::remove_file(base.join("foveation_preview.json")).ok();
        let mut editor = Self {
            dir: base.join("foveation_profiles"),
            last_game_file: base.join("foveation_last_game.json"),
            preview_file: base.join("foveation_preview.json"),
            headset_view_file: base.join("headset_view.json"),
            headset_view: HeadsetView::default(),
            previewed: None,
            last_preview: None,
            default: GameProfile::default(),
            default_edit: GameProfile::default(),
            default_status: String::new(),
            saved: vec![],
            last_game: LastGame::default(),
            choice: Choice::None,
            edit: GameProfile::default(),
            status: String::new(),
            last_poll: None,
        };
        editor.reload();
        editor.default_edit = editor.default.clone();
        editor
    }

    fn reload(&mut self) {
        self.default = read_profile(&self.dir.join(DEFAULT_FILE), true).unwrap_or_default();
        self.default.name = "Default".into();
        self.saved.clear();
        if let Ok(entries) = fs::read_dir(&self.dir) {
            for entry in entries.flatten() {
                let file = entry.file_name().to_string_lossy().to_string();
                if !file.to_lowercase().ends_with(".json") || file.eq_ignore_ascii_case(DEFAULT_FILE) {
                    continue;
                }
                if let Some(profile) = read_profile(&entry.path(), false) {
                    self.saved.push((file, profile));
                }
            }
        }
        self.saved.sort_by(|a, b| a.1.name.to_lowercase().cmp(&b.1.name.to_lowercase()));
    }

    fn profile_of(&self, choice: &Choice) -> GameProfile {
        match choice {
            Choice::None => GameProfile::default(),
            Choice::Saved(file) => self
                .saved
                .iter()
                .find(|(f, _)| f == file)
                .map(|(_, p)| p.clone())
                .unwrap_or_default(),
            Choice::New(path, name) => {
                // Nothing of its own yet, named after the game (or its program).
                let mut profile = GameProfile::default();
                profile.name = if name.is_empty() {
                    Path::new(path).file_stem().map(|s| s.to_string_lossy().to_string()).unwrap_or_default()
                } else {
                    name.clone()
                };
                profile.path = path.clone();
                profile.executable_from_path();
                profile
            }
        }
    }

    // The profile a program uses (as the driver finds it: by the full path, by the file name only
    // where a profile's path is gone), else a new one for it.
    fn choice_for_program(&self, path: &str, name: &str) -> Choice {
        let file_name = Path::new(path).file_name().map(|n| n.to_string_lossy().to_string()).unwrap_or_default();
        let by_path = self.saved.iter().find(|(_, p)| !p.path.is_empty() && p.path.eq_ignore_ascii_case(path));
        let by_name = self
            .saved
            .iter()
            .find(|(_, p)| p.path_gone() && !p.executable.is_empty() && p.executable.eq_ignore_ascii_case(&file_name));
        match by_path.or(by_name) {
            Some((file, _)) => Choice::Saved(file.clone()),
            None => Choice::New(path.to_string(), name.to_string()),
        }
    }

    // The profile the last game started uses: its own, or a new one.
    fn choice_for_last_game(&self) -> Choice {
        if self.last_game.executable.is_empty() {
            return self.saved.first().map_or(Choice::None, |(file, _)| Choice::Saved(file.clone()));
        }
        self.choice_for_program(&self.last_game.path.clone(), "")
    }

    // The Games tab's "Profile": that game's profile shown (a new one when it has none).
    pub fn show_program(&mut self, path: &str, name: &str) {
        self.poll();
        let choice = self.choice_for_program(path, name);
        self.select(choice);
    }

    fn select(&mut self, choice: Choice) {
        self.edit = self.profile_of(&choice);
        self.choice = choice;
        self.status.clear();
    }

    fn unsaved(&self) -> bool {
        matches!(self.choice, Choice::New(..)) || (self.choice != Choice::None && self.edit != self.profile_of(&self.choice))
    }

    fn poll(&mut self) {
        let now = Instant::now();
        if self.last_poll.is_some_and(|last| now < last + POLL_INTERVAL) {
            return;
        }
        let first = self.last_poll.is_none();
        self.last_poll = Some(now);
        let unsaved = !first && self.unsaved() && !matches!(self.choice, Choice::New(..));
        // Shown as saved: changes made elsewhere (ALVR Home's resolution override) are taken in.
        let shown_as_saved = !first && !matches!(self.choice, Choice::New(..)) && !self.unsaved();
        let defaults_as_saved = self.default_edit == self.default;
        self.reload();
        if shown_as_saved {
            self.edit = self.profile_of(&self.choice);
        }
        if defaults_as_saved {
            self.default_edit = self.default.clone();
        }
        self.headset_view = read(&self.headset_view_file).unwrap_or_default();
        let last_game: LastGame = read(&self.last_game_file).unwrap_or_default();
        // A profile from before without a path, its game just started: its path from now on.
        if !last_game.path.is_empty() {
            let mut filled = vec![];
            for (file, profile) in &self.saved {
                if profile.path.is_empty() && !profile.executable.is_empty() && profile.executable.eq_ignore_ascii_case(&last_game.executable) {
                    let mut profile = profile.clone();
                    profile.path = last_game.path.clone();
                    filled.push((file.clone(), profile));
                }
            }
            let any = !filled.is_empty();
            for (file, profile) in filled {
                if self.write(&file, &profile).is_ok() {
                    self.status = format!("{} got the path of its program", profile.name);
                }
            }
            if any {
                self.reload();
            }
        }
        let new_game = last_game.executable != self.last_game.executable || last_game.path != self.last_game.path;
        self.last_game = last_game;
        // A game started: its profile shown, unless edits of another one are not saved yet.
        if first || (new_game && !unsaved) || (self.choice == Choice::None && !self.saved.is_empty()) {
            let choice = self.choice_for_last_game();
            self.select(choice);
        }
    }

    fn write(&self, file: &str, profile: &GameProfile) -> Result<(), String> {
        fs::create_dir_all(&self.dir).map_err(|e| format!("Cannot create {}: {e}", self.dir.display()))?;
        let value = profile_to_value(profile, file.eq_ignore_ascii_case(DEFAULT_FILE));
        let text = serde_json::to_string_pretty(&value).map_err(|e| format!("Cannot save: {e}"))?;
        fs::write(self.dir.join(file), text).map_err(|e| format!("Cannot save {file}: {e}"))
    }

    fn save(&mut self) {
        if self.choice == Choice::None {
            return;
        }
        // Known by its path; the file name kept from it.
        self.edit.executable_from_path();
        // The parts turned on have values of their own from now on.
        self.edit.foveation_set |= self.edit.foveation_override;
        self.edit.upscaling_set |= self.edit.upscaling_override;
        self.edit.lens_mask_set |= self.edit.lens_mask_override;
        let file = file_name(&self.edit.name);
        if let Err(e) = self.write(&file, &self.edit) {
            self.status = e;
            return;
        }
        // Renamed: the old file goes.
        if let Choice::Saved(old) = &self.choice {
            if *old != file {
                fs::remove_file(self.dir.join(old)).ok();
            }
        }
        self.reload();
        self.choice = Choice::Saved(file.clone());
        self.edit = self.profile_of(&self.choice);
        self.status = format!("Saved as {file}");
    }

    fn save_defaults(&mut self) {
        let mut profile = self.default_edit.clone();
        profile.name = "Default".into();
        profile.executable.clear();
        profile.path.clear();
        profile.match_path = false;
        match self.write(DEFAULT_FILE, &profile) {
            Ok(()) => {
                self.reload();
                self.default_edit = self.default.clone();
                self.default_status = "Saved".into();
            }
            Err(e) => self.default_status = e,
        }
    }

    fn delete(&mut self) {
        if let Choice::Saved(file) = &self.choice {
            fs::remove_file(self.dir.join(file)).ok();
            self.reload();
            let choice = self.choice_for_last_game();
            self.select(choice);
            self.status = "Profile deleted".into();
        }
    }

    fn choice_label(&self, choice: &Choice) -> String {
        match choice {
            Choice::None => "none".into(),
            Choice::Saved(file) => self
                .saved
                .iter()
                .find(|(f, _)| f == file)
                .map(|(_, p)| p.name.clone())
                .unwrap_or_else(|| file.clone()),
            Choice::New(path, name) => format!(
                "{} (new profile)",
                if name.is_empty() { Path::new(path).file_name().map(|n| n.to_string_lossy().to_string()).unwrap_or_default() } else { name.clone() }
            ),
        }
    }

    // The unsaved values for the driver (foveation_preview.json), so they show in the game at once:
    // "for" names what they stand in for ("default", "profile:<name>", "new:<program>"), so the
    // driver takes them only where they belong. Gone once saved or undone.
    fn update_preview(&mut self, wanted: Option<(String, GameProfile)>) {
        if wanted == self.previewed {
            return;
        }
        let now = Instant::now();
        if self.last_preview.is_some_and(|last| now < last + Duration::from_millis(100)) {
            return;
        }
        self.last_preview = Some(now);
        match &wanted {
            Some((target, profile)) => {
                let mut value = profile_to_value(profile, target == "default");
                value["for"] = target.clone().into();
                let temporary = self.preview_file.with_extension("json.tmp");
                if fs::write(&temporary, serde_json::to_string_pretty(&value).unwrap_or_default()).is_ok() {
                    fs::rename(&temporary, &self.preview_file).ok();
                }
            }
            None => {
                fs::remove_file(&self.preview_file).ok();
            }
        }
        self.previewed = wanted;
    }

    fn row_height(ui: &Ui) -> f32 {
        (ui.text_style_height(&egui::TextStyle::Button) + 2.0 * ui.spacing().button_padding.y).max(ui.spacing().interact_size.y)
    }

    // Settings -> Rendering: before its rows are drawn.
    pub fn defaults_begin(&mut self) {
        self.poll();
    }

    // Settings -> Rendering, in its grid right under a switch ("foveated_rendering", "upscaling"):
    // that part's default values, for every game that does not override it, and the buttons that
    // save or undo the defaults (both parts). True when rows were added.
    pub fn defaults_rows(&mut self, ui: &mut Ui, entry: &str, globals: RenderingGlobals) -> bool {
        let builtin = GameProfile::default();
        // Greyed out while the global switch is off (a game's override in the Profiles tab still
        // starts from them).
        let on = match entry {
            "foveated_rendering" => {
                foveation_rows(ui, &mut self.default_edit, &builtin, globals.foveation);
                globals.foveation
            }
            "upscaling" => {
                upscaling_rows(ui, &mut self.default_edit, &builtin, globals.upscaling);
                globals.upscaling
            }
            _ => return false,
        };
        ui.label("");
        centered(ui, |ui| {
            let unsaved = self.default_edit != self.default;
            // Save and undo stay for changes made before the switch went off.
            if !on && !unsaved {
                ui.disable();
            }
            if ui.add_enabled(unsaved, egui::Button::new("Save")).on_hover_text("Saves the defaults (both parts).").clicked() {
                self.save_defaults();
            }
            if ui
                .add_enabled(unsaved, egui::Button::new("Undo changes"))
                .on_hover_text("Back to the defaults as they were saved.")
                .clicked()
            {
                self.default_edit = self.default.clone();
            }
            let (text, help) = if entry == "upscaling" {
                ("Default values", "FSR, 0.8, sharpness 0.7, radius 0.6, sharper textures at 1.0. Saved only with Save.")
            } else {
                ("Default values", "Radial, 0.3 / 0.4 / 0.5, no shift, 4x4. Saved only with Save.")
            };
            if ui.add_enabled(on, egui::Button::new(text)).on_hover_text(help).clicked() {
                if entry == "upscaling" {
                    self.default_edit.take_upscaling(&builtin);
                } else {
                    self.default_edit.take_foveation(&builtin);
                }
            }
            if unsaved {
                ui.label(RichText::new("Not saved").weak());
            } else if !self.default_status.is_empty() {
                ui.label(RichText::new(&self.default_status).weak());
            }
        });
        ui.end_row();
        true
    }

    // Settings -> Rendering: after its rows; the unsaved defaults for the driver at once.
    pub fn defaults_end(&mut self) {
        let wanted = (self.default_edit != self.default).then(|| ("default".to_string(), self.default_edit.clone()));
        self.update_preview(wanted);
    }

    // Settings -> Profiles: a game's profile, its resolution override, and per part whether it
    // overrides the global values.
    pub fn profiles_ui(&mut self, ui: &mut Ui, globals: RenderingGlobals) {
        self.poll();

        let mut choices: Vec<Choice> = self.saved.iter().map(|(f, _)| Choice::Saved(f.clone())).collect();
        // A new profile: the one shown (asked for by the Games tab), else the last game's.
        if matches!(self.choice, Choice::New(..)) {
            choices.push(self.choice.clone());
        } else if let new @ Choice::New(..) = self.choice_for_last_game() {
            choices.push(new);
        }
        let global_defaults = self.default.clone();

        ui.add_space(10.0);
        Grid::new("game_profiles_grid")
            .striped(true)
            .num_columns(2)
            .min_col_width(MIN_COLUMN_SIZE)
            .min_row_height(Self::row_height(ui))
            .show(ui, |ui| {
                section(ui, "Game profiles");

                name(ui, "Last game started", "The game that started last while the driver ran, by its program.", false, true);
                centered(ui, |ui| {
                    if self.last_game.executable.is_empty() {
                        ui.label("none since the driver came up");
                    } else {
                        let uses = if self.last_game.profile.is_empty() {
                            "no profile yet: the global values".to_string()
                        } else {
                            format!("profile \"{}\"", self.last_game.profile)
                        };
                        ui.label(format!("{} ({uses})", self.last_game.executable))
                            .on_hover_text(&self.last_game.path);
                    }
                });
                ui.end_row();

                name(
                    ui,
                    "Profile",
                    "One profile is shown at a time. A game gets one when you save it here (start the game first: it is offered as a new profile), or when ALVR Home sets its resolution.",
                    false,
                    true,
                );
                centered(ui, |ui| {
                    if choices.is_empty() {
                        ui.label(RichText::new("none yet: start a game, then its new profile is offered here").weak());
                        return;
                    }
                    let mut selected = self.choice.clone();
                    ComboBox::from_id_salt("game_profile")
                        .width(320.0)
                        .selected_text(self.choice_label(&self.choice))
                        .show_ui(ui, |ui| {
                            for choice in &choices {
                                ui.selectable_value(&mut selected, choice.clone(), self.choice_label(choice));
                            }
                        });
                    if selected != self.choice {
                        self.select(selected);
                    }
                    // The profile's file in the program Windows opens JSON files with.
                    let file = match &self.choice {
                        Choice::Saved(f) => Some(self.dir.join(f)),
                        _ => None,
                    };
                    let tip = match &file {
                        Some(path) => format!(
                            "Opens this profile's file in the program Windows opens JSON files with:\n{}\nSaved there, the changes show here within a second (unless this page has unsaved ones).",
                            path.display()
                        ),
                        None => "A new profile has no file yet: save it first.".to_string(),
                    };
                    if ui
                        .add_enabled(file.is_some(), egui::Button::new("✏"))
                        .on_hover_text(&tip)
                        .on_disabled_hover_text(&tip)
                        .clicked()
                    {
                        if let Some(path) = file {
                            if let Err(e) = std::process::Command::new("explorer").arg(&path).spawn() {
                                self.status = format!("Cannot open {}: {e}", path.display());
                            }
                        }
                    }
                });
                ui.end_row();

                if self.choice == Choice::None {
                    return;
                }

                name(ui, "Profile name", "Also the name of its file in foveation_profiles.", false, true);
                centered(ui, |ui| ui.add(TextEdit::singleline(&mut self.edit.name).desired_width(320.0)));
                ui.end_row();

                name(
                    ui,
                    "Path",
                    "The game's program, by its full path: the profile is for this program only. Should it not be there any more (the game moved or was installed anew), a program of the same file name gets the profile.",
                    false,
                    true,
                );
                centered(ui, |ui| {
                    ui.add(TextEdit::singleline(&mut self.edit.path).desired_width(560.0));
                    if !self.edit.path.is_empty() && self.edit.path_gone() {
                        ui.label(RichText::new("not found: known by its file name for now").weak());
                    }
                });
                ui.end_row();

                // --- Resolution ---
                section(ui, "Emulated headset view resolution");
                name(
                    ui,
                    "Override",
                    "Stands in for Video -> Emulated headset view resolution while this game runs on ALVR-Host: the size the game is told to render at (ALVR Home changes it in 10 % steps on the game's page). The frames are scaled to the Video setting's size. Under SteamVR the resolution is fixed when SteamVR starts, so this has no effect there. Takes effect when the game starts.",
                    false,
                    true,
                );
                toggle(ui, &mut self.edit.resolution_override.enabled, false, true);
                ui.end_row();
                let overridden = self.edit.resolution_override.enabled;
                let view = self.headset_view;
                // The upscaling renders smaller still (the game's own, or the global one).
                let (up_on, up_scale) = if self.edit.upscaling_override {
                    (self.edit.upscaling, self.edit.render_scale)
                } else {
                    (globals.upscaling, global_defaults.render_scale)
                };
                let upscaled = up_on && up_scale < 1.0;
                if overridden {
                    let o = &mut self.edit.resolution_override;
                    name(ui, "Kind", "As under Video: a share of the headset's own view size, or pixels.", false, overridden);
                    with_reset(ui, &mut o.variant, &"Scale".to_string(), "Scale", overridden, |ui, variant| {
                        ui.radio_value(variant, "Scale".to_string(), "Scale");
                        ui.radio_value(variant, "Absolute".to_string(), "Absolute");
                    });
                    ui.end_row();
                    if o.variant == "Absolute" {
                        name(ui, "Width", "Pixels per eye.", false, overridden);
                        with_reset(ui, &mut o.width, &2048, "2048", overridden, |ui, value| {
                            ui.add(Slider::new(value, 32..=8192).step_by(32.0));
                        });
                        ui.end_row();
                        name(ui, "Height", "0: from the headset's aspect.", false, overridden);
                        with_reset(ui, &mut o.height, &0, "0 (aspect)", overridden, |ui, value| {
                            ui.add(Slider::new(value, 0..=8192).step_by(32.0));
                        });
                        ui.end_row();
                    } else {
                        name(ui, "Scale", "Of the headset's own view size, per side.", false, overridden);
                        with_reset(ui, &mut o.percent, &100, "100 %", overridden, |ui, value| {
                            ui.add(Slider::new(value, 25..=200).suffix(" %"));
                        });
                        ui.end_row();
                    }
                    name(ui, "Per eye", "What the game is told to render at, and the Video setting it stands in for.", false, true);
                    centered(ui, |ui| match (view.pixels(o), view.known()) {
                        (Some((w, h)), true) => {
                            let video = format!("Video: {} × {}", view.emulated_width, view.emulated_height);
                            let (w, h) = if overridden { (w, h) } else { (view.emulated_width, view.emulated_height) };
                            let upscaling = if upscaled {
                                format!(", with upscaling {up_scale:.2}: renders {} × {}", (w as f32 * up_scale) as u32, (h as f32 * up_scale) as u32)
                            } else {
                                String::new()
                            };
                            if overridden {
                                ui.label(format!("{w} × {h}  ({video}){upscaling}"));
                            } else {
                                ui.label(format!("{video}{upscaling}"));
                            }
                        }
                        _ => {
                            ui.label(RichText::new("The headset's own size is known once it has connected.").weak());
                        }
                    });
                    ui.end_row();
                }

                // --- Foveated rendering ---
                section(ui, "Foveated rendering");
                let switched = override_row(
                    ui,
                    &mut self.edit.foveation_override,
                    "Settings of its own for this game. Off: the defaults and the switch under Rendering.",
                    if globals.foveation { "on" } else { "off" },
                );
                if switched && self.edit.foveation_override && !self.edit.foveation_set {
                    // Never had values of its own: it starts from the global ones.
                    self.edit.take_foveation(&global_defaults);
                    self.edit.enabled = globals.foveation;
                    self.edit.foveation_set = true;
                }
                if self.edit.foveation_override {
                    name(
                        ui,
                        "On for this game",
                        "Foveated rendering in this game. Off together with Upscaling: the DLL stays out of the game entirely, for games with an anti-cheat it does not recognize. Takes effect when the game starts.",
                        false,
                        true,
                    );
                    toggle(ui, &mut self.edit.enabled, globals.foveation, true);
                    ui.end_row();
                    let on = self.edit.enabled;
                    foveation_rows(ui, &mut self.edit, &global_defaults, on);
                }

                // --- Upscaling ---
                section(ui, "Upscaling");
                let switched = override_row(
                    ui,
                    &mut self.edit.upscaling_override,
                    "Settings of its own for this game. Off: the defaults and the switch under Rendering.",
                    if globals.upscaling { "on" } else { "off" },
                );
                if switched && self.edit.upscaling_override && !self.edit.upscaling_set {
                    self.edit.take_upscaling(&global_defaults);
                    self.edit.upscaling = globals.upscaling;
                    self.edit.upscaling_set = true;
                }
                if self.edit.upscaling_override {
                    name(
                        ui,
                        "On for this game",
                        "Upscaling in this game. The render scale takes effect when the game starts.",
                        false,
                        true,
                    );
                    toggle(ui, &mut self.edit.upscaling, globals.upscaling, true);
                    ui.end_row();
                    let on = self.edit.upscaling;
                    upscaling_rows(ui, &mut self.edit, &global_defaults, on);
                }

                // --- Lens mask ---
                section(ui, "Lens mask");
                let switched = override_row(
                    ui,
                    &mut self.edit.lens_mask_override,
                    "A lens mask of its own for this game. Off: the one under Rendering. The driver switches SteamVR's mask over when it sees the game start; a game that reads the mask very early in its start takes its own one from its second start on.",
                    if globals.lens_mask { "on" } else { "off" },
                );
                if switched && self.edit.lens_mask_override && !self.edit.lens_mask_set {
                    self.edit.lens_mask = LensMask {
                        enabled: globals.lens_mask,
                        radius: globals.lens_radius,
                        via_dll: globals.lens_via_dll,
                    };
                    self.edit.lens_mask_set = true;
                }
                if self.edit.lens_mask_override {
                    let lens = &mut self.edit.lens_mask;
                    name(ui, "On for this game", "The lens mask in this game.", false, true);
                    toggle(ui, &mut lens.enabled, globals.lens_mask, true);
                    ui.end_row();
                    let on = lens.enabled;
                    name(
                        ui,
                        "Radius",
                        "The circle around each eye's view axis that stays visible, in the measure of the foveated rendering radii: 1 is half the eye's width. The image's corners are at about 1.4 to 1.7.",
                        true,
                        on,
                    );
                    with_reset(ui, &mut lens.radius, &globals.lens_radius, &format!("{:.2}", globals.lens_radius), on, |ui, value| {
                        ui.add(Slider::new(value, 0.5..=2.0).step_by(0.01));
                    });
                    ui.end_row();
                    name(
                        ui,
                        "Also through the DLL",
                        "For games that ignore SteamVR's mask: the foveated rendering DLL leaves the same edges out. Needs foveated rendering on for the game.",
                        true,
                        on,
                    );
                    toggle(ui, &mut lens.via_dll, globals.lens_via_dll, on);
                    ui.end_row();
                }

                ui.label("");
                centered(ui, |ui| {
                    let unsaved = self.unsaved();
                    if ui.add_enabled(unsaved, egui::Button::new("Save")).clicked() {
                        self.save();
                    }
                    let saved = self.profile_of(&self.choice);
                    if ui
                        .add_enabled(self.edit != saved, egui::Button::new("Undo changes"))
                        .on_hover_text("Back to the profile as it was saved.")
                        .clicked()
                    {
                        self.edit = saved;
                    }
                    if matches!(self.choice, Choice::Saved(_)) && ui.button("Delete profile").clicked() {
                        self.delete();
                    }
                    if unsaved {
                        ui.label(RichText::new("Not saved").weak());
                    } else if !self.status.is_empty() {
                        ui.label(RichText::new(&self.status).weak());
                    }
                });
                ui.end_row();
            });

        let wanted = self.unsaved().then(|| {
            let target = match &self.choice {
                Choice::Saved(_) => format!("profile:{}", self.profile_of(&self.choice).name),
                Choice::New(path, _) => format!(
                    "new:{}",
                    Path::new(path).file_name().map(|n| n.to_string_lossy().to_lowercase()).unwrap_or_default()
                ),
                Choice::None => String::new(),
            };
            (target, self.edit.clone())
        });
        self.update_preview(wanted);
    }
}

// A part's "Override" switch; true when it was switched. `global`: what the game gets without it.
fn override_row(ui: &mut Ui, value: &mut bool, help: &str, global: &str) -> bool {
    name(ui, "Override", help, false, true);
    let before = *value;
    centered(ui, |ui| {
        alvr_gui_common::switch(ui, value);
        if !*value {
            ui.label(RichText::new(format!("global: {global}")).weak());
        }
    });
    ui.end_row();
    before != *value
}

// The zones of foveated rendering; `enabled`: whether they apply (greyed out else).
fn foveation_rows(ui: &mut Ui, p: &mut GameProfile, defaults: &GameProfile, enabled: bool) {
    let radial = enabled && p.mode != "encoding";
    name(
        ui,
        "Area",
        "Radial: circles around the eye's view axis, full resolution inside, coarser rings outside.\nMatch foveated encoding: coarser only where the foveated encoding (Video tab) drops the detail anyway; never visible, saves less.",
        true,
        enabled,
    );
    with_reset(ui, &mut p.mode, &defaults.mode, "Radial", enabled, |ui, mode| {
        ui.radio_value(mode, "radial".to_string(), "Radial");
        ui.radio_value(mode, "encoding".to_string(), "Match foveated encoding");
    });
    ui.end_row();

    let slider = |ui: &mut Ui, label: &str, value: &mut f32, default: f32, range: std::ops::RangeInclusive<f32>, help: &str| {
        name(ui, label, help, true, radial);
        with_reset(ui, value, &default, &format!("{default:.2}"), radial, |ui, value| {
            ui.add(Slider::new(value, range).step_by(0.01));
        });
        ui.end_row();
    };
    slider(ui, "Inner radius", &mut p.inner_radius, defaults.inner_radius, 0.0..=2.0,
           "End of the full resolution circle. 1 is half the eye's width from the center.");
    slider(ui, "Middle radius", &mut p.mid_radius, defaults.mid_radius, 0.0..=2.0,
           "End of the first ring, at half resolution in one direction.");
    slider(ui, "Outer radius", &mut p.outer_radius, defaults.outer_radius, 0.0..=2.0,
           "End of the second ring (2x2 pixels per shade). Beyond it the coarsest shading.");

    name(ui, "Keep horizontal resolution in the first ring", "The first ring halves the vertical resolution only (1x2), not the horizontal one.", true, radial);
    toggle(ui, &mut p.favor_horizontal, defaults.favor_horizontal, radial);
    ui.end_row();

    slider(ui, "Center shift X", &mut p.center_shift_x, defaults.center_shift_x, -0.5..=0.5,
           "Moves the circles from the view axis, in parts of the eye's width; positive is towards the nose.");
    slider(ui, "Center shift Y", &mut p.center_shift_y, defaults.center_shift_y, -0.5..=0.5,
           "Moves the circles from the view axis, in parts of the eye's height; positive is down.");

    name(ui, "Coarsest shading", "2x2 for games that draw nothing where the shading would be 4x4 (DOOM VFR), or flicker there.", true, enabled);
    with_reset(ui, &mut p.max_rate, &defaults.max_rate, "4x4", enabled, |ui, rate| {
        ui.radio_value(rate, 4, "4x4");
        ui.radio_value(rate, 2, "2x2");
    });
    ui.end_row();

    name(
        ui,
        "Eye order override",
        "For games rendering each eye into a target of its own that is not the texture they hand over: the order per frame, L, R or S (skip), e.g. LRLR. Empty: guessed.",
        true,
        enabled,
    );
    with_reset(ui, &mut p.eye_order, &defaults.eye_order, "empty (guessed)", enabled, |ui, order| {
        ui.add(TextEdit::singleline(order).desired_width(120.0));
    });
    ui.end_row();
}

// Upscaling's values; `enabled`: whether they apply (greyed out else).
fn upscaling_rows(ui: &mut Ui, p: &mut GameProfile, defaults: &GameProfile, enabled: bool) {
    name(
        ui,
        "Method",
        "FSR: AMD FidelityFX Super Resolution 1, edge-adaptive upscaling, then sharpening. Clean, slightly soft. Best at render scale 0.7 to 0.85.\nNIS: NVIDIA Image Scaling, upscaling and sharpening in one pass. Crisper, can overshoot at edges. 0.75 to 0.9.\nCAS: AMD Contrast Adaptive Sharpening, simple upscaling with very natural sharpening, the cheapest. Best at 0.9 to 1.0 (at 1.0 it only sharpens).",
        true,
        enabled,
    );
    with_reset(ui, &mut p.upscale_method, &defaults.upscale_method, "FSR", enabled, |ui, method| {
        ui.radio_value(method, "fsr".to_string(), "FSR");
        ui.radio_value(method, "nis".to_string(), "NIS");
        ui.radio_value(method, "cas".to_string(), "CAS");
    });
    ui.end_row();

    name(
        ui,
        "Render scale",
        "Per axis: 0.8 renders 80 % of the width and of the height, 64 % of the pixels. (SteamVR's resolution counts pixels: its 64 % is 0.8 here.) 1.0: the game's full size, only sharpened. Takes effect when the game starts.",
        false,
        enabled,
    );
    with_reset(ui, &mut p.render_scale, &defaults.render_scale, &format!("{:.2}", defaults.render_scale), enabled, |ui, value| {
        ui.add(Slider::new(value, 0.5..=1.0).step_by(0.01));
    });
    ui.end_row();

    name(ui, "Sharpness", "How much the picture is sharpened, 0 to 1.", true, enabled);
    with_reset(ui, &mut p.sharpness, &defaults.sharpness, &format!("{:.2}", defaults.sharpness), enabled, |ui, value| {
        ui.add(Slider::new(value, 0.0..=1.0).step_by(0.01));
    });
    ui.end_row();

    name(
        ui,
        "Upscaling radius",
        "The area upscaled and sharpened with the method, around each eye's view axis, in parts of the eye's height; beyond it the cheaper bilinear scaling. 2 or more: the whole eye.",
        true,
        enabled,
    );
    with_reset(ui, &mut p.upscale_radius, &defaults.upscale_radius, &format!("{:.2}", defaults.upscale_radius), enabled, |ui, value| {
        ui.add(Slider::new(value, 0.2..=2.0).step_by(0.01));
    });
    ui.end_row();

    let scaled = enabled && p.render_scale < 1.0;
    name(
        ui,
        "Sharper textures (MIP bias)",
        "At a lower render scale the GPU picks coarser texture levels, as the pixels are larger, and no upscaler brings that detail back. This makes the game pick the levels of the full render size, so textures stay as detailed as without upscaling. Costs nothing; fine patterns may shimmer a little more. Only for textures filtered anisotropically (the game's surfaces, not its post-processing). Direct3D 11 follows changes at once; Vulkan and Direct3D 12 when the game starts.",
        true,
        scaled,
    );
    toggle(ui, &mut p.mip_bias, defaults.mip_bias, scaled);
    ui.end_row();

    let biased = scaled && p.mip_bias;
    name_at(
        ui,
        3,
        "Strength",
        "1: textures as detailed as at the full render size. Less: softer, less shimmering; more: sharper than the full size.",
        true,
        biased,
    );
    let render_scale = p.render_scale;
    with_reset(ui, &mut p.mip_bias_strength, &defaults.mip_bias_strength, &format!("{:.2}", defaults.mip_bias_strength), biased, |ui, value| {
        ui.add(Slider::new(value, 0.0..=1.5).step_by(0.05));
        if biased {
            ui.label(RichText::new(format!("bias {:.2}", *value * render_scale.log2())).weak());
        }
    });
    ui.end_row();
}

// A grid cell's content in a row, centered in its height as the settings' controls are.
fn centered<R>(ui: &mut Ui, add: impl FnOnce(&mut Ui) -> R) -> R {
    ui.with_layout(Layout::left_to_right(Align::Center), add).inner
}

// A row of a profile: indented as the settings of a section.
fn name(ui: &mut Ui, text: &str, help: &str, live: bool, enabled: bool) {
    name_at(ui, 2, text, help, live, enabled);
}

// A row's name as the settings show theirs: indented by `level`, the help behind ❓, 🔵 when a
// change shows in a running game at once.
fn name_at(ui: &mut Ui, level: usize, text: &str, help: &str, live: bool, enabled: bool) {
    centered(ui, |ui| {
        ui.add_space(INDENTATION_STEP * level as f32);
        ui.add_enabled(enabled, egui::Label::new(text));
        if !help.is_empty() && ui.colored_label(INFO_LIGHT, "❓").hovered() {
            alvr_gui_common::tooltip(ui, &format!("{text}_foveation_help"), help);
        }
        // The emoji is blue but it will be green in the UI
        if live && ui.colored_label(OK_GREEN, "🔵").hovered() {
            alvr_gui_common::tooltip(ui, "foveation_live_tooltip", "Shows in a running game at once; kept with Save.");
        }
    });
}

// A row's control, and the settings' reset button when it differs from `default`.
fn with_reset<T: PartialEq + Clone>(
    ui: &mut Ui,
    value: &mut T,
    default: &T,
    default_text: &str,
    enabled: bool,
    add: impl FnOnce(&mut Ui, &mut T),
) {
    centered(ui, |ui| {
        ui.add_enabled_ui(enabled, |ui| add(ui, value));
        if reset_button(ui, enabled && *value != *default, default_text).clicked() {
            *value = default.clone();
        }
    });
}

// A switch, as the settings' on/off values.
fn toggle(ui: &mut Ui, value: &mut bool, default: bool, enabled: bool) {
    with_reset(ui, value, &default, if default { "on" } else { "off" }, enabled, |ui, value| {
        alvr_gui_common::switch(ui, value);
    });
}

// A section's title row.
fn section(ui: &mut Ui, title: &str) {
    centered(ui, |ui| {
        ui.add_space(INDENTATION_STEP);
        ui.label(RichText::new(title).strong());
    });
    ui.label("");
    ui.end_row();
}

#[cfg(test)]
mod tests {
    use super::*;

    // A profile from before (format 1, as ALVR Home wrote DOOM's) and what profiles_v2.py made of it.
    const DOOM_V1: &str = r#"{ "center_shift_x": 0, "center_shift_y": 0, "enabled": true, "executable": "doomvfrx64.exe",
        "eye_order": "", "favor_horizontal": true, "inner_radius": 0.29999999999999999, "match_path": false, "max_rate": 2,
        "mid_radius": 0.40000000000000002, "mode": "radial", "name": "doomvfrx64", "outer_radius": 0.5,
        "path": "C:\\Program Files (x86)\\Steam\\steamapps\\common\\DOOM VFR\\DOOMVFRx64.exe",
        "resolution_override": { "enabled": true, "height": 0, "percent": 66, "variant": "Scale", "width": 0 } }"#;
    const DOOM_V2: &str = r#"{ "format": 2, "name": "doomvfrx64",
        "path": "C:\\Program Files (x86)\\Steam\\steamapps\\common\\DOOM VFR\\DOOMVFRx64.exe", "program": "doomvfrx64.exe",
        "resolution": { "override": true, "kind": "scale", "percent": 66, "width": 0, "height": 0 },
        "foveated_rendering": { "override": true, "on": true, "area": "radial", "inner_radius": 0.3, "middle_radius": 0.4,
          "outer_radius": 0.5, "keep_horizontal": true, "center_shift_x": 0, "center_shift_y": 0, "coarsest_shading": "2x2", "eye_order": "" },
        "upscaling": { "override": false }, "lens_mask": { "override": false } }"#;

    fn parse(text: &str) -> GameProfile {
        profile_from_value(&serde_json::from_str(text).unwrap(), false).unwrap()
    }

    #[test]
    fn format1_and_format2_read_the_same() {
        let (a, b) = (parse(DOOM_V1), parse(DOOM_V2));
        assert_eq!(a.max_rate, 2);
        assert!(a.foveation_override && !a.upscaling_override && !a.lens_mask_override);
        assert!(a.resolution_override.enabled && a.resolution_override.percent == 66);
        assert!(a == b, "format 1 and format 2 differ");
    }

    #[test]
    fn written_and_read_again_is_the_same() {
        for text in [DOOM_V1, DOOM_V2] {
            let p = parse(text);
            let written = profile_to_value(&p, false);
            assert!(profile_from_value(&written, false).unwrap() == p, "changed by writing: {written}");
            assert_eq!(written["foveated_rendering"]["inner_radius"].to_string(), "0.3");
            assert!(written["upscaling"].get("method").is_none(), "a part without own values got values");
        }
        // The defaults: the parts' values only.
        let d = GameProfile::default();
        let written = profile_to_value(&d, true);
        assert!(written.get("name").is_none() && written["foveated_rendering"].get("override").is_none());
        assert!(profile_from_value(&written, true).unwrap().inner_radius == d.inner_radius);
    }

    #[test]
    fn an_override_turned_on_keeps_its_values_once_saved() {
        let mut p = parse(DOOM_V2);
        p.upscaling_override = true;
        p.upscaling_set = true;
        p.render_scale = 0.75;
        p.upscaling_override = false; // turned off again: the values stay in the file
        let again = profile_from_value(&profile_to_value(&p, false), false).unwrap();
        assert!(!again.upscaling_override && again.upscaling_set && again.render_scale == 0.75);
    }
}
