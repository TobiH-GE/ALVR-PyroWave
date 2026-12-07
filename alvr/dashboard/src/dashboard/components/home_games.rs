// ALVR Home's game list (home/home.json next to session.json, with Home's own settings;
// ALVR-Host's Home keeps it and reads it again when it changes; a game's resolution is in its
// game profile, Settings -> Rendering): games added by hand (program, arguments, cover), and any
// game's name, program, arguments, working folder and cover changed. What is changed here is
// noted in the game's "user_set", so Home's Steam / GOG / Epic searches leave it as it is. A new
// or changed program gets "needs_scan": Home searches its folder for the VR libraries.
// The Steam / GOG / Epic searches themselves run here too, with Home's own code
// (bin\win64\alvr_home_scan.exe, host/home_scan.cpp): it merges its finds into home.json.

use alvr_gui_common::theme::{log_colors::INFO_LIGHT, KO_RED, OK_GREEN};
use eframe::egui::{self, Grid, RichText, ScrollArea, TextEdit, Ui};
use serde_json::{json, Value};
use std::{
    fs,
    io::{BufRead, BufReader},
    path::{Path, PathBuf},
    process::{Command, Stdio},
    sync::mpsc,
    time::{Duration, Instant, SystemTime},
};

const POLL_INTERVAL: Duration = Duration::from_secs(1);
const CONFIRM_TIME: Duration = Duration::from_secs(3);
// Ids of games not from Steam (Steam's app ids stay below).
const FIRST_OWN_ID: u64 = 0x8000_0000;

#[derive(Clone, Default, PartialEq)]
struct Form {
    id: Option<u64>, // None: a new game
    source: String,
    name: String,
    executable: String,
    arguments: String,
    working_dir: String,
    cover: String, // full path
    user_set: Vec<String>,
}

#[derive(Clone, Copy, PartialEq)]
enum Pick {
    Program,
    Cover,
}

// A line of alvr_home_scan.exe.
enum ScanMessage {
    Progress(String, u32),                    // where it searches, games found so far
    Done(Result<(u32, u32, u32), String>),    // new, known, skipped (removed by the user)
}

// A search running: its source ("steam"), where it is, the games found so far.
struct Scan {
    source: &'static str,
    receiver: mpsc::Receiver<ScanMessage>,
    place: String,
    found: u32,
}

const SCAN_SOURCES: [&str; 3] = ["steam", "gog", "epic"];

pub struct HomeGamesTab {
    dir: PathBuf,
    games: Vec<Value>,
    removed: usize,
    stamp: Option<SystemTime>,
    last_poll: Option<Instant>,
    form: Option<Form>,
    original: Form,
    dialog: Option<(Pick, mpsc::Receiver<Option<PathBuf>>)>,
    confirm_remove: Option<(u64, Instant)>,
    status: (String, bool), // text, is an error
    // The cover shown in the form: its file, and its picture (None: could not be read).
    cover_preview: Option<(String, Option<egui::TextureHandle>)>,
    scan: Option<Scan>,
}

fn text(game: &Value, key: &str) -> String {
    game.get(key).and_then(Value::as_str).unwrap_or_default().to_string()
}

fn source_name(source: &str) -> &str {
    match source {
        "steam" => "Steam",
        "gog" => "GOG",
        "epic" => "Epic",
        "manual" => "Added by hand",
        other => other,
    }
}

fn file_name(path: &str) -> String {
    Path::new(path).file_name().map(|f| f.to_string_lossy().to_string()).unwrap_or_default()
}

// A name from the program: its file name without the usual build suffixes.
fn name_from_program(path: &Path) -> String {
    let stem = path.file_stem().map(|s| s.to_string_lossy().to_string()).unwrap_or_default();
    let mut name = stem.as_str();
    for suffix in ["-Win64-Shipping", "-Shipping", "_x64", "x64", "-Win64"] {
        if let Some(cut) = name.strip_suffix(suffix) {
            name = cut;
        }
    }
    name.to_string()
}

