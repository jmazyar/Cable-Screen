use std::{
    net::{Ipv4Addr, SocketAddr},
    sync::{
        Arc, Mutex,
        atomic::{AtomicBool, Ordering},
    },
    thread,
    time::Duration,
};

use anyhow::{Context, Result, ensure};
use axum::{
    Router,
    body::{Body, Bytes},
    extract::{ConnectInfo, DefaultBodyLimit, Query, State},
    http::{HeaderMap, StatusCode, header},
    response::Response,
    routing::{get, post},
};
use serde::Deserialize;
use subtle::ConstantTimeEq;
use tokio::sync::{Semaphore, watch};

use crate::capture;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Mode {
    Mirror,
    Extended,
    Virtual,
}

#[derive(Debug, Clone)]
pub struct Options {
    pub bind: Ipv4Addr,
    pub viewer: Ipv4Addr,
    pub port: u16,
    pub mode: Mode,
    pub monitor: Option<u32>,
    pub width: u32,
    pub height: u32,
    pub fps: u32,
    pub quality: u8,
    pub audio: bool,
    pub input: bool,
}

impl Default for Options {
    fn default() -> Self {
        Self {
            bind: Ipv4Addr::LOCALHOST,
            viewer: Ipv4Addr::LOCALHOST,
            port: 8765,
            mode: Mode::Mirror,
            monitor: None,
            width: 2560,
            height: 1600,
            fps: 30,
            quality: 90,
            audio: false,
            input: false,
        }
    }
}

impl Options {
    fn validate(&self) -> Result<()> {
        for ip in [self.bind, self.viewer] {
            ensure!(
                !ip.is_unspecified() && !ip.is_multicast() && !ip.is_broadcast(),
                "Enter a single IPv4 address for the host and viewer."
            );
        }
        ensure!(
            (1..=60).contains(&self.fps)
                && (1..=95).contains(&self.quality)
                && (64..=7680).contains(&self.width)
                && (64..=4320).contains(&self.height),
            "Invalid FPS, resolution or JPEG quality."
        );
        ensure!(
            self.mode != Mode::Virtual || self.monitor.is_none(),
            "Virtual Extend selects its own display."
        );
        ensure!(
            cfg!(windows) || (self.mode != Mode::Virtual && !self.audio && !self.input),
            "Virtual Extend, system audio and remote input require a Windows host."
        );
        Ok(())
    }
}

#[derive(Debug, Default, Clone)]
pub struct Frame {
    pub sequence: u64,
    pub bytes: Bytes,
    pub format: String,
    pub error: Option<String>,
}

#[derive(Debug, Clone)]
pub struct Feed(watch::Sender<Frame>);

impl Default for Feed {
    fn default() -> Self {
        Self(watch::channel(Frame::default()).0)
    }
}

impl Feed {
    pub fn publish(&self, bytes: Vec<u8>, format: &str) {
        self.0.send_modify(|frame| {
            frame.sequence += 1;
            frame.bytes = Bytes::from(bytes);
            if frame.format != format {
                frame.format = format.to_owned();
            }
        });
    }

    pub fn fail(&self, error: impl ToString) {
        self.0
            .send_modify(|frame| frame.error = Some(error.to_string()));
    }

    pub fn latest(&self) -> Frame {
        self.0.borrow().clone()
    }

    async fn wait(&self, after: u64) -> Option<Frame> {
        let mut frames = self.0.subscribe();
        let available = tokio::time::timeout(
            Duration::from_secs(3),
            frames.wait_for(|frame| frame.sequence > after || frame.error.is_some()),
        )
        .await;
        available.ok()?.ok().map(|frame| frame.clone())
    }
}

#[derive(Debug, Default)]
pub struct Geometry {
    pub x: i32,
    pub y: i32,
    pub width: u32,
    pub height: u32,
}

#[derive(Debug)]
pub struct Session {
    pub url: String,
    pub video: Feed,
    pub audio: Feed,
    stop: Arc<AtomicBool>,
    worker: Mutex<Option<thread::JoinHandle<()>>>,
    shutdown: watch::Sender<bool>,
}

