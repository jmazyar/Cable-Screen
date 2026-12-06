use std::{
    net::{Ipv4Addr, SocketAddrV4},
    time::Duration,
};

use anyhow::{Context, Result, bail, ensure};
use bytes::{Bytes, BytesMut};
use http_body_util::{BodyExt, Empty};
use hyper::{Request, StatusCode, client::conn::http1};
use hyper_util::rt::TokioIo;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Endpoint(pub SocketAddrV4);

pub fn endpoint(value: &str) -> Result<Endpoint> {
    let raw = value.trim();
    let raw = raw
        .strip_prefix("http://")
        .unwrap_or(raw)
        .trim_end_matches('/');
    let socket: SocketAddrV4 = raw
        .parse()
        .or_else(|_| {
            raw.parse::<Ipv4Addr>()
                .map(|ip| SocketAddrV4::new(ip, 8765))
        })
        .context("Enter the host IPv4 address or its CableScreen URL.")?;
    ensure!(
        !socket.ip().is_unspecified()
            && !socket.ip().is_multicast()
            && !socket.ip().is_broadcast()
            && socket.port() != 0,
        "Enter a valid host IPv4 address and port."
    );
    Ok(Endpoint(socket))
}

#[derive(Debug, Clone)]
pub struct Frame {
    pub sequence: u64,
    pub width: u32,
    pub height: u32,
    pub pixels: Bytes,
}

#[derive(Clone)]
pub struct Client {
    endpoint: Endpoint,
    sender: std::sync::Arc<tokio::sync::Mutex<Option<http1::SendRequest<Empty<Bytes>>>>>,
}

impl Client {
    pub fn new(endpoint: Endpoint) -> Self {
        Self {
            endpoint,
            sender: Default::default(),
        }
    }

    pub async fn next(&self, after: u64) -> Result<Option<Frame>> {
        tokio::time::timeout(Duration::from_secs(8), self.fetch(after))
            .await
            .context("The CableScreen host timed out.")?
    }

    async fn fetch(&self, after: u64) -> Result<Option<Frame>> {
        let Endpoint(address) = self.endpoint;
        let mut connection_slot = self.sender.lock().await;
        if connection_slot
            .as_ref()
            .is_none_or(http1::SendRequest::is_closed)
        {
            let stream = tokio::net::TcpStream::connect(address)
                .await
                .context("Unable to reach the CableScreen host.")?;
            stream.set_nodelay(true)?;
            let (sender, connection) = http1::handshake(TokioIo::new(stream)).await?;
            tokio::spawn(connection);
            *connection_slot = Some(sender);
        }
        let sender = connection_slot.as_mut().expect("viewer connection");
        sender.ready().await?;
        let host = if address.port() == 80 {
            address.ip().to_string()
        } else {
            address.to_string()
        };
        let request = Request::builder()
            .uri(format!("/frame?after={after}"))
            .header("Host", host)
            .body(Empty::<Bytes>::new())?;
        let response = sender.send_request(request).await?;
        if response.status() == StatusCode::NO_CONTENT {
            return Ok(None);
        }
        if response.status() == StatusCode::FORBIDDEN {
            bail!("The host has not allowed this device’s IPv4 address.");
        }
        ensure!(
            response.status() == StatusCode::OK,
            "CableScreen returned HTTP {}.",
            response.status().as_u16()
        );
        let sequence: u64 = response
            .headers()
            .get("X-Frame-Sequence")
            .context("Missing frame sequence.")?
            .to_str()?
            .parse()?;
        ensure!(sequence > after, "The host sent an out-of-order frame.");
        let mut body = response.into_body();
        let mut bytes = BytesMut::new();
        while let Some(frame) = body.frame().await {
            if let Ok(data) = frame?.into_data() {
                ensure!(
                    data.len().saturating_add(bytes.len()) <= 24 * 1024 * 1024,
                    "The frame is too large."
                );
                bytes.extend_from_slice(&data);
            }
        }
        let image = tokio::task::spawn_blocking(move || {
            let mut reader = image::ImageReader::with_format(
                std::io::Cursor::new(bytes),
                image::ImageFormat::Jpeg,
            );
            let mut limits = image::Limits::default();
            limits.max_image_width = Some(7680);
            limits.max_image_height = Some(4320);
            limits.max_alloc = Some(200 * 1024 * 1024);
            reader.limits(limits);
            reader.decode().map(|image| image.into_rgba8())
        })
        .await??;
        Ok(Some(Frame {
            sequence,
            width: image.width(),
            height: image.height(),
            pixels: image.into_raw().into(),
        }))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use axum::{Router, routing::get};

    #[test]
    fn address_input() {
        assert_eq!(endpoint("http://192.0.2.10:9000/").unwrap().0.port(), 9000);
        assert_eq!(endpoint("192.0.2.10").unwrap().0.port(), 8765);
        assert!(endpoint("https://192.0.2.10/").is_err());
        assert!(endpoint("0.0.0.0").is_err());
    }

    #[tokio::test]
    async fn decodes_the_host_frame() {
        let listener = tokio::net::TcpListener::bind((Ipv4Addr::LOCALHOST, 0))
            .await
            .unwrap();
        let addr = listener.local_addr().unwrap();
        let mut bytes = vec![];
        image::codecs::jpeg::JpegEncoder::new(&mut bytes)
            .encode_image(&image::RgbImage::from_pixel(
                32,
                24,
                image::Rgb([120, 40, 100]),
            ))
            .unwrap();
        let router = Router::new().route(
            "/frame",
            get(move || async move {
                (
                    [("Content-Type", "image/jpeg"), ("X-Frame-Sequence", "1")],
                    bytes,
                )
            }),
        );
        let server = tokio::spawn(async move {
            axum::serve(listener, router).await.unwrap();
        });
        let result = Client::new(endpoint(&addr.to_string()).unwrap())
            .next(0)
            .await
            .unwrap()
            .unwrap();
        assert_eq!(
            (
                result.sequence,
                result.width,
                result.height,
                result.pixels.len()
            ),
            (1, 32, 24, 32 * 24 * 4)
        );
        server.abort();
    }
}
