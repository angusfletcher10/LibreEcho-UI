"""Loopback-only host for the Dot monitor. No third-party dependencies."""
import argparse
import json
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import queue
import subprocess
import threading
import time
import webbrowser

from archive import Library, call_id, entry_id
from demo import generate, Examples
from feed import debug_settings, read_debug, set_debug
from feed import live, current_conversation, saved_conversations, transcript_key, transcript_page

HERE = Path(__file__).resolve().parent
FILES = {'/': ('index.html', 'text/html'), '/style.css': ('style.css', 'text/css'),
         '/archive.mjs': ('archive.mjs', 'text/javascript'),
         '/archive.css': ('archive.css', 'text/css'),
         '/conversation.mjs': ('conversation.mjs', 'text/javascript'),
         '/monitor.js': ('monitor.js', 'text/javascript'), '/icon.svg': ('icon.svg', 'image/svg+xml')}


class Hub:
    """Share one USB reader. A slow or suspended tab cannot stall other clients."""

    def __init__(self, demo):
        self.demo = demo
        self.lock = threading.Lock()
        self.control_lock = threading.Lock()
        self.clients = set()
        self.running = False
        self.done = False

    def join(self):
        client = queue.Queue(maxsize=32)
        with self.lock:
            if self.done or len(self.clients) >= 5:
                return None
            self.clients.add(client)
            if not self.running:
                self.running = True
                threading.Thread(target=self.pump, daemon=True).start()
        return client

    def leave(self, client):
        with self.lock:
            self.clients.discard(client)

    @staticmethod
    def end(client):
        while True:
            try:
                client.get_nowait()
            except queue.Empty:
                break
        client.put_nowait(None)

    def pump(self):
        try:
            stream = generate if self.demo else live
            for data in stream(lambda: self.done):
                with self.lock:
                    if not self.clients or self.done:
                        break
                    for client in list(self.clients):
                        try:
                            client.put_nowait(data)
                        except queue.Full:
                            self.clients.discard(client)
                            self.end(client)
        except (OSError, ValueError, KeyError, subprocess.SubprocessError):
            pass  # Mute, device disconnect or invalid stream. Never print audio.
        finally:
            with self.lock:
                for client in self.clients:
                    self.end(client)
                self.clients.clear()
                self.running = False

    def close(self):
        with self.lock:
            self.done = True
            for client in self.clients:
                self.end(client)
            self.clients.clear()


def recent_page(library, key, events):
    # Live or recent RAM window first. A service restart can expire it while
    # the corresponding private archive is already available on the Mac.
    try:
        page = transcript_page(key, events)
        if page is not None:
            return page
    except (OSError, ValueError, subprocess.SubprocessError):
        pass
    try:
        item = library.get(entry_id(key))
    except FileNotFoundError:
        return None
    field = 'events' if events else 'deltas'
    rows = item[field]
    cursor = key['cursor']
    if cursor>len(rows):
        return None
    return dict(key, capture_id=str(key['capture_id']), next=min(cursor+48, len(rows)),
                count=len(rows), **{field: rows[cursor:cursor+48]})


def input_key(path, body):
    if path in ('/debug', '/renew'):
        return debug_settings(body)
    if path in ('/events', '/transcript'):
        return transcript_key(body)
    if path == '/archive':
        if (not isinstance(body, dict) or set(body) != {'offset'} or
                type(body['offset']) is not int or not 0 <= body['offset'] <= 10**7):
            raise ValueError('Invalid page')
        return body['offset']
    if not isinstance(body, dict) or set(body) != {'id'}:
        raise ValueError('Invalid archive request')
    return call_id(body['id'])


