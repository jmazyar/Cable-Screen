use super::*;
#[cfg(target_os = "macos")]
use anyhow::Context;

pub(super) fn monitors() -> Result<Vec<(Monitor, xcap::Monitor)>> {
    xcap::Monitor::all()?
        .into_iter()
        .map(|native| {
            let name = native.name()?;
            #[cfg(windows)]
            let virtual_display = crate::windows::is_virtual_monitor(&name);
            #[cfg(not(windows))]
            let virtual_display = false;
            let info = Monitor {
                id: native.id()?,
                name: native.friendly_name().unwrap_or(name),
                primary: native.is_primary()?,
                x: native.x()?,
                y: native.y()?,
                width: native.width()?,
                height: native.height()?,
                virtual_display,
            };
            Ok((info, native))
        })
        .collect()
}

pub(super) fn capture(options: &Options, state: &ServerState, stop: &AtomicBool) -> Result<()> {
    #[cfg(windows)]
    let virtual_device = if options.mode == Mode::Virtual {
        Some(crate::windows::VirtualDisplay::start()?)
    } else {
        None
    };
    let deadline =
        Instant::now() + Duration::from_secs(if options.mode == Mode::Virtual { 12 } else { 4 });
    #[cfg(windows)]
    if options.mode == Mode::Extended && !monitors()?.iter().any(|(monitor, _)| !monitor.primary) {
        crate::windows::extend_desktop();
    }
    #[cfg(windows)]
    let mut extend_at = Instant::now() + Duration::from_secs(1);
    let (monitor, native) = loop {
        if !running(stop) {
            return Ok(());
        }
        #[cfg(windows)]
        ensure!(
            !virtual_device
                .as_ref()
                .is_some_and(crate::windows::VirtualDisplay::finished),
            "The virtual display helper stopped. Check that the signed driver is installed for this Windows architecture."
        );
        let available = monitors()?;
        let list = available
            .iter()
            .map(|(info, _)| info.clone())
            .collect::<Vec<_>>();
        match selected(&list, options) {
            Ok(monitor) => {
                break available
                    .into_iter()
                    .find(|(info, _)| info.id == monitor.id)
                    .unwrap();
            }
            Err(_) if options.mode == Mode::Virtual && Instant::now() < deadline => {
                #[cfg(windows)]
                if Instant::now() >= extend_at {
                    crate::windows::extend_desktop();
                    extend_at = Instant::now() + Duration::from_secs(2);
                }
                std::thread::sleep(Duration::from_millis(200));
            }
            #[cfg(windows)]
            Err(_) if options.mode == Mode::Extended && Instant::now() < deadline => {
                std::thread::sleep(Duration::from_millis(150));
            }
            Err(_) if options.mode == Mode::Virtual => bail!(
                "The virtual display did not become active. Check that the signed driver is installed and Windows can extend the desktop."
            ),
            Err(error) => return Err(error),
        }
    };
    set_geometry(state, &monitor);
    #[cfg(windows)]
    let _audio = if options.audio {
        match crate::windows::audio(state.audio.clone()) {
            Ok(stream) => Some(stream),
            Err(error) => {
                state.audio.fail(error);
                None
            }
        }
    } else {
        None
    };

    // Windows GDI screenshots support IddCx virtual outputs where desktop
    // duplication can be unavailable. ScreenCaptureKit streams on macOS.
    #[cfg(windows)]
    {
        let mut next_check = Instant::now() + Duration::from_secs(1);
        while running(stop) {
            let started = Instant::now();
            if started >= next_check {
                ensure!(
                    monitors()?.iter().any(|(info, _)| info == &monitor),
                    "Display layout changed. Restart the stream."
                );
                next_check = started + Duration::from_secs(1);
            }
            publish(
                DynamicImage::ImageRgba8(native.capture_image()?),
                options,
                state,
            )?;
            pace(started, options.fps);
        }
        Ok(())
    }
    #[cfg(target_os = "macos")]
    {
        let (recorder, frames) = native
            .video_recorder_with_options(
                xcap::VideoRecorderOptions::default()
                    .fps(options.fps)
                    .captures_cursor(false),
            )
            .context(
                "Allow CableScreen under Privacy & Security → Screen & System Audio Recording.",
            )?;
        recorder.start()?;
        let result = (|| {
            let mut last_frame = Instant::now();
            while running(stop) {
                let frame = match frames.recv_timeout(Duration::from_millis(250)) {
                    Ok(frame) => frame,
                    Err(std::sync::mpsc::RecvTimeoutError::Timeout)
                        if last_frame.elapsed() < Duration::from_secs(10) =>
                    {
                        continue;
                    }
                    Err(error) => return Err(error.into()),
                };
                last_frame = Instant::now();
                let image = image::RgbaImage::from_raw(frame.width, frame.height, frame.raw)
                    .context("Invalid ScreenCaptureKit frame.")?;
                publish(DynamicImage::ImageRgba8(image), options, state)?;
            }
            Ok(())
        })();
        let _ = recorder.stop();
        result
    }
}