impl Session {
    pub async fn start(options: Options) -> Result<Arc<Self>> {
        options.validate()?;
        let listener = tokio::net::TcpListener::bind((options.bind, options.port))
            .await
            .with_context(|| format!("Cannot listen on {}:{}.", options.bind, options.port))?;
        let server = server_state(listener.local_addr()?, &options)?;
        let url = format!("{}/", server.origin);
        let video = server.video.clone();
        let audio = server.audio.clone();
        let (shutdown, mut closing) = watch::channel(false);
        let stop = Arc::new(AtomicBool::new(false));
        let capture_stop = stop.clone();
        let capture_state = server.clone();
        let runtime = tokio::runtime::Handle::current();
        let worker = thread::Builder::new()
            .name("screen-capture".into())
            .spawn(move || {
                if let Err(error) = capture::run(&options, &capture_state, &capture_stop, &runtime)
                    && !capture_stop.load(Ordering::Acquire)
                {
                    capture_state.video.fail(format!("{error:#}"));
                }
            })?;
        tokio::spawn(async move {
            let video = server.video.clone();
            let service = router(server).into_make_service_with_connect_info::<SocketAddr>();
            if let Err(error) = axum::serve(listener, service)
                .with_graceful_shutdown(async move {
                    let _ = closing.wait_for(|stop| *stop).await;
                })
                .await
            {
                video.fail(error);
            }
        });
        Ok(Arc::new(Self {
            url,
            video,
            audio,
            stop,
            worker: Mutex::new(Some(worker)),
            shutdown,
        }))
    }

    fn signal_stop(&self) {
        self.stop.store(true, Ordering::Release);
        self.shutdown.send_replace(true);
    }

    pub async fn stop(&self) {
        self.signal_stop();
        let worker = self.worker.lock().unwrap().take();
        if let Some(worker) = worker {
            let _ = tokio::task::spawn_blocking(move || worker.join()).await;
        }
    }
}

impl Drop for Session {
    fn drop(&mut self) {
        self.signal_stop();
    }
}

pub struct ServerState {
    pub video: Feed,
    pub audio: Feed,
    pub geometry: Mutex<Option<Geometry>>,
    viewer: Ipv4Addr,
    host: String,
    origin: String,
    token: String,
    page: String,
    pending: Semaphore,
    audio_enabled: bool,
}

fn server_state(local: SocketAddr, options: &Options) -> Result<Arc<ServerState>> {
    let host = if local.port() == 80 {
        local.ip().to_string()
    } else {
        local.to_string()
    };
    let token = if options.input {
        let mut random = [0u8; 24];
        getrandom::fill(&mut random)
            .map_err(|error| anyhow::anyhow!("Cannot generate viewer token: {error}"))?;
        random.iter().map(|byte| format!("{byte:02x}")).collect()
    } else {
        String::new()
    };
    let page = include_str!("../viewer.html")
        .replace("__INPUT_TOKEN__", &token)
        .replace(
            "__AUDIO_ENABLED__",
            if options.audio { "true" } else { "false" },
        );
    Ok(Arc::new(ServerState {
        video: Feed::default(),
        audio: Feed::default(),
        geometry: Mutex::new(None),
        viewer: options.viewer,
        origin: format!("http://{host}"),
        host,
        token,
        page,
        pending: Semaphore::new(32),
        audio_enabled: options.audio,
    }))
}

fn router(state: Arc<ServerState>) -> Router {
    Router::new()
        .route("/", get(page))
        .route("/frame", get(video))
        .route("/audio", get(audio))
        .route("/input", post(input))
        .layer(DefaultBodyLimit::max(2048))
        .with_state(state)
}

fn response(status: StatusCode, mime: &'static str, body: impl Into<Body>) -> Response {
    Response::builder().status(status)
        .header(header::CONTENT_TYPE, mime)
        .header(header::CACHE_CONTROL, "no-store")
        .header("X-Content-Type-Options", "nosniff")
        .header("Referrer-Policy", "no-referrer")
        .header("Content-Security-Policy", "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; img-src blob:; connect-src 'self'; frame-ancestors 'none'")
        .body(body.into()).expect("static response headers")
}

