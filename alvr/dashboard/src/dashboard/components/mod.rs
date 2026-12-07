mod about;
mod debug;
mod devices;
mod logs;
mod new_version_popup;
mod notifications;
mod settings;
mod settings_controls;
mod setup_wizard;
mod statistics;

#[cfg(not(target_arch = "wasm32"))]
mod game_profiles;
#[cfg(not(target_arch = "wasm32"))]
mod home_games;
#[cfg(not(target_arch = "wasm32"))]
mod installation;

pub use about::*;
pub use debug::*;
pub use devices::*;
pub use logs::*;
pub use new_version_popup::*;
pub use notifications::*;
pub use settings::*;
pub use settings_controls::*;
pub use setup_wizard::*;
pub use statistics::*;

#[cfg(not(target_arch = "wasm32"))]
pub use game_profiles::*;
#[cfg(not(target_arch = "wasm32"))]
pub use home_games::*;
#[cfg(not(target_arch = "wasm32"))]
pub use installation::*;