impl HomeGamesTab {
    pub fn new(session_path: &Path) -> Self {
        let mut tab = Self {
            dir: session_path.parent().unwrap_or(Path::new(".")).join("home"),
            games: vec![],
            removed: 0,
            stamp: None,
            last_poll: None,
            form: None,
            original: Form::default(),
            dialog: None,
            confirm_remove: None,
            status: (String::new(), false),
            cover_preview: None,
            scan: None,
        };
        tab.reload();
        tab
    }

    fn file(&self) -> PathBuf {
        self.dir.join("home.json")
    }

    fn read_file(&self) -> Value {
        fs::read_to_string(self.file())
            .ok()
            .and_then(|t| serde_json::from_str::<Value>(&t).ok())
            .filter(Value::is_object)
            .unwrap_or_else(|| json!({ "version": 2, "games": [], "removed": [] }))
    }

    fn reload(&mut self) {
        self.stamp = fs::metadata(self.file()).and_then(|m| m.modified()).ok();
        let root = self.read_file();
        self.games = root["games"].as_array().cloned().unwrap_or_default();
        self.games.sort_by_key(|g| text(g, "name").to_lowercase());
        self.removed = root["removed"].as_array().map_or(0, Vec::len);
    }

    fn poll(&mut self) {
        if self.last_poll.is_some_and(|t| t.elapsed() < POLL_INTERVAL) {
            return;
        }
        self.last_poll = Some(Instant::now());
        let stamp = fs::metadata(self.file()).and_then(|m| m.modified()).ok();
        if stamp != self.stamp {
            self.reload();
        }
    }

    // The file read again right before the change (Home may have written it meanwhile), changed,
    // and written in one step (Home never reads half a file).
    fn change(&mut self, edit: impl FnOnce(&mut Value, &Path) -> Result<String, String>) {
        let mut root = self.read_file();
        if !root["games"].is_array() {
            root["games"] = json!([]);
        }
        if !root["removed"].is_array() {
            root["removed"] = json!([]);
        }
        let result = edit(&mut root, &self.dir).and_then(|done| {
            fs::create_dir_all(&self.dir).map_err(|e| e.to_string())?;
            let temp = self.dir.join("home.json.dashboard");
            fs::write(&temp, serde_json::to_string_pretty(&root).map_err(|e| e.to_string())?)
                .map_err(|e| e.to_string())?;
            fs::rename(&temp, self.file()).map_err(|e| e.to_string())?;
            Ok(done)
        });
        self.status = match result {
            Ok(done) => (done, false),
            Err(e) => (e, true),
        };
        self.reload();
    }

    fn open_form(&mut self, game: Option<&Value>) {
        let form = match game {
            Some(g) => Form {
                id: g["id"].as_u64(),
                source: text(g, "source"),
                name: text(g, "name"),
                executable: text(g, "executable"),
                arguments: text(g, "arguments"),
                working_dir: text(g, "working_dir"),
                cover: match text(g, "cover") {
                    c if c.is_empty() => c,
                    c => self.dir.join(c).to_string_lossy().replace('/', "\\"),
                },
                user_set: g["user_set"]
                    .as_array()
                    .map(|a| a.iter().filter_map(|v| v.as_str().map(str::to_string)).collect())
                    .unwrap_or_default(),
            },
            None => Form { source: "manual".into(), ..Default::default() },
        };
        self.original = form.clone();
        self.form = Some(form);
        self.status = (String::new(), false);
    }

