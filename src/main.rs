#![cfg_attr(all(windows, not(debug_assertions)), windows_subsystem = "windows")]

mod tray;
mod viewer;

use std::{net::Ipv4Addr, sync::Arc, time::Duration};

use cablescreen::{
    capture::{self, Monitor},
    network::{self, Adapter},
    streaming::{Mode, Options, Session},
};
use iced::{
    Alignment, ContentFit, Element, Length, Size, Subscription, Task, Theme, clipboard,
    widget::{
        self, button, column, container, image, pick_list, row, rule, scrollable, text, text_input,
    },
    window,
};

const HOST_HEIGHT: f32 = if cfg!(windows) { 550.0 } else { 465.0 };
const HOST_WIDTH: f32 = 730.0;
const EMBLEM: &[u8] = include_bytes!("../assets/cablescreen.png");

fn main() -> iced::Result {
    if std::env::args_os().len() > 1 {
        std::process::exit(
            if cablescreen::cli::main() == std::process::ExitCode::SUCCESS {
                0
            } else {
                1
            },
        );
    }
    iced::daemon(
        || {
            (
                App::new(image::Handle::from_bytes(EMBLEM)),
                open_window(Tab::Host),
            )
        },
        App::update,
        App::view,
    )
    .title(|_: &App, _| "CableScreen".to_owned())
    .theme(|_: &App, _| Theme::Dark)
    .settings(iced::Settings {
        default_text_size: iced::Pixels(18.0),
        ..Default::default()
    })
    .subscription(App::subscription)
    .run()
}

