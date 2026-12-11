import base64
import hmac
import os
import socket
import struct
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

HOST = os.environ.get("WAKE_HOST", "wake.example.com")
TOPIC = b"wt32/desktop/wake"
RATE_LIMIT_SECONDS = 3
rate_lock = threading.Lock()
last_publish = float("-inf")


def mqtt_string(data):
    return struct.pack("!H", len(data)) + data


def mqtt_packet(kind, body):
    length = len(body)
    encoded = bytearray()
    while length > 127:
        encoded.append((length & 127) | 128)
        length >>= 7
    encoded.append(length)
    return bytes([kind]) + encoded + body


def publish(password):
    with socket.create_connection(("127.0.0.1", 19002), timeout=4) as sock:
        with sock.makefile("rb") as reply:
            connect = b"\x00\x04MQTT\x04\xc2\x00\x0a"
            connect += mqtt_string(b"wake-gateway") + mqtt_string(b"wake-web") + mqtt_string(password)
            sock.sendall(mqtt_packet(0x10, connect))
            if reply.read(4) != b"\x20\x02\x00\x00":
                raise OSError("Broker rejected connection")
            body = mqtt_string(TOPIC) + b"\x00\x01" + str(int(time.time())).encode("ascii")
            sock.sendall(mqtt_packet(0x32, body))
            if reply.read(4) != b"\x40\x02\x00\x01":
                raise OSError("Broker did not acknowledge publish")
            sock.sendall(b"\xe0\x00")


def direct_navigation(headers):
    return (headers.get("Sec-Fetch-Site") == "none" and
            headers.get("Sec-Fetch-Mode") == "navigate" and
            headers.get("Sec-Fetch-User") == "?1" and
            not headers.get("Purpose") and not headers.get("Sec-Purpose"))


class WakeHandler(BaseHTTPRequestHandler):
    def respond(self, code, message, *, challenge=False, button=False):
        form = '<form method="post" action="/wake"><button>开机</button></form>' if button else ""
        body = (f'<!doctype html><html lang="zh-CN"><meta charset="utf-8">'
                f'<meta name="viewport" content="width=device-width,initial-scale=1">'
                f'<title>远程开机</title><main><p>{message}</p>{form}</main></html>').encode()
        self.send_response(code)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Security-Policy", "default-src 'none'; form-action 'self'; frame-ancestors 'none'")
        if challenge:
            self.send_header("WWW-Authenticate", 'Basic realm="Wake", charset="UTF-8"')
        self.end_headers()
        self.wfile.write(body)

    def handle_wake(self, send):
        global last_publish
        if self.path != "/wake":
            return self.respond(404, "地址不存在。")
        authorization = self.headers.get("Authorization", "").encode("utf-8")
        if not hmac.compare_digest(authorization, self.server.authorization):
            return self.respond(401, "请登录后开机。", challenge=True)
        if not send:
            return self.respond(200, "远程开机", button=True)
        with rate_lock:
            if time.monotonic() - last_publish < RATE_LIMIT_SECONDS:
                return self.respond(429, "请等几秒再试。")
            try:
                publish(self.server.mqtt_password)
            except OSError:
                return self.respond(503, "开机服务暂不可用。", button=True)
            last_publish = time.monotonic()
        self.respond(200, "开机指令已提交，等待电脑启动。")

    def do_GET(self):
        self.handle_wake(direct_navigation(self.headers))

    def do_POST(self):
        origin = self.headers.get("Origin")
        site = self.headers.get("Sec-Fetch-Site")
        native_request = origin is None and site is None
        browser_request = origin == f"https://{HOST}" and site in (None, "same-origin")
        if not (native_request or browser_request):
            return self.respond(403, "请求来源不正确。")
        self.handle_wake(True)


if __name__ == "__main__":
    credentials = Path(os.environ["CREDENTIALS_DIRECTORY"])
    with ThreadingHTTPServer(("127.0.0.1", 19003), WakeHandler) as server:
        password = (credentials / "http-password").read_bytes().strip()
        server.authorization = b"Basic " + base64.b64encode(b"wake:" + password)
        server.mqtt_password = (credentials / "mqtt-password").read_bytes().strip()
        server.serve_forever()