    fn save_form(&mut self) {
        let Some(form) = self.form.clone() else { return };
        let original = self.original.clone();
        if form.executable.trim().is_empty() || form.name.trim().is_empty() {
            self.status = ("A game needs a name and a program.".into(), true);
            return;
        }
        if !Path::new(form.executable.trim()).is_file() {
            self.status = (format!("{} does not exist.", form.executable.trim()), true);
            return;
        }
        if !form.cover.is_empty() && !Path::new(&form.cover).is_file() {
            self.status = (format!("{} does not exist.", form.cover), true);
            return;
        }
        self.change(|root, dir| {
            let games = root["games"].as_array_mut().unwrap();
            let executable = form.executable.trim().to_string();
            let program_dir = Path::new(&executable).parent().map(|p| p.to_string_lossy().to_string()).unwrap_or_default();
            let (index, new) = match form.id {
                Some(id) => (games.iter().position(|g| g["id"].as_u64() == Some(id)).ok_or("The game is no longer in the list.")?, false),
                None => {
                    let id = games.iter().filter_map(|g| g["id"].as_u64()).filter(|&i| i >= FIRST_OWN_ID).max().map_or(FIRST_OWN_ID, |i| i + 1);
                    games.push(json!({
                        "id": id,
                        "source": "manual",
                        "source_id": id.to_string(),
                        "install_dir": program_dir,
                        "last_played": 0,
                    }));
                    (games.len() - 1, true)
                }
            };
            let game = &mut games[index];
            let manual = text(game, "source") == "manual";
            let mut user_set: Vec<String> = form.user_set.clone();
            let mut set = |game: &mut Value, key: &str, value: String, before: &str| {
                if new || value != before {
                    game[key] = Value::String(value);
                    if !manual && !user_set.iter().any(|f| f == key) {
                        user_set.push(key.to_string());
                    }
                }
            };
            set(game, "name", form.name.trim().to_string(), &original.name);
            set(game, "executable", executable.clone(), &original.executable);
            set(game, "arguments", form.arguments.trim().to_string(), &original.arguments);
            let working = if form.working_dir.trim().is_empty() { program_dir.clone() } else { form.working_dir.trim().to_string() };
            set(game, "working_dir", working, &original.working_dir);
            if new || executable != original.executable {
                game["needs_scan"] = json!(true);
                // The game's program Home learned at a start was that of the old one.
                if let Some(map) = game.as_object_mut() {
                    map.remove("game_program");
                }
                if manual {
                    game["install_dir"] = json!(program_dir);
                }
            }
            if new || form.cover != original.cover {
                // Our own copy in home/covers (the original may move or go).
                let relative = if form.cover.is_empty() {
                    String::new()
                } else {
                    let ext = Path::new(&form.cover).extension().map(|e| e.to_string_lossy().to_lowercase()).unwrap_or("jpg".into());
                    let id: String = text(game, "source_id").chars().map(|c| if c.is_ascii_alphanumeric() { c } else { '_' }).collect();
                    let name = format!("user_{}_{id}.{ext}", text(game, "source"));
                    fs::create_dir_all(dir.join("covers")).map_err(|e| e.to_string())?;
                    fs::copy(&form.cover, dir.join("covers").join(&name)).map_err(|e| format!("The cover could not be copied: {e}"))?;
                    format!("covers/{name}")
                };
                game["cover"] = json!(relative);
                if !manual && !user_set.iter().any(|f| f == "cover") {
                    user_set.push("cover".into());
                }
            }
            if !user_set.is_empty() {
                game["user_set"] = json!(user_set);
            }
            Ok(if new { format!("{} added.", form.name.trim()) } else { format!("{} saved.", form.name.trim()) })
        });
        if !self.status.1 {
            self.form = None;
        }
    }

    // A searched game back to what its source says (at the next search of Home).
    fn reset_user_set(&mut self, id: u64) {
        self.change(|root, _| {
            let game = root["games"].as_array_mut().unwrap().iter_mut().find(|g| g["id"].as_u64() == Some(id)).ok_or("The game is no longer in the list.")?;
            if let Some(map) = game.as_object_mut() {
                map.remove("user_set");
            }
            Ok(format!("{}: Home's next search fills in the values of {} again.", text(game, "name"), source_name(&text(game, "source"))))
        });
        self.form = None;
    }

