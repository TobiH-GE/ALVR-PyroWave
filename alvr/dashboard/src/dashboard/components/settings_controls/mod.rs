pub mod array;
pub mod boolean;
pub mod choice;
pub mod collapsible;
pub mod dictionary;
pub mod notice;
pub mod number;
pub mod optional;
pub mod presets;
pub mod reset;
pub mod section;
pub mod switch;
pub mod text;
pub mod up_down;
pub mod vector;

use alvr_packets::{PathSegment, PathValuePair};
use alvr_session::settings_schema::SchemaNode;
use eframe::egui::Ui;
use serde_json as json;
use std::collections::HashMap;

pub const INDENTATION_STEP: f32 = 20.0;

thread_local! {
    // The codec chosen under Video ("H264", "Hevc", "AV1", "PyroWave"), set by the settings tab
    // before it draws (set_preferred_codec), for unused_with_codec.
    static PREFERRED_CODEC: std::cell::RefCell<String> = const { std::cell::RefCell::new(String::new()) };
}

thread_local! {
    // While a section draws an entry unused_with_codec names: the heads of switches and choices
    // (one grid cell each) disable themselves; their content, entries of sections of their own, is
    // checked by its own path. A whole entry cannot go into a disabled child Ui, since content
    // spanning grid rows ends them on the Ui it is given.
    static DRAWING_UNUSED: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}

thread_local! {
    // Switches that are off but show their content greyed out (GREY_WHEN_OFF), while it draws:
    // their paths, for switched_off.
    static SWITCHED_OFF: std::cell::RefCell<Vec<Vec<String>>> = const { std::cell::RefCell::new(Vec::new()) };
}

// Switches whose content stays in view, greyed out, while they are off (else it is hidden):
// the Rendering tab's lens mask, like the defaults under its other switches.
const GREY_WHEN_OFF: &[&[&str]] = &[&["session_settings", "rendering", "hidden_area"]];

fn path_names(path: &[PathSegment]) -> Vec<String> {
    path.iter()
        .filter_map(|segment| match segment {
            PathSegment::Name(name) => Some(name.clone()),
            PathSegment::Index(_) => None,
        })
        .collect()
}

pub fn grey_when_off(path: &[PathSegment]) -> bool {
    let names = path_names(path);
    GREY_WHEN_OFF.iter().any(|p| names.iter().map(String::as_str).eq(p.iter().copied()))
}

// Draws a switch's content while it is off (see SWITCHED_OFF).
pub fn with_switched_off<R>(path: &[PathSegment], draw: impl FnOnce() -> R) -> R {
    SWITCHED_OFF.with(|s| s.borrow_mut().push(path_names(path)));
    let result = draw();
    SWITCHED_OFF.with(|s| s.borrow_mut().pop());
    result
}

// Whether the setting at `path` is under a switch that is off (greyed out, not editable).
pub fn switched_off(path: &[PathSegment]) -> Option<&'static str> {
    let names = path_names(path);
    SWITCHED_OFF
        .with(|s| s.borrow().iter().any(|off| names.starts_with(off)))
        .then_some("Off: turn the switch above on to change it.")
}

// See DRAWING_UNUSED.
pub fn drawing_unused() -> bool {
    DRAWING_UNUSED.with(|d| d.get())
}

// Draws with DRAWING_UNUSED set to `unused`, as it was afterwards.
pub fn with_drawing_unused<R>(unused: bool, draw: impl FnOnce() -> R) -> R {
    let before = DRAWING_UNUSED.with(|d| d.replace(unused));
    let result = draw();
    DRAWING_UNUSED.with(|d| d.set(before));
    result
}

pub fn set_preferred_codec(codec: &str) {
    PREFERRED_CODEC.with(|c| {
        if *c.borrow() != codec {
            *c.borrow_mut() = codec.to_string();
        }
    });
}

