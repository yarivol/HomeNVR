"""Камера с выключателем микрофона: RTSP-прокси перед тестовой камерой.

Дорожка звука объявлена всегда, но пока есть файл /tmp/mute, сам звук не идёт.
Так ведут себя настоящие камеры, когда микрофон выключен в их настройках.
"""
import os
import re
import socket
import threading

CAMERA = ("camera", 8554)
AUDIO_CHANNEL = 2  # у тестовой камеры звук идёт второй дорожкой


def close(*sockets):
    for s in sockets:
        try:
            s.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass


def to_camera(client, camera):
    try:
        while data := client.recv(65536):
            camera.sendall(data)
    except OSError:
        pass
    close(client, camera)


def to_client(camera, client):
    stream = camera.makefile("rb")
    try:
        while first := stream.read(1):
            if first == b"$":  # кадр: канал, длина, данные
                head = stream.read(3)
                data = first + head + stream.read(int.from_bytes(head[1:], "big"))
                if head[0] == AUDIO_CHANNEL and os.path.exists("/tmp/mute"):
                    continue
            else:  # обычный ответ RTSP
                data = first
                while not data.endswith(b"\r\n\r\n"):
                    line = stream.readline()
                    if not line:
                        return
                    data += line
                length = re.search(rb"(?i)content-length: *(\d+)", data)
                data += stream.read(int(length[1])) if length else b""
            client.sendall(data)
    except OSError:
        pass
    finally:
        close(client, camera)


open("/tmp/mute", "w").close()
server = socket.create_server(("", 8554))
while True:
    client = server.accept()[0]
    camera = socket.create_connection(CAMERA)
    threading.Thread(target=to_camera, args=(client, camera), daemon=True).start()
    threading.Thread(target=to_client, args=(camera, client), daemon=True).start()