fn open_window(tab: Tab) -> Task<Message> {
    let host = tab == Tab::Host;
    let icon = ::image::load_from_memory(EMBLEM).ok().and_then(|image| {
        let rgba = image.into_rgba8();
        let size = rgba.dimensions();
        window::icon::from_rgba(rgba.into_raw(), size.0, size.1).ok()
    });
    let (_, task) = window::open(window::Settings {
        size: if host {
            Size::new(HOST_WIDTH, HOST_HEIGHT)
        } else {
            Size::new(960.0, 650.0)
        },
        min_size: Some(if host {
            Size::new(HOST_WIDTH, 360.0)
        } else {
            Size::new(620.0, 400.0)
        }),
        max_size: host.then_some(Size::new(8192.0, HOST_HEIGHT)),
        exit_on_close_request: false,
        minimizable: false,
        icon,
        ..Default::default()
    });
    task.map(Message::WindowFound)
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Tab {
    Host,
    Viewer,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum DisplayMode {
    Mirror,
    Extended,
    Virtual,
}

impl std::fmt::Display for DisplayMode {
    fn fmt(&self, out: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        out.write_str(match self {
            Self::Mirror if capture::wayland() => "System screen picker",
            Self::Mirror => "Mirror primary display",
            Self::Extended => "Existing extended display",
            Self::Virtual => "Virtual Extend",
        })
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
struct Resolution(u32, u32);
impl std::fmt::Display for Resolution {
    fn fmt(&self, out: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(out, "{} × {}", self.0, self.1)
    }
}

#[derive(Debug, Clone)]
enum Message {
    WindowFound(window::Id),
    Close,
    Minimize,
    Tick,
    Tab(Tab),
    Adapter(Adapter),
    Address(String),
    DiscoveredViewer(Ipv4Addr),
    Mode(DisplayMode),
    Monitor(Monitor),
    Resolution(Resolution),
    #[cfg(windows)]
    Audio(bool),
    #[cfg(windows)]
    Input(bool),
    Refresh,
    Refreshed(Vec<Adapter>, Vec<Monitor>, Option<Adapter>, Vec<Ipv4Addr>),
    Start,
    Started(Result<Arc<Session>, String>),
    Stop,
    Stopped,
    Copy,
    ViewerAddress(String),
    Connect,
    Disconnect,
    Frame(u64, Result<Option<viewer::Frame>, String>),
    Fullscreen,
    #[cfg(windows)]
    Install,
    #[cfg(windows)]
    ChooseDriver,
    #[cfg(windows)]
    DriverSelected(Option<std::path::PathBuf>),
    #[cfg(windows)]
    Remove,
    #[cfg(windows)]
    DriverDone(Result<String, String>),
}

struct Viewer {
    address: String,
    endpoint: Option<viewer::Client>,
    generation: u64,
    sequence: u64,
    frame: Option<image::Handle>,
    status: String,
    fullscreen: bool,
}

struct App {
    logo: image::Handle,
    tab: Tab,
    window: Option<window::Id>,
    tray: Option<tray::Tray>,
    hidden: bool,
    adapters: Vec<Adapter>,
    adapter: Option<Adapter>,
    monitors: Vec<Monitor>,
    monitor: Option<Monitor>,
    mode: DisplayMode,
    resolution: Resolution,
    address: String,
    suggested: bool,
    viewer_candidates: Vec<Ipv4Addr>,
    audio: bool,
    input: bool,
    session: Option<Arc<Session>>,
    busy: bool,
    refreshing: bool,
    live: bool,
    audio_failed: bool,
    status: String,
    viewer: Viewer,
    #[cfg(windows)]
    confirm_remove: bool,
}

impl App {
    fn new(logo: image::Handle) -> Self {
        let adapters = network::adapters();
        let adapter = default_adapter(&adapters);
        Self {
            logo,
            tab: Tab::Host,
            window: None,
            tray: None,
            hidden: false,
            adapters,
            adapter,
            monitors: capture::monitors().unwrap_or_default(),
            monitor: None,
            mode: DisplayMode::Mirror,
            resolution: Resolution(2560, 1600),
            address: String::new(),
            suggested: false,
            viewer_candidates: Vec::new(),
            audio: cfg!(windows),
            input: false,
            session: None,
            busy: false,
            refreshing: false,
            live: false,
            audio_failed: false,
            status: "Ready to stream.".into(),
            viewer: Viewer {
                address: String::new(),
                endpoint: None,
                generation: 0,
                sequence: 0,
                frame: None,
                status: "Enter the host’s viewer URL.".into(),
                fullscreen: false,
            },
            #[cfg(windows)]
            confirm_remove: false,
        }
    }

    fn subscription(&self) -> Subscription<Message> {
        Subscription::batch([
            window::close_requests().map(|_| Message::Close),
            iced::time::every(Duration::from_millis(200)).map(|_| Message::Tick),
        ])
    }

    fn refresh(&mut self) -> Task<Message> {
        self.refreshing = true;
        let selected = self.adapter.clone();
        Task::perform(
            async move {
                tokio::task::spawn_blocking(move || {
                    let adapters = network::adapters();
                    let monitors = capture::monitors().unwrap_or_default();
                    let matching = selected.and_then(|selected| {
                        adapters
                            .iter()
                            .find(|candidate| {
                                candidate.same_interface(&selected)
                                    && candidate.address == selected.address
                            })
                            .or_else(|| {
                                adapters
                                    .iter()
                                    .find(|candidate| candidate.same_interface(&selected))
                            })
                            .cloned()
                    });
                    let candidates = matching
                        .as_ref()
                        .map(network::viewer_candidates)
                        .unwrap_or_default();
                    (adapters, monitors, matching, candidates)
                })
                .await
                .unwrap_or_default()
            },
            |(adapters, monitors, selected, candidates)| {
                Message::Refreshed(adapters, monitors, selected, candidates)
            },
        )
    }

    fn hide(&mut self, close: bool) -> Task<Message> {
        let Some(id) = self.window else {
            return Task::none();
        };
        if self.tray.as_ref().is_some_and(tray::Tray::ready) {
            self.hidden = true;
            self.viewer.fullscreen = false;
            self.window = None;
            window::close(id)
        } else if close {
            iced::exit()
        } else {
            window::minimize(id, true)
        }
    }

    fn next_frame(&self) -> Task<Message> {
        let Some(endpoint) = self.viewer.endpoint.clone() else {
            return Task::none();
        };
        let generation = self.viewer.generation;
        let after = self.viewer.sequence;
        Task::perform(
            async move {
                endpoint
                    .next(after)
                    .await
                    .map_err(|error| error.to_string())
            },
            move |result| Message::Frame(generation, result),
        )
    }

    fn update(&mut self, message: Message) -> Task<Message> {
        match message {
            Message::WindowFound(id) => {
                self.window = Some(id);
                if self.tray.is_none() {
                    self.tray = tray::Tray::new();
                }
            }
            Message::Close => return self.hide(true),
            Message::Minimize => return self.hide(false),
            Message::Tick => {
                if let Some(tray) = &self.tray {
                    match tray.event() {
                        Some(tray::Event::Quit) => return iced::exit(),
                        Some(tray::Event::Show) => {
                            if let Some(id) = self.window {
                                return window::minimize(id, false).chain(window::gain_focus(id));
                            }
                            if self.hidden {
                                self.hidden = false;
                                return open_window(self.tab);
                            }
                        }
                        None if self.hidden && !tray.ready() => {
                            self.hidden = false;
                            return open_window(self.tab);
                        }
                        None => (),
                    }
                }
                if let Some(session) = self.session.as_ref() {
                    let video = session.video.latest();
                    if let Some(error) = video.error {
                        let task = self.stop();
                        self.status = error;
                        return task;
                    }
                    if !self.live && video.sequence > 0 {
                        self.live = true;
                        self.status = "Streaming. Open the viewer URL on the other device.".into();
                    }
                    if !self.audio_failed
                        && let Some(error) = session.audio.latest().error
                    {
                        self.audio_failed = true;
                        self.status = format!("Audio unavailable. {error}");
                    }
                }
            }
            Message::Tab(tab) if tab != self.tab => {
                self.tab = tab;
                if let Some(id) = self.window {
                    return match tab {
                        Tab::Host => {
                            self.viewer.fullscreen = false;
                            window::set_mode(id, window::Mode::Windowed)
                                .chain(window::set_min_size(id, Some(Size::new(HOST_WIDTH, 360.0))))
                                .chain(window::set_max_size(
                                    id,
                                    Some(Size::new(8192.0, HOST_HEIGHT)),
                                ))
                                .chain(window::resize(id, Size::new(HOST_WIDTH, HOST_HEIGHT)))
                        }
                        Tab::Viewer => window::set_max_size(id, None)
                            .chain(window::set_min_size(id, Some(Size::new(620.0, 400.0))))
                            .chain(window::resize(id, Size::new(960.0, 650.0))),
                    };
                }
            }
            Message::Tab(_) => (),
            Message::Adapter(adapter) => {
                if self.suggested {
                    self.address.clear();
                    self.suggested = false;
                }
                self.viewer_candidates.clear();
                if adapter.address.is_unspecified() {
                    self.status =
                        "This adapter has no IPv4 address. Configure IPv4, then click Refresh."
                            .into();
                }
                self.adapter = Some(adapter);
            }
            Message::DiscoveredViewer(ip) => {
                if self.viewer_candidates.contains(&ip) {
                    self.address = ip.to_string();
                    self.suggested = true;
                    self.status = "Viewer IP selected. Verify it before starting.".into();
                }
            }
            Message::Address(address) => {
                self.address = address;
                self.suggested = false;
            }
            Message::Mode(mode) => {
                self.mode = mode;
                self.monitor = None;
            }
            Message::Monitor(monitor) => self.monitor = Some(monitor),
            Message::Resolution(resolution) => self.resolution = resolution,
            #[cfg(windows)]
            Message::Audio(audio) => self.audio = audio,
            #[cfg(windows)]
            Message::Input(input) => self.input = input,
            Message::Refresh => return self.refresh(),
            Message::Refreshed(adapters, monitors, selected, candidates) => {
                self.refreshing = false;
                let same_interface = self
                    .adapter
                    .as_ref()
                    .zip(selected.as_ref())
                    .is_some_and(|(previous, selected)| previous.same_interface(selected));
                self.adapter = selected.or_else(|| default_adapter(&adapters));
                self.adapters = adapters;
                self.viewer_candidates = candidates;
                if self.monitor.as_ref().is_some_and(|m| !monitors.contains(m)) {
                    self.monitor = None;
                }
                self.monitors = monitors;
                if self.suggested
                    && (!same_interface
                        || !self
                            .viewer_candidates
                            .iter()
                            .any(|ip| ip.to_string() == self.address))
                {
                    self.address.clear();
                    self.suggested = false;
                }
                if self
                    .adapter
                    .as_ref()
                    .is_some_and(|adapter| adapter.address.is_unspecified())
                {
                    self.status =
                        "This adapter has no IPv4 address. Configure IPv4, then click Refresh."
                            .into();
                } else if !self.address.trim().is_empty() {
                    self.status = "Adapters refreshed. Viewer address kept.".into();
                } else if self
                    .adapter
                    .as_ref()
                    .is_some_and(|a| a.address.is_loopback())
                {
                    self.status =
                        "Loopback is selected. Leave the viewer address blank for a local test."
                            .into();
                } else {
                    self.status = match self.viewer_candidates.as_slice() {
                        [ip] => {
                            self.address = ip.to_string();
                            self.suggested = true;
                            "Suggested viewer IP. Verify it on the viewer device before starting."
                                .into()
                        }
                        [] => {
                            "No viewer IP found on this adapter. Enter the viewer’s IPv4 address."
                                .into()
                        }
                        _ => "Multiple devices found. Choose a discovered viewer or enter an IPv4 address.".into(),
                    };
                }
            }
            Message::Start => {
                let Some(adapter) = &self.adapter else {
                    return Task::none();
                };
                if adapter.address.is_unspecified() {
                    self.status =
                        "This adapter has no IPv4 address. Configure IPv4, then click Refresh."
                            .into();
                    return Task::none();
                }
                let parsed = self.address.trim().parse::<Ipv4Addr>().ok();
                let viewer = if self.address.trim().is_empty() && adapter.address.is_loopback() {
                    Ipv4Addr::LOCALHOST
                } else if let Some(viewer) = parsed {
                    viewer
                } else {
                    self.status = "Enter the viewer’s IPv4 address.".into();
                    return Task::none();
                };
                let options = Options {
                    bind: adapter.address,
                    viewer,
                    mode: match self.mode {
                        DisplayMode::Mirror => Mode::Mirror,
                        DisplayMode::Extended => Mode::Extended,
                        DisplayMode::Virtual => Mode::Virtual,
                    },
                    monitor: self.monitor.as_ref().map(|monitor| monitor.id),
                    width: self.resolution.0,
                    height: self.resolution.1,
                    audio: self.audio,
                    input: self.input,
                    ..Default::default()
                };
                self.busy = true;
                self.live = false;
                self.audio_failed = false;
                self.status = "Starting the host…".into();
                return Task::perform(
                    async move {
                        Session::start(options)
                            .await
                            .map_err(|error| format!("{error:#}"))
                    },
                    Message::Started,
                );
            }
            Message::Started(result) => {
                self.busy = false;
                match result {
                    Ok(session) => {
                        self.session = Some(session);
                        self.status = if capture::wayland() {
                            "Choose the display in the system picker."
                        } else {
                            "Waiting for screen capture…"
                        }
                        .into();
                    }
                    Err(error) => self.status = error,
                }
            }
            Message::Stop => {
                self.status = "Stopping…".into();
                return self.stop();
            }
            Message::Stopped => {
                self.busy = false;
                if self.status == "Stopping…" {
                    self.status = "Host stopped.".into();
                }
            }
            Message::Copy => {
                if let Some(session) = &self.session {
                    self.status = "Viewer URL copied.".into();
                    return clipboard::write(session.url.clone());
                }
            }
            Message::ViewerAddress(address) => self.viewer.address = address,
            Message::Connect => {
                self.viewer.generation = self.viewer.generation.wrapping_add(1);
                match viewer::endpoint(&self.viewer.address) {
                    Ok(endpoint) => {
                        self.viewer.status = "Connecting…".into();
                        self.viewer.endpoint = Some(viewer::Client::new(endpoint));
                        self.viewer.sequence = 0;
                        self.viewer.frame = None;
                        return self.next_frame();
                    }
                    Err(error) => self.viewer.status = error.to_string(),
                }
            }
            Message::Disconnect => {
                self.viewer.generation = self.viewer.generation.wrapping_add(1);
                self.viewer.endpoint = None;
                self.viewer.frame = None;
                self.viewer.status = "Disconnected.".into();
            }
            Message::Frame(generation, result) if generation == self.viewer.generation => {
                match result {
                    Ok(frame) => {
                        if let Some(frame) = frame {
                            self.viewer.sequence = frame.sequence;
                            self.viewer.frame = Some(image::Handle::from_rgba(
                                frame.width,
                                frame.height,
                                frame.pixels,
                            ));
                            self.viewer.status = "Live".into();
                        }
                        return self.next_frame();
                    }
                    Err(error) => {
                        self.viewer.endpoint = None;
                        self.viewer.status = error;
                    }
                }
            }
            Message::Frame(..) => (),
            Message::Fullscreen => {
                if let Some(id) = self.window {
                    self.viewer.fullscreen = !self.viewer.fullscreen;
                    return window::set_mode(
                        id,
                        if self.viewer.fullscreen {
                            window::Mode::Fullscreen
                        } else {
                            window::Mode::Windowed
                        },
                    );
                }
            }
            #[cfg(windows)]
            Message::Install => {
                if let Some(inf) = cablescreen::windows::bundled_driver() {
                    return self.driver_action(Some(inf));
                } else {
                    return self.update(Message::ChooseDriver);
                }
            }
            #[cfg(windows)]
            Message::ChooseDriver => {
                self.busy = true;
                self.status = "Select the INF from your signed CableScreen driver package.".into();
                return Task::perform(
                    async {
                        rfd::AsyncFileDialog::new()
                            .set_title("Select the signed CableScreen driver INF")
                            .add_filter("Windows driver INF", &["inf"])
                            .pick_file()
                            .await
                            .map(|file| file.path().to_path_buf())
                    },
                    Message::DriverSelected,
                );
            }
            #[cfg(windows)]
            Message::DriverSelected(Some(inf)) => return self.driver_action(Some(inf)),
            #[cfg(windows)]
            Message::DriverSelected(None) => {
                self.busy = false;
                self.status = "Driver installation cancelled.".into();
            }
            #[cfg(windows)]
            Message::Remove => {
                if self.confirm_remove {
                    return self.driver_action(None);
                }
                self.confirm_remove = true;
                self.status = "Click Confirm removal to uninstall the CableScreen driver.".into();
            }
            #[cfg(windows)]
            Message::DriverDone(result) => {
                self.busy = false;
                self.status = match result {
                    Ok(message) | Err(message) => message,
                };
            }
        }
        Task::none()
    }

    fn stop(&mut self) -> Task<Message> {
        if let Some(session) = self.session.take() {
            self.busy = true;
            Task::perform(
                async move {
                    session.stop().await;
                },
                |()| Message::Stopped,
            )
        } else {
            Task::none()
        }
    }

    #[cfg(windows)]
    fn driver_action(&mut self, inf: Option<std::path::PathBuf>) -> Task<Message> {
        self.busy = true;
        self.confirm_remove = false;
        self.status = "Approve the Windows administrator prompt.".into();
        Task::perform(
            async move {
                tokio::task::spawn_blocking(move || {
                    cablescreen::windows::manage_driver(inf.as_deref())
                })
                .await
                .map_err(|error| error.to_string())?
                .map_err(|error| format!("{error:#}"))
            },
            Message::DriverDone,
        )
    }

    fn view(&self, _window: window::Id) -> Element<'_, Message> {
        let tabs = row![
            button("Host")
                .style(if self.tab == Tab::Host {
                    button::primary
                } else {
                    button::secondary
                })
                .on_press(Message::Tab(Tab::Host)),
            button("Viewer")
                .style(if self.tab == Tab::Viewer {
                    button::primary
                } else {
                    button::secondary
                })
                .on_press(Message::Tab(Tab::Viewer)),
            widget::space::horizontal(),
            button("Minimize to tray")
                .style(button::secondary)
                .on_press(Message::Minimize),
        ]
        .spacing(8)
        .align_y(Alignment::Center);
        let header = row![
            image(self.logo.clone()).width(54).height(54),
            column![
                text("CableScreen").size(30),
                text(match self.tab {
                    Tab::Host => self.status.as_str(),
                    Tab::Viewer => self.viewer.status.as_str(),
                })
                .size(17)
            ]
            .width(Length::Fill)
        ]
        .align_y(Alignment::Center)
        .spacing(13);
        let frame = column![header, tabs, rule::horizontal(1)]
            .spacing(12)
            .width(Length::Fill);
        if self.tab == Tab::Host {
            scrollable(frame.push(self.host_view()).padding(16)).into()
        } else {
            frame
                .push(self.viewer_view())
                .padding(16)
                .height(Length::Fill)
                .into()
        }
    }

    fn host_view(&self) -> Element<'_, Message> {
        let editable = self.session.is_none() && !self.busy && !self.refreshing;
        let modes = if capture::wayland() {
            vec![DisplayMode::Mirror]
        } else if cfg!(windows) {
            vec![
                DisplayMode::Mirror,
                DisplayMode::Extended,
                DisplayMode::Virtual,
            ]
        } else {
            vec![DisplayMode::Mirror, DisplayMode::Extended]
        };
        let displays: Vec<_> = self
            .monitors
            .iter()
            .filter(|monitor| !monitor.primary)
            .cloned()
            .collect();
        let name = |value| text(value).width(215);
        let adapter = row![
            name("Host network adapter"),
            chooser(
                editable,
                self.adapters.clone(),
                self.adapter.clone(),
                "Select adapter",
                Message::Adapter
            )
        ]
        .spacing(12)
        .align_y(Alignment::Center);
        let mut address = row![
            name("Viewer IPv4 address"),
            text_input("Enter IPv4 address", &self.address)
                .on_input_maybe(editable.then_some(Message::Address))
                .width(Length::Fill)
        ]
        .spacing(12)
        .align_y(Alignment::Center);
        if editable && self.viewer_candidates.len() > 1 {
            let selected = self
                .address
                .parse::<Ipv4Addr>()
                .ok()
                .filter(|ip| self.viewer_candidates.contains(ip));
            address = address.push(
                pick_list(
                    self.viewer_candidates.as_slice(),
                    selected,
                    Message::DiscoveredViewer,
                )
                .placeholder("Discovered viewers")
                .width(200),
            );
        }
        let mode = row![
            name("Display mode"),
            chooser(
                editable,
                modes,
                Some(self.mode),
                "Select display mode",
                Message::Mode
            )
        ]
        .spacing(12)
        .align_y(Alignment::Center);
        let monitor = row![
            name("Display"),
            chooser(
                editable && self.mode == DisplayMode::Extended,
                displays,
                self.monitor.clone(),
                "Automatic",
                Message::Monitor
            )
        ]
        .spacing(12)
        .align_y(Alignment::Center);
        let resolution = row![
            name("Maximum resolution"),
            chooser(
                editable,
                vec![
                    Resolution(2560, 1600),
                    Resolution(1920, 1200),
                    Resolution(1280, 800)
                ],
                Some(self.resolution),
                "Select resolution",
                Message::Resolution
            )
        ]
        .spacing(12)
        .align_y(Alignment::Center);
        let fields = column![adapter, address, mode, monitor, resolution].spacing(8);
        #[cfg(windows)]
        let fields = fields
            .push(
                row![
                    widget::checkbox(self.audio)
                        .label("Windows audio")
                        .on_toggle_maybe(editable.then_some(Message::Audio)),
                    widget::checkbox(self.input)
                        .label("Allow remote keyboard and mouse")
                        .on_toggle_maybe(editable.then_some(Message::Input)),
                ]
                .spacing(20),
            )
            .push(
                row![
                    button("Install driver").on_press_maybe(editable.then_some(Message::Install)),
                    button("Choose signed INF…")
                        .style(button::secondary)
                        .on_press_maybe(editable.then_some(Message::ChooseDriver)),
                    button(if self.confirm_remove {
                        "Confirm removal"
                    } else {
                        "Remove driver"
                    })
                    .style(button::secondary)
                    .on_press_maybe(editable.then_some(Message::Remove)),
                ]
                .spacing(8),
            );
        let controls = row![
            button("Start").on_press_maybe(
                (editable
                    && self
                        .adapter
                        .as_ref()
                        .is_some_and(|a| !a.address.is_unspecified()))
                .then_some(Message::Start)
            ),
            button("Stop")
                .style(button::secondary)
                .on_press_maybe(self.session.is_some().then_some(Message::Stop)),
            button("Refresh adapters and displays")
                .style(button::secondary)
                .on_press_maybe(editable.then_some(Message::Refresh)),
        ]
        .spacing(8);
        let url = self
            .session
            .as_ref()
            .map_or("", |session| session.url.as_str());
        let viewer_url = row![
            container(
                text(if url.is_empty() { "Viewer URL" } else { url }).font(iced::Font::MONOSPACE)
            )
            .style(container::rounded_box)
            .padding([6, 10])
            .width(Length::Fill),
            button("Copy URL")
                .style(button::secondary)
                .on_press_maybe(self.session.is_some().then_some(Message::Copy)),
        ]
        .spacing(8);
        column![fields, controls, viewer_url]
            .spacing(12)
            .width(Length::Fill)
            .into()
    }

    fn viewer_view(&self) -> Element<'_, Message> {
        let controls = row![
            text_input("http://192.0.2.10:8765/", &self.viewer.address)
                .on_input_maybe(
                    self.viewer
                        .endpoint
                        .is_none()
                        .then_some(Message::ViewerAddress)
                )
                .on_submit_maybe(self.viewer.endpoint.is_none().then_some(Message::Connect))
                .width(Length::Fill),
            button("Connect")
                .on_press_maybe(self.viewer.endpoint.is_none().then_some(Message::Connect)),
            button("Disconnect")
                .style(button::secondary)
                .on_press_maybe(
                    self.viewer
                        .endpoint
                        .is_some()
                        .then_some(Message::Disconnect)
                ),
            button(if self.viewer.fullscreen {
                "Exit fullscreen"
            } else {
                "Fullscreen"
            })
            .style(button::secondary)
            .on_press(Message::Fullscreen),
        ]
        .spacing(8);
        let screen: Element<'_, Message> = if let Some(frame) = &self.viewer.frame {
            image(frame.clone())
                .width(Length::Fill)
                .height(Length::Fill)
                .content_fit(ContentFit::Contain)
                .into()
        } else {
            container(text("The shared display will appear here.").size(18))
                .center(Length::Fill)
                .into()
        };
        column![
            controls,
            container(screen).width(Length::Fill).height(Length::Fill)
        ]
        .spacing(12)
        .height(Length::Fill)
        .into()
    }
}

fn default_adapter(adapters: &[Adapter]) -> Option<Adapter> {
    adapters
        .iter()
        .find(|adapter| !adapter.address.is_unspecified())
        .cloned()
}

fn chooser<'a, T: ToString + PartialEq + Clone + 'a>(
    editable: bool,
    options: Vec<T>,
    selected: Option<T>,
    placeholder: &'a str,
    message: fn(T) -> Message,
) -> Element<'a, Message> {
    if editable {
        pick_list(options, selected, message)
            .placeholder(placeholder)
            .width(Length::Fill)
            .into()
    } else {
        text_input(
            placeholder,
            &selected.map(|item| item.to_string()).unwrap_or_default(),
        )
        .width(Length::Fill)
        .into()
    }
}