// Whether the setting at `path` has no effect with the codec chosen under Video: shown greyed
// out and not editable. From what each encoder reads (VideoEncoderPyroWave.cpp and
// PyroWaveMotion.cpp; VideoEncoderNVENC.cpp and the others; the client decodes PyroWave with its own
// decoder, full range). Settings of the frame render (resolution, foveated encoding, color
// correction, encoding gamma, HDR) apply to every codec.
pub fn unused_with_codec(path: &[PathSegment]) -> Option<&'static str> {
    let names = path
        .iter()
        .filter_map(|segment| match segment {
            PathSegment::Name(name) => Some(name.as_str()),
            PathSegment::Index(_) => None,
        })
        .collect::<Vec<_>>();
    let tail = match names.as_slice() {
        ["session_settings", "video", rest @ ..] => rest,
        _ => return None,
    };
    PREFERRED_CODEC.with(|codec| {
        let codec = codec.borrow();
        let unused = match codec.as_str() {
            "PyroWave" => matches!(
                tail,
                ["bitrate", ..]
                    | ["force_software_decoder", ..]
                    | ["mediacodec_extra_options", ..]
                    // The client's own foveation, post-processing and upscaling of the decoded
                    // frame (the game's upscaling is under Rendering).
                    | ["clientside_foveation", ..]
                    | ["clientside_post_processing", ..]
                    | ["upscaling", ..]
                    | ["encoder_config", "quality_preset", ..]
                    | ["encoder_config", "enable_vbaq", ..]
                    | ["encoder_config", "rate_control_mode", ..]
                    | ["encoder_config", "h264_profile", ..]
                    | ["encoder_config", "entropy_coding", ..]
                    | ["encoder_config", "filler_data", ..]
                    | ["encoder_config", "use_10bit", ..]
                    | ["encoder_config", "server_overrides_use_10bit", ..]
                    | ["encoder_config", "use_full_range", ..]
                    | ["encoder_config", "server_overrides_use_full_range", ..]
                    | ["encoder_config", "nvenc", ..]
                    | ["encoder_config", "amf", ..]
                    | ["encoder_config", "software", ..]
            ),
            "" => false,
            other => {
                // The PyroWave encoder's own settings. The motion vectors, which NVENC's frames
                // get as well (FrameMotion.cpp), are in Video → Frame interpolation.
                matches!(tail, ["encoder_config", "pyrowave", ..])
                    || (other != "H264"
                        && matches!(
                            tail,
                            ["encoder_config", "h264_profile", ..] | ["encoder_config", "entropy_coding", ..]
                        ))
                    || (other != "Hevc" && matches!(tail, ["encoder_config", "nvenc", "mv_hevc", ..]))
            }
        };
        unused.then_some(match codec.as_str() {
            "PyroWave" => "Not used with PyroWave (the codec chosen above).",
            "H264" => "Not used with H264 (the codec chosen above).",
            "Hevc" => "Not used with HEVC (the codec chosen above).",
            _ => "Not used with AV1 (the codec chosen above).",
        })
    })
}

fn get_single_value(
    nesting_info: &NestingInfo,
    leaf: PathSegment,
    new_value: json::Value,
) -> Option<PathValuePair> {
    let mut path = nesting_info.path.clone();
    path.push(leaf);

    Some(PathValuePair {
        path,
        value: new_value,
    })
}

fn grid_flow_inline(ui: &mut Ui, allow_inline: bool) {
    if !allow_inline {
        // Note: ui.add_space() does not work
        ui.label(" ");
    }
}

pub fn get_display_name(id: &str, strings: &HashMap<String, String>) -> String {
    strings.get("display_name").cloned().unwrap_or_else(|| {
        let mut chars = id.chars();
        chars.next().unwrap().to_uppercase().collect::<String>()
            + chars.as_str().replace('_', " ").as_str()
    })
}

pub fn f64_eq(f1: f64, f2: f64) -> bool {
    f64::abs(f1 - f2) < f32::EPSILON as f64
    // Alternative solution:
    // format!("{:.6}", f1) == format!("{:.6}", f2)
}

pub fn json_values_eq(a: &serde_json::Value, b: &serde_json::Value) -> bool {
    if let (serde_json::Value::Number(n1), serde_json::Value::Number(n2)) = (a, b) {
        // Note: is_f64() will exclude integers, while just as_f64() will silently do the conversion
        if n1.is_f64() || n2.is_f64() {
            if let (Some(f1), Some(f2)) = (n1.as_f64(), n2.as_f64()) {
                return f64_eq(f1, f2);
            }
        }
    }
    a == b
}

