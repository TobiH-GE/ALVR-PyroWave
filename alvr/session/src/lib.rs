mod settings;

pub use settings::*;
pub use settings_schema;

use alvr_common::{
    anyhow::{bail, Result},
    semver::Version,
    ConnectionState, ToAny, ALVR_VERSION,
};
use serde::{Deserialize, Serialize};
use serde_json as json;
use settings_schema::{NumberType, SchemaNode};
use std::{
    collections::{HashMap, HashSet},
    net::IpAddr,
};

// SessionSettings is similar to Settings but it contains every branch, even unused ones. This is
// the settings representation that the UI uses.
pub type SessionSettings = settings::SettingsDefault;

// This structure is used to store the minimum configuration data that ALVR driver needs to
// initialize OpenVR before having the chance to communicate with a client. When a client is
// connected, a new OpenvrConfig instance is generated, then the connection is accepted only if that
// instance is equivalent to the one stored in the session, otherwise SteamVR is restarted.
// Other components (like the encoder, audio recorder) don't need this treatment and are initialized
// dynamically.
// todo: properties that can be set after the OpenVR initialization should be removed and set with
// UpdateForStream.
#[expect(clippy::pub_underscore_fields)]
#[derive(Serialize, Deserialize, PartialEq, Default, Clone, Debug)]
pub struct OpenvrConfig {
    pub eye_resolution_width: u32,
    pub eye_resolution_height: u32,
    pub target_eye_resolution_width: u32,
    pub target_eye_resolution_height: u32,
    pub tracking_ref_only: bool,
    pub enable_vive_tracker_proxy: bool,
    pub minimum_idr_interval_ms: u64,
    pub adapter_index: u32,
    pub codec: u8,
    pub h264_profile: u32,
    pub refresh_rate: u32,
    pub use_10bit_encoder: bool,
    pub use_full_range_encoding: bool,
    pub encoding_gamma: f32,
    pub enable_hdr: bool,
    pub force_hdr_srgb_correction: bool,
    pub clamp_hdr_extended_range: bool,
    pub enable_amf_pre_analysis: bool,
    pub enable_vbaq: bool,
    pub enable_amf_hmqb: bool,
    pub use_amf_preproc: bool,
    pub amf_preproc_sigma: u32,
    pub amf_preproc_tor: u32,
    pub encoder_quality_preset: u32,
    pub rate_control_mode: u32,
    pub filler_data: bool,
    pub entropy_coding: u32,
    pub force_sw_encoding: bool,
    pub sw_thread_count: u32,
    pub controller_is_tracker: bool,
    pub controllers_enabled: bool,
    pub body_tracking_vive_enabled: bool,
    pub body_tracking_has_legs: bool,
    pub enable_foveated_encoding: bool,
    pub foveation_center_size_x: f32,
    pub foveation_center_size_y: f32,
    pub foveation_center_shift_x: f32,
    pub foveation_center_shift_y: f32,
    pub foveation_edge_ratio_x: f32,
    pub foveation_edge_ratio_y: f32,
    pub enable_color_correction: bool,
    pub brightness: f32,
    pub contrast: f32,
    pub saturation: f32,
    pub gamma: f32,
    pub sharpening: f32,
    pub linux_async_compute: bool,
    pub linux_async_reprojection: bool,
    pub nvenc_quality_preset: u32,
    pub nvenc_tuning_preset: u32,
    pub nvenc_multi_pass: u32,
    pub nvenc_adaptive_quantization_mode: u32,
    pub nvenc_low_delay_key_frame_scale: i64,
    pub nvenc_refresh_rate: i64,
    pub enable_intra_refresh: bool,
    pub intra_refresh_period: i64,
    pub intra_refresh_count: i64,
    pub max_num_ref_frames: i64,
    pub gop_length: i64,
    pub p_frame_strategy: i64,
    pub nvenc_rate_control_mode: i64,
    pub rc_buffer_size: i64,
    pub rc_initial_delay: i64,
    pub rc_max_bitrate: i64,
    pub rc_average_bitrate: i64,
    pub nvenc_enable_weighted_prediction: bool,
    // Foveated QP map (NVENC, HEVC and AV1 only, with foveated encoding).
    pub nvenc_foveated_qp_map: bool,
    pub nvenc_center_qp_offset: i32,
    pub nvenc_edge_qp_offset: i32,
    // NVENC, H.264/HEVC: an encoder per eye, the halves sent one after the other.
    pub nvenc_split_eyes: bool,
    pub nvenc_mv_hevc: bool,
    pub capture_frame_dir: String,
    pub amd_bitrate_corruption_fix: bool,
    pub use_separate_hand_trackers: bool,

