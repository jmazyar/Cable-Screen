"""CableScreen: screen capture and HTTP frame transport for one viewer IP."""
import argparse
import hmac
import ipaddress
import json
import secrets
import threading
import time
import io
import socket
from contextlib import nullcontext
from displays import select_extended, primary_geometry
from pathlib import Path
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlsplit, parse_qs


class CableScreenServer(ThreadingHTTPServer):
    def server_bind(self):
        if hasattr(socket, 'SO_EXCLUSIVEADDRUSE'):
            self.allow_reuse_address = False
            self.socket.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        super().server_bind()


class Frames:
    def __init__(self):
        self.condition = threading.Condition()
        self.sequence = 0
        self.jpeg = b''
        self.error = None

    def publish(self, jpeg):
        with self.condition:
            self.sequence += 1
            self.jpeg = jpeg
            self.condition.notify_all()

    def fail(self, error):
        with self.condition:
            self.error = str(error)
            self.condition.notify_all()

    def next(self, after):
        with self.condition:
            self.condition.wait_for(lambda: self.sequence > after or self.error, timeout=3)
            return self.sequence, self.jpeg, self.error

def capture(frames, stop, args):
    try:
        # Import here so protocol tests can run without a Windows desktop.
        import mss
        from PIL import Image
        with mss.mss() as screen:
            if not 1 <= args.monitor < len(screen.monitors):
                raise ValueError(f'Monitor {args.monitor} unavailable; use --list-monitors.')
            monitor = screen.monitors[args.monitor]
            if args.virtual_display:
                from virtual_display import MONITOR_ID
                if MONITOR_ID not in (monitor.get('unique_id') or '').upper():
                    raise ValueError('The selected monitor is no longer the CableScreen virtual display.')
            frames.monitor = monitor
            if args.extended and select_extended(screen.monitors, primary_geometry(), args.monitor) != args.monitor:
                raise ValueError('Selected display is no longer extended.')
            next_check = time.monotonic() + 1
            while not stop.is_set():
                started = time.monotonic()
                if started >= next_check:
                    # Open a fresh MSS instance to avoid cached monitor geometry.
                    with mss.mss() as check:
                        if args.extended:
                            select_extended(check.monitors, primary_geometry(), args.monitor)
                        if args.monitor >= len(check.monitors) or check.monitors[args.monitor] != monitor:
                            raise ValueError('Display layout changed; restart CableScreen.')
                    next_check = started + 1
                shot = screen.grab(monitor)
                image = Image.frombytes('RGB', shot.size, shot.bgra, 'raw', 'BGRX')
                image.thumbnail((args.width, args.height), Image.Resampling.BILINEAR)
                buffer = io.BytesIO()
                image.save(buffer, 'JPEG', quality=args.quality)
                frames.publish(buffer.getvalue())
                stop.wait(max(0, 1 / args.fps - (time.monotonic() - started)))
    except Exception as exc:
        frames.fail(exc)
        print('Capture failed:', exc, flush=True)

