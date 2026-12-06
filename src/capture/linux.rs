use super::*;
use anyhow::Context;
use ashpd::desktop::{
    PersistMode,
    screencast::{CursorMode, Screencast, SourceType},
};
use gst::prelude::*;
use gstreamer as gst;
use std::os::fd::AsRawFd;
use x11rb::{
    connection::Connection,
    protocol::{
        randr,
        xproto::{ConnectionExt, ImageFormat, ImageOrder},
    },
    rust_connection::RustConnection,
};

fn enumerate(connection: &RustConnection, screen: usize) -> Result<Vec<Monitor>> {
    let root = &connection.setup().roots[screen];
    let actual = randr::get_monitors(connection, root.root, true)
        .ok()
        .and_then(|cookie| cookie.reply().ok())
        .map(|reply| reply.monitors)
        .unwrap_or_default();
    let mut monitors = Vec::new();
    for native in actual {
        let name = connection.get_atom_name(native.name)?.reply()?.name;
        monitors.push(Monitor {
            id: native.name,
            name: String::from_utf8_lossy(&name).into(),
            primary: native.primary,
            x: native.x.into(),
            y: native.y.into(),
            width: native.width.into(),
            height: native.height.into(),
            virtual_display: false,
        });
    }
    if monitors.is_empty() {
        monitors.push(Monitor {
            id: root.root,
            name: "X11 desktop".into(),
            primary: true,
            x: 0,
            y: 0,
            width: root.width_in_pixels.into(),
            height: root.height_in_pixels.into(),
            virtual_display: false,
        });
    } else if !monitors.iter().any(|monitor| monitor.primary) {
        monitors[0].primary = true;
    }
    Ok(monitors)
}

pub(super) fn monitors() -> Result<Vec<Monitor>> {
    let (connection, screen) = x11rb::connect(None).context("Cannot open the X11 display.")?;
    enumerate(&connection, screen)
}

pub(super) fn x11_capture(options: &Options, state: &ServerState, stop: &AtomicBool) -> Result<()> {
    let (connection, screen) = x11rb::connect(None).context("Cannot open the X11 display.")?;
    let available = enumerate(&connection, screen)?;
    let display = selected(&available, options)?;
    set_geometry(state, display);
    let setup = connection.setup();
    let root = &setup.roots[screen];
    let formats = &setup.pixmap_formats;
    let little = setup.image_byte_order == ImageOrder::LSB_FIRST;
    let mut next_check = Instant::now() + Duration::from_secs(1);
    while running(stop) {
        let started = Instant::now();
        if started >= next_check {
            ensure!(
                enumerate(&connection, screen)?.contains(display),
                "Display layout changed. Restart the stream."
            );
            next_check = started + Duration::from_secs(1);
        }
        let result = connection
            .get_image(
                ImageFormat::Z_PIXMAP,
                root.root,
                display.x.try_into()?,
                display.y.try_into()?,
                display.width.try_into()?,
                display.height.try_into()?,
                u32::MAX,
            )?
            .reply()?;
        let format = formats
            .iter()
            .find(|f| f.depth == result.depth)
            .context("Unknown X11 pixel depth.")?;
        let visual = root
            .allowed_depths
            .iter()
            .flat_map(|depth| &depth.visuals)
            .find(|visual| visual.visual_id == result.visual)
            .context("Unknown X11 pixel format.")?;
        let width = display.width as usize;
        let height = display.height as usize;
        let bytes = usize::from(format.bits_per_pixel).div_ceil(8);
        let pad = usize::from(format.scanline_pad);
        ensure!(
            (2..=4).contains(&bytes) && pad >= 8,
            "Unsupported X11 pixel format."
        );
        let stride = (width * usize::from(format.bits_per_pixel)).div_ceil(pad) * (pad / 8);
        ensure!(
            stride >= width * bytes && result.data.len() >= stride * height,
            "Incomplete X11 image."
        );
        let mut pixels = Vec::with_capacity(width * height * 3);
        let masks = [visual.red_mask, visual.green_mask, visual.blue_mask];
        if little && bytes == 4 && masks == [0xff0000, 0xff00, 0xff] {
            for row in result.data.chunks_exact(stride).take(height) {
                for pixel in row[..width * 4].as_chunks::<4>().0 {
                    pixels.extend_from_slice(&[pixel[2], pixel[1], pixel[0]]);
                }
            }
        } else {
            for row in result.data.chunks_exact(stride).take(height) {
                for pixel in row[..width * bytes].chunks_exact(bytes) {
                    let mut raw = [0; 4];
                    let value = if little {
                        raw[..bytes].copy_from_slice(pixel);
                        u32::from_le_bytes(raw)
                    } else {
                        raw[4 - bytes..].copy_from_slice(pixel);
                        u32::from_be_bytes(raw)
                    };
                    for mask in masks {
                        let shift = mask.trailing_zeros();
                        let channel = if mask == 0 {
                            0
                        } else {
                            (u64::from((value & mask) >> shift) * 255 / u64::from(mask >> shift))
                                as u8
                        };
                        pixels.push(channel);
                    }
                }
            }
        }
        publish(rgb(display.width, display.height, pixels)?, options, state)?;
        pace(started, options.fps);
    }
    Ok(())
}