    // PyroWave encoder settings (see platform/win32/VideoEncoderPyroWave.h). Only used when
    // `codec` above selects PyroWave.
    pub pyrowave_bits_per_pixel: f32,
    pub pyrowave_stripe_height: u32,
    // Largest PyroWave packet that still fits one UDP datagram of the stream socket.
    pub pyrowave_packet_bytes: u32,
    // Pad packets to exactly pyrowave_packet_bytes, so that the stream socket can hand
    // consecutive ones to Windows in one segmented send call.
    pub pyrowave_pad_packets: bool,
    pub pyrowave_chroma_444: bool,
    pub pyrowave_intermediate_16bit: bool,
    pub pyrowave_high_priority_queue: bool,
    // Rate control quality threshold (an RDO bucket of PyroWave's rate control), 0 = off.
    pub pyrowave_quality_threshold: u32,
    // Weight the rate control for the headset's pixel density instead of a PC monitor's.
    pub pyrowave_headset_weights: bool,
    // Video -> Server frame interpolation: frames sent per game frame (1 = off), the stream's rate.
    pub server_frame_generation: u32,
    pub server_frame_generation_rate: f32,
    // 0 interpolation, 1 extrapolation.
    pub server_frame_generation_method: u32,
    // Server frame interpolation's "Use motion choice".
    pub server_frame_generation_choice: bool,
    // "In-betweens in the game frame's view".
    pub server_frame_generation_game_view: bool,
    pub pyrowave_motion_vectors: bool,
    pub pyrowave_motion_choice: bool,
    pub pyrowave_motion_choice_edges: bool,
    pub pyrowave_motion_choice_rigid_text: bool,
    pub pyrowave_frame_generation: u32,
    pub pyrowave_motion_choice_per_generated_frame: bool,
    pub pyrowave_motion_vectors_cut_percent: u32,
    pub pyrowave_motion_vectors_level: u32,
    pub pyrowave_motion_vectors_both_directions: bool,
    pub pyrowave_motion_vectors_quarter_resolution: bool,
    pub pyrowave_motion_vectors_grid: u32,
    pub pyrowave_motion_vectors_neighbourhood_check: bool,
    pub pyrowave_motion_vectors_pattern_check: bool,
    pub pyrowave_motion_vectors_follow_surroundings: bool,
    pub pyrowave_motion_vectors_from_game: bool,
    pub pyrowave_motion_vectors_compensate_rotation: bool,
    pub pyrowave_motion_vectors_rotation_hints: bool,
    pub pyrowave_motion_vectors_planes: bool,
    pub pyrowave_hud_mask_from_game: bool,

    // these settings are not used on the C++ side, but we need them to correctly trigger a SteamVR
    // restart
    pub _controller_profile: i32,
    pub _server_impl_debug: bool,
    pub _client_impl_debug: bool,
    pub _server_core_debug: bool,
    pub _client_core_debug: bool,
    pub _connection_debug: bool,
    pub _sockets_debug: bool,
    pub _server_gfx_debug: bool,
    pub _client_gfx_debug: bool,
    pub _encoder_debug: bool,
    pub _decoder_debug: bool,
}

#[derive(Serialize, Deserialize, Clone, Debug)]
pub struct ClientConnectionConfig {
    pub display_name: String,
    pub current_ip: Option<IpAddr>,
    pub manual_ips: HashSet<IpAddr>,
    pub trusted: bool,
    pub connection_state: ConnectionState,
}

#[derive(Serialize, Deserialize, Clone, Debug)]
pub struct SessionConfig {
    pub server_version: Version,
    pub openvr_config: OpenvrConfig,
    // The hashmap key is the hostname
    pub client_connections: HashMap<String, ClientConnectionConfig>,
    pub session_settings: SessionSettings,
}

