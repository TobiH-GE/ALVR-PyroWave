// The game profiles of foveated rendering in the game (Rendering tab): one file per profile in
// foveation_profiles next to session.json, default.json for the games without one. The driver
// reads them while games run (GameFoveation.cpp) and writes foveation_last_game.json when a game
// starts, which this editor shows and selects the profile of.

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
    // The game's program: its file name, and its full path for games told apart by it.
    executable: String,
    path: String,
    match_path: bool,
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
        }
    }
}

impl GameProfile {
    // The default values, keeping which game it is for and whether it is on.
    fn reset_values(&mut self) {
        let defaults = GameProfile::default();
        self.mode = defaults.mode;
        self.inner_radius = defaults.inner_radius;
        self.mid_radius = defaults.mid_radius;
        self.outer_radius = defaults.outer_radius;
        self.favor_horizontal = defaults.favor_horizontal;
        self.center_shift_x = defaults.center_shift_x;
        self.center_shift_y = defaults.center_shift_y;
        self.eye_order = defaults.eye_order;
        self.max_rate = defaults.max_rate;
    }

    fn fits(&self, game: &LastGame) -> bool {
        if self.match_path {
            !self.path.is_empty() && self.path.eq_ignore_ascii_case(&game.path)
        } else {
            !self.executable.is_empty() && self.executable.eq_ignore_ascii_case(&game.executable)
        }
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
    Default,
    // A saved profile, by its file name.
    Saved(String),
    // A new profile for the last game started.
    New,
}

pub struct GameProfilesEditor {
    dir: PathBuf,
    last_game_file: PathBuf,
    default: GameProfile,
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

impl GameProfilesEditor {
    pub fn new(session_path: &Path) -> Self {
        let base = session_path.parent().unwrap_or(Path::new(".")).to_owned();
        // A preview left from before (the dashboard closed with unsaved changes) no longer counts.
        fs::remove_file(base.join("foveation_preview.json")).ok();
        let mut editor = Self {
            dir: base.join("foveation_profiles"),
            last_game_file: base.join("foveation_last_game.json"),
            preview_file: base.join("foveation_preview.json"),
            previewed: None,
            last_preview: None,
            default: GameProfile::default(),
            saved: vec![],
            last_game: LastGame::default(),
            choice: Choice::Default,
            edit: GameProfile::default(),
            status: String::new(),
            last_poll: None,
        };
        editor.reload();
        editor
    }

    fn reload(&mut self) {
        self.default = read(&self.dir.join(DEFAULT_FILE)).unwrap_or_default();
        self.default.name = "Default".into();
        self.saved.clear();
        if let Ok(entries) = fs::read_dir(&self.dir) {
            for entry in entries.flatten() {
                let file = entry.file_name().to_string_lossy().to_string();
                if !file.to_lowercase().ends_with(".json") || file.eq_ignore_ascii_case(DEFAULT_FILE) {
                    continue;
                }
                if let Some(profile) = read::<GameProfile>(&entry.path()) {
                    self.saved.push((file, profile));
                }
            }
        }
        self.saved.sort_by(|a, b| a.1.name.to_lowercase().cmp(&b.1.name.to_lowercase()));
    }

    fn profile_of(&self, choice: &Choice) -> GameProfile {
        match choice {
            Choice::Default => self.default.clone(),
            Choice::Saved(file) => self
                .saved
                .iter()
                .find(|(f, _)| f == file)
                .map(|(_, p)| p.clone())
                .unwrap_or_default(),
            Choice::New => {
                // The default values, named after the game's program.
                let mut profile = self.default.clone();
                profile.name = Path::new(&self.last_game.executable)
                    .file_stem()
                    .map(|s| s.to_string_lossy().to_string())
                    .unwrap_or_default();
                profile.executable = self.last_game.executable.clone();
                profile.path = self.last_game.path.clone();
                profile.match_path = false;
                profile
            }
        }
    }

    // The profile the last game started uses: its own, or a new one with the default values.
    fn choice_for_last_game(&self) -> Choice {
        if self.last_game.executable.is_empty() {
            return Choice::Default;
        }
        // As the driver does: by path first, then by file name.
        let by_path = self.saved.iter().find(|(_, p)| p.match_path && p.fits(&self.last_game));
        let by_name = self.saved.iter().find(|(_, p)| !p.match_path && p.fits(&self.last_game));
        match by_path.or(by_name) {
            Some((file, _)) => Choice::Saved(file.clone()),
            None => Choice::New,
        }
    }

    fn select(&mut self, choice: Choice) {
        self.edit = self.profile_of(&choice);
        self.choice = choice;
        self.status.clear();
    }

    fn unsaved(&self) -> bool {
        self.choice == Choice::New || self.edit != self.profile_of(&self.choice)
    }

