#[cfg(target_os = "linux")]
mod linux_steamvr;
#[cfg(windows)]
mod windows_steamvr;

use crate::data_sources;
use alvr_adb::commands as adb;
use alvr_common::{
    anyhow::{Context, Result},
    debug,
    glam::bool,
    once_cell::sync::Lazy,
    parking_lot::Mutex,
    warn,
};
use alvr_filesystem as afs;
use serde_json::{self, json};
use std::{
    ffi::OsStr,
    fs,
    marker::PhantomData,
    thread,
    time::{Duration, Instant},
};
use sysinfo::{ProcessesToUpdate, System};

const SHUTDOWN_TIMEOUT: Duration = Duration::from_secs(10);
const DRIVER_KEY: &str = "driver_alvr_server";
const BLOCKED_KEY: &str = "blocked_by_safe_mode";

pub fn is_steamvr_running() -> bool {
    System::new_all()
        .processes_by_name(OsStr::new(&afs::exec_fname("vrserver")))
        .count()
        != 0
}

// For the side panel, every frame: whether SteamVR and the ALVR-Host run, looked up at most once a
// second (a process list takes a few milliseconds).
pub struct RuntimeStates {
    pub steamvr: bool,
    pub alvr_host: bool,
}

pub fn runtime_states() -> RuntimeStates {
    static CACHE: Lazy<Mutex<Option<(Instant, bool, bool)>>> = Lazy::new(|| Mutex::new(None));
    let mut cache = CACHE.lock();
    if cache.is_none_or(|(at, _, _)| at.elapsed() > Duration::from_secs(1)) {
        let mut system = System::new();
        system.refresh_processes(ProcessesToUpdate::All, true);
        let steamvr = system.processes_by_name(OsStr::new(&afs::exec_fname("vrserver"))).count() != 0;
        let alvr_host = system.processes_by_name(OsStr::new(&afs::exec_fname("alvr_host"))).count() != 0;
        *cache = Some((Instant::now(), steamvr, alvr_host));
    }
    let (_, steamvr, alvr_host) = cache.unwrap();
    RuntimeStates { steamvr, alvr_host }
}

pub fn maybe_kill_steamvr() {
    let mut system = System::new_all();

    #[allow(unused_variables)]
    for process in system.processes_by_name(OsStr::new(&afs::exec_fname("vrmonitor"))) {
        debug!("Killing vrmonitor");

        #[cfg(target_os = "linux")]
        linux_steamvr::terminate_process(process);
        #[cfg(windows)]
        windows_steamvr::kill_process(process.pid().as_u32());

        thread::sleep(Duration::from_secs(1));
    }

    system.refresh_processes(ProcessesToUpdate::All, true);

    #[allow(unused_variables)]
    for process in system.processes_by_name(OsStr::new(&afs::exec_fname("vrserver"))) {
        debug!("Killing vrserver");

        #[cfg(target_os = "linux")]
        linux_steamvr::terminate_process(process);
        #[cfg(windows)]
        windows_steamvr::kill_process(process.pid().as_u32());

        thread::sleep(Duration::from_secs(1));
    }
}

fn unblock_alvr_driver() -> Result<()> {
    if !cfg!(target_os = "linux") {
        return Ok(());
    }

    let path = alvr_server_io::steamvr_settings_file_path()?;
    let text = fs::read_to_string(&path).with_context(|| format!("Failed to read {path:?}"))?;
    let new_text = unblock_alvr_driver_within_vrsettings(text.as_str())
        .with_context(|| "Failed to rewrite .vrsettings.")?;
    fs::write(&path, new_text)
        .with_context(|| "Failed to write .vrsettings back after changing it.")?;
    Ok(())
}

// Reads and writes back steamvr.vrsettings in order to
// ensure the ALVR driver is not blocked (safe mode).
fn unblock_alvr_driver_within_vrsettings(text: &str) -> Result<String> {
    let mut settings = serde_json::from_str::<serde_json::Value>(text)?;
    let values = settings
        .as_object_mut()
        .with_context(|| "Failed to parse .vrsettings.")?;
    let blocked = values
        .get(DRIVER_KEY)
        .and_then(|driver| driver.get(BLOCKED_KEY))
        .and_then(|blocked| blocked.as_bool())
        .unwrap_or(false);

    if blocked {
        debug!("Unblocking ALVR driver in SteamVR.");
        if !values.contains_key(DRIVER_KEY) {
            values.insert(DRIVER_KEY.into(), json!({}));
        }
        let driver = settings[DRIVER_KEY]
            .as_object_mut()
            .with_context(|| "Did not find ALVR key in settings.")?;
        driver.insert(BLOCKED_KEY.into(), json!(false)); // overwrites if present
    } else {
        debug!("ALVR is not blocked in SteamVR.");
    }

    Ok(serde_json::to_string_pretty(&settings)?)
}