class Handler(BaseHTTPRequestHandler):
    timeout = 4

    def log_message(self, *args):
        pass

    def headers_for(self, kind, length=None):
        self.send_response(200)
        self.send_header('Content-Type', kind)
        self.send_header('Cache-Control', 'no-store')
        self.send_header('X-Content-Type-Options', 'nosniff')
        self.send_header('Cross-Origin-Resource-Policy', 'same-origin')
        self.send_header('Content-Security-Policy', "default-src 'self'; style-src 'self' 'unsafe-inline'; "
                         "frame-ancestors 'none'; base-uri 'none'; form-action 'none'; object-src 'none'")
        self.send_header('Permissions-Policy', 'microphone=(), camera=()')
        self.send_header('X-Input', 'demo' if self.server.hub.demo else 'usb')
        if length is not None:
            self.send_header('Content-Length', str(length))
        self.end_headers()

    def do_GET(self):
        if self.headers.get('Host') != self.server.host:
            return self.send_error(403)
        if self.path not in FILES:
            return self.send_error(404)
        name, kind = FILES[self.path]
        data = (HERE/name).read_bytes()
        self.headers_for(kind+'; charset=utf-8', len(data))
        self.wfile.write(data)

    def do_POST(self):
        origin = 'http://'+self.server.host
        payloads = ('/events', '/transcript', '/debug', '/renew', '/archive', '/entry', '/recording')
        if (self.path not in ('/feed', '/conversation', '/conversations', '/settings', *payloads) or
                self.headers.get('Host') != self.server.host or
                self.headers.get('Origin') != origin or self.headers.get('X-Dot-Monitor') != '1'):
            return self.send_error(403)
        hub = self.server.hub
        library = self.server.library
        if self.path in payloads:
            try:
                length = int(self.headers.get('Content-Length', '0'))
                if (self.headers.get('Transfer-Encoding') or not 0 < length <= 256 or
                        self.headers.get_content_type() != 'application/json'):
                    return self.send_error(400)
                key = input_key(self.path, json.loads(self.rfile.read(length)))
            except (ValueError, TypeError, RecursionError):
                return self.send_error(400)
        if self.path != '/feed':
            try:
                if self.path == '/archive':
                    result = library.index(key)
                elif self.path == '/entry':
                    result = library.get(key)
                elif self.path == '/recording':
                    if not self.server.audio_limit.acquire(blocking=False):
                        return self.send_error(429)
                    try:
                        body = library.get(key, audio=True)
                        self.headers_for('audio/wav', len(body))
                        try:
                            self.wfile.write(body)
                        except OSError:
                            pass
                    finally:
                        self.server.audio_limit.release()
                    return
                elif self.path in ('/debug', '/renew', '/settings'):
                    # Cancelling a fetch cannot retract a USB write. Serialize
                    # lookup and send so a delayed change cannot beat a reset.
                    with hub.control_lock:
                        if hub.demo or not hub.clients:
                            return self.send_error(409)
                        result = (read_debug() if self.path == '/settings' else
                                  set_debug(key, renew=self.path == '/renew'))
                elif self.path == '/conversation':
                    result = None if hub.demo else current_conversation()
                elif self.path in ('/transcript', '/events'):
                    result = None if hub.demo else recent_page(library, key, self.path == '/events')
                else:
                    result = [] if hub.demo else saved_conversations()
                body = json.dumps(result).encode()
            except FileNotFoundError:
                return self.send_error(404)
            except (OSError, ValueError, KeyError, TypeError, AttributeError,
                    RecursionError, subprocess.SubprocessError):
                return self.send_error(503)
            self.headers_for('application/json', len(body))
            self.wfile.write(body)
            return
        client = hub.join()
        if not client:
            return self.send_error(503)
        try:
            self.headers_for('application/octet-stream')
            while (data := client.get(timeout=8)) is not None:
                self.wfile.write(data)
        except (OSError, queue.Empty):
            pass
        finally:
            hub.leave(client)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('--demo', action='store_true', help='synthetic signals without USB')
    cli.add_argument('--port', type=int, default=8765, help='127.0.0.1 port, 0 picks a free port')
    cli.add_argument('--open', action='store_true', help='open the system browser')
    cli.add_argument('--minutes', type=int, default=120, help='stop after this many minutes')
    args = cli.parse_args()
    if not 1 <= args.minutes <= 1440:
        cli.error('choose a duration between 1 and 1440 minutes')
    with ThreadingHTTPServer(('127.0.0.1', args.port), Handler) as server:
        server.hub = Hub(args.demo)
        server.audio_limit = threading.BoundedSemaphore(2)
        server.library = Examples() if args.demo else Library()
        if not args.demo:
            server.library.start()
        server.host = '127.0.0.1:'+str(server.server_port)
        server.timeout = .5
        url = 'http://'+server.host+'/'
        print(f'Dot Monitor {"(demo)" if args.demo else "(USB)"}  {url}  ·  Ctrl+C to stop', flush=True)
        if args.open:
            webbrowser.open(url)
        deadline = time.monotonic()+args.minutes*60
        try:
            while time.monotonic() < deadline:
                server.handle_request()
        except KeyboardInterrupt:
            pass
        finally:
            server.hub.close()
            if not args.demo:
                server.library.close()


if __name__ == '__main__':
    main()
