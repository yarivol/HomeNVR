"""Камера с причудами: RTSP-прокси перед тестовой камерой.

Порт 8554: выключатель микрофона. Дорожка звука объявлена всегда, но пока есть
файл /tmp/mute, сам звук не идёт. Так ведут себя камеры с выключенным микрофоном.
Порты 8561 и 8562: камера пускает одно и два подключения, остальным отказывает. Первая при
этом отвечает 403, хотя пароль верный: бывают и такие.
Порт 8571: подключение одно, но новое не отвергается, а выбивает прежнее.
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


def to_client(camera, client, mutable):
    stream = camera.makefile("rb")
    try:
        while first := stream.read(1):
            if first == b"$":  # кадр: канал, длина, данные
                head = stream.read(3)
                data = first + head + stream.read(int.from_bytes(head[1:], "big"))
                if mutable and head[0] == AUDIO_CHANNEL and os.path.exists("/tmp/mute"):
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


def serve(client, free, mutable, refusal=b"453 Not Enough Bandwidth"):
    if free and not free.acquire(blocking=False):
        cseq = re.search(rb"(?i)cseq: *(\d+)", client.recv(4096))
        client.sendall(b"RTSP/1.0 %s\r\nCSeq: %s\r\n\r\n" % (refusal, cseq[1] if cseq else b"1"))
        client.close()
        return
    try:
        camera = socket.create_connection(CAMERA)
        reader = threading.Thread(target=to_client, args=(camera, client, mutable), daemon=True)
        reader.start()
        to_camera(client, camera)
        reader.join()
    except OSError:
        close(client)
    finally:
        if free:
            free.release()


def listen_last(port):
    server = socket.create_server(("", port))
    last = None
    while True:
        client = server.accept()[0]
        if last:
            close(last)
        last = client
        threading.Thread(target=serve, args=(client, None, False), daemon=True).start()


def listen(port, *args):
    server = socket.create_server(("", port))
    while True:
        threading.Thread(target=serve, args=(server.accept()[0], *args), daemon=True).start()


open("/tmp/mute", "w").close()
threading.Thread(target=listen, args=(8561, threading.Semaphore(1), False, b"403 Forbidden")).start()
threading.Thread(target=listen, args=(8562, threading.Semaphore(2), False)).start()
threading.Thread(target=listen_last, args=(8571,)).start()
listen(8554, None, True)