def handler_for(frames, viewer_ip, audio=None, desktop_input=None):
    input_token = secrets.token_hex(24) if desktop_input else ''
    page = Path(__file__).with_name('viewer.html').read_bytes()
    page = page.replace(b'__INPUT_TOKEN__', input_token.encode('ascii'))
    page = page.replace(b'__AUDIO_ENABLED__', b'true' if audio else b'false')

    class Handler(BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'

        def setup(self):
            super().setup()
            self.connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            self.connection.settimeout(10)

        def reply(self, status, body=b'', mime='text/plain; charset=utf-8', seq=None, audio_format=None):
            self.send_response(status)
            self.send_header('Content-Type', mime)
            self.send_header('Content-Length', str(len(body)))
            self.send_header('Cache-Control', 'no-store')
            self.send_header('X-Content-Type-Options', 'nosniff')
            self.send_header('Referrer-Policy', 'no-referrer')
            self.send_header('Content-Security-Policy', "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; img-src blob:; connect-src 'self'; frame-ancestors 'none'")
            if seq is not None:
                self.send_header('X-Frame-Sequence', str(seq))
            if audio_format is not None:
                self.send_header('X-Audio-Format', audio_format)
            self.end_headers()
            if body:
                self.wfile.write(body)

        def allowed(self):
            address, port = self.connection.getsockname()
            host = address if port == 80 else f'{address}:{port}'
            return self.client_address[0] == viewer_ip and self.headers.get('Host') == host

        def do_POST(self):
            if self.path != '/input' or desktop_input is None:
                self.close_connection = True
                return self.reply(404, b'Input is disabled on Windows.')
            supplied = self.headers.get('X-CableScreen-Input', '').encode('utf-8')
            local_host, port = self.connection.getsockname()
            local_origin = f'http://{local_host}' if port == 80 else f'http://{local_host}:{port}'
            if (not self.allowed() or self.headers.get('Origin') != local_origin
                    or not hmac.compare_digest(supplied, input_token.encode('ascii'))):
                self.close_connection = True
                return self.reply(403, b'Input request denied.')
            try:
                length = int(self.headers.get('Content-Length', '0'))
                if not 1 <= length <= 2048:
                    self.close_connection = True
                    return self.reply(400, b'Invalid input request size.')
                event = json.loads(self.rfile.read(length))
                if not isinstance(event, dict):
                    raise ValueError('Expected an input event.')
                desktop_input.apply(event)
            except (KeyError, ValueError, TypeError, OverflowError, TimeoutError):
                return self.reply(400, b'Invalid input event or unavailable desktop.')
            return self.reply(204)

        def do_GET(self):
            try:
                if not self.allowed():
                    return self.reply(403, b'This address is not the configured Mac IP.')
                url = urlsplit(self.path)
                if url.path == '/':
                    return self.reply(200, page, 'text/html; charset=utf-8')
                if url.path not in ('/frame', '/audio') or (url.path == '/audio' and audio is None):
                    return self.reply(404, b'Not found')
                try:
                    after = int(parse_qs(url.query).get('after', ['0'])[0])
                    if after < 0:
                        raise ValueError()
                except ValueError:
                    return self.reply(400, b'Invalid sequence')
                source = frames if url.path == '/frame' else audio
                seq, data, error = source.next(after)
                if error:
                    return self.reply(503, error.encode('utf-8'))
                if seq <= after or not data:
                    return self.reply(204)
                if url.path == '/audio':
                    return self.reply(200, data, 'application/octet-stream', seq, source.audio_format)
                self.reply(200, data, 'image/jpeg', seq)
            except (BrokenPipeError, ConnectionResetError):
                pass

        def log_message(self, fmt, *args):
            pass  # Avoid writing a log entry for every video frame.
    return Handler

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bind', default='127.0.0.1', help='Windows wired adapter IPv4 address')
    parser.add_argument('--viewer-ip', help='Mac IPv4 address, required when listening on a network adapter')
    parser.add_argument('--port', type=int, default=8765)
    parser.add_argument('--monitor', type=int, help='MSS monitor number; optional if exactly one secondary display exists')
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument('--mirror', action='store_true', help='Mirror the primary screen')
    modes.add_argument('--virtual-display', action='store_true', help='Create and stream the CableScreen virtual monitor')
    parser.add_argument('--list-monitors', action='store_true')
    parser.add_argument('--fps', type=int, default=30)
    parser.add_argument('--width', type=int, default=2560)
    parser.add_argument('--height', type=int, default=1600)
    parser.add_argument('--quality', type=int, default=90)
    parser.add_argument('--audio', action='store_true', help='Stream the Windows default playback device')
    parser.add_argument('--input', action='store_true', help='Allow mouse and keyboard input from the configured viewer')
    args = parser.parse_args()
    args.extended = not args.mirror
    if args.list_monitors:
        import mss
        with mss.mss() as screen:
            primary = primary_geometry()
            for i, monitor in enumerate(screen.monitors[1:], 1):
                geometry = tuple(monitor[k] for k in ('left','top','width','height'))
                print(i, 'PRIMARY' if geometry == primary else 'SECONDARY', monitor)
        return
    try:
        address = ipaddress.IPv4Address(args.bind)
        if address.is_unspecified or address.is_multicast:
            raise ValueError('Specify a single local adapter address.')
        if args.viewer_ip is None and not address.is_loopback:
            raise ValueError('Specify the Mac IPv4 address with --viewer-ip.')
        viewer_ip = ipaddress.IPv4Address(args.viewer_ip) if args.viewer_ip else address
        if viewer_ip.is_unspecified or viewer_ip.is_multicast:
            raise ValueError('Specify a single Mac IPv4 address.')
    except ValueError as exc:
        parser.error(str(exc))
    if not (1 <= args.fps <= 60 and 1 <= args.quality <= 95 and 64 <= args.width <= 7680 and 64 <= args.height <= 4320 and 1 <= args.port <= 65535):
        parser.error('Invalid quality, FPS, resolution or port.')
    if args.virtual_display and args.monitor is not None:
        parser.error('Virtual Extend selects the CableScreen monitor automatically.')
    device = nullcontext()
    if args.virtual_display:
        from virtual_display import virtual_display
        device = virtual_display()
    try:
        with device:
            serve(parser, args, viewer_ip)
    except OSError as exc:
        parser.exit(1, f'{exc}\n')


def serve(parser, args, viewer_ip):
    try:
        import mss
        if args.virtual_display:
            from virtual_display import find_virtual_monitor
            print('Waiting for the CableScreen virtual monitor...', flush=True)
            args.monitor = find_virtual_monitor()
        with mss.mss() as screen:
            if args.extended:
                args.monitor = select_extended(screen.monitors, primary_geometry(), args.monitor)
            else:
                args.monitor = args.monitor or next(i for i, m in enumerate(screen.monitors[1:], 1) if tuple(m[k] for k in ('left','top','width','height')) == primary_geometry())
            if not 1 <= args.monitor < len(screen.monitors):
                raise ValueError('Monitor not available.')
            print('Streaming display:', args.monitor, screen.monitors[args.monitor])
    except Exception as exc:
        parser.error(str(exc))
    frames, stop = Frames(), threading.Event()
    audio = Frames() if args.audio else None
    desktop_input = None
    if args.input:
        try:
            from desktop_io import DesktopInput
            desktop_input = DesktopInput(frames)
        except Exception as exc:
            parser.error(f'Cannot initialize Mac input: {exc}')
    try:
        server = CableScreenServer((args.bind, args.port), handler_for(frames, str(viewer_ip), audio, desktop_input))
    except OSError as exc:
        parser.exit(1, f'Cannot listen on {args.bind}:{args.port}. Check the Windows adapter IPv4 address with ipconfig and make sure the port is free. {exc}\n')
    with server:
        worker = threading.Thread(target=capture, args=(frames, stop, args), daemon=True)
        worker.start()
        if audio:
            from desktop_io import capture_audio
            threading.Thread(target=capture_audio, args=(audio, stop), daemon=True).start()
        print(f'Open http://{args.bind}:{args.port}/ in your Mac browser.')
        print(f'Allowed viewer: {viewer_ip}\nPress Ctrl+C to stop.', flush=True)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass
        finally:
            stop.set()
            worker.join(timeout=3)

if __name__ == '__main__':
    main()