impl Default for SessionConfig {
    fn default() -> Self {
        Self {
            server_version: ALVR_VERSION.clone(),
            openvr_config: OpenvrConfig {
                // avoid realistic resolutions, as on first start, on Linux, it
                // could trigger direct mode on an existing monitor
                eye_resolution_width: 800,
                eye_resolution_height: 900,
                target_eye_resolution_width: 800,
                target_eye_resolution_height: 900,
                adapter_index: 0,
                refresh_rate: 60,
                controllers_enabled: false,
                body_tracking_vive_enabled: false,
                enable_foveated_encoding: false,
                enable_color_correction: false,
                linux_async_reprojection: false,
                capture_frame_dir: "/tmp".into(),
                ..<_>::default()
            },
            client_connections: HashMap::new(),
            session_settings: settings::session_settings_default(),
        }
    }
}

impl SessionConfig {
    // If json_value is not a valid representation of SessionConfig (because of version upgrade),
    // use some fuzzy logic to extrapolate as much information as possible.
    // Since SessionConfig cannot have a schema (because SessionSettings would need to also have a
    // schema, but it is generated out of our control), we only do basic name checking on fields and
    // deserialization will fail if the type of values does not match. Because of this,
    // `session_settings` must be handled separately to do a better job of retrieving data using the
    // settings schema.
    pub fn merge_from_json(&mut self, json_value: &json::Value) -> Result<()> {
        const SESSION_SETTINGS_STR: &str = "session_settings";

        let mut moved = json_value.clone();
        carry_over_moved_settings(&mut moved);
        carry_over_frame_generation(&mut moved);
        let json_value = &moved;

        if let Ok(session_desc) = json::from_value(json_value.clone()) {
            *self = session_desc;
            return Ok(());
        }

        // Note: unwrap is safe because current session is expected to serialize correctly
        let old_session_json = json::to_value(self.clone()).unwrap();
        let old_session_fields = old_session_json.as_object().unwrap();

        let maybe_session_settings_json =
            json_value
                .get(SESSION_SETTINGS_STR)
                .map(|new_session_settings_json| {
                    extrapolate_session_settings_from_session_settings(
                        &old_session_fields[SESSION_SETTINGS_STR],
                        new_session_settings_json,
                        &Settings::schema(settings::session_settings_default()),
                    )
                });

        let new_fields = old_session_fields
            .iter()
            .map(|(name, json_field_value)| {
                let new_json_field_value = if name == SESSION_SETTINGS_STR {
                    json::to_value(settings::session_settings_default()).unwrap()
                } else {
                    json_value.get(name).unwrap_or(json_field_value).clone()
                };
                (name.clone(), new_json_field_value)
            })
            .collect();
        // Failure to extrapolate other session_desc fields is not notified.
        let mut session_desc_mut =
            json::from_value::<SessionConfig>(json::Value::Object(new_fields)).unwrap_or_default();

        match maybe_session_settings_json
            .to_any()
            .and_then(|s| serde_json::from_value::<SessionSettings>(s).map_err(|e| e.into()))
        {
            Ok(session_settings) => {
                session_desc_mut.session_settings = session_settings;
                *self = session_desc_mut;
                Ok(())
            }
            Err(e) => {
                *self = session_desc_mut;

                bail!("Error while deserializing extrapolated session settings: {e}")
            }
        }
    }

    pub fn to_settings(&self) -> Settings {
        let session_settings_json = json::to_value(&self.session_settings).unwrap();
        let schema = Settings::schema(settings::session_settings_default());

        json::from_value::<Settings>(json_session_settings_to_settings(
            &session_settings_json,
            &schema,
        ))
        .map_err(|e| dbg!(e))
        .unwrap()
    }
}

// Current data extrapolation strategy: match both field name and value type exactly.
// Integer bounds are not validated, if they do not match the schema, deserialization will fail and
// all data is lost.
// Future strategies: check if value respects schema constraints, fuzzy field name matching, accept
// integer to float and float to integer, tree traversal.
// Settings that moved to another place, carried over from where an older session.json has them
// (the extrapolation below only knows fields by their own place): the motion vectors went from
// video.encoder_config.pyrowave to video.frame_interpolation (2026-11-10). Only when the new
// place is not there yet, so later changes there are never overwritten.
fn carry_over_moved_settings(session_json: &mut json::Value) {
    const MOTION: [&str; 8] = [
        "motion_vectors",
        "motion_choice",
        "motion_vectors_level",
        "motion_vectors_both_directions",
        "motion_vectors_quarter_resolution",
        "motion_vectors_grid",
        "motion_vectors_neighbourhood_check",
        "motion_vectors_pattern_check",
    ];
    let Some(video) = session_json
        .get_mut("session_settings")
        .and_then(|s| s.get_mut("video"))
        .and_then(|v| v.as_object_mut())
    else {
        return;
    };
    if video.contains_key("frame_interpolation") {
        return;
    }
    let Some(pyrowave) = video
        .get("encoder_config")
        .and_then(|e| e.get("pyrowave"))
        .and_then(|p| p.as_object())
    else {
        return;
    };
    let carried = MOTION
        .iter()
        .filter_map(|key| pyrowave.get(*key).map(|value| (key.to_string(), value.clone())))
        .collect::<json::Map<_, _>>();
    if !carried.is_empty() {
        let mut section = carried;
        section.insert("gui_collapsed".into(), json::Value::Bool(true));
        video.insert("frame_interpolation".into(), json::Value::Object(section));
    }
}

