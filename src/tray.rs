#[derive(Debug, Clone, Copy)]
pub enum Event {
    Show,
    Quit,
}

#[cfg(any(windows, target_os = "macos"))]
mod native {
    use super::*;
    use tray_icon::{
        Icon, TrayIcon, TrayIconBuilder, TrayIconEvent,
        menu::{Menu, MenuEvent, MenuId, MenuItem},
    };

    pub struct Tray {
        _icon: TrayIcon,
        show: MenuId,
        quit: MenuId,
    }

    impl Tray {
        pub fn new() -> Option<Self> {
            let rgba = image::load_from_memory(include_bytes!("../assets/cablescreen.png"))
                .ok()?
                .into_rgba8();
            let rgba =
                image::imageops::resize(&rgba, 32, 32, image::imageops::FilterType::Lanczos3);
            let icon = Icon::from_rgba(rgba.into_raw(), 32, 32).ok()?;
            let menu = Menu::new();
            let show = MenuItem::new("Show CableScreen", true, None);
            let quit = MenuItem::new("Quit", true, None);
            menu.append_items(&[&show, &quit]).ok()?;
            let icon = TrayIconBuilder::new()
                .with_tooltip("CableScreen")
                .with_icon(icon)
                .with_menu(Box::new(menu))
                .with_menu_on_left_click(false)
                .build()
                .ok()?;
            Some(Self {
                _icon: icon,
                show: show.id().clone(),
                quit: quit.id().clone(),
            })
        }

        pub fn ready(&self) -> bool {
            true
        }

        pub fn event(&self) -> Option<Event> {
            if let Ok(event) = MenuEvent::receiver().try_recv() {
                if event.id == self.show {
                    return Some(Event::Show);
                }
                if event.id == self.quit {
                    return Some(Event::Quit);
                }
            }
            if let Ok(TrayIconEvent::Click {
                button: tray_icon::MouseButton::Left,
                button_state: tray_icon::MouseButtonState::Up,
                ..
            }) = TrayIconEvent::receiver().try_recv()
            {
                return Some(Event::Show);
            }
            None
        }
    }
}

#[cfg(target_os = "linux")]
mod native {
    use super::*;
    use ksni::{MenuItem, OfflineReason, menu::StandardItem};
    use std::sync::{
        Arc,
        atomic::{AtomicBool, Ordering},
        mpsc,
    };

    struct Item {
        events: mpsc::Sender<Event>,
        ready: Arc<AtomicBool>,
    }

    impl ksni::Tray for Item {
        fn id(&self) -> String {
            "com.cablescreen.host".into()
        }
        fn title(&self) -> String {
            "CableScreen".into()
        }
        fn icon_pixmap(&self) -> Vec<ksni::Icon> {
            let Ok(image) = image::load_from_memory(include_bytes!("../assets/cablescreen.png"))
            else {
                return vec![];
            };
            let mut data = image
                .resize_exact(32, 32, image::imageops::FilterType::Lanczos3)
                .into_rgba8()
                .into_raw();
            for pixel in data.as_chunks_mut::<4>().0 {
                pixel.rotate_right(1);
            }
            vec![ksni::Icon {
                width: 32,
                height: 32,
                data,
            }]
        }
        fn activate(&mut self, _: i32, _: i32) {
            let _ = self.events.send(Event::Show);
        }
        fn watcher_online(&self) {
            self.ready.store(true, Ordering::Release);
        }
        fn watcher_offline(&self, _: OfflineReason) -> bool {
            self.ready.store(false, Ordering::Release);
            true
        }
        fn menu(&self) -> Vec<MenuItem<Self>> {
            vec![
                StandardItem {
                    label: "Show CableScreen".into(),
                    activate: Box::new(|item: &mut Self| {
                        let _ = item.events.send(Event::Show);
                    }),
                    ..Default::default()
                }
                .into(),
                StandardItem {
                    label: "Quit".into(),
                    activate: Box::new(|item: &mut Self| {
                        let _ = item.events.send(Event::Quit);
                    }),
                    ..Default::default()
                }
                .into(),
            ]
        }
    }

    pub struct Tray {
        events: mpsc::Receiver<Event>,
        ready: Arc<AtomicBool>,
        _stop: mpsc::Sender<()>,
    }

    impl Tray {
        pub fn new() -> Option<Self> {
            use ksni::blocking::TrayMethods;
            let (send, events) = mpsc::channel();
            let (stop, keep_alive) = mpsc::channel();
            let ready = Arc::new(AtomicBool::new(false));
            let item = Item {
                events: send,
                ready: ready.clone(),
            };
            std::thread::Builder::new()
                .name("system-tray".into())
                .spawn(move || {
                    let ready = item.ready.clone();
                    if let Ok(handle) = item.spawn() {
                        ready.store(true, Ordering::Release);
                        let _ = keep_alive.recv();
                        handle.shutdown().wait();
                    }
                    ready.store(false, Ordering::Release);
                })
                .ok()?;
            Some(Self {
                events,
                ready,
                _stop: stop,
            })
        }
        pub fn ready(&self) -> bool {
            self.ready.load(Ordering::Acquire)
        }
        pub fn event(&self) -> Option<Event> {
            self.events.try_recv().ok()
        }
    }
}

pub use native::Tray;