    fn remove(&mut self, id: u64) {
        self.change(|root, dir| {
            let games = root["games"].as_array_mut().unwrap();
            let index = games.iter().position(|g| g["id"].as_u64() == Some(id)).ok_or("The game is no longer in the list.")?;
            let game = games.remove(index);
            let cover = text(&game, "cover");
            if cover.starts_with("covers/") {
                fs::remove_file(dir.join(&cover)).ok();
            }
            if text(&game, "source") != "manual" {
                // Searches do not bring it back.
                let key = format!("{}:{}", text(&game, "source"), text(&game, "source_id"));
                root["removed"].as_array_mut().unwrap().push(json!(key));
            }
            Ok(format!("{} removed.", text(&game, "name")))
        });
    }

    // One of Home's searches (alvr_home_scan.exe, without a window), its lines read on a thread.
    fn start_scan(&mut self, source: &'static str, ctx: &egui::Context) {
        let exe = crate::get_filesystem_layout().openvr_driver_lib_dir().join(alvr_filesystem::exec_fname("alvr_home_scan"));
        let mut command = Command::new(&exe);
        command.arg(&self.dir).arg(source).stdin(Stdio::null()).stdout(Stdio::piped()).stderr(Stdio::null());
        #[cfg(windows)]
        {
            use std::os::windows::process::CommandExt;
            const CREATE_NO_WINDOW: u32 = 0x0800_0000;
            command.creation_flags(CREATE_NO_WINDOW);
        }
        let mut child = match command.spawn() {
            Ok(child) => child,
            Err(e) => {
                self.status = (format!("The search cannot start ({}): {e}", exe.display()), true);
                return;
            }
        };
        let (sender, receiver) = mpsc::channel();
        let ctx = ctx.clone();
        let stdout = child.stdout.take();
        std::thread::spawn(move || {
            let mut done = false;
            for line in stdout.into_iter().flat_map(|out| BufReader::new(out).lines().map_while(Result::ok)) {
                let parts: Vec<&str> = line.trim_end().split('\t').collect();
                let number = |i: usize| parts.get(i).and_then(|p| p.parse::<u32>().ok()).unwrap_or_default();
                let message = match parts.first().copied() {
                    Some("progress") => ScanMessage::Progress(parts.get(1).unwrap_or(&"").to_string(), number(2)),
                    Some("result") => ScanMessage::Done(Ok((number(1), number(2), number(3)))),
                    Some("failed") => ScanMessage::Done(Err(parts[1..].join(" "))),
                    _ => continue,
                };
                done |= matches!(message, ScanMessage::Done(_));
                sender.send(message).ok();
                ctx.request_repaint();
            }
            let exit = child.wait();
            if !done {
                let why = match exit {
                    Ok(status) => format!("it stopped ({status})"),
                    Err(e) => e.to_string(),
                };
                sender.send(ScanMessage::Done(Err(why))).ok();
            }
            ctx.request_repaint();
        });
        self.status = (String::new(), false);
        self.scan = Some(Scan { source, receiver, place: String::new(), found: 0 });
    }

    fn take_scan_messages(&mut self) {
        let Some(scan) = self.scan.as_mut() else { return };
        let mut done = None;
        for message in scan.receiver.try_iter() {
            match message {
                ScanMessage::Progress(place, found) => {
                    scan.place = place;
                    scan.found = found;
                }
                ScanMessage::Done(result) => done = Some(result),
            }
        }
        let Some(result) = done else { return };
        let name = source_name(scan.source).to_string();
        self.scan = None;
        self.status = match result {
            Ok((0, 0, 0)) => (format!("{name}: no VR games found."), false),
            Ok((added, known, skipped)) => {
                let mut text = format!("{name}: {added} new · {known} already in the list");
                if skipped > 0 {
                    text += &format!(" · {skipped} removed by you, not added again");
                }
                (text, false)
            }
            Err(e) => (format!("{name}: the search failed: {e}"), true),
        };
        self.reload();
    }