// "Frame generation" (2026-11-15). Before it Preferred FPS was the rate SteamVR ran at: 45 for
// a headset that shows 90 Hz and generates every second frame, 30 with frame_generation_3x, and
// below 45 counted as 45 without that. Now Preferred FPS is what the headset shows and the
// setting divides it. A session.json from before gets the setting that keeps it running as it
// did; only while the setting is not there yet.
fn carry_over_frame_generation(session_json: &mut json::Value) {
    let Some(video) = session_json
        .get_mut("session_settings")
        .and_then(|s| s.get_mut("video"))
        .and_then(|v| v.as_object_mut())
    else {
        return;
    };
    let Some(fps) = video.get("preferred_fps").and_then(|v| v.as_f64()) else {
        return;
    };
    // From the parked frame generation "Host" (2026-11-19/20, branch parked/host-frame-generation):
    // "Host" was the PC's generation through OFXR-Bridge, now Off; "Headset" held 2x/3x.
    if let Some(generation) = video
        .get_mut("frame_interpolation")
        .and_then(|s| s.get_mut("frame_generation"))
        .and_then(|g| g.as_object_mut())
    {
        let variant = generation.get("variant").and_then(|v| v.as_str()).map(str::to_owned);
        let headset = generation
            .get("Headset")
            .and_then(|h| h.get("variant"))
            .and_then(|v| v.as_str())
            .map(str::to_owned);
        let carried = match (variant.as_deref(), headset.as_deref()) {
            (Some("Host"), _) => Some("Off".to_owned()),
            (Some("Headset"), Some(x @ ("X2" | "X3"))) => Some(x.to_owned()),
            (Some("Headset"), _) => Some("X2".to_owned()),
            _ => None,
        };
        if let Some(carried) = carried {
            generation.clear();
            generation.insert("variant".into(), json::json!(carried));
        }
        return;
    }
    let section = video.get("frame_interpolation").and_then(|v| v.as_object());
    let three = section
        .and_then(|s| s.get("frame_generation_3x"))
        .and_then(|v| v.as_bool())
        .unwrap_or(false);
    let ran_at = if three { fps } else { fps.max(45.0) };
    let (variant, factor) = if ran_at < 37.5 {
        ("X3", 3.0)
    } else if ran_at < 60.0 {
        ("X2", 2.0)
    } else {
        ("Off", 1.0)
    };
    if factor > 1.0 {
        video.insert("preferred_fps".into(), json::json!((ran_at * factor).round()));
    }
    if let Some(section) = video
        .entry("frame_interpolation")
        .or_insert_with(|| json::json!({}))
        .as_object_mut()
    {
        section.insert("frame_generation".into(), json::json!({ "variant": variant }));
    }
}