fn text(status: StatusCode, body: impl Into<Body>) -> Response {
    response(status, "text/plain; charset=utf-8", body)
}

fn header_value<'a>(headers: &'a HeaderMap, name: &str) -> &'a str {
    let mut values = headers.get_all(name).iter();
    let value = values
        .next()
        .and_then(|value| value.to_str().ok())
        .unwrap_or_default();
    if values.next().is_none() { value } else { "" }
}

fn allowed(server: &ServerState, remote: SocketAddr, headers: &HeaderMap) -> bool {
    remote.ip() == server.viewer && header_value(headers, "host") == server.host
}

async fn page(
    State(server): State<Arc<ServerState>>,
    ConnectInfo(remote): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
) -> Response {
    if !allowed(&server, remote, &headers) {
        return text(StatusCode::FORBIDDEN, "Viewer address denied.");
    }
    response(
        StatusCode::OK,
        "text/html; charset=utf-8",
        server.page.clone(),
    )
}

#[derive(Deserialize)]
struct After {
    after: Option<u64>,
}

async fn video(
    State(server): State<Arc<ServerState>>,
    ConnectInfo(remote): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    query: Result<Query<After>, axum::extract::rejection::QueryRejection>,
) -> Response {
    frame(server, remote, headers, query, false).await
}

async fn audio(
    State(server): State<Arc<ServerState>>,
    ConnectInfo(remote): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    query: Result<Query<After>, axum::extract::rejection::QueryRejection>,
) -> Response {
    frame(server, remote, headers, query, true).await
}

async fn frame(
    server: Arc<ServerState>,
    remote: SocketAddr,
    headers: HeaderMap,
    query: Result<Query<After>, axum::extract::rejection::QueryRejection>,
    audio: bool,
) -> Response {
    if !allowed(&server, remote, &headers) {
        return text(StatusCode::FORBIDDEN, "Viewer address denied.");
    }
    if audio && !server.audio_enabled {
        return text(StatusCode::NOT_FOUND, "Audio is disabled.");
    }
    let Ok(Query(query)) = query else {
        return text(StatusCode::BAD_REQUEST, "Invalid sequence.");
    };
    let Ok(_permit) = server.pending.try_acquire() else {
        return text(
            StatusCode::SERVICE_UNAVAILABLE,
            "Too many pending requests.",
        );
    };
    let source = if audio { &server.audio } else { &server.video };
    let Some(frame) = source.wait(query.after.unwrap_or_default()).await else {
        return text(StatusCode::NO_CONTENT, "");
    };
    if let Some(error) = frame.error {
        return text(StatusCode::SERVICE_UNAVAILABLE, error);
    }
    let mut response = response(
        StatusCode::OK,
        if audio {
            "application/octet-stream"
        } else {
            "image/jpeg"
        },
        frame.bytes,
    );
    response
        .headers_mut()
        .insert("X-Frame-Sequence", frame.sequence.into());
    if audio && let Ok(format) = frame.format.parse() {
        response.headers_mut().insert("X-Audio-Format", format);
    }
    response
}

async fn input(
    State(server): State<Arc<ServerState>>,
    ConnectInfo(remote): ConnectInfo<SocketAddr>,
    headers: HeaderMap,
    body: Bytes,
) -> Response {
    if server.token.is_empty() {
        return text(StatusCode::NOT_FOUND, "Input is disabled.");
    }
    if !allowed(&server, remote, &headers)
        || header_value(&headers, "origin") != server.origin
        || !bool::from(
            header_value(&headers, "x-cablescreen-input")
                .as_bytes()
                .ct_eq(server.token.as_bytes()),
        )
    {
        return text(StatusCode::FORBIDDEN, "Input request denied.");
    }
    #[cfg(windows)]
    if let Some(geometry) = server.geometry.lock().unwrap().as_ref()
        && server.video.latest().sequence != 0
        && server.video.latest().error.is_none()
        && crate::windows::input(&body, geometry).is_ok()
    {
        return text(StatusCode::NO_CONTENT, "");
    }
    let _ = body;
    text(
        StatusCode::BAD_REQUEST,
        "Invalid input event or unavailable desktop.",
    )
}