    fn browse(&mut self, pick: Pick, ctx: &egui::Context) {
        let (sender, receiver) = mpsc::channel();
        let ctx = ctx.clone();
        std::thread::spawn(move || {
            let result = match pick {
                Pick::Program => file_dialog::open("Choose the game's program", "Programs", "*.exe"),
                Pick::Cover => file_dialog::open("Choose a cover picture", "Pictures", "*.jpg;*.jpeg;*.png;*.bmp"),
            };
            sender.send(result).ok();
            ctx.request_repaint();
        });
        self.dialog = Some((pick, receiver));
    }

    fn take_dialog_result(&mut self) {
        let Some((pick, receiver)) = &self.dialog else { return };
        let Ok(result) = receiver.try_recv() else { return };
        let pick = *pick;
        self.dialog = None;
        let (Some(path), Some(form)) = (result, self.form.as_mut()) else { return };
        let path_text = path.to_string_lossy().to_string();
        match pick {
            Pick::Program => {
                if form.name.trim().is_empty() {
                    form.name = name_from_program(&path);
                }
                form.executable = path_text;
            }
            Pick::Cover => form.cover = path_text,
        }
    }

    // Returns the program path and name of a game whose "Profile" was clicked.
    pub fn ui(&mut self, ui: &mut Ui) -> Option<(String, String)> {
        self.poll();
        self.take_dialog_result();
        self.take_scan_messages();
        let waiting = self.dialog.is_some();
        // No changes of ours while a search writes the file.
        let scanning = self.scan.is_some();
        let idle = self.form.is_none() && !scanning;

        ui.label(
            "The games ALVR Home shows. Steam games come in by themselves; search Steam, GOG and Epic here or in Home's settings (gear). \
             Add other games by hand. What you change here stays: the searches leave it as it is.",
        );
        ui.horizontal(|ui| {
            if ui.add_enabled(idle, egui::Button::new("➕  Add game…")).clicked() {
                self.open_form(None);
            }
            ui.label(RichText::new(self.file().to_string_lossy()).weak().size(12.0));
        });
        ui.horizontal(|ui| {
            ui.label("Search for games in");
            let mut start = None;
            for source in SCAN_SOURCES {
                if ui
                    .add_enabled(idle, egui::Button::new(source_name(source)))
                    .on_hover_text(format!(
                        "Adds the VR games installed with {} (games you removed stay out, your changes stay)",
                        source_name(source)
                    ))
                    .clicked()
                {
                    start = Some(source);
                }
            }
            if let Some(scan) = &self.scan {
                ui.add_space(8.0);
                ui.spinner();
                let place = if scan.place.is_empty() { "starting …".to_string() } else { scan.place.clone() };
                ui.label(RichText::new(format!("{} · {place} · {} found", source_name(scan.source), scan.found)).color(INFO_LIGHT));
            }
            if let Some(source) = start {
                self.start_scan(source, ui.ctx());
            }
        });

        if let Some(form) = self.form.as_mut() {
            ui.add_space(8.0);
            let mut browse = None;
            let mut save = false;
            let mut cancel = false;
            let mut reset = None;
            egui::Frame::group(ui.style()).show(ui, |ui| {
                let title = if form.id.is_none() { "New game".to_string() } else { format!("Edit: {}", self.original.name) };
                ui.label(RichText::new(title).size(17.0));
                Grid::new("home_game_form").num_columns(2).spacing([16.0, 8.0]).show(ui, |ui| {
                    ui.label("Program");
                    ui.horizontal(|ui| {
                        ui.add(TextEdit::singleline(&mut form.executable).desired_width(520.0));
                        if ui.add_enabled(!waiting, egui::Button::new("Browse…")).clicked() {
                            browse = Some(Pick::Program);
                        }
                    });
                    ui.end_row();
                    ui.label("Name");
                    ui.add(TextEdit::singleline(&mut form.name).desired_width(520.0));
                    ui.end_row();
                    ui.label("Arguments");
                    ui.add(TextEdit::singleline(&mut form.arguments).desired_width(520.0).hint_text("for example -vr"));
                    ui.end_row();
                    ui.label("Working folder");
                    ui.add(TextEdit::singleline(&mut form.working_dir).desired_width(520.0).hint_text("empty: the program's folder"));
                    ui.end_row();
                    ui.label("Cover");
                    ui.horizontal(|ui| {
                        ui.add(TextEdit::singleline(&mut form.cover).desired_width(520.0).hint_text("a portrait picture (600 × 900 fits best)"));
                        if ui.add_enabled(!waiting, egui::Button::new("Browse…")).clicked() {
                            browse = Some(Pick::Cover);
                        }
                        if ui.add_enabled(!form.cover.is_empty(), egui::Button::new("Clear")).clicked() {
                            form.cover.clear();
                        }
                    });
                    ui.end_row();
                    // The picture itself.
                    if !form.cover.trim().is_empty() {
                        ui.label("");
                        match cover_shown(&mut self.cover_preview, ui.ctx(), form.cover.trim()) {
                            Some(texture) => {
                                let size = texture.size_vec2();
                                let height = 240.0_f32.min(size.y);
                                ui.image((texture.id(), egui::vec2(size.x * height / size.y, height)));
                            }
                            None => {
                                ui.label(RichText::new("No preview (only JPEG and PNG are shown, or the file cannot be read)").weak());
                            }
                        }
                        ui.end_row();
                    }
                });
                ui.add_space(6.0);
                ui.horizontal(|ui| {
                    save = ui.add_enabled(!waiting && !scanning, egui::Button::new(if form.id.is_none() { "Add" } else { "Save" })).clicked();
                    cancel = ui.button("Cancel").clicked();
                    if form.source != "manual" && !form.user_set.is_empty() {
                        ui.add_space(20.0);
                        if ui
                            .button(format!("Use {}'s values again", source_name(&form.source)))
                            .on_hover_text(format!("Set by you now: {}", form.user_set.join(", ")))
                            .clicked()
                        {
                            reset = form.id;
                        }
                    }
                    if waiting {
                        ui.label(RichText::new("A file dialog is open …").color(INFO_LIGHT));
                    }
                });
            });
            if let Some(pick) = browse {
                self.browse(pick, ui.ctx());
            }
            if save {
                self.save_form();
            } else if cancel {
                self.form = None;
                self.status = (String::new(), false);
            } else if let Some(id) = reset {
                self.reset_user_set(id);
            }
        }
        if waiting {
            ui.ctx().request_repaint_after(Duration::from_millis(200));
        }

        if !self.status.0.is_empty() {
            ui.add_space(4.0);
            ui.label(RichText::new(&self.status.0).color(if self.status.1 { KO_RED } else { OK_GREEN }));
        }
        ui.add_space(8.0);
        ui.separator();
        let removed = if self.removed > 0 { format!(" · {} removed (Home's settings bring them back)", self.removed) } else { String::new() };
        ui.label(RichText::new(format!("{} games{removed}", self.games.len())).weak());

        let mut edit = None;
        let mut remove = None;
        let mut profile = None;
        let armed = self.confirm_remove.filter(|(_, t)| t.elapsed() < CONFIRM_TIME).map(|(id, _)| id);
        if self.confirm_remove.is_some() && armed.is_none() {
            self.confirm_remove = None;
        } else if armed.is_some() {
            ui.ctx().request_repaint_after(Duration::from_millis(250));
        }
        ScrollArea::vertical().auto_shrink([false, false]).show(ui, |ui| {
            Grid::new("home_games").striped(true).num_columns(4).spacing([18.0, 6.0]).show(ui, |ui| {
                ui.label(RichText::new("Name").strong());
                ui.label(RichText::new("From").strong());
                ui.label(RichText::new("Program").strong());
                ui.label("");
                ui.end_row();
                for game in &self.games {
                    let id = game["id"].as_u64().unwrap_or_default();
                    let user_set: Vec<&str> = game["user_set"].as_array().map(|a| a.iter().filter_map(Value::as_str).collect()).unwrap_or_default();
                    let name = ui.label(text(game, "name"));
                    if !user_set.is_empty() {
                        name.on_hover_text(format!("Set by you: {}", user_set.join(", ")));
                    }
                    let source = text(game, "source");
                    ui.label(if user_set.is_empty() { source_name(&source).to_string() } else { format!("{} ✎", source_name(&source)) });
                    let program = text(game, "executable");
                    // A launcher's game: the program that really runs (Home learns it at a start
                    // from Home); its game profile goes by that one.
                    let game_program = text(game, "game_program");
                    let profile_program = if game_program.is_empty() { program.clone() } else { game_program.clone() };
                    let present = Path::new(&program).is_file();
                    let mut hover = if present { program.clone() } else { format!("{program}\nnot found (not installed any more?)") };
                    if !game_program.is_empty() {
                        hover += &format!("\n\nRuns as {game_program}\n(its game profile goes by this program)");
                    }
                    ui.add(egui::Label::new(RichText::new(&program).size(12.0).color(if present { ui.visuals().weak_text_color() } else { KO_RED })).truncate())
                        .on_hover_text(hover);
                    ui.horizontal(|ui| {
                        if ui.add_enabled(idle, egui::Button::new("Edit")).clicked() {
                            edit = Some(game.clone());
                        }
                        let really = armed == Some(id);
                        let button = egui::Button::new(if really { "Really remove?" } else { "Remove" });
                        let button = if really { button.fill(KO_RED) } else { button };
                        if ui.add_enabled(idle, button).clicked() {
                            remove = Some((id, really));
                        }
                        if ui
                            .add_enabled(!program.is_empty(), egui::Button::new("Profile"))
                            .on_hover_text(if game_program.is_empty() {
                                "Settings -> Profiles with this game's profile (a new one when it has none yet)".to_string()
                            } else {
                                format!("Settings -> Profiles with this game's profile (a new one when it has none yet), for {}", file_name(&game_program))
                            })
                            .clicked()
                        {
                            profile = Some((profile_program.clone(), text(game, "name")));
                        }
                    });
                    ui.end_row();
                }
            });
        });
        if let Some(game) = edit {
            self.open_form(Some(&game));
        }
        match remove {
            Some((id, true)) => {
                self.confirm_remove = None;
                self.remove(id);
            }
            Some((id, false)) => self.confirm_remove = Some((id, Instant::now())),
            None => {}
        }
        profile
    }
}