#[derive(Clone)]
pub struct NestingInfo {
    pub path: Vec<PathSegment>,
    pub indentation_level: usize,
}

pub enum SettingControl {
    Section(section::Control),
    Choice(choice::Control),
    Optional(optional::Control),
    Switch(switch::Control),
    Boolean(boolean::Control),
    Text(text::Control),
    Numeric(number::Control),
    Array(array::Control),
    Vector(vector::Control),
    Dictionary(dictionary::Control),
    None,
}

impl SettingControl {
    pub fn new(nesting_info: NestingInfo, schema: SchemaNode) -> Self {
        match schema {
            SchemaNode::Section {
                entries,
                gui_collapsible,
            } => Self::Section(section::Control::new(
                nesting_info,
                entries,
                gui_collapsible,
            )),
            SchemaNode::Choice {
                default,
                variants,
                gui,
            } => Self::Choice(choice::Control::new(nesting_info, default, variants, gui)),
            SchemaNode::Optional {
                default_set,
                content,
            } => Self::Optional(optional::Control::new(nesting_info, default_set, *content)),
            SchemaNode::Switch {
                default_enabled,
                content,
            } => Self::Switch(switch::Control::new(
                nesting_info,
                default_enabled,
                *content,
            )),
            SchemaNode::Boolean { default } => {
                Self::Boolean(boolean::Control::new(nesting_info, default))
            }
            SchemaNode::Number {
                default,
                ty,
                gui,
                suffix,
            } => Self::Numeric(number::Control::new(nesting_info, default, ty, gui, suffix)),
            SchemaNode::Text { default } => Self::Text(text::Control::new(nesting_info, default)),
            SchemaNode::Array(schema_array) => {
                Self::Array(array::Control::new(nesting_info, schema_array))
            }
            SchemaNode::Vector {
                default_element,
                default,
            } => Self::Vector(vector::Control::new(
                nesting_info,
                *default_element,
                default,
            )),
            SchemaNode::Dictionary {
                default_key,
                default_value,
                default,
            } => Self::Dictionary(dictionary::Control::new(
                nesting_info,
                default_key,
                *default_value,
                default,
            )),
            _ => Self::None,
        }
    }

    // The content of a switch, optional or choice whose head is drawn as unused (drawing_unused,
    // see section.rs): a single cell (a slider, a box) gets no entry and path of its own, so it is
    // drawn disabled here; sections check their entries by their own paths. Until 2026-12-17 the
    // Constant bitrate slider stayed editable with PyroWave, which does not use it.
    pub fn content_ui(
        &mut self,
        ui: &mut Ui,
        session_fragment: &mut json::Value,
        allow_inline: bool,
    ) -> Option<PathValuePair> {
        if drawing_unused() && matches!(self, Self::Boolean(_) | Self::Text(_) | Self::Numeric(_)) {
            ui.add_enabled_ui(false, |ui| self.ui(ui, session_fragment, allow_inline)).inner
        } else {
            self.ui(ui, session_fragment, allow_inline)
        }
    }

    // inline: first field child, could be rendered beside the field label
    pub fn ui(
        &mut self,
        ui: &mut Ui,
        session_fragment: &mut json::Value,
        allow_inline: bool,
    ) -> Option<PathValuePair> {
        match self {
            Self::Section(control) => control.ui(ui, session_fragment, allow_inline),
            Self::Choice(control) => control.ui(ui, session_fragment, allow_inline),
            Self::Optional(control) => control.ui(ui, session_fragment, allow_inline),
            Self::Switch(control) => control.ui(ui, session_fragment, allow_inline),
            Self::Boolean(control) => control.ui(ui, session_fragment, allow_inline),
            Self::Text(control) => control.ui(ui, session_fragment, allow_inline),
            Self::Numeric(control) => control.ui(ui, session_fragment, allow_inline),
            Self::Array(control) => control.ui(ui, session_fragment, allow_inline),
            Self::Vector(control) => control.ui(ui, session_fragment, allow_inline),
            Self::Dictionary(control) => control.ui(ui, session_fragment, allow_inline),
            Self::None => {
                grid_flow_inline(ui, allow_inline);
                ui.add_enabled_ui(false, |ui| ui.label("Unimplemented UI"));

                None
            }
        }
    }
}