#[cfg(test)]
mod tests {
    use super::*;
    use http_body_util::{BodyExt, Empty};
    use hyper::Request;
    use hyper_util::rt::TokioIo;

    async fn get(address: SocketAddr, host: &str, path: &str) -> (StatusCode, HeaderMap, Bytes) {
        let io = TokioIo::new(tokio::net::TcpStream::connect(address).await.unwrap());
        let (mut client, connection) = hyper::client::conn::http1::handshake(io).await.unwrap();
        tokio::spawn(connection);
        let response = client
            .send_request(
                Request::builder()
                    .uri(path)
                    .header("host", host)
                    .body(Empty::<Bytes>::new())
                    .unwrap(),
            )
            .await
            .unwrap();
        let (parts, body) = response.into_parts();
        (
            parts.status,
            parts.headers,
            body.collect().await.unwrap().to_bytes(),
        )
    }

    async fn testing_server(viewer: Ipv4Addr) -> (SocketAddr, Feed, tokio::task::JoinHandle<()>) {
        let listener = tokio::net::TcpListener::bind((Ipv4Addr::LOCALHOST, 0))
            .await
            .unwrap();
        let local = listener.local_addr().unwrap();
        let state = server_state(
            local,
            &Options {
                viewer,
                ..Options::default()
            },
        )
        .unwrap();
        let feed = state.video.clone();
        let server = tokio::spawn(async move {
            axum::serve(
                listener,
                router(state).into_make_service_with_connect_info::<SocketAddr>(),
            )
            .await
            .unwrap();
        });
        (local, feed, server)
    }

    #[tokio::test]
    async fn browser_round_trip_and_host_validation() {
        let (address, feed, server) = testing_server(Ipv4Addr::LOCALHOST).await;
        let host = address.to_string();
        let (status, _, page) = get(address, &host, "/").await;
        assert_eq!(status, StatusCode::OK);
        let page = std::str::from_utf8(&page).unwrap();
        assert!(page.contains("<title>CableScreen</title>"));
        assert!(!page.contains("__INPUT_TOKEN__"));
        assert_eq!(
            get(address, "other.test", "/").await.0,
            StatusCode::FORBIDDEN
        );
        assert_eq!(
            get(address, &host, "/frame?after=-1").await.0,
            StatusCode::BAD_REQUEST
        );
        assert_eq!(get(address, &host, "/audio").await.0, StatusCode::NOT_FOUND);

        feed.publish(b"first".to_vec(), "");
        let (status, headers, body) = get(address, &host, "/frame?after=0").await;
        assert_eq!(
            (
                status,
                headers["X-Frame-Sequence"].to_str().unwrap(),
                &body[..]
            ),
            (StatusCode::OK, "1", &b"first"[..])
        );
        let waiting = tokio::spawn(async move { get(address, &host, "/frame?after=1").await });
        tokio::time::sleep(Duration::from_millis(50)).await;
        assert!(!waiting.is_finished());
        feed.publish(b"second".to_vec(), "");
        assert_eq!(waiting.await.unwrap().2, "second");
        feed.fail("display disconnected");
        assert_eq!(
            get(address, &address.to_string(), "/frame?after=2").await.0,
            StatusCode::SERVICE_UNAVAILABLE
        );
        server.abort();
    }

    #[tokio::test]
    async fn refuses_unconfigured_viewer_address() {
        let (address, _, server) = testing_server(Ipv4Addr::new(192, 0, 2, 20)).await;
        assert_eq!(
            get(address, &address.to_string(), "/").await.0,
            StatusCode::FORBIDDEN
        );
        server.abort();
    }
}