// The form's cover, loaded when its path changed (a free function: the form borrows the tab).
fn cover_shown(preview: &mut Option<(String, Option<egui::TextureHandle>)>, ctx: &egui::Context, path: &str) -> Option<egui::TextureHandle> {
    if preview.as_ref().map(|(p, _)| p.as_str()) != Some(path) {
        let texture = cover_image(Path::new(path)).map(|image| ctx.load_texture(format!("cover:{path}"), image, egui::TextureOptions::LINEAR));
        *preview = Some((path.to_string(), texture));
    }
    preview.as_ref().and_then(|(_, t)| t.clone())
}

// A cover picture (JPEG or PNG) as RGBA.
fn cover_image(path: &Path) -> Option<egui::ColorImage> {
    let file = std::io::BufReader::new(fs::File::open(path).ok()?);
    let ext = path.extension().map(|e| e.to_string_lossy().to_lowercase()).unwrap_or_default();
    if ext == "png" {
        let mut decoder = png::Decoder::new(file);
        decoder.set_transformations(png::Transformations::normalize_to_color8());
        let mut reader = decoder.read_info().ok()?;
        let mut buffer = vec![0; reader.output_buffer_size()];
        let info = reader.next_frame(&mut buffer).ok()?;
        let pixels = &buffer[..info.buffer_size()];
        let (w, h) = (info.width as usize, info.height as usize);
        let rgba: Vec<u8> = match info.color_type {
            png::ColorType::Rgba => pixels.to_vec(),
            png::ColorType::Rgb => pixels.chunks(3).flat_map(|c| [c[0], c[1], c[2], 255]).collect(),
            png::ColorType::GrayscaleAlpha => pixels.chunks(2).flat_map(|c| [c[0], c[0], c[0], c[1]]).collect(),
            png::ColorType::Grayscale => pixels.iter().flat_map(|&g| [g, g, g, 255]).collect(),
            _ => return None,
        };
        return Some(egui::ColorImage::from_rgba_unmultiplied([w, h], &rgba));
    }
    let mut decoder = jpeg_decoder::Decoder::new(file);
    let pixels = decoder.decode().ok()?;
    let info = decoder.info()?;
    let (w, h) = (info.width as usize, info.height as usize);
    let rgba: Vec<u8> = match info.pixel_format {
        jpeg_decoder::PixelFormat::RGB24 => pixels.chunks(3).flat_map(|c| [c[0], c[1], c[2], 255]).collect(),
        jpeg_decoder::PixelFormat::L8 => pixels.iter().flat_map(|&g| [g, g, g, 255]).collect(),
        _ => return None,
    };
    Some(egui::ColorImage::from_rgba_unmultiplied([w, h], &rgba))
}

