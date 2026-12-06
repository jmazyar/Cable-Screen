use std::{cell::RefCell, net::Ipv4Addr, rc::Rc, sync::Arc, time::Duration};

use cablescreen::{
    capture, network,
    streaming::{Mode, Options, Session},
};
use slint::{ComponentHandle, Image, SharedPixelBuffer, SharedString, Timer, TimerMode, VecModel};

use crate::{tray, viewer};

slint::slint! {
    #[edition = "1.19"]
    import { Button, CheckBox, ComboBox, LineEdit, Palette } from "std-widgets.slint";

    component Field inherits HorizontalLayout {
        in property <string> label;
        spacing: 12px;
        Text { text: root.label; width: 165px; vertical-alignment: center; color: Palette.foreground; }
        @children
    }

    export component Desktop inherits Window {
        title: "CableScreen";
        in property <image> logo;
        icon: logo;
        preferred-width: 760px;
        preferred-height: viewer ? 650px : 480px;
        max-height: viewer ? 10000px : 480px;
        default-font-size: 17px;
        in-out property <bool> viewer;
        in property <bool> windows-host;
        in property <bool> can-configure-cable;
        in property <bool> busy;
        in property <bool> hosting;
        in property <bool> viewing;
        in property <string> host-status: "Ready to stream.";
        in property <string> viewer-status: "Enter the host’s viewer URL.";
        in property <string> url;
        in property <image> frame;
        in property <[string]> adapters;
        in property <[string]> monitors;
        in property <[string]> modes;
        in property <[string]> candidates;
        in-out property <int> adapter-index;
        in-out property <int> monitor-index;
        in-out property <int> mode-index;
        in-out property <int> resolution-index;
        in-out property <string> address;
        in-out property <string> viewer-address;
        in-out property <bool> audio;
        in-out property <bool> input;
        in property <bool> confirm-remove;
        callback refresh();
        callback configure-cable();
        callback adapter-changed();
        callback candidate-selected(string);
        callback start-host();
        callback stop-host();
        callback connect();
        callback disconnect();
        callback fullscreen();
        callback host-tab();
        callback minimize();
        callback copy-url();
        callback driver(int);

        VerticalLayout {
            padding: 18px;
            spacing: 10px;
            HorizontalLayout {
                spacing: 12px;
                Image { source: root.icon; width: 44px; height: 44px; }
                Text { text: "CableScreen"; font-size: 27px; vertical-alignment: center; color: Palette.foreground; }
                Rectangle { horizontal-stretch: 1; }
                Button { text: "Host"; checked: !root.viewer; clicked => { root.viewer = false; root.host-tab(); } }
                Button { text: "Viewer"; checked: root.viewer; clicked => { root.viewer = true; } }
                Button { text: "Minimize"; clicked => { root.minimize(); } }
            }
            Text {
                text: root.viewer ? root.viewer-status : root.host-status;
                color: Palette.foreground;
                wrap: word-wrap;
            }
            if !root.viewer : VerticalLayout {
                spacing: 8px;
                Field {
                    label: "Network adapter";
                    ComboBox {
                        model: root.adapters;
                        current-index <=> root.adapter-index;
                        enabled: !root.busy && !root.hosting;
                        selected => { root.adapter-changed(); }
                    }
                    if root.can-configure-cable : Button {
                        text: "Set Windows IPv4";
                        enabled: !root.busy && !root.hosting;
                        clicked => { root.configure-cable(); }
                    }
                }
                Field {
                    label: "Viewer IPv4";
                    LineEdit { text <=> root.address; placeholder-text: "Enter viewer IPv4"; enabled: !root.busy && !root.hosting; }
                    if root.candidates.length > 1 : ComboBox {
                        model: root.candidates;
                        accessible-label: "Discovered viewers";
                        min-width: 185px;
                        enabled: !root.busy && !root.hosting;
                        selected(value) => { root.candidate-selected(value); }
                    }
                }
                Field {
                    label: "Display mode";
                    ComboBox {
                        model: root.modes;
                        current-index <=> root.mode-index;
                        enabled: !root.busy && !root.hosting;
                    }
                }
                if root.mode-index == 1 : Field {
                    label: "Display";
                    ComboBox { model: root.monitors; current-index <=> root.monitor-index; enabled: !root.busy && !root.hosting; }
                }
                Field {
                    label: "Maximum resolution";
                    ComboBox {
                        model: ["2560 × 1600", "1920 × 1200", "1280 × 800"];
                        current-index <=> root.resolution-index;
                        enabled: !root.busy && !root.hosting;
                    }
                }
                if root.windows-host : HorizontalLayout {
                    CheckBox { text: "Windows audio"; checked <=> root.audio; enabled: !root.busy && !root.hosting; }
                    CheckBox { text: "Allow remote input"; checked <=> root.input; enabled: !root.busy && !root.hosting; }
                }
                if root.windows-host : HorizontalLayout {
                    spacing: 8px;
                    Button { text: "Install driver"; enabled: !root.busy && !root.hosting; clicked => { root.driver(0); } }
                    Button { text: "Choose signed INF…"; enabled: !root.busy && !root.hosting; clicked => { root.driver(1); } }
                    Button { text: root.confirm-remove ? "Confirm removal" : "Remove driver"; enabled: !root.busy && !root.hosting; clicked => { root.driver(2); } }
                }
                HorizontalLayout {
                    spacing: 8px;
                    Button { text: "Start"; enabled: !root.busy && !root.hosting; clicked => { root.start-host(); } }
                    Button { text: "Stop"; enabled: root.hosting; clicked => { root.stop-host(); } }
                    Button { text: "Refresh adapters and displays"; enabled: !root.busy && !root.hosting; clicked => { root.refresh(); } }
                }
                if root.hosting : HorizontalLayout {
                    spacing: 8px;
                    LineEdit { text: root.url; read-only: true; }
                    Button { text: "Copy URL"; clicked => { root.copy-url(); } }
                }
            }
            if root.viewer : VerticalLayout {
                spacing: 8px;
                HorizontalLayout {
                    spacing: 8px;
                    LineEdit { text <=> root.viewer-address; placeholder-text: "http://192.0.2.10:8765/"; accepted => { root.connect(); } }
                    Button { text: "Connect"; clicked => { root.connect(); } }
                    Button { text: "Disconnect"; enabled: root.viewing; clicked => { root.disconnect(); } }
                    Button { text: "Fullscreen"; clicked => { root.fullscreen(); } }
                }
                Rectangle {
                    vertical-stretch: 1;
                    background: #111820;
                    Image { source: root.frame; width: parent.width; height: parent.height; image-fit: contain; }
                }
            }
        }
    }
}

