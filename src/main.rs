#![cfg_attr(all(windows, not(debug_assertions)), windows_subsystem = "windows")]

mod desktop;
mod tray;
mod viewer;

fn main() -> anyhow::Result<()> {
    if std::env::args_os().len() > 1 {
        std::process::exit(i32::from(
            cablescreen::cli::main() != std::process::ExitCode::SUCCESS,
        ));
    }
    desktop::run()
}
