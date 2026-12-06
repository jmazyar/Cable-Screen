use std::{
    sync::atomic::{AtomicBool, Ordering},
    time::{Duration, Instant},
};

use anyhow::{Result, bail, ensure};
use image::{DynamicImage, codecs::jpeg::JpegEncoder, imageops::FilterType};

use crate::streaming::{Geometry, Mode, Options, ServerState};

#[cfg(target_os = "linux")]
mod linux;
#[cfg(any(windows, target_os = "macos"))]
mod native;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Monitor {
    pub id: u32,
    pub name: String,
    pub primary: bool,
    pub x: i32,
    pub y: i32,
    pub width: u32,
    pub height: u32,
    pub virtual_display: bool,
}

impl std::fmt::Display for Monitor {
    fn fmt(&self, out: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(out, "{} · {} × {}", self.name, self.width, self.height)
    }
}

pub fn wayland() -> bool {
    cfg!(target_os = "linux")
        && std::env::var("GDK_BACKEND").as_deref() != Ok("x11")
        && (std::env::var_os("WAYLAND_DISPLAY").is_some()
            || std::env::var("XDG_SESSION_TYPE").as_deref() == Ok("wayland"))
}

pub fn monitors() -> Result<Vec<Monitor>> {
    #[cfg(target_os = "linux")]
    return if wayland() {
        Ok(vec![])
    } else {
        linux::monitors()
    };
    #[cfg(any(windows, target_os = "macos"))]
    return Ok(native::monitors()?
        .into_iter()
        .map(|(monitor, _)| monitor)
        .collect());
}

fn selected<'a>(monitors: &'a [Monitor], options: &Options) -> Result<&'a Monitor> {
    let mut candidates = monitors.iter().filter(|monitor| match options.mode {
        Mode::Virtual => monitor.virtual_display && !monitor.primary,
        Mode::Extended => !monitor.primary && options.monitor.is_none_or(|id| id == monitor.id),
        Mode::Mirror => monitor.primary && options.monitor.is_none_or(|id| id == monitor.id),
    });
    let Some(display) = candidates.next() else {
        bail!("The requested display is unavailable.");
    };
    ensure!(
        candidates.next().is_none(),
        "Choose which secondary display to stream."
    );
    Ok(display)
}

fn publish(image: DynamicImage, options: &Options, state: &ServerState) -> Result<()> {
    let image = if image.width() > options.width || image.height() > options.height {
        image.resize(options.width, options.height, FilterType::Triangle)
    } else {
        image
    };
    let mut jpeg = Vec::new();
    JpegEncoder::new_with_quality(&mut jpeg, options.quality).encode_image(&image)?;
    state.video.publish(jpeg, "");
    Ok(())
}

pub fn run(
    options: &Options,
    state: &ServerState,
    stop: &AtomicBool,
    runtime: &tokio::runtime::Handle,
) -> Result<()> {
    #[cfg(target_os = "linux")]
    if wayland() {
        ensure!(
            options.monitor.is_none() && options.mode == Mode::Mirror,
            "Choose the display in the Wayland screen-sharing picker."
        );
        return linux::wayland_capture(options, state, stop, runtime);
    }
    let _ = runtime;
    #[cfg(target_os = "linux")]
    return linux::x11_capture(options, state, stop);
    #[cfg(any(windows, target_os = "macos"))]
    return native::capture(options, state, stop);
}

fn set_geometry(state: &ServerState, monitor: &Monitor) {
    *state.geometry.lock().unwrap() = Some(Geometry {
        x: monitor.x,
        y: monitor.y,
        width: monitor.width,
        height: monitor.height,
    });
}

fn running(stop: &AtomicBool) -> bool {
    !stop.load(Ordering::Acquire)
}

#[cfg(any(windows, target_os = "linux"))]
fn pace(started: Instant, fps: u32) {
    std::thread::sleep(
        Duration::from_secs_f64(1.0 / f64::from(fps)).saturating_sub(started.elapsed()),
    );
}

#[cfg(target_os = "linux")]
fn rgb(width: u32, height: u32, data: Vec<u8>) -> Result<DynamicImage> {
    Ok(DynamicImage::ImageRgb8(
        image::RgbImage::from_raw(width, height, data)
            .ok_or_else(|| anyhow::anyhow!("Capture returned an invalid image buffer."))?,
    ))
}