struct Pipeline(gst::Pipeline);
impl Drop for Pipeline {
    fn drop(&mut self) {
        let _ = self.0.set_state(gst::State::Null);
    }
}

pub(super) fn wayland_capture(
    options: &Options,
    state: &ServerState,
    stop: &AtomicBool,
    runtime: &tokio::runtime::Handle,
) -> Result<()> {
    gst::init()?;
    ensure!(
        gst::ElementFactory::find("pipewiresrc").is_some(),
        "Install the GStreamer PipeWire plugin to share a Wayland display."
    );
    let session = runtime.block_on(async {
        let portal = Screencast::new().await?;
        let session = portal.create_session().await?;
        let start = async {
            portal.select_sources(&session, CursorMode::Hidden, SourceType::Monitor.into(),
                false, None, PersistMode::DoNot).await?.response()?;
            let response = portal.start(&session, None).await?.response()?;
            let node = response.streams().first().context("No monitor selected.")?.pipe_wire_node_id();
            let fd = portal.open_pipe_wire_remote(&session).await?;
            anyhow::Ok((node, fd))
        };
        let result = tokio::select! {
            result = start => result.map(Some),
            _ = async { while running(stop) { tokio::time::sleep(Duration::from_millis(100)).await; } } => Ok(None)
        };
        match result {
            Ok(Some((node, fd))) => Ok(Some((session, node, fd))),
            other => { let _ = session.close().await; other.map(|_| None) }
        }
    })?;
    let Some((session, node, fd)) = session else {
        return Ok(());
    };
    let result = (|| {
        let pipeline = Pipeline(gst::parse::launch(&format!(
            "pipewiresrc fd={} path={} ! videoconvert ! video/x-raw,format=RGB ! appsink name=frames drop=true max-buffers=1 sync=false",
            fd.as_raw_fd(), node))?.downcast::<gst::Pipeline>().map_err(|_| anyhow::anyhow!("Cannot create PipeWire pipeline."))?);
        let sink = pipeline
            .0
            .by_name("frames")
            .context("Missing PipeWire frame sink.")?
            .downcast::<gstreamer_app::AppSink>()
            .map_err(|_| anyhow::anyhow!("Invalid PipeWire frame sink."))?;
        let bus = pipeline.0.bus().context("Missing PipeWire bus.")?;
        pipeline.0.set_state(gst::State::Playing)?;
        while running(stop) {
            let started = Instant::now();
            if let Some(message) = bus.timed_pop_filtered(
                gst::ClockTime::ZERO,
                &[gst::MessageType::Error, gst::MessageType::Eos],
            ) {
                match message.view() {
                    gst::MessageView::Error(error) => bail!("PipeWire: {}", error.error()),
                    _ => bail!("The screen-sharing session ended."),
                }
            }
            if let Some(sample) = sink.try_pull_sample(gst::ClockTime::from_mseconds(250)) {
                let info = gstreamer_video::VideoInfo::from_caps(
                    sample.caps().context("No PipeWire pixel format.")?,
                )?;
                let buffer = sample.buffer_owned().context("No PipeWire frame.")?;
                let frame = gstreamer_video::VideoFrame::from_buffer_readable(buffer, &info)
                    .map_err(|_| anyhow::anyhow!("Cannot map PipeWire frame."))?;
                let stride: usize = info.stride()[0].try_into()?;
                let row = info.width() as usize * 3;
                let data = frame.plane_data(0)?;
                ensure!(
                    stride >= row && data.len() >= stride * (info.height() as usize - 1) + row,
                    "Invalid PipeWire frame size."
                );
                let mut pixels = Vec::with_capacity(row * info.height() as usize);
                for y in 0..info.height() as usize {
                    pixels.extend_from_slice(&data[y * stride..y * stride + row]);
                }
                publish(rgb(info.width(), info.height(), pixels)?, options, state)?;
                pace(started, options.fps);
            }
        }
        Ok(())
    })();
    let _ = runtime.block_on(session.close());
    result
}