pub struct Launcher {
    _phantom: PhantomData<()>,
}

impl Launcher {
    // What SteamVR and the ALVR-Host both need: no ADB server left over, this ALVR's driver the only
    // one registered (the driver finds its files by its registration, also in the host).
    fn prepare_driver(&self) {
        // The ADB server might be left running because of a unclean termination of SteamVR
        // Note that this will also kill a system wide ADB server not started by ALVR
        let wired_enabled = data_sources::get_read_only_local_session()
            .session()
            .client_connections
            .contains_key(alvr_sockets::WIRED_CLIENT_HOSTNAME);
        if wired_enabled {
            if let Some(path) = adb::get_adb_path(&crate::get_filesystem_layout()) {
                adb::kill_server(&path).ok();
            }
        }

        let alvr_driver_dir = crate::get_filesystem_layout().openvr_driver_root_dir;

        // Make sure to unregister any other ALVR driver because it would cause a socket conflict
        let other_alvr_dirs = alvr_server_io::get_registered_drivers()
            .unwrap_or_default()
            .into_iter()
            .filter(|path| {
                path.to_string_lossy().to_lowercase().contains("alvr") && *path != alvr_driver_dir
            })
            .collect::<Vec<_>>();
        alvr_server_io::driver_registration(&other_alvr_dirs, false).ok();

        alvr_server_io::driver_registration(&[alvr_driver_dir], true).ok();
    }

    // ALVR-Host (bin/win64/alvr_host.exe): the driver without SteamVR, in a console window of its
    // own that shows its log. Not while SteamVR runs: both would load the driver (one port).
    pub fn launch_alvr_host(&self) {
        if is_steamvr_running() {
            warn!("SteamVR is running: close it before launching the ALVR-Host");
            return;
        }
        if runtime_states().alvr_host {
            return;
        }
        self.prepare_driver();
        let layout = crate::get_filesystem_layout();
        fs::remove_file(layout.openvr_driver_root_dir.join("alvr_host.stop")).ok();
        let exe = layout.openvr_driver_lib_dir().join(afs::exec_fname("alvr_host"));
        let mut command = std::process::Command::new(&exe);
        command.current_dir(layout.openvr_driver_lib_dir());
        #[cfg(windows)]
        {
            use std::os::windows::process::CommandExt;
            const CREATE_NEW_CONSOLE: u32 = 0x0000_0010;
            command.creation_flags(CREATE_NEW_CONSOLE);
        }
        if let Err(err) = command.spawn() {
            warn!("Cannot launch the ALVR-Host ({}): {err}", exe.display());
        }
    }

    // Asks the ALVR-Host to stop (it looks for the file twice a second and shuts the driver down).
    pub fn stop_alvr_host(&self) {
        let root = crate::get_filesystem_layout().openvr_driver_root_dir;
        if let Err(err) = fs::write(root.join("alvr_host.stop"), b"stop") {
            warn!("Cannot ask the ALVR-Host to stop: {err}");
        }
    }

    pub fn launch_steamvr(&self) {
        if runtime_states().alvr_host {
            warn!("The ALVR-Host is running: stop it before launching SteamVR");
            return;
        }
        self.prepare_driver();

        #[cfg(target_os = "linux")]
        linux_steamvr::linux_hardware_checks();

        if let Err(err) = unblock_alvr_driver() {
            warn!("Failed to unblock ALVR driver: {:?}", err);
        }

        #[cfg(target_os = "linux")]
        {
            let vrcompositor_wrap_result = linux_steamvr::maybe_wrap_vrcompositor_launcher();
            alvr_common::show_err(linux_steamvr::maybe_wrap_vrcompositor_launcher());
            if vrcompositor_wrap_result.is_err() {
                return;
            }
        }

        if !is_steamvr_running() {
            debug!("SteamVR is dead. Launching...");

            #[cfg(windows)]
            windows_steamvr::start_steamvr();

            #[cfg(target_os = "linux")]
            linux_steamvr::start_steamvr();
        }
    }

    pub fn ensure_steamvr_shutdown(&self) {
        debug!("Waiting for SteamVR to shutdown...");
        let start_time = Instant::now();
        while start_time.elapsed() < SHUTDOWN_TIMEOUT && is_steamvr_running() {
            thread::sleep(Duration::from_millis(500));
        }

        maybe_kill_steamvr();
    }

    pub fn restart_steamvr(&self) {
        self.ensure_steamvr_shutdown();
        self.launch_steamvr();
    }
}

// Singleton with exclusive access
pub static LAUNCHER: Lazy<Mutex<Launcher>> = Lazy::new(|| {
    Mutex::new(Launcher {
        _phantom: PhantomData,
    })
});
