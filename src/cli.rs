use std::{net::Ipv4Addr, process::ExitCode, time::Duration};

use anyhow::{Context, Result, ensure};
use clap::Parser;

use crate::{
    capture,
    streaming::{Mode, Options, Session},
};

#[derive(Parser)]
#[command(
    name = "CableScreenHost",
    version,
    about = "Share a display with a CableScreen viewer"
)]
struct Arguments {
    #[arg(long, default_value = "127.0.0.1")]
    bind: Ipv4Addr,
    #[arg(long)]
    viewer_ip: Option<Ipv4Addr>,
    #[arg(long, default_value_t = 8765)]
    port: u16,
    #[arg(long, conflicts_with_all = ["extended", "virtual_display"])]
    mirror: bool,
    #[arg(long, conflicts_with = "virtual_display")]
    extended: bool,
    #[arg(long)]
    virtual_display: bool,
    #[arg(long)]
    monitor: Option<u32>,
    #[arg(long, default_value_t = 2560)]
    width: u32,
    #[arg(long, default_value_t = 1600)]
    height: u32,
    #[arg(long, default_value_t = 30)]
    fps: u32,
    #[arg(long, default_value_t = 90)]
    quality: u8,
    #[arg(long)]
    audio: bool,
    #[arg(long)]
    input: bool,
    #[arg(long)]
    list_monitors: bool,
    #[cfg(windows)]
    #[arg(long, value_name = "INF", conflicts_with = "remove_driver")]
    install_driver: Option<std::path::PathBuf>,
    #[cfg(windows)]
    #[arg(long)]
    remove_driver: bool,
    #[cfg(windows)]
    #[arg(long, hide = true)]
    virtual_helper: Option<String>,
    #[cfg(windows)]
    #[arg(long, hide = true)]
    cable_ipv4_helper: Option<u32>,
}

pub fn main() -> ExitCode {
    let args = Arguments::parse();
    match run(args) {
        Ok(()) => ExitCode::SUCCESS,
        Err(error) => {
            eprintln!("{error:#}");
            ExitCode::FAILURE
        }
    }
}

fn run(args: Arguments) -> Result<()> {
    #[cfg(windows)]
    {
        if let Some(index) = args.cable_ipv4_helper {
            return crate::windows::assign_cable_ipv4(index);
        }
        if let Some(session) = args.virtual_helper {
            return crate::windows::virtual_helper(&session);
        }
        if let Some(inf) = args.install_driver {
            return crate::windows::manage_driver(Some(&inf)).map(|message| println!("{message}"));
        }
        if args.remove_driver {
            return crate::windows::manage_driver(None).map(|message| println!("{message}"));
        }
    }
    if args.list_monitors {
        if capture::wayland() {
            println!("Select a display in the Wayland picker when starting the stream.");
        }
        for (index, monitor) in capture::monitors()?.into_iter().enumerate() {
            println!(
                "{} {}{}",
                index + 1,
                monitor,
                if monitor.primary { " PRIMARY" } else { "" }
            );
        }
        return Ok(());
    }

    ensure!(
        args.bind.is_loopback() || args.viewer_ip.is_some(),
        "Specify the viewer IPv4 address with --viewer-ip."
    );
    let monitor = if let Some(number) = args.monitor {
        ensure!(
            !capture::wayland(),
            "Choose the display in the Wayland screen-sharing picker."
        );
        let index = number
            .checked_sub(1)
            .context("Monitor numbers start at 1.")? as usize;
        Some(
            capture::monitors()?
                .get(index)
                .context("Display number not found. Use --list-monitors.")?
                .id,
        )
    } else {
        None
    };
    let options = Options {
        bind: args.bind,
        viewer: args.viewer_ip.unwrap_or(args.bind),
        port: args.port,
        mode: if args.virtual_display {
            Mode::Virtual
        } else if args.extended {
            Mode::Extended
        } else {
            Mode::Mirror
        },
        monitor,
        width: args.width,
        height: args.height,
        fps: args.fps,
        quality: args.quality,
        audio: args.audio,
        input: args.input,
    };
    tokio::runtime::Builder::new_multi_thread()
        .enable_all()
        .build()?
        .block_on(async {
            let session = Session::start(options).await?;
            println!("Open {} in your browser.", session.url);
            let mut ticker = tokio::time::interval(Duration::from_millis(150));
            let interrupt = interrupt();
            tokio::pin!(interrupt);
            let result = loop {
                tokio::select! {
                    result = &mut interrupt => break result,
                    _ = ticker.tick() => if let Some(error) = session.video.latest().error {
                        break Err(anyhow::anyhow!(error));
                    },
                }
            };
            session.stop().await;
            result
        })
}

async fn interrupt() -> Result<()> {
    #[cfg(unix)]
    {
        use tokio::signal::unix::{SignalKind, signal};
        let mut terminate = signal(SignalKind::terminate())?;
        tokio::select! {
            input = tokio::signal::ctrl_c() => input?,
            _ = terminate.recv() => (),
        }
    }
    #[cfg(not(unix))]
    tokio::signal::ctrl_c().await?;
    Ok(())
}