    fn poll(&mut self) {
        let now = Instant::now();
        if self.last_poll.is_some_and(|last| now < last + POLL_INTERVAL) {
            return;
        }
        let first = self.last_poll.is_none();
        self.last_poll = Some(now);
        let unsaved = !first && self.unsaved() && self.choice != Choice::New;
        self.reload();
        let last_game: LastGame = read(&self.last_game_file).unwrap_or_default();
        let new_game = last_game.executable != self.last_game.executable || last_game.path != self.last_game.path;
        self.last_game = last_game;
        // A game started: its profile shown, unless edits of another one are not saved yet.
        if first || (new_game && !unsaved) {
            let choice = self.choice_for_last_game();
            self.select(choice);
        }
    }

    fn save(&mut self) {
        if let Err(e) = fs::create_dir_all(&self.dir) {
            self.status = format!("Cannot create {}: {e}", self.dir.display());
            return;
        }
        let file = if self.choice == Choice::Default {
            self.edit.name = "Default".into();
            self.edit.executable.clear();
            self.edit.path.clear();
            self.edit.match_path = false;
            DEFAULT_FILE.to_string()
        } else {
            file_name(&self.edit.name)
        };
        let text = match serde_json::to_string_pretty(&self.edit) {
            Ok(text) => text,
            Err(e) => {
                self.status = format!("Cannot save: {e}");
                return;
            }
        };
        if let Err(e) = fs::write(self.dir.join(&file), text) {
            self.status = format!("Cannot save {file}: {e}");
            return;
        }
        // Renamed: the old file goes.
        if let Choice::Saved(old) = &self.choice {
            if *old != file {
                fs::remove_file(self.dir.join(old)).ok();
            }
        }
        self.reload();
        self.choice = if file == DEFAULT_FILE { Choice::Default } else { Choice::Saved(file.clone()) };
        self.edit = self.profile_of(&self.choice);
        self.status = format!("Saved as {file}");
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
            Choice::Default => "Default (games without a profile)".into(),
            Choice::Saved(file) => self
                .saved
                .iter()
                .find(|(f, _)| f == file)
                .map(|(_, p)| p.name.clone())
                .unwrap_or_else(|| file.clone()),
            Choice::New => format!("{} (new profile)", self.last_game.executable),
        }
    }