fn extrapolate_session_settings_from_session_settings(
    old_session_settings: &json::Value,
    new_session_settings: &json::Value,
    schema: &SchemaNode,
) -> json::Value {
    match schema {
        SchemaNode::Section {
            entries,
            gui_collapsible,
        } => json::Value::Object({
            let mut entries: json::Map<String, json::Value> = entries
                .iter()
                .map(|named_entry| {
                    let value_json = extrapolate_session_settings_from_session_settings(
                        &old_session_settings[&named_entry.name],
                        &new_session_settings[&named_entry.name],
                        &named_entry.content,
                    );
                    (named_entry.name.clone(), value_json)
                })
                .collect();

            if *gui_collapsible {
                let collapsed_json = if new_session_settings["gui_collapsed"].is_boolean() {
                    new_session_settings["gui_collapsed"].clone()
                } else {
                    old_session_settings["gui_collapsed"].clone()
                };
                entries.insert("gui_collapsed".into(), collapsed_json);
            }

            entries
        }),

        SchemaNode::Choice { variants, .. } => {
            let variant_json = json::from_value(new_session_settings["variant"].clone())
                .ok()
                .filter(|variant_str| {
                    variants
                        .iter()
                        .any(|named_entry| *variant_str == named_entry.name)
                })
                .map_or_else(
                    || old_session_settings["variant"].clone(),
                    json::Value::String,
                );

            let mut fields: json::Map<_, _> = variants
                .iter()
                .filter_map(|named_entry| {
                    named_entry.content.as_ref().map(|data_schema| {
                        let value_json = extrapolate_session_settings_from_session_settings(
                            &old_session_settings[&named_entry.name],
                            &new_session_settings[&named_entry.name],
                            data_schema,
                        );
                        (named_entry.name.clone(), value_json)
                    })
                })
                .collect();
            fields.insert("variant".into(), variant_json);

            json::Value::Object(fields)
        }

        SchemaNode::Optional { content, .. } => {
            let set_value = new_session_settings["set"]
                .as_bool()
                .unwrap_or_else(|| old_session_settings["set"].as_bool().unwrap());

            let content_json = extrapolate_session_settings_from_session_settings(
                &old_session_settings["content"],
                &new_session_settings["content"],
                content,
            );

            json::json!({
                "set": set_value,
                "content": content_json
            })
        }

        SchemaNode::Switch { content, .. } => {
            let enabled = new_session_settings["enabled"]
                .as_bool()
                .unwrap_or_else(|| old_session_settings["enabled"].as_bool().unwrap());

            let content_json = extrapolate_session_settings_from_session_settings(
                &old_session_settings["content"],
                &new_session_settings["content"],
                content,
            );

            json::json!({
                "enabled": enabled,
                "content": content_json
            })
        }

        SchemaNode::Boolean { .. } => {
            if new_session_settings.is_boolean() {
                new_session_settings.clone()
            } else {
                old_session_settings.clone()
            }
        }

        SchemaNode::Number { ty, .. } => {
            if let Some(value) = new_session_settings.as_f64() {
                match ty {
                    NumberType::UnsignedInteger => json::Value::from(value.abs() as u64),
                    NumberType::SignedInteger => json::Value::from(value as i64),
                    NumberType::Float => new_session_settings.clone(),
                }
            } else {
                old_session_settings.clone()
            }
        }

        SchemaNode::Text { .. } => {
            if new_session_settings.is_string() {
                new_session_settings.clone()
            } else {
                old_session_settings.clone()
            }
        }

        SchemaNode::Array(array_schema) => {
            let gui_collapsed = new_session_settings["gui_collapsed"]
                .as_bool()
                .unwrap_or_else(|| old_session_settings["gui_collapsed"].as_bool().unwrap());

            let array_vec = array_schema
                .iter()
                .enumerate()
                .map(|(idx, schema)| {
                    extrapolate_session_settings_from_session_settings(
                        &old_session_settings["content"][idx],
                        &new_session_settings["content"][idx],
                        schema,
                    )
                })
                .collect::<Vec<_>>();

            json::json!({
                "gui_collapsed": gui_collapsed,
                "content": array_vec
            })
        }

        SchemaNode::Vector {
            default_element, ..
        } => {
            let gui_collapsed = new_session_settings["gui_collapsed"]
                .as_bool()
                .unwrap_or_else(|| old_session_settings["gui_collapsed"].as_bool().unwrap());

            let element_json = extrapolate_session_settings_from_session_settings(
                &old_session_settings["element"],
                &new_session_settings["element"],
                default_element,
            );

            let content_json =
                json::from_value::<Vec<json::Value>>(new_session_settings["content"].clone())
                    .ok()
                    .map(|vec| {
                        vec.iter()
                            .enumerate()
                            .map(|(idx, new_element)| {
                                extrapolate_session_settings_from_session_settings(
                                    &old_session_settings["content"]
                                        .get(idx)
                                        .cloned()
                                        .unwrap_or_else(|| element_json.clone()),
                                    new_element,
                                    default_element,
                                )
                            })
                            .collect()
                    })
                    .map_or_else(
                        || old_session_settings["content"].clone(),
                        json::Value::Array,
                    );

            json::json!({
                "gui_collapsed": gui_collapsed,
                "element": element_json,
                "content": content_json
            })
        }

        SchemaNode::Dictionary { default_value, .. } => {
            let gui_collapsed = new_session_settings["gui_collapsed"]
                .as_bool()
                .unwrap_or_else(|| old_session_settings["gui_collapsed"].as_bool().unwrap());

            let key_str = new_session_settings["key"]
                .as_str()
                .unwrap_or_else(|| old_session_settings["key"].as_str().unwrap());

            let value_json = extrapolate_session_settings_from_session_settings(
                &old_session_settings["value"],
                &new_session_settings["value"],
                default_value,
            );

            let content_json = json::from_value::<HashMap<String, json::Value>>(
                new_session_settings["content"].clone(),
            )
            .ok()
            .map(|map| {
                map.iter()
                    .map(|(key, new_value)| {
                        let value = extrapolate_session_settings_from_session_settings(
                            &old_session_settings["content"]
                                .get(key)
                                .cloned()
                                .unwrap_or_else(|| value_json.clone()),
                            new_value,
                            default_value,
                        );
                        (key, value)
                    })
                    .map(|(key, value)| {
                        json::Value::Array(vec![json::Value::String(key.clone()), value])
                    })
                    .collect()
            })
            .map_or_else(
                || old_session_settings["content"].clone(),
                json::Value::Array,
            );

            json::json!({
                "gui_collapsed": gui_collapsed,
                "key": key_str,
                "value": value_json,
                "content": content_json
            })
        }
        _ => unreachable!(),
    }
}

