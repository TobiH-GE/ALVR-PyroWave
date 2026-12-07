use super::{
    presets::{builtin_schema, PresetControl},
    NestingInfo, SettingControl,
};
use crate::dashboard::ServerRequest;
use alvr_gui_common::{theme, DisplayString};
use alvr_session::{SessionSettings, Settings};
use eframe::egui::{self, Align, Frame, Grid, Layout, RichText, ScrollArea, Ui};
#[cfg(target_arch = "wasm32")]
use instant::Instant;
use serde_json as json;
use settings_schema::SchemaNode;
use std::time::Duration;
#[cfg(not(target_arch = "wasm32"))]
use std::time::Instant;

const DATA_UPDATE_INTERVAL: Duration = Duration::from_secs(1);
const MIN_COLUMN_SIZE: f32 = 300.0;

struct TopLevelEntry {
    id: DisplayString,
    control: SettingControl,
}

pub struct SettingsTab {
    selected_top_tab_id: String,
    resolution_preset: PresetControl,
    framerate_preset: PresetControl,
    encoder_preset: PresetControl,
    foveation_preset: PresetControl,
    codec_preset: PresetControl,
    game_audio_preset: PresetControl,
    microphone_preset: PresetControl,
    hand_tracking_interaction_preset: PresetControl,
    eye_face_tracking_preset: PresetControl,
    top_level_entries: Vec<TopLevelEntry>,
    session_settings_json: Option<json::Value>,
    last_update_instant: Instant,
    #[cfg(not(target_arch = "wasm32"))]
    game_profiles: super::GameProfilesEditor,
}

impl SettingsTab {
    pub fn new() -> Self {
        let nesting_info = NestingInfo {
            path: vec!["session_settings".into()],
            indentation_level: 0,
        };
        let schema = Settings::schema(alvr_session::session_settings_default());

        // Top level node must be a section
        let SchemaNode::Section { entries, .. } = schema else {
            unreachable!();
        };

        let top_level_entries = entries
            .into_iter()
            .map(|entry| {
                let id = entry.name;
                let display = super::get_display_name(&id, &entry.strings);

                let mut nesting_info = nesting_info.clone();
                nesting_info.path.push(id.clone().into());

                TopLevelEntry {
                    id: DisplayString { id, display },
                    control: SettingControl::new(nesting_info, entry.content),
                }
            })
            .collect();

        Self {
            selected_top_tab_id: "presets".into(),
            resolution_preset: PresetControl::new(builtin_schema::resolution_schema()),
            framerate_preset: PresetControl::new(builtin_schema::framerate_schema()),
            encoder_preset: PresetControl::new(builtin_schema::encoder_preset_schema()),
            foveation_preset: PresetControl::new(builtin_schema::foveation_preset_schema()),
            codec_preset: PresetControl::new(builtin_schema::codec_preset_schema()),
            game_audio_preset: PresetControl::new(builtin_schema::game_audio_schema()),
            microphone_preset: PresetControl::new(builtin_schema::microphone_schema()),
            hand_tracking_interaction_preset: PresetControl::new(
                builtin_schema::hand_tracking_interaction_schema(),
            ),
            eye_face_tracking_preset: PresetControl::new(builtin_schema::eye_face_tracking_schema()),
            top_level_entries,
            session_settings_json: None,
            last_update_instant: Instant::now(),
            #[cfg(not(target_arch = "wasm32"))]
            game_profiles: super::GameProfilesEditor::new(&crate::get_filesystem_layout().session()),
        }
    }

    // The Games tab's "Profile": Settings -> Profiles with that game's profile.
    #[cfg(not(target_arch = "wasm32"))]
    pub fn open_profile(&mut self, path: &str, name: &str) {
        self.selected_top_tab_id = "profiles".into();
        self.game_profiles.show_program(path, name);
    }

    pub fn update_session(&mut self, session_settings: &SessionSettings) {
        let settings_json = json::to_value(session_settings).unwrap();

        self.resolution_preset
            .update_session_settings(&settings_json);
        self.framerate_preset
            .update_session_settings(&settings_json);
        self.encoder_preset.update_session_settings(&settings_json);
        self.foveation_preset
            .update_session_settings(&settings_json);
        self.codec_preset.update_session_settings(&settings_json);
        self.game_audio_preset
            .update_session_settings(&settings_json);
        self.microphone_preset
            .update_session_settings(&settings_json);
        self.hand_tracking_interaction_preset
            .update_session_settings(&settings_json);
        self.eye_face_tracking_preset
            .update_session_settings(&settings_json);

        self.session_settings_json = Some(settings_json);
    }