    // The unsaved values for the driver (foveation_preview.json), so they show in the game at once:
    // "for" names what they stand in for, so the driver takes them only in the game that profile is
    // for. Gone once saved or undone.
    fn update_preview(&mut self) {
        let target = match &self.choice {
            Choice::Default => "default".to_string(),
            Choice::Saved(_) => format!("profile:{}", self.profile_of(&self.choice).name),
            Choice::New => format!("new:{}", self.last_game.executable.to_lowercase()),
        };
        let wanted = self.unsaved().then(|| (target, self.edit.clone()));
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
                let mut value = serde_json::to_value(profile).unwrap_or_default();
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

    // Whether games without a profile get foveated rendering: the default profile's switch, saved
    // at once as the main switch above it is.
    fn set_default_enabled(&mut self, on: bool) {
        let mut profile = self.default.clone();
        profile.enabled = on;
        let written = fs::create_dir_all(&self.dir).is_ok()
            && serde_json::to_string_pretty(&profile)
                .is_ok_and(|text| fs::write(self.dir.join(DEFAULT_FILE), text).is_ok());
        if !written {
            self.status = format!("Cannot save {DEFAULT_FILE}");
            return;
        }
        self.default = profile;
        if self.choice == Choice::Default {
            self.edit.enabled = on;
        }
    }

    // As the settings around it: one striped grid, the names left (help behind ❓), the controls
    // right, centered in their rows, each with a reset button where there is a default. `master`:
    // the main switch above (the Rendering settings).
    pub fn ui(&mut self, ui: &mut Ui, master: bool) {
        self.poll();

        let mut choices = vec![Choice::Default];
        choices.extend(self.saved.iter().map(|(f, _)| Choice::Saved(f.clone())));
        if self.choice_for_last_game() == Choice::New {
            choices.push(Choice::New);
        }
        let is_default = self.choice == Choice::Default;
        let radial = self.edit.mode != "encoding";
        let defaults = GameProfile::default();
        let row_height = (ui.text_style_height(&egui::TextStyle::Button) + 2.0 * ui.spacing().button_padding.y)
            .max(ui.spacing().interact_size.y);

        ui.add_space(10.0);
        Grid::new("foveation_profile_grid")
            .striped(true)
            .num_columns(2)
            .min_col_width(MIN_COLUMN_SIZE)
            // The rows as high as those of the settings, which all have a reset button.
            .min_row_height(row_height)
            .show(ui, |ui| {
                name_at(
                    ui,
                    1,
                    "On for games without a profile",
                    "Games get a profile of their own only when you save one for them (Save below). All others use the default profile's values, if this is on.\nOff: the DLL stays out of them entirely. Takes effect when a game starts.",
                    false,
                    master,
                );
                let mut default_on = self.default.enabled;
                toggle(ui, &mut default_on, true, master);
                if default_on != self.default.enabled {
                    self.set_default_enabled(default_on);
                }
                ui.end_row();

                centered(ui, |ui| {
                    ui.add_space(INDENTATION_STEP);
                    ui.label(RichText::new("Game profiles").strong());
                });
                ui.label("");
                ui.end_row();

                name(ui, "Last game started", "The game that started last while the driver ran, by its program.", false, true);
                centered(ui, |ui| {
                    if self.last_game.executable.is_empty() {
                        ui.label("none since the driver came up");
                    } else {
                        let uses = if self.last_game.profile.is_empty() {
                            "no profile yet: the default values".to_string()
                        } else {
                            format!("profile \"{}\"", self.last_game.profile)
                        };
                        ui.label(format!("{} ({uses})", self.last_game.executable))
                            .on_hover_text(&self.last_game.path);
                    }
                });
                ui.end_row();

                name(ui, "Profile", "One profile is shown at a time. Default is for every game without a profile of its own.", false, true);
                centered(ui, |ui| {
                    let mut selected = self.choice.clone();
                    ComboBox::from_id_salt("foveation_profile")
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
                });
                ui.end_row();

                if !is_default {
                    name(ui, "Profile name", "Also the name of its file in foveation_profiles.", false, true);
                    centered(ui, |ui| ui.add(TextEdit::singleline(&mut self.edit.name).desired_width(320.0)));
                    ui.end_row();

                    name(ui, "Program", "The game's program file the profile is for.", false, true);
                    centered(ui, |ui| ui.add(TextEdit::singleline(&mut self.edit.executable).desired_width(320.0)));
                    ui.end_row();

                    name(ui, "Path", "The program's full path, used with \"Identify by path\".", false, true);
                    centered(ui, |ui| ui.add(TextEdit::singleline(&mut self.edit.path).desired_width(480.0)));
                    ui.end_row();

                    name(
                        ui,
                        "Identify by path",
                        "For games whose program has a common name (Game.exe, for one): only this path gets the profile.",
                        false,
                        true,
                    );
                    toggle(ui, &mut self.edit.match_path, defaults.match_path, true);
                    ui.end_row();
                }

                // (The default profile's switch is the row at the top.)
                if !is_default {
                    name(
                        ui,
                        "On for this game",
                        "Off: the DLL stays out of the game entirely, for games with an anti-cheat it does not recognize. Takes effect when the game starts.",
                        false,
                        true,
                    );
                    toggle(ui, &mut self.edit.enabled, defaults.enabled, true);
                    ui.end_row();
                }

                name(
                    ui,
                    "Area",
                    "Radial: circles around the eye's view axis, full resolution inside, coarser rings outside.\nMatch foveated encoding: coarser only where the foveated encoding (Video tab) drops the detail anyway; never visible, saves less.",
                    true,
                    true,
                );
                with_reset(ui, &mut self.edit.mode, &defaults.mode, "Radial", true, |ui, mode| {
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
                slider(ui, "Inner radius", &mut self.edit.inner_radius, defaults.inner_radius, 0.0..=2.0,
                       "End of the full resolution circle. 1 is half the eye's width from the center.");
                slider(ui, "Middle radius", &mut self.edit.mid_radius, defaults.mid_radius, 0.0..=2.0,
                       "End of the first ring, at half resolution in one direction.");
                slider(ui, "Outer radius", &mut self.edit.outer_radius, defaults.outer_radius, 0.0..=2.0,
                       "End of the second ring (2x2 pixels per shade). Beyond it the coarsest shading.");

                name(ui, "Keep horizontal resolution in the first ring", "The first ring halves the vertical resolution only (1x2), not the horizontal one.", true, radial);
                toggle(ui, &mut self.edit.favor_horizontal, defaults.favor_horizontal, radial);
                ui.end_row();

                slider(ui, "Center shift X", &mut self.edit.center_shift_x, defaults.center_shift_x, -0.5..=0.5,
                       "Moves the circles from the view axis, in parts of the eye's width; positive is towards the nose.");
                slider(ui, "Center shift Y", &mut self.edit.center_shift_y, defaults.center_shift_y, -0.5..=0.5,
                       "Moves the circles from the view axis, in parts of the eye's height; positive is down.");

                name(ui, "Coarsest shading", "2x2 for games that draw nothing where the shading would be 4x4 (DOOM VFR), or flicker there.", true, true);
                with_reset(ui, &mut self.edit.max_rate, &defaults.max_rate, "4x4", true, |ui, rate| {
                    ui.radio_value(rate, 4, "4x4");
                    ui.radio_value(rate, 2, "2x2");
                });
                ui.end_row();

                name(
                    ui,
                    "Eye order override",
                    "For games rendering each eye into a target of its own that is not the texture they hand over: the order per frame, L, R or S (skip), e.g. LRLR. Empty: guessed.",
                    true,
                    true,
                );
                with_reset(ui, &mut self.edit.eye_order, &defaults.eye_order, "empty (guessed)", true, |ui, order| {
                    ui.add(TextEdit::singleline(order).desired_width(120.0));
                });
                ui.end_row();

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
                    if ui
                        .button("Default values")
                        .on_hover_text("Radial, 0.3 / 0.4 / 0.5, no shift, 4x4. Saved only with Save.")
                        .clicked()
                    {
                        self.edit.reset_values();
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
        self.update_preview();
    }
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