// session_settings does not get validated here, it must be already valid
fn json_session_settings_to_settings(
    session_settings: &json::Value,
    schema: &SchemaNode,
) -> json::Value {
    match schema {
        SchemaNode::Section { entries, .. } => json::Value::Object(
            entries
                .iter()
                .map(|named_entry| {
                    (
                        named_entry.name.clone(),
                        json_session_settings_to_settings(
                            &session_settings[&named_entry.name],
                            &named_entry.content,
                        ),
                    )
                })
                .collect(),
        ),

        SchemaNode::Choice { variants, .. } => {
            let variant = session_settings["variant"].as_str().unwrap();
            let maybe_content = variants
                .iter()
                .find(|named_entry| named_entry.name == variant)
                .and_then(|named_entry| named_entry.content.as_ref())
                .map(|data_schema| {
                    json_session_settings_to_settings(&session_settings[variant], data_schema)
                });
            if let Some(content) = maybe_content {
                json::json!({ variant: content })
            } else {
                json::Value::String(variant.to_owned())
            }
        }

        SchemaNode::Optional { content, .. } => {
            if session_settings["set"].as_bool().unwrap() {
                json_session_settings_to_settings(&session_settings["content"], content)
            } else {
                json::Value::Null
            }
        }

        SchemaNode::Switch { content, .. } => {
            if session_settings["enabled"].as_bool().unwrap() {
                let content =
                    json_session_settings_to_settings(&session_settings["content"], content);

                json::json!({ "Enabled": content })
            } else {
                json::Value::String("Disabled".into())
            }
        }

        SchemaNode::Boolean { .. } | SchemaNode::Number { .. } | SchemaNode::Text { .. } => {
            session_settings.clone()
        }

        SchemaNode::Array(array_schema) => json::Value::Array(
            array_schema
                .iter()
                .enumerate()
                .map(|(idx, element_schema)| {
                    json_session_settings_to_settings(
                        &session_settings["content"][idx],
                        element_schema,
                    )
                })
                .collect(),
        ),

        SchemaNode::Vector {
            default_element, ..
        } => json::to_value(
            session_settings["content"]
                .as_array()
                .unwrap()
                .iter()
                .map(|element_json| {
                    json_session_settings_to_settings(element_json, default_element)
                })
                .collect::<Vec<_>>(),
        )
        .unwrap(),

        SchemaNode::Dictionary { default_value, .. } => json::to_value(
            json::from_value::<Vec<(String, json::Value)>>(session_settings["content"].clone())
                .unwrap()
                .into_iter()
                .map(|(key, value_json)| {
                    (
                        key,
                        json_session_settings_to_settings(&value_json, default_value),
                    )
                })
                .collect::<Vec<_>>(),
        )
        .unwrap(),
        _ => unreachable!(),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_manual_session_to_settings() {
        let default = session_settings_default();
        let settings_schema = json::to_value(&default).unwrap();
        let schema = Settings::schema(default);

        let _settings = json::from_value::<Settings>(json_session_settings_to_settings(
            &settings_schema,
            &schema,
        ))
        .err();
    }

    #[test]
    fn test_session_to_settings() {
        let _settings = SessionConfig::default().to_settings();
    }

    // A session.json from before 2026-11-10, with the motion vectors still under
    // video.encoder_config.pyrowave and not their defaults, keeps their values in
    // video.frame_interpolation.
    // A session.json from before "Frame generation" keeps running as it did: Preferred FPS
    // becomes the headset's rate, the setting what divided it.
    #[test]
    fn test_frame_generation_carried_over() {
        let carried = |fps: f64, section: json::Value| {
            let mut session = json::json!({
                "session_settings": { "video": { "preferred_fps": fps, "frame_interpolation": section } }
            });
            carry_over_frame_generation(&mut session);
            let video = &session["session_settings"]["video"];
            (
                video["preferred_fps"].as_f64().unwrap(),
                video["frame_interpolation"]["frame_generation"]["variant"]
                    .as_str()
                    .unwrap()
                    .to_owned(),
            )
        };
        assert_eq!(carried(45.0, json::json!({})), (90.0, "X2".to_owned()));
        assert_eq!(carried(50.0, json::json!({})), (100.0, "X2".to_owned()));
        assert_eq!(
            carried(30.0, json::json!({ "frame_generation_3x": true })),
            (90.0, "X3".to_owned())
        );
        // Below 45 without the 3x switch counted as 45.
        assert_eq!(carried(30.0, json::json!({})), (90.0, "X2".to_owned()));
        assert_eq!(carried(90.0, json::json!({})), (90.0, "Off".to_owned()));
        // Set already: nothing is touched.
        assert_eq!(
            carried(45.0, json::json!({ "frame_generation": { "variant": "Off" } })),
            (45.0, "Off".to_owned())
        );
        // From the parked "Host" / "Headset" form: Host is Off, Headset its 2x/3x; the rate stays.
        assert_eq!(
            carried(90.0, json::json!({ "frame_generation": { "Headset": { "variant": "X2" }, "variant": "Host" } })),
            (90.0, "Off".to_owned())
        );
        assert_eq!(
            carried(90.0, json::json!({ "frame_generation": { "Headset": { "variant": "X3" }, "variant": "Headset" } })),
            (90.0, "X3".to_owned())
        );
    }

    #[test]
    fn test_motion_vectors_carried_over() {
        let mut old = json::to_value(SessionConfig::default()).unwrap();
        let video = &mut old["session_settings"]["video"];
        let mut moved = video.as_object_mut().unwrap().remove("frame_interpolation").unwrap();
        moved["motion_vectors"] = json::Value::Bool(true);
        moved["motion_vectors_quarter_resolution"] = json::Value::Bool(true);
        moved["motion_vectors_level"]["variant"] = json::Value::String("Fast".into());
        let pyrowave = video["encoder_config"]["pyrowave"].as_object_mut().unwrap();
        for (key, value) in moved.as_object().unwrap() {
            if key != "gui_collapsed" {
                pyrowave.insert(key.clone(), value.clone());
            }
        }

        let mut session = SessionConfig::default();
        session.merge_from_json(&old).unwrap();
        let settings = session.to_settings();
        let fi = &settings.video.frame_interpolation;
        assert!(fi.motion_vectors);
        assert!(fi.motion_vectors_quarter_resolution);
        assert!(matches!(fi.motion_vectors_level, settings::OpticalFlowPerfLevel::Fast));
        assert!(fi.motion_choice);
    }

    #[test]
    fn test_session_extrapolation_trivial() {
        SessionConfig::default()
            .merge_from_json(&json::to_value(SessionConfig::default()).unwrap())
            .unwrap();
    }

    #[test]
    fn test_session_extrapolation_diff() {
        let input_json_string = r#"{
            "session_settings": {
              "fjdshfks": false,
              "video": {
                "preferred_fps": 60.0
              },
              "headset": {
                "gui_collapsed": false,
                "controllers": {
                  "enabled": false
                }
              }
            }
          }"#;

        let mut session = SessionConfig::default();
        session
            .merge_from_json(&json::from_str(input_json_string).unwrap())
            .unwrap();

        let settings = session.to_settings();

        assert_eq!(settings.video.preferred_fps, 60.0);
        assert!(settings.headset.controllers.as_option().is_none());
    }
}