#[derive(Default)]
struct State {
    adapters: Vec<network::Adapter>,
    monitors: Vec<capture::Monitor>,
    session: Option<Arc<Session>>,
    viewer: Option<tokio::task::JoinHandle<()>>,
    generation: u64,
    suggested_address: Option<String>,
    clipboard: Option<arboard::Clipboard>,
    live: bool,
    audio_failed: bool,
}

fn strings(values: impl IntoIterator<Item = impl ToString>) -> slint::ModelRc<SharedString> {
    slint::ModelRc::new(VecModel::from(
        values
            .into_iter()
            .map(|value| SharedString::from(value.to_string()))
            .collect::<Vec<_>>(),
    ))
}

fn selected<T>(values: &[T], index: i32) -> Option<&T> {
    usize::try_from(index)
        .ok()
        .and_then(|index| values.get(index))
}

fn refresh(ui: &Desktop, state: &mut State) {
    let adapter = selected(&state.adapters, ui.get_adapter_index()).cloned();
    let monitor = selected(&state.monitors, ui.get_monitor_index() - 1).map(|monitor| monitor.id);
    state.adapters = network::adapters();
    state.monitors = capture::monitors()
        .unwrap_or_default()
        .into_iter()
        .filter(|monitor| !monitor.primary)
        .collect();
    let matching = adapter.as_ref().and_then(|previous| {
        state
            .adapters
            .iter()
            .position(|adapter| {
                adapter.same_interface(previous) && adapter.address == previous.address
            })
            .or_else(|| {
                state
                    .adapters
                    .iter()
                    .position(|adapter| adapter.same_interface(previous))
            })
    });
    let index = matching
        .or_else(|| {
            state
                .adapters
                .iter()
                .position(|adapter| !adapter.address.is_unspecified())
        })
        .unwrap_or(0);
    ui.set_adapters(strings(&state.adapters));
    ui.set_adapter_index(index as i32);
    ui.set_monitors(strings(
        std::iter::once("Automatic".to_owned())
            .chain(state.monitors.iter().map(ToString::to_string)),
    ));
    ui.set_monitor_index(
        state
            .monitors
            .iter()
            .position(|entry| Some(entry.id) == monitor)
            .map_or(0, |index| index as i32 + 1),
    );
    discover_viewers(ui, state, matching.is_some());
}