// Windows' own file dialog (on a thread of its own: it blocks until closed).
mod file_dialog {
    use std::path::PathBuf;

    #[cfg(windows)]
    pub fn open(title: &str, filter_name: &str, filter: &str) -> Option<PathBuf> {
        use windows::{
            core::{HSTRING, PCWSTR},
            Win32::{
                System::Com::{CoCreateInstance, CoInitializeEx, CoTaskMemFree, CoUninitialize, CLSCTX_INPROC_SERVER, COINIT_APARTMENTTHREADED, COINIT_DISABLE_OLE1DDE},
                UI::Shell::{Common::COMDLG_FILTERSPEC, FileOpenDialog, IFileOpenDialog, SIGDN_FILESYSPATH},
            },
        };
        unsafe {
            let initialized = CoInitializeEx(None, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE).is_ok();
            let result = (|| {
                let dialog: IFileOpenDialog = CoCreateInstance(&FileOpenDialog, None, CLSCTX_INPROC_SERVER).ok()?;
                let name = HSTRING::from(filter_name);
                let spec = HSTRING::from(filter);
                let all = HSTRING::from("All files");
                let any = HSTRING::from("*.*");
                let specs = [
                    COMDLG_FILTERSPEC { pszName: PCWSTR(name.as_ptr()), pszSpec: PCWSTR(spec.as_ptr()) },
                    COMDLG_FILTERSPEC { pszName: PCWSTR(all.as_ptr()), pszSpec: PCWSTR(any.as_ptr()) },
                ];
                dialog.SetFileTypes(&specs).ok()?;
                dialog.SetTitle(&HSTRING::from(title)).ok()?;
                dialog.Show(None).ok()?; // an error when cancelled
                let item = dialog.GetResult().ok()?;
                let path = item.GetDisplayName(SIGDN_FILESYSPATH).ok()?;
                let text = path.to_string().ok();
                CoTaskMemFree(Some(path.0 as _));
                text.map(PathBuf::from)
            })();
            if initialized {
                CoUninitialize();
            }
            result
        }
    }

    #[cfg(not(windows))]
    pub fn open(_title: &str, _filter_name: &str, _filter: &str) -> Option<PathBuf> {
        None
    }
}
