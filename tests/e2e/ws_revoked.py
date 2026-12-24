#!/usr/bin/env python3
"""Две открытые страницы: у одной доступ отбирают, у другой он остаётся.

    python3 tests/e2e/ws_revoked.py <отобранный токен> <действующий токен> <сколько ждать, с>

Токен это значение cookie homenvr_session. Когда обе страницы подключились, печатает «ready».
Код 0: первую сервер закрыл сам и назвал причину, вторая по-прежнему открыта.
"""
import base64
import os
import socket
import sys
import time


class Page:
    def __init__(self, token):
        self.data, self.closed = b"", None
        self.sock = socket.create_connection(("127.0.0.1", 80), timeout=10)
        self.sock.sendall((f"GET /ws HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                           f"Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: {base64.b64encode(os.urandom(16)).decode()}\r\n"
                           f"Cookie: homenvr_session={token}\r\n\r\n").encode())
        while b"\r\n\r\n" not in self.data:
            chunk = self.sock.recv(4096)
            if not chunk:
                sys.exit("соединение не принято")
            self.data += chunk
        head, self.data = self.data.split(b"\r\n\r\n", 1)
        if b" 101 " not in head.split(b"\r\n", 1)[0]:
            sys.exit(f"сервер ответил {head[:40]!r}")
        self.sock.settimeout(0.5)

    def read(self):
        """Причина закрытия, если сервер его прислал. Обрыв связи: пустая строка"""
        try:
            chunk = self.sock.recv(4096)
        except TimeoutError:
            return
        if not chunk:
            self.closed = self.closed or ""
            return
        self.data += chunk
        while len(self.data) >= 2:  # кадры сервера без маски, события короткие
            size, head = self.data[1] & 127, 2
            if size == 126:
                if len(self.data) < 4:
                    return
                size, head = int.from_bytes(self.data[2:4], "big"), 4
            if len(self.data) < head + size:
                return
            if self.data[0] & 15 == 8:
                self.closed = self.data[head + 2:head + size].decode()
                return
            self.data = self.data[head + size:]


revoked, valid = Page(sys.argv[1]), Page(sys.argv[2])
print("ready", flush=True)
end = time.time() + float(sys.argv[3])
while time.time() < end and revoked.closed is None:
    revoked.read()
    valid.read()
print(f"закрыта с причиной {revoked.closed!r}, вторая {valid.closed!r}")
sys.exit(0 if revoked.closed == "session is over" and valid.closed is None else 1)