fn discover_viewers(ui: &Desktop, state: &mut State, keep_suggestion: bool) {
    let adapter = selected(&state.adapters, ui.get_adapter_index());
    #[cfg(windows)]
    ui.set_can_configure_cable(
        adapter
            .and_then(network::Adapter::cable_setup_index)
            .is_some(),
    );
    let candidates = adapter.map(network::viewer_candidates).unwrap_or_default();
    ui.set_candidates(strings(&candidates));
    if let Some(previous) = state.suggested_address.take() {
        if ui.get_address().as_str() == previous {
            if keep_suggestion && candidates.iter().any(|ip| ip.to_string() == previous) {
                state.suggested_address = Some(previous);
            } else {
                ui.set_address("".into());
            }
        }
    }
    if ui.get_address().trim().is_empty()
        && let [ip] = candidates.as_slice()
    {
        let address = ip.to_string();
        state.suggested_address = Some(address.clone());
        ui.set_address(address.into());
        ui.set_host_status("Suggested viewer address. Verify it before starting.".into());
    } else {
        ui.set_host_status(
            if candidates.len() > 1 {
                "Choose a discovered viewer or enter an IPv4 address."
            } else if adapter.is_some_and(|adapter| adapter.address.is_unspecified()) {
                "This host adapter has no IPv4 address. Configure IPv4, then refresh."
            } else if adapter.is_some_and(|adapter| adapter.address.is_loopback()) {
                "Loopback is selected. Leave the viewer address blank for a local test."
            } else if candidates.is_empty() && ui.get_address().trim().is_empty() {
                "No viewer IPv4 found on this adapter. Enter it manually or refresh."
            } else {
                "Viewer address ready."
            }
            .into(),
        );
    }
}

fn options(ui: &Desktop, state: &State) -> anyhow::Result<Options> {
    let bind = selected(&state.adapters, ui.get_adapter_index())
        .filter(|adapter| !adapter.address.is_unspecified())
        .ok_or_else(|| anyhow::anyhow!("Select an adapter with an IPv4 address."))?
        .address;
    let address = ui.get_address();
    let viewer = if bind.is_loopback() && address.trim().is_empty() {
        Ipv4Addr::LOCALHOST
    } else {
        address
            .trim()
            .parse()
            .map_err(|_| anyhow::anyhow!("Enter the viewer’s IPv4 address."))?
    };
    let mode = match ui.get_mode_index() {
        1 => Mode::Extended,
        2 => Mode::Virtual,
        _ => Mode::Mirror,
    };
    let (width, height) = match ui.get_resolution_index() {
        1 => (1920, 1200),
        2 => (1280, 800),
        _ => (2560, 1600),
    };
    Ok(Options {
        bind,
        viewer,
        mode,
        width,
        height,
        monitor: (mode == Mode::Extended)
            .then(|| {
                selected(&state.monitors, ui.get_monitor_index() - 1).map(|monitor| monitor.id)
            })
            .flatten(),
        audio: ui.get_audio(),
        input: ui.get_input(),
        ..Default::default()
    })
}

