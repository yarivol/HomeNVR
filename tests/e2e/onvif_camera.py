"""Имитация ONVIF-камеры для сквозного теста.

Придирается к тому, на чём спотыкались настоящие камеры: проверяет WS-Security
(с часами, уехавшими на два часа), пространства имён XML и то, что настройки
меняют у основного потока, хотя в списке профилей первым идёт дополнительный.
Среди профилей есть MJPEG и профиль без видео, а адрес media-сервиса она сообщает
неверный, как камера со сменившимся IP.
"""
import base64
import datetime as dt
import hashlib
import os
import xml.etree.ElementTree as ET
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

STALE_HOST = "192.0.2.1"  # адрес из документации, по нему никто не ответит
RTSP = os.environ.get("RTSP_HOST", "127.0.0.1")
PORT = 8899
USER, PASSWORD = "cam", "p@ss#1&x"
CLOCK_SKEW = dt.timedelta(hours=2)

SOAP = "{http://www.w3.org/2003/05/soap-envelope}"
TT = "{http://www.onvif.org/ver10/schema}"
TRT = "{http://www.onvif.org/ver10/media/wsdl}"
OASIS = "http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-"
WSSE, WSU = "{%ssecext-1.0.xsd}" % OASIS, "{%sutility-1.0.xsd}" % OASIS

video = {"w": 1280, "h": 720, "fps": 15, "kbps": 2147483647}  # битрейт «не ограничен», как у Axis


def now():
    return dt.datetime.now(dt.timezone.utc).replace(tzinfo=None) + CLOCK_SKEW


def envelope(body):
    return (
        '<?xml version="1.0"?><e:Envelope xmlns:e="http://www.w3.org/2003/05/soap-envelope" '
        'xmlns:tt="http://www.onvif.org/ver10/schema" xmlns:trt="http://www.onvif.org/ver10/media/wsdl" '
        'xmlns:tds="http://www.onvif.org/ver10/device/wsdl"><e:Body>%s</e:Body></e:Envelope>' % body
    ).encode()


def encoder(tag, token, w, h, codec="H264"):
    return (
        f'<{tag} token="{token}"><tt:Name>v</tt:Name><tt:UseCount>1</tt:UseCount><tt:Encoding>{codec}</tt:Encoding>'
        f"<tt:Resolution><tt:Width>{w}</tt:Width><tt:Height>{h}</tt:Height></tt:Resolution><tt:Quality>4.5</tt:Quality>"
        f"<tt:RateControl><tt:FrameRateLimit>{video['fps']}</tt:FrameRateLimit><tt:EncodingInterval>1</tt:EncodingInterval>"
        f"<tt:BitrateLimit>{video['kbps']}</tt:BitrateLimit></tt:RateControl></{tag}>"
    )


def profile(token, config, w, h, codec="H264"):
    return f'<trt:Profiles token="{token}"><tt:Name>{token}</tt:Name>' + encoder(
        "tt:VideoEncoderConfiguration", config, w, h, codec) + "</trt:Profiles>"


def authorized(root):
    try:
        t = root.find(".//" + WSSE + "UsernameToken")
        created = t.find(WSU + "Created").text
        nonce = base64.b64decode(t.find(WSSE + "Nonce").text)
        digest = base64.b64encode(hashlib.sha1(nonce + created.encode() + PASSWORD.encode()).digest()).decode()
        age = abs(dt.datetime.strptime(created, "%Y-%m-%dT%H:%M:%SZ") - now()).total_seconds()
        return t.find(WSSE + "Username").text == USER and t.find(WSSE + "Password").text == digest and age < 30
    except (AttributeError, ValueError):
        return False


def set_video(op):
    config = op.find(TRT + "Configuration")
    size = config.find(TT + "Resolution") if config is not None else None
    if size is None or config.get("token") != "V1" or config.findtext(TT + "Quality") != "4.5":
        return False
    rate = config.find(TT + "RateControl")
    video.update(w=int(size.findtext(TT + "Width")), h=int(size.findtext(TT + "Height")),
                 # больше 20 обещает, но не умеет: молча ставит 20, как многие настоящие камеры
                 fps=min(20, int(rate.findtext(TT + "FrameRateLimit"))), kbps=int(rate.findtext(TT + "BitrateLimit")))
    return True