    pub fn ui(&mut self, ui: &mut Ui) -> Vec<ServerRequest> {
        let mut requests = vec![];

        let now = Instant::now();
        if now > self.last_update_instant + DATA_UPDATE_INTERVAL {
            if self.session_settings_json.is_none() {
                requests.push(ServerRequest::GetSession);
            }

            self.last_update_instant = now;
        }

        let mut path_value_pairs = vec![];
        ui.with_layout(Layout::left_to_right(Align::Min), |ui| {
            Frame::group(ui.style())
                .fill(theme::DARKER_BG)
                .inner_margin(egui::vec2(15.0, 12.0))
                .show(ui, |ui| {
                    ui.horizontal_wrapped(|ui| {
                        ui.selectable_value(
                            &mut self.selected_top_tab_id,
                            "presets".into(),
                            RichText::new("Presets").raised().size(15.0),
                        );
                        for entry in &mut self.top_level_entries {
                            ui.selectable_value(
                                &mut self.selected_top_tab_id,
                                entry.id.id.clone(),
                                RichText::new(entry.id.display.clone()).raised().size(15.0),
                            );
                            // The games' profiles, right after Rendering (not a part of the session).
                            #[cfg(not(target_arch = "wasm32"))]
                            if entry.id.id == "rendering" {
                                ui.selectable_value(
                                    &mut self.selected_top_tab_id,
                                    "profiles".into(),
                                    RichText::new("Profiles").raised().size(15.0),
                                );
                            }
                        }
                    })
                })
        });

        // Rendering's switches and lens mask, for the defaults and the profiles' "global" values.
        #[cfg(not(target_arch = "wasm32"))]
        let globals = {
            let rendering = self.session_settings_json.as_ref().map(|s| s["rendering"].clone()).unwrap_or_default();
            super::RenderingGlobals {
                foveation: rendering["foveated_rendering"].as_bool() == Some(true),
                upscaling: rendering["upscaling"].as_bool() == Some(true),
                lens_mask: rendering["hidden_area"]["enabled"].as_bool() == Some(true),
                lens_radius: rendering["hidden_area"]["content"]["radius"].as_f64().unwrap_or(1.3) as f32,
                lens_via_dll: rendering["hidden_area"]["content"]["via_dll"].as_bool() != Some(false),
            }
        };

        #[cfg(not(target_arch = "wasm32"))]
        if self.selected_top_tab_id == "profiles" {
            ScrollArea::new([false, true]).id_salt("profiles_scroll").show(ui, |ui| {
                self.game_profiles.profiles_ui(ui, globals);
            });
            return requests;
        }

        if self.selected_top_tab_id == "presets" {
            ScrollArea::new([false, true])
                .id_salt("presets_scroll")
                .show(ui, |ui| {
                    Grid::new("presets_grid")
                        .striped(true)
                        .num_columns(2)
                        .min_col_width(MIN_COLUMN_SIZE)
                        .show(ui, |ui| {
                            path_value_pairs.extend(self.resolution_preset.ui(ui));
                            ui.end_row();

                            path_value_pairs.extend(self.framerate_preset.ui(ui));
                            ui.end_row();

                            path_value_pairs.extend(self.encoder_preset.ui(ui));
                            ui.end_row();

                            path_value_pairs.extend(self.foveation_preset.ui(ui));
                            ui.end_row();

                            path_value_pairs.extend(self.codec_preset.ui(ui));
                            ui.end_row();

                            path_value_pairs.extend(self.game_audio_preset.ui(ui));
                            ui.end_row();

                            path_value_pairs.extend(self.microphone_preset.ui(ui));
                            ui.end_row();

                            path_value_pairs.extend(self.hand_tracking_interaction_preset.ui(ui));
                            ui.end_row();

                            path_value_pairs.extend(self.eye_face_tracking_preset.ui(ui));
                            ui.end_row();
                        })
                });
        } else {
            ScrollArea::new([false, true])
                .id_salt(format!("{}_scroll", self.selected_top_tab_id))
                .show(ui, |ui| {
                    Grid::new(format!("{}_grid", self.selected_top_tab_id))
                        .striped(true)
                        .num_columns(2)
                        .min_col_width(MIN_COLUMN_SIZE)
                        .show(ui, |ui| {
                            if let Some(session_fragment) = &mut self.session_settings_json {
                                // What the chosen codec does not use is greyed out (unused_with_codec).
                                super::set_preferred_codec(
                                    session_fragment["video"]["preferred_codec"]["variant"]
                                        .as_str()
                                        .unwrap_or(""),
                                );
                                let session_fragments_mut =
                                    session_fragment.as_object_mut().unwrap();

                                let entry = self
                                    .top_level_entries
                                    .iter_mut()
                                    .find(|entry: &&mut TopLevelEntry| {
                                        entry.id.id == self.selected_top_tab_id
                                    })
                                    .unwrap();

                                // Rendering: each switch with its default values right under it.
                                #[cfg(not(target_arch = "wasm32"))]
                                let response = match &mut entry.control {
                                    super::SettingControl::Section(section) if entry.id.id == "rendering" => {
                                        self.game_profiles.defaults_begin();
                                        let profiles = &mut self.game_profiles;
                                        let response = section.ui_with(
                                            ui,
                                            &mut session_fragments_mut[&entry.id.id],
                                            false,
                                            &mut |ui, id| profiles.defaults_rows(ui, id, globals),
                                        );
                                        self.game_profiles.defaults_end();
                                        response
                                    }
                                    control => control.ui(ui, &mut session_fragments_mut[&entry.id.id], false),
                                };
                                #[cfg(target_arch = "wasm32")]
                                let response = entry.control.ui(
                                    ui,
                                    &mut session_fragments_mut[&entry.id.id],
                                    false,
                                );

                                if let Some(response) = response {
                                    path_value_pairs.push(response);
                                }

                                ui.end_row();
                            }
                        });
                });
        }

        if !path_value_pairs.is_empty() {
            requests.push(ServerRequest::SetValues(path_value_pairs));
        }

        requests
    }
}