pub fn run() -> anyhow::Result<()> {
    let runtime = tokio::runtime::Builder::new_multi_thread()
        .enable_all()
        .build()?;
    let ui = Desktop::new()?;
    let logo = image::load_from_memory(include_bytes!("../assets/cablescreen.png"))?.into_rgba8();
    ui.set_logo(Image::from_rgba8(SharedPixelBuffer::clone_from_slice(
        logo.as_raw(),
        logo.width(),
        logo.height(),
    )));
    let state = Rc::new(RefCell::new(State::default()));
    ui.set_windows_host(cfg!(windows));
    ui.set_audio(cfg!(windows));
    let modes: &[&str] = if capture::wayland() {
        &["System screen picker"][..]
    } else if cfg!(windows) {
        &[
            "Mirror primary display",
            "Existing extended display",
            "Virtual Extend",
        ]
    } else {
        &["Mirror primary display", "Existing extended display"]
    };
    ui.set_modes(strings(modes));
    refresh(&ui, &mut state.borrow_mut());

    macro_rules! callback {
        ($name:ident, |$window:ident, $state:ident $(, $arg:ident)?| $body:block) => {{
            let weak = ui.as_weak();
            let app = Rc::clone(&state);
            ui.$name(move |$($arg)?| {
                if let Some($window) = weak.upgrade() {
                    let $state = &mut *app.borrow_mut();
                    $body
                }
            });
        }};
    }

    callback!(on_refresh, |ui, state| {
        refresh(&ui, state);
    });
    callback!(on_adapter_changed, |ui, state| {
        discover_viewers(&ui, state, false);
    });
    callback!(on_candidate_selected, |ui, state, address| {
        state.suggested_address = Some(address.to_string());
        ui.set_address(address);
    });
    let handle = runtime.handle().clone();
    let (started_tx, started_rx) = std::sync::mpsc::channel();
    callback!(on_start_host, |ui, state| {
        match options(&ui, state) {
            Ok(options) => {
                ui.set_busy(true);
                ui.set_host_status("Starting the host…".into());
                let sender = started_tx.clone();
                handle.spawn(async move {
                    let _ = sender.send(Session::start(options).await);
                });
            }
            Err(error) => ui.set_host_status(error.to_string().into()),
        }
    });
    let handle = runtime.handle().clone();
    let (stopped_tx, stopped_rx) = std::sync::mpsc::channel();
    let failed_tx = stopped_tx.clone();
    callback!(on_stop_host, |ui, state| {
        if let Some(session) = state.session.take() {
            ui.set_busy(true);
            ui.set_hosting(false);
            ui.set_host_status("Stopping…".into());
            let sender = stopped_tx.clone();
            handle.spawn(async move {
                session.stop().await;
                let _ = sender.send("Host stopped.".to_owned());
            });
        }
    });
    callback!(on_copy_url, |ui, state| {
        let result = (|| {
            if state.clipboard.is_none() {
                state.clipboard = Some(arboard::Clipboard::new()?);
            }
            state
                .clipboard
                .as_mut()
                .unwrap()
                .set_text(ui.get_url().to_string())
        })();
        match result {
            Ok(()) => ui.set_host_status("Viewer URL copied.".into()),
            Err(error) => ui.set_host_status(format!("Could not copy the URL. {error}").into()),
        }
    });

    let handle = runtime.handle().clone();
    let (frame_tx, mut frame_rx) = tokio::sync::mpsc::channel(1);
    callback!(on_connect, |ui, state| {
        match viewer::endpoint(&ui.get_viewer_address()) {
            Ok(endpoint) => {
                cancel_viewer(state);
                let generation = state.generation;
                let sender = frame_tx.clone();
                ui.set_frame(Image::default());
                ui.set_viewing(true);
                ui.set_viewer_status("Connecting…".into());
                state.viewer = Some(handle.spawn(async move {
                    let client = viewer::Client::new(endpoint);
                    let mut sequence = 0;
                    loop {
                        match client.next(sequence).await {
                            Ok(Some(frame)) => {
                                sequence = frame.sequence;
                                let _ = sender.try_send((generation, Ok(frame)));
                            }
                            Ok(None) => (),
                            Err(error) => {
                                let _ = sender.send((generation, Err(error))).await;
                                break;
                            }
                        }
                    }
                }));
            }
            Err(error) => ui.set_viewer_status(error.to_string().into()),
        }
    });
    callback!(on_disconnect, |ui, state| {
        cancel_viewer(state);
        ui.set_viewing(false);
        ui.set_frame(Image::default());
        ui.set_viewer_status("Disconnected.".into());
        ui.window().set_fullscreen(false);
    });
    callback!(on_fullscreen, |ui, _state| {
        ui.window().set_fullscreen(!ui.window().is_fullscreen());
    });
    callback!(on_host_tab, |ui, _state| {
        ui.window().set_fullscreen(false);
    });

    #[cfg(windows)]
    let (driver_tx, driver_rx) = std::sync::mpsc::channel();
    #[cfg(windows)]
    let (cable_tx, cable_rx) = std::sync::mpsc::channel();
    #[cfg(windows)]
    {
        let handle = runtime.handle().clone();
        callback!(on_configure_cable, |ui, state| {
            if let Some(index) = selected(&state.adapters, ui.get_adapter_index())
                .and_then(network::Adapter::cable_setup_index)
            {
                ui.set_busy(true);
                ui.set_host_status(
                    "Approve the Windows prompt to set a temporary link-local IPv4 address.".into(),
                );
                let sender = cable_tx.clone();
                handle.spawn_blocking(move || {
                    let _ = sender.send(cablescreen::windows::configure_cable_ipv4(index));
                });
            }
        });
        let handle = runtime.handle().clone();
        callback!(on_driver, |ui, _state, action| {
            if action == 2 && !ui.get_confirm_remove() {
                ui.set_confirm_remove(true);
                ui.set_host_status("Click Confirm removal to uninstall the driver.".into());
            } else {
                ui.set_confirm_remove(false);
                ui.set_busy(true);
                ui.set_host_status("Driver setup in progress.".into());
                let sender = driver_tx.clone();
                handle.spawn_blocking(move || {
                    let result = if action == 2 {
                        cablescreen::windows::manage_driver(None)
                    } else if action == 0 {
                        cablescreen::windows::bundled_driver()
                            .ok_or_else(|| anyhow::anyhow!("This build has no bundled signed driver. Use Choose signed INF with a signed CableScreen driver package."))
                            .and_then(|path| cablescreen::windows::manage_driver(Some(&path)))
                    } else {
                        match rfd::FileDialog::new()
                                .set_title("Select the signed CableScreen driver INF")
                                .add_filter("Windows driver INF", &["inf"])
                                .pick_file() {
                            Some(path) => cablescreen::windows::manage_driver(Some(&path)),
                            None => Ok("Driver installation cancelled.".into()),
                        }
                    };
                    let _ = sender.send(result);
                });
            }
        });
    }

    ui.show()?;
    let tray = Rc::new(tray::Tray::new());
    let minimize_tray = Rc::clone(&tray);
    callback!(on_minimize, |ui, _state| {
        if minimize_tray
            .as_ref()
            .as_ref()
            .is_some_and(tray::Tray::ready)
        {
            let _ = ui.hide();
        } else {
            ui.window().set_minimized(true);
        }
    });
    let weak = ui.as_weak();
    let close_tray = Rc::clone(&tray);
    ui.window().on_close_requested(move || {
        if close_tray.as_ref().as_ref().is_some_and(tray::Tray::ready) {
            slint::CloseRequestResponse::HideWindow
        } else {
            if let Some(ui) = weak.upgrade() {
                let _ = ui.hide();
            }
            let _ = slint::quit_event_loop();
            slint::CloseRequestResponse::KeepWindowShown
        }
    });
    let weak = ui.as_weak();
    let app = Rc::clone(&state);
    let timer = Timer::default();
    let handle = runtime.handle().clone();
    timer.start(TimerMode::Repeated, Duration::from_millis(16), move || {
        let Some(ui) = weak.upgrade() else { return };
        let mut state = app.borrow_mut();
        if let Some(event) = tray.as_ref().as_ref().and_then(tray::Tray::event) {
            match event {
                tray::Event::Show => {
                    let _ = ui.show();
                    ui.window().set_minimized(false);
                }
                tray::Event::Quit => {
                    let _ = slint::quit_event_loop();
                }
            }
        }
        if let Ok(result) = started_rx.try_recv() {
            ui.set_busy(false);
            match result {
                Ok(session) => {
                    state.live = false;
                    state.audio_failed = false;
                    ui.set_url(session.url.clone().into());
                    ui.set_hosting(true);
                    ui.set_host_status(
                        if capture::wayland() {
                            "Choose a display in the system picker."
                        } else {
                            "Waiting for screen capture…"
                        }
                        .into(),
                    );
                    state.session = Some(session);
                }
                Err(error) => ui.set_host_status(format!("{error:#}").into()),
            }
        }
        if let Ok(status) = stopped_rx.try_recv() {
            ui.set_busy(false);
            ui.set_host_status(status.into());
        }
        if let Some(session) = &state.session {
            let video = session.video.latest();
            if let Some(error) = video.error {
                let session = Arc::clone(session);
                state.session = None;
                ui.set_hosting(false);
                ui.set_busy(true);
                ui.set_host_status(error.clone().into());
                let sender = failed_tx.clone();
                handle.spawn(async move {
                    session.stop().await;
                    let _ = sender.send(error);
                });
            } else if !state.audio_failed
                && let Some(error) = session.audio.latest().error
            {
                state.audio_failed = true;
                ui.set_host_status(format!("Audio unavailable. {error}").into());
            } else if !state.live && video.sequence > 0 {
                state.live = true;
                if !state.audio_failed {
                    ui.set_host_status(
                        "Streaming. Open the viewer URL on the other device.".into(),
                    );
                }
            }
        }
        if let Ok((generation, result)) = frame_rx.try_recv()
            && generation == state.generation
        {
            match result {
                Ok(frame) => {
                    ui.set_frame(Image::from_rgba8(SharedPixelBuffer::clone_from_slice(
                        &frame.pixels,
                        frame.width,
                        frame.height,
                    )));
                    ui.set_viewer_status("Live".into());
                }
                Err(error) => {
                    ui.set_viewing(false);
                    ui.set_viewer_status(error.to_string().into());
                }
            }
        }
        #[cfg(windows)]
        if let Ok(result) = driver_rx.try_recv() {
            ui.set_busy(false);
            ui.set_host_status(result.unwrap_or_else(|error| format!("{error:#}")).into());
        }
        #[cfg(windows)]
        if let Ok(result) = cable_rx.try_recv() {
            ui.set_busy(false);
            match result {
                Ok(()) => refresh(&ui, &mut state),
                Err(error) => ui.set_host_status(format!("{error:#}").into()),
            }
        }
    });
    let result = slint::run_event_loop_until_quit();
    timer.stop();
    let mut state = state.borrow_mut();
    cancel_viewer(&mut state);
    if let Some(session) = state.session.take() {
        runtime.block_on(session.stop());
    }
    result?;
    Ok(())
}

fn cancel_viewer(state: &mut State) {
    state.generation = state.generation.wrapping_add(1);
    if let Some(task) = state.viewer.take() {
        task.abort();
    }
}