def answer(name, op):
    if name == "GetDeviceInformation":
        return "<tds:GetDeviceInformationResponse><tds:Manufacturer>Test</tds:Manufacturer><tds:Model>Cam1</tds:Model></tds:GetDeviceInformationResponse>"
    if name == "GetCapabilities":
        return (f"<tds:GetCapabilitiesResponse><tds:Capabilities><tt:Media><tt:XAddr>http://{STALE_HOST}:{PORT}/onvif/media</tt:XAddr>"
                "</tt:Media></tds:Capabilities></tds:GetCapabilitiesResponse>")
    if name == "GetProfiles":
        return ("<trt:GetProfilesResponse>" + profile("P0", "V0", 320, 180, "JPEG")
                + '<trt:Profiles token="PM"><tt:Name>metadata</tt:Name></trt:Profiles>'
                + profile("P2", "V2", 640, 360)
                + profile("P1", "V1", video["w"], video["h"]) + "</trt:GetProfilesResponse>")
    if name == "GetStreamUri":
        path = {"P1": "main", "P2": "sub"}.get(op.findtext(TRT + "ProfileToken"), "nosuch")
        return (f"<trt:GetStreamUriResponse><trt:MediaUri><tt:Uri>rtsp://{RTSP}:8554/{path}</tt:Uri></trt:MediaUri>"
                "</trt:GetStreamUriResponse>")
    if name == "GetVideoEncoderConfigurations":
        return ("<trt:GetVideoEncoderConfigurationsResponse>" + encoder("trt:Configurations", "V2", 640, 360)
                + encoder("trt:Configurations", "V1", video["w"], video["h"]) + "</trt:GetVideoEncoderConfigurationsResponse>")
    if name == "GetVideoEncoderConfigurationOptions":
        sizes = "".join(f"<tt:ResolutionsAvailable><tt:Width>{w}</tt:Width><tt:Height>{h}</tt:Height></tt:ResolutionsAvailable>"
                        for w, h in ((1920, 1080), (1280, 720)))
        return ("<trt:GetVideoEncoderConfigurationOptionsResponse><trt:Options>"
                "<tt:JPEG><tt:ResolutionsAvailable><tt:Width>320</tt:Width><tt:Height>180</tt:Height></tt:ResolutionsAvailable>"
                "<tt:FrameRateRange><tt:Min>1</tt:Min><tt:Max>5</tt:Max></tt:FrameRateRange></tt:JPEG><tt:H264>" + sizes
                + "<tt:FrameRateRange><tt:Min>1</tt:Min><tt:Max>25</tt:Max></tt:FrameRateRange></tt:H264><tt:Extension><tt:H264>"
                "<tt:BitrateRange><tt:Min>64</tt:Min><tt:Max>8192</tt:Max></tt:BitrateRange></tt:H264></tt:Extension></trt:Options>"
                "</trt:GetVideoEncoderConfigurationOptionsResponse>")
    if name == "SetVideoEncoderConfiguration":
        return "<trt:SetVideoEncoderConfigurationResponse/>" if set_video(op) else None
    return ""


class Camera(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        try:
            root = ET.fromstring(self.rfile.read(int(self.headers["Content-Length"])))
        except ET.ParseError:
            return self.reply(400, "<e:Fault>bad xml</e:Fault>")
        op = list(root.find(SOAP + "Body"))[0]
        name = op.tag.split("}")[1]
        if name == "GetSystemDateAndTime":
            t = now()
            return self.reply(200, "<tds:GetSystemDateAndTimeResponse><tds:SystemDateAndTime><tt:UTCDateTime>"
                              f"<tt:Time><tt:Hour>{t.hour}</tt:Hour><tt:Minute>{t.minute}</tt:Minute><tt:Second>{t.second}</tt:Second></tt:Time>"
                              f"<tt:Date><tt:Year>{t.year}</tt:Year><tt:Month>{t.month}</tt:Month><tt:Day>{t.day}</tt:Day></tt:Date>"
                              "</tt:UTCDateTime></tds:SystemDateAndTime></tds:GetSystemDateAndTimeResponse>")
        if not authorized(root):
            print("не авторизован:", name)
            return self.reply(400, "<e:Fault>NotAuthorized</e:Fault>")
        body = answer(name, op)
        print(name, "ok" if body is not None else "отклонён")
        self.reply(200 if body is not None else 400, body if body is not None else "<e:Fault>InvalidArgs</e:Fault>")

    def reply(self, code, body):
        data = envelope(body)
        self.send_response(code)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


ThreadingHTTPServer(("0.0.0.0", PORT), Camera).serve_forever()
