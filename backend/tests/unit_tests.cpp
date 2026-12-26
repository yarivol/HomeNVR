// Модульные тесты без внешних зависимостей: чистая логика, которую сложно
// проверить через API. Сборка: cmake -DHOMENVR_TESTS=ON, запуск: unit-tests
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <mutex>
#include <opencv2/imgproc.hpp>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../src/api/common.hpp"
#include "../src/camera/camera_manager.hpp"
#include "../src/camera/connection_sharing.hpp"
#include "../src/camera/discovery.hpp"
#include "../src/camera/onvif_client.hpp"
#include "../src/camera/rtsp_url.hpp"
#include "../src/common/crypto.hpp"
#include "../src/common/live_config.hpp"
#include "../src/common/process.hpp"
#include "../src/media/archive_range.hpp"
#include "../src/motion/live_clock.hpp"
#include "../src/motion/motion_analyzer.hpp"
#include "../src/recorder/audio_transcoder.hpp"
#include "../src/recorder/dts_smoother.hpp"
#include "../src/recorder/packet_tap.hpp"
#include "../src/recorder/segment_index.hpp"
#include "../src/recorder/segment_writer.hpp"
#include "../src/storage/segment_path.hpp"

namespace {
int failed = 0, passed = 0;
void check(bool ok, const char* expr, int line) {
    if (ok) {
        ++passed;
        return;
    }
    ++failed;
    std::printf("FAIL строка %d: %s\n", line, expr);
}
#define CHECK(x) check((x), #x, __LINE__)

template <typename F>
bool throws(F&& f) {
    try {
        f();
    } catch (const std::exception&) {
        return true;
    }
    return false;
}

// --- детектор движения ---

// Сцена с текстурой и шумом матрицы; draw дорисовывает движение
class Scene {
public:
    Scene() : base_(MotionAnalyzer::kHeight, MotionAnalyzer::kWidth, CV_8UC1), rng_(1) {
        for (int y = 0; y < base_.rows; ++y)
            for (int x = 0; x < base_.cols; ++x)
                base_.at<uchar>(y, x) = static_cast<uchar>(90 + 30 * ((x / 16 + y / 16) % 2));
    }
    template <typename F>
    cv::Mat frame(F&& draw, double noise = 6) {
        cv::Mat f = base_.clone();
        draw(f);
        cv::Mat n(f.size(), CV_16SC1);
        rng_.fill(n, cv::RNG::NORMAL, 0, noise);
        cv::Mat out;
        cv::add(f, n, out, cv::noArray(), CV_8U);
        return out;
    }

private:
    cv::Mat base_;
    cv::RNG rng_;
};
const auto nothing = [](cv::Mat&) {};

// сколько кадров из n детектор считает движением
template <typename F>
int moving_frames(MotionAnalyzer& a, Scene& s, int n, F&& draw, double noise = 6) {
    int hits = 0;
    for (int i = 0; i < n; ++i)
        if (a.feed(s.frame([&](cv::Mat& f) { draw(f, i); }, noise)) > a.start_score()) ++hits;
    return hits;
}
// человек ростом 1/6 кадра: 10-15 м от камеры
const auto walker = [](cv::Mat& f, int i) {
    cv::rectangle(f, {(20 + i * 3) % 300, 90, 11, 30}, 200, cv::FILLED);
};

void test_motion() {
    {
        Scene s;
        MotionAnalyzer a(0.5);
        CHECK(moving_frames(a, s, 100, [](cv::Mat&, int) {}) == 0);  // пустая сцена
        CHECK(moving_frames(a, s, 80, walker) > 60);                 // далёкий человек виден
        moving_frames(a, s, 60, [](cv::Mat&, int) {});
        CHECK(moving_frames(a, s, 60, [](cv::Mat&, int) {}) == 0);  // ушёл — тишина
    }
    {
        Scene s;
        MotionAnalyzer a(0.5);
        CHECK(moving_frames(a, s, 100, [](cv::Mat&, int) {}, 14) == 0);  // ночной шум
    }
    {
        Scene s;  // включили свет: вспышка на пару кадров, но не «движение» на минуту
        MotionAnalyzer a(0.5);
        moving_frames(a, s, 20, [](cv::Mat&, int) {});
        CHECK(moving_frames(a, s, 60, [](cv::Mat& f, int) { f += 60; }) <= 3);
    }
    {
        Scene s;  // машина подъехала и стоит
        MotionAnalyzer a(0.5);
        moving_frames(a, s, 20, [](cv::Mat&, int) {});
        CHECK(moving_frames(a, s, 60, [](cv::Mat& f, int) { cv::rectangle(f, {100, 80, 60, 40}, 220, cv::FILLED); }) <= 3);
    }
    {
        Scene s;  // ветка качается перед камерой: сначала срабатывает, потом к ней привыкаем
        MotionAnalyzer a(0.5);
        const auto branch = [](cv::Mat& f, int i) {
            for (int k = 0; k < 6; ++k)
                cv::rectangle(f, {60 + k * 24 + (i % 4 < 2 ? 0 : 8), 20, 8, 60}, i % 2 ? 40 : 170, cv::FILLED);
        };
        const int first = moving_frames(a, s, 60, branch);
        moving_frames(a, s, 300, branch);
        const int later = moving_frames(a, s, 100, branch);
        CHECK(first > 10);
        CHECK(later < 10);
        // человек в стороне от ветки при этом виден
        CHECK(moving_frames(a, s, 80, [&](cv::Mat& f, int i) { branch(f, i); walker(f, i); }) > 50);
    }
    {
        Scene s;  // зоны
        MotionAnalyzer ignore(0.5), detect(0.5), other(0.5);
        ignore.set_zones({}, {{0, 0.4, 1, 0.4}});
        detect.set_zones({{0, 0.4, 1, 0.4}}, {});
        other.set_zones({{0, 0, 1, 0.2}}, {});
        for (MotionAnalyzer* a : {&ignore, &detect, &other}) a->feed(s.frame(nothing));
        CHECK(moving_frames(ignore, s, 80, walker) == 0);
        CHECK(moving_frames(detect, s, 80, walker) > 60);
        CHECK(moving_frames(other, s, 80, walker) == 0);
    }
    {
        // чувствительность: на минимуме мелочь не замечаем, порог меняется монотонно
        CHECK(MotionAnalyzer(0).start_score() > MotionAnalyzer(0.5).start_score());
        CHECK(MotionAnalyzer(0.5).start_score() > MotionAnalyzer(1).start_score());
        Scene s;
        MotionAnalyzer a(0);
        CHECK(moving_frames(a, s, 80, walker) == 0);
    }
    CHECK(parse_zones("[]").empty());
    CHECK(parse_zones("не json").empty());
    CHECK(parse_zones("[1,2]").empty());
    CHECK(parse_zones(R"([{"x":0.1,"y":0.2,"w":0.3,"h":0.4}])").size() == 1);
}

// --- адреса камеры, шифрование, процессы, даты ---

void test_rtsp() {
    CHECK(rtsp::valid_url("rtsp://1.2.3.4/a"));
    CHECK(!rtsp::valid_url("file:///etc/passwd"));
    CHECK(rtsp::with_credentials("rtsp://h:554/s", "cam", "p@ss#1&x") == "rtsp://cam:p%40ss%231%26x@h:554/s");
    CHECK(rtsp::with_credentials("rtsp://a:b@h/s", "cam", "x") == "rtsp://a:b@h/s");
    CHECK(rtsp::with_credentials("rtsp://h/s?u=a@b", "cam", "x") == "rtsp://cam:x@h/s?u=a@b");
    CHECK(rtsp::with_credentials("rtsp://h/s", "", "x") == "rtsp://h/s");
    CHECK(rtsp::strip_credentials("rtsp://a:b@h/s") == "rtsp://h/s");
    CHECK(rtsp::moved("rtsp://10.0.0.5:554/s?a=1", "10.0.0.5", "10.0.0.7") == "rtsp://10.0.0.7:554/s?a=1");
    CHECK(rtsp::moved("rtsp://a:b@10.0.0.5/s", "10.0.0.5", "10.0.0.7") == "rtsp://a:b@10.0.0.7/s");
    CHECK(rtsp::moved("rtsp://server/s", "10.0.0.5", "10.0.0.7") == "rtsp://server/s");
    CHECK(rtsp::moved("rtsp://10.0.0.5/s", "10.0.0.5", "") == "rtsp://10.0.0.5/s");
    CHECK(proc::mask_credentials("open rtsp://a:b@h/s failed") == "open rtsp://***@h/s failed");
}

void test_crypto() {
    const std::string key(64, 'a'), other(64, 'b');
    for (const std::string text : {std::string(""), std::string("пароль p@ss"), std::string(5000, 'x')}) {
        const auto e = crypto::encrypt(text, key);
        CHECK(e.find(text) == std::string::npos || text.empty());
        CHECK(crypto::decrypt(e, key) == text);
        CHECK(e != crypto::encrypt(text, key));  // новый iv каждый раз
        CHECK(throws([&] { crypto::decrypt(e, other); }));
        CHECK(!crypto::try_decrypt(e, other) && crypto::try_decrypt(e, key) == text);
    }
    CHECK(throws([&] { crypto::decrypt("мусор", key); }));
}

void test_process() {
    CHECK(proc::run({"true"}, 5, "test"));
    CHECK(!proc::run({"false"}, 5, "test"));
    CHECK(!proc::run({"no-such-binary-here"}, 5, "test"));
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(!proc::run({"sleep", "30"}, 1, "test"));  // таймаут
    std::atomic<bool> keep{true};
    std::thread stopper([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        keep = false;
    });
    CHECK(!proc::run({"sleep", "30"}, 30, "test", &keep));  // остановка backend'а
    stopper.join();
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(8));
    proc::terminate(-1);  // не должно убить всех вокруг
    CHECK(getpid() > 0);
}

void test_onvif_profiles() {
    CHECK(rtsp::authority("http://10.0.0.5:8899/onvif") == "10.0.0.5:8899");
    CHECK(rtsp::authority("rtsp://u:p@cam/live") == "cam");
    CHECK(rtsp::authority("rtsp://cam?x=1") == "cam");
    CHECK(rtsp::authority("cam/live").empty());
    CHECK(rtsp::with_host("rtsp://192.168.1.10:554/a/192.168.1.10", "10.0.0.5") ==
          "rtsp://10.0.0.5:554/a/192.168.1.10");
    CHECK(rtsp::with_host("rtsp://u:p@old/live?ch=1", "new") == "rtsp://u:p@new/live?ch=1");

    const auto order = [](std::vector<OnvifProfile> p) {
        arrange_profiles(p);
        std::string s;
        for (const auto& x : p) s += x.token;
        return s;
    };
    const OnvifProfile big{"", "B", "", "H264", 2560, 1440}, small{"", "S", "", "H264", 640, 360},
        jpeg{"", "J", "", "JPEG", 320, 240}, huge_jpeg{"", "H", "", "JPEG", 4000, 3000},
        empty{"", "E", "", "", 0, 0};
    CHECK(order({small, big}) == "BS");
    auto low = big;  // тот же кадр, но для слабого канала: у панорамных Bosch такой в списке первый
    low.token = "L";
    low.bitrate = 400;
    auto high = big;
    high.bitrate = 13000;
    CHECK(order({small, low, high}) == "BLS");
    CHECK(order({jpeg, small, empty, big, huge_jpeg}) == "BS");  // MJPEG и пустые не годятся
    CHECK(order({jpeg}) == "J");                                 // но лучше, чем ничего
    CHECK(order({empty}) == "E");
    CHECK(order({}).empty());
}

// Камера по HTTP: отвечает тем, что вернёт handler. Нужна, чтобы проверить клиент
// на ответах, которые дают камеры разных производителей
class FakeCamera {
public:
    struct Request { std::string path, headers, body; };
    struct Reply { int status; std::string body, headers; };
    using Handler = std::function<Reply(const Request&, const std::string& base)>;

    explicit FakeCamera(Handler h) : handler_(std::move(h)), fd_(socket(AF_INET, SOCK_STREAM, 0)) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(a);
        if (bind(fd_, reinterpret_cast<sockaddr*>(&a), len) || listen(fd_, 16) ||
            getsockname(fd_, reinterpret_cast<sockaddr*>(&a), &len)) std::abort();
        port = ntohs(a.sin_port);
        thread_ = std::thread([this] {
            for (int c; (c = accept(fd_, nullptr, nullptr)) >= 0; close(c)) serve(c);
        });
    }
    ~FakeCamera() {
        shutdown(fd_, SHUT_RDWR);
        thread_.join();
        close(fd_);
    }
    int port = 0;

private:
    void serve(int c) {
        std::string in;
        char buf[4096];
        size_t head = std::string::npos, need = 0;
        while (head == std::string::npos || in.size() < head + 4 + need) {
            const auto n = recv(c, buf, sizeof(buf), 0);
            if (n <= 0) return;
            in.append(buf, static_cast<size_t>(n));
            if (head == std::string::npos && (head = in.find("\r\n\r\n")) != std::string::npos)
                if (const auto p = in.find("Content-Length: "); p < head) need = std::stoul(in.substr(p + 16));
        }
        const auto path = in.find(' ') + 1;
        const Reply r = handler_({in.substr(path, in.find(' ', path) - path), in.substr(0, head), in.substr(head + 4)},
                                 "http://127.0.0.1:" + std::to_string(port));
        const std::string out = "HTTP/1.1 " + std::to_string(r.status) + " X\r\nConnection: close\r\nContent-Length: " +
                                std::to_string(r.body.size()) + "\r\n" + r.headers + "\r\n" + r.body;
        for (size_t sent = 0; sent < out.size();) {
            const auto n = send(c, out.data() + sent, out.size() - sent, MSG_NOSIGNAL);
            if (n <= 0) return;
            sent += static_cast<size_t>(n);
        }
    }

    Handler handler_;
    int fd_;
    std::thread thread_;
};

void test_onvif_vendors() {
    using Req = FakeCamera::Request;
    using Reply = FakeCamera::Reply;
    const auto soap = [](const std::string& body) {
        return "<?xml version=\"1.0\" encoding=\"UTF-8\"?><E:Envelope xmlns:E=\"http://www.w3.org/2003/05/soap-envelope\" "
               "xmlns:trt=\"http://www.onvif.org/ver10/media/wsdl\" xmlns:tt=\"http://www.onvif.org/ver10/schema\"><E:Body>" +
               body + "</E:Body></E:Envelope>";
    };
    const auto fault = [&](const std::string& code) {
        return Reply{400, soap("<E:Fault><E:Code><E:Subcode><E:Value>" + code + "</E:Value></E:Subcode></E:Code></E:Fault>"), ""};
    };
    const auto profile = [](const std::string& token, int w, int h) {
        return "<trt:Profiles token=\"" + token + "\"><tt:Name>" + token + "</tt:Name><tt:VideoEncoderConfiguration token=\"V" +
               token + "\"><tt:Encoding>H265</tt:Encoding><tt:Resolution><tt:Width>" + std::to_string(w) +
               "</tt:Width><tt:Height>" + std::to_string(h) + "</tt:Height></tt:Resolution></tt:VideoEncoderConfiguration></trt:Profiles>";
    };
    const std::string info = "<GetDeviceInformationResponse><Manufacturer>Acme</Manufacturer><Model>X1</Model></GetDeviceInformationResponse>";
    const auto has = [](const Req& r, const char* s) { return r.body.find(s) != std::string::npos; };
    // обычная камера; тесты ниже подменяют отдельные ответы
    const auto normal = [&](const Req& r, const std::string& base) -> Reply {
        if (has(r, "GetSystemDateAndTime")) return {400, "", ""};  // пустой ответ, но камера на связи
        if (has(r, "GetDeviceInformation")) return {200, soap(info), ""};
        // Category из запроса не учтена: media-сервис в списке не первый
        if (has(r, "GetCapabilities"))
            return {200, soap("<C><tt:Analytics><tt:XAddr>" + base + "/a</tt:XAddr></tt:Analytics><tt:Device><tt:XAddr>" + base +
                              "/d</tt:XAddr></tt:Device><tt:Media><tt:XAddr>\n " + base + "/m \n</tt:XAddr></tt:Media></C>"), ""};
        if (r.path != "/m") return fault("ter:ActionNotSupported");
        if (has(r, "GetProfiles"))
            return {200, soap("<trt:GetProfilesResponse>" + profile("P1", 2560, 1440) + profile("P2", 1920, 1080) +
                              profile("P3", 640, 360) + "</trt:GetProfilesResponse>"), ""};
        if (has(r, "GetStreamUri")) {
            if (has(r, ">P1<")) return fault("ter:IncompleteConfiguration");  // самый крупный профиль не отдаётся
            return {200, soap("<tt:Uri>\n rtsp://127.0.0.1:554/s?a=1&amp;p=" + std::string(has(r, ">P2<") ? "2" : "3") + " \n</tt:Uri>"), ""};
        }
        if (has(r, "GetVideoEncoderConfigurationOptions"))  // раздела H265 в этой версии ONVIF нет
            return {200, soap("<tt:JPEG><tt:FrameRateRange><tt:Min>1</tt:Min><tt:Max>5</tt:Max></tt:FrameRateRange></tt:JPEG>"
                              "<tt:H264><tt:FrameRateRange><tt:Min>1</tt:Min><tt:Max>25</tt:Max></tt:FrameRateRange></tt:H264>"), ""};
        return {404, "<html>Not Found</html>", ""};
    };

    {
        FakeCamera cam(normal);
        const auto r = discovery::find_streams("127.0.0.1", cam.port, "u", "p");
        CHECK(r.onvif && r.device.model == "X1");
        CHECK(r.profiles.size() == 3 && !r.rejected);
        CHECK(r.main && r.main->url == "rtsp://127.0.0.1:554/s?a=1&p=2" && r.main->width == 1920);
        CHECK(r.sub && r.sub->url == "rtsp://127.0.0.1:554/s?a=1&p=3");

        OnvifClient c("127.0.0.1", cam.port, "u", "p");
        VideoEncoderOptions o;
        CHECK(c.get_video_encoder_options("P1", "VP1", "H265", o) && o.fps_max == 25);
        VideoEncoderConfig cfg;
        CHECK(c.get_video_encoder_config("P1", cfg));  // 404, но кодировщик описан и в профиле
        CHECK(cfg.token == "VP1" && cfg.encoding == "H265" && cfg.width == 2560 && cfg.height == 1440);
        CHECK(cfg.raw_xml.starts_with("<trt:Configuration token=\"VP1\"") && cfg.raw_xml.find("xmlns:tt=") != std::string::npos);
        CHECK(!c.get_video_encoder_config("P4", cfg));  // такого профиля нет
        CHECK(!c.set_video_encoder_config(cfg));  // 404 вместо ответа камеры
    }
    {   // только HTTP Digest, даже для времени, и пустое тело при отказе
        FakeCamera cam([&](const Req& r, const std::string& base) -> Reply {
            if (r.headers.find("Authorization: Digest username=\"u\"") == std::string::npos)
                return {401, "", "WWW-Authenticate: Digest realm=\"r\", qop=\"auth\", nonce=\"n1\"\r\n"};
            return normal(r, base);
        });
        CHECK(discovery::find_streams("127.0.0.1", cam.port, "u", "p").main.has_value());
    }
    {   // неверный пароль: сведения о себе камера отдаёт всем, профили нет
        FakeCamera cam([&](const Req& r, const std::string& base) -> Reply {
            if (has(r, "GetProfiles")) return fault("ter:NotAuthorized");
            return normal(r, base);
        });
        const auto r = discovery::find_streams("127.0.0.1", cam.port, "u", "p");
        CHECK(r.rejected && !r.main && r.device.model == "X1");
    }
    {   // мусор вместо XML: бесконечная вложенность и сотни мегабайт
        std::string deep;
        for (int i = 0; i < 500000; ++i) deep += "<a>";
        for (int i = 0; i < 500000; ++i) deep += "</a>";
        FakeCamera nested([&](const Req&, const std::string&) { return Reply{200, deep, ""}; });
        CHECK(!discovery::find_streams("127.0.0.1", nested.port, "u", "p").main);
        const std::string huge = soap("<!--" + std::string(200u << 20, 'x') + "-->" + info);
        const auto big = std::make_unique<FakeCamera>([&](const Req&, const std::string&) { return Reply{200, huge, ""}; });
        CHECK(!discovery::find_streams("127.0.0.1", big->port, "u", "p").onvif);
    }
    {   // за пробросом порта: свой адрес камера назвала верно, а порт внутренний
        FakeCamera cam([&](const Req& r, const std::string& base) {
            return normal(r, has(r, "GetCapabilities") ? "http://127.0.0.1:1" : base);
        });
        CHECK(discovery::find_streams("127.0.0.1", cam.port, "u", "p").main.has_value());
    }
    {   // медиа-сервис и правда на другом порту, а на основном его нет
        FakeCamera media(normal);
        FakeCamera cam([&](const Req& r, const std::string&) {
            return r.path == "/m" ? Reply{404, "", ""} : normal(r, "http://127.0.0.1:" + std::to_string(media.port));
        });
        CHECK(discovery::find_streams("127.0.0.1", cam.port, "u", "p").main.has_value());
    }
    {   // название в GBK: базе и JSON нужен UTF-8
        FakeCamera cam([&](const Req& r, const std::string& base) -> Reply {
            if (has(r, "GetDeviceInformation"))
                return {200, soap("<Manufacturer>\xBA\xA3\xBF\xB5 Cam</Manufacturer><Model>X1</Model>"), ""};
            return normal(r, base);
        });
        const auto r = discovery::find_streams("127.0.0.1", cam.port, "u", "p");
        CHECK(r.device.manufacturer == "???? Cam" && r.device.model == "X1");
    }
}

void test_connection_sharing() {
    using S = ConnectionSharing;
    // камера отказала мне трижды, а другим между попытками отдавала видео
    RefusalCounter r;
    CHECK(!r.failed(99'000, 100'000));
    CHECK(!r.failed(109'500, 110'000));
    CHECK(r.failed(119'500, 120'000));
    // эфир сообщает о видео раз в 20 с, а попытки идут каждые 10
    RefusalCounter rare;
    int found = 0;
    for (int i = 0; i < 6 && !found; ++i) found = rare.failed(100'000 + i / 2 * 20'000, 105'000 + i * 10'000) ? i : 0;
    CHECK(found >= 2);
    // камера пропала для всех: это не отказ, сколько ни пробуй
    RefusalCounter gone;
    bool refused = false;
    for (int i = 0; i < 20; ++i) refused |= gone.failed(100'500, 100'000 + i * 10'000);
    CHECK(!refused);

    long long now = 1'000'000;
    int changes = 0, live_changes = 0;
    const auto make = [&] {
        auto s = std::make_unique<S>([&now] { return now; });
        s->set_on_change([&](bool live) { ++changes; live_changes += live; });
        return s;
    };
    auto s = make();
    CHECK(s->level() == S::kSeparate);
    s->refused("эфир");
    CHECK(s->level() == S::kMotionFromLive && changes == 1 && live_changes == 0);
    s->refused("запись");  // место ещё не успело освободиться
    CHECK(s->level() == S::kMotionFromLive && changes == 1);
    now += 20'000;
    s->refused("запись");
    CHECK(s->level() == S::kLiveFromRecorder && changes == 2 && live_changes == 1);
    s->reset();
    CHECK(s->level() == S::kSeparate);

    // рекордер подключается первым, но с двух неудач подряд остальных больше не держит
    CHECK(s->recorder_first());
    s->recorder_failed(Miss::Refused);
    CHECK(s->recorder_first());
    s->recorder_failed(Miss::Refused);
    CHECK(!s->recorder_first() && !s->recorder_in());
    s->recorder_lost(true);
    CHECK(s->recorder_first());
    s->recorder_connected();
    CHECK(!s->recorder_first() && s->recorder_in());
    s->reset();
    CHECK(s->recorder_first() && !s->recorder_in());

    const auto shared = [&] {
        auto x = make();
        x->recorder_connected();
        x->refused("эфир");
        now += 20'000;
        x->refused("эфир");
        return x;
    };
    // камера перезагружается десять минут: место за рекордером сохраняется
    s = shared();
    s->recorder_lost(true);
    for (int i = 0; i < 60; ++i, now += 10'000) s->recorder_failed(Miss::Offline);
    CHECK(s->level() == S::kLiveFromRecorder);
    // а если основного потока больше нет, остальные снова смотрят камеру сами, хотя
    // раньше рекордер подключался
    for (int i = 0; i < 4; ++i, now += 10'000) s->recorder_failed(Miss::Broken);
    CHECK(s->level() == S::kSeparate);
    now += 20'000;
    s->refused("движение");  // эфир и движение делятся и без рекордера
    now += 20'000;
    s->refused("эфир");
    CHECK(s->level() == S::kMotionFromLive);
    s->recorder_connected();
    s->refused("эфир");
    CHECK(s->level() == S::kLiveFromRecorder);

    // отказ был случайным: понемногу возвращаемся
    s = shared();
    CHECK(!s->recheck_due());
    now += 25 * 60'000;
    CHECK(s->recheck_due());
    live_changes = 0;
    s->recheck_done(true);
    CHECK(s->level() == S::kMotionFromLive && live_changes == 1 && !s->recheck_due());
    now += 25 * 60'000;
    CHECK(s->recheck_due());
    s->recheck_done(true);
    CHECK(s->level() == S::kSeparate && live_changes == 1);
    // камера не отказывает, а выбивает рекордер каждым новым подключением
    s = make();
    for (int i = 0; i < 3; ++i, now += 10'000) { s->recorder_connected(); s->knock(); s->recorder_lost(true); }
    CHECK(s->level() == S::kMotionFromLive && s->recorder_drops() == 3 && s->evicts());
    // проверка места у неё тоже выбивает запись: пробуем один раз через 6 часов
    s->recorder_connected();
    now += 3'600'000;
    CHECK(!s->recheck_due());
    now += 5 * 3'600'000;
    CHECK(s->recheck_due());
    s->recheck_done(false);
    now += 100 * 3'600'000LL;
    CHECK(!s->recheck_due() && s->evicts());
    // плохая связь: запись обрывается, но перед этим никто не подключался
    s = make();
    for (int i = 0; i < 20; ++i, now += 40'000) { s->recorder_connected(); s->recorder_lost(true); }
    CHECK(s->level() == S::kSeparate && !s->evicts());
    // сами переподключились после смены настроек: камера ни при чём
    s = make();
    for (int i = 0; i < 9; ++i, now += 5'000) { s->recorder_connected(); s->knock(); s->recorder_lost(false); }
    CHECK(s->level() == S::kSeparate);
    // а обрыв раз в час ничего не меняет
    s = make();
    for (int i = 0; i < 24; ++i, now += 3'600'000) { s->recorder_connected(); s->knock(); s->recorder_lost(true); }
    CHECK(s->level() == S::kSeparate);
    // камера и правда пускает одного: спрашиваем её всё реже
    s = shared();
    int asked = 0;
    for (int minute = 0; minute < 24 * 60; ++minute, now += 60'000)
        if (s->recheck_due()) { s->recheck_done(false); ++asked; }
    CHECK(s->level() == S::kLiveFromRecorder && asked >= 3 && asked <= 8);

    // 403 при работающем подключении значит «мест нет», а без него, как и 401, неверный пароль
    CHECK(no_places(AVERROR_HTTP_FORBIDDEN, now - 5'000, now));
    CHECK(!no_places(AVERROR_HTTP_FORBIDDEN, 0, now) && !no_places(AVERROR_HTTP_FORBIDDEN, now - 120'000, now));
    CHECK(!no_places(AVERROR_HTTP_UNAUTHORIZED, now - 5'000, now));
}

// Настройки сменили, пока идёт подключение: его итог относится к прежним, и показывать его нельзя
void test_camera_reload() {
    CameraManager cam;
    std::atomic<int> tries{0};
    std::string events;
    cam.set_url_provider([&] {
        if (tries++ == 0) cam.reload();
        return "rtsp://127.0.0.1:1/x";  // отказ приходит сразу
    });
    cam.set_event_callback([&](const std::string& event, const std::string&) { events += event + " "; });
    cam.start();
    for (int i = 0; i < 100 && (tries < 2 || cam.state() != CameraState::Reconnecting); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    cam.stop();
    CHECK(events == "camera.reconnecting camera.disconnected ");  // второе при остановке
}

// Рядом с архивом могут лежать чужие видео: своими считаем только файлы рекордера
void test_segment_names() {
    CHECK(storage::is_segment("camera/2026/12/24/21/2106.mp4") && storage::is_segment("camera/2026/12/24/21/2106_12.mp4"));
    for (const char* other : {"film.mp4", "camera/film.mp4", "camera/2026/12/24/21/film.mp4", "camera/2026/12/24/21/2106.mkv",
                              "camera/2026/12/24/21/2106_.mp4", "camera/2026/12/24/21/2106_1a.mp4",
                              "camera/2026/12/24/21/2106 (1).mp4", "../camera/2026/12/24/21/2106.mp4",
                              "camera/2026/12/24/21/x/2106.mp4", ""})
        CHECK(!storage::is_segment(other));
}

// Отвод от рекордера: пакеты доходят целыми, а память за долгую работу не растёт
void test_packet_tap() {
    const auto rss_mb = [] {
        long pages = 0;
        if (FILE* f = std::fopen("/proc/self/statm", "r")) {
            if (std::fscanf(f, "%*s %ld", &pages) != 1) pages = 0;
            std::fclose(f);
        }
        return static_cast<double>(pages) * static_cast<double>(sysconf(_SC_PAGESIZE)) / (1 << 20);
    };
    AVFormatContext* in = avformat_alloc_context();
    AVStream* st = avformat_new_stream(in, nullptr);
    st->time_base = {1, 90000};
    st->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    st->codecpar->codec_id = AV_CODEC_ID_H264;
    st->codecpar->width = 640;
    st->codecpar->height = 360;

    constexpr int kCount = 1'000'000;  // больше двух суток видео
    PacketTap tap("test");
    avx::Interrupt irq;
    irq.arm_seconds(600);  // на загруженной машине и две минуты не предел
    const int fd = tap.open(false);
    CHECK(fd >= 0);
    std::atomic<int> got{0}, bad{0};
    std::thread reader([&] {
        TapReader io(fd, irq);
        AVFormatContext* f = avformat_alloc_context();
        f->pb = io.io();
        f->flags |= AVFMT_FLAG_NOPARSE | AVFMT_FLAG_NOFILLIN;
        if (avformat_open_input(&f, "", av_find_input_format("nut"), nullptr) < 0) return;
        AVPacket* pkt = av_packet_alloc();
        std::int64_t last = -1;
        while (av_read_frame(f, pkt) >= 0) {
            if (pkt->size != 100 || pkt->pts <= last || pkt->data[0] != static_cast<std::uint8_t>(got)) ++bad;
            last = pkt->pts;
            ++got;
            av_packet_unref(pkt);
        }
        av_packet_free(&pkt);
        avformat_close_input(&f);
    });
    double before = 0;
    AVPacket* pkt = av_packet_alloc();
    for (int i = 0; i < kCount; ++i) {
        if (av_new_packet(pkt, 100) != 0) break;
        std::fill_n(pkt->data, 100, static_cast<std::uint8_t>(i));
        pkt->stream_index = 0;
        pkt->pts = pkt->dts = i * 6000LL;
        if (i % 2 == 0) pkt->flags |= AV_PKT_FLAG_KEY;  // чаще некуда: каждый опорный кадр копился в указателе
        tap.push(in, 0, -1, pkt);
        av_packet_unref(pkt);
        // под конец ждём почти каждый: недочитанное отвод при закрытии бросает
        while (i - got > (i < kCount - 10'000 ? 5000 : 100) && !avx::Interrupt::check(&irq)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (i == kCount / 10) before = rss_mb();
    }
    const double grown = rss_mb() - before;
    tap.close();
    reader.join();
    av_packet_free(&pkt);
    avformat_free_context(in);
    CHECK(got == kCount && bad == 0);
    if (grown > 10) std::printf("память отвода выросла на %.0f МБ\n", grown);
    CHECK(grown <= 10);

    // получателя прервали: ждать кадра он не остаётся
    std::atomic<bool> running{true};
    avx::Interrupt stop(&running);
    PacketTap quiet("test");
    TapReader waiting(quiet.open(false), stop);
    std::thread stopper([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        running = false;
    });
    CHECK(avio_r8(waiting.io()) == 0 && avio_feof(waiting.io()));
    stopper.join();
}

// Эфир приходит кусками по 2 с, а часы камеры за сутки уходят на 17 с
void test_segment_index() {
    using namespace std::chrono_literals;
    using Row = SegmentIndex::Row;
    std::mutex m;
    std::vector<std::string> log;
    std::atomic<bool> hang{true}, down{false};
    const auto save = [&](const Row& r) {
        while (hang) std::this_thread::sleep_for(1ms);
        if (down || r.path == "bad") throw std::runtime_error("нет базы");
        std::lock_guard lock(m);
        log.push_back(r.path + (r.gone ? " удалён" : r.ended > 0 ? " закрыт" : " открыт"));
    };
    const auto wait_log = [&](size_t n) {
        for (int i = 0; i < 2000; ++i, std::this_thread::sleep_for(1ms)) {
            std::lock_guard lock(m);
            if (log.size() >= n) return true;
        }
        return false;
    };
    const auto row = [](const char* path, double ended = 0) {
        Row r;
        r.path = path;
        r.ended = ended;
        return r;
    };
    {
        SegmentIndex index(save, 5ms);
        // база молчит: запись её не ждёт
        const auto t0 = std::chrono::steady_clock::now();
        index.put(row("a"));
        std::this_thread::sleep_for(20ms);  // «a» уже отправлена и зависла
        index.put(row("a", 5));
        index.put(row("b"));
        index.put(row("b", 6));  // первое состояние «b» никому уже не нужно
        CHECK(std::chrono::steady_clock::now() - t0 < 500ms);
        hang = false;
        CHECK(wait_log(3));
        CHECK((log == std::vector<std::string>{"a открыт", "a закрыт", "b закрыт"}));

        // базы нет: строка дожидается её и приходит последней версией. Негодная остальных не держит
        log.clear();
        down = true;
        index.put(row("bad"));
        index.put(row("c"));
        std::this_thread::sleep_for(30ms);
        Row empty = row("c");
        empty.gone = true;
        index.put(empty);
        down = false;
        CHECK(wait_log(1));
        CHECK((log == std::vector<std::string>{"c удалён"}));
        down = true;
        index.put(row("d"));
    }  // остановка без базы не зависает
    CHECK(log.size() == 1);
    {   // а с базой ничего не теряет
        down = false;
        SegmentIndex index(save, 1h);
        index.put(row("e", 7));
    }
    CHECK(log.back() == "e закрыт");
    {   // даже если остановка застала негодную строку, а остальные ещё в очереди
        hang = true;
        SegmentIndex index(save, 1h);
        index.put(row("bad"));
        std::this_thread::sleep_for(20ms);
        index.put(row("f", 8));
        std::thread([&] {
            std::this_thread::sleep_for(50ms);
            hang = false;
        }).detach();
    }
    CHECK(log.back() == "f закрыт");
}

void test_live_config() {
    using State = LiveConfig::State;
    const State base{{"10.0.0.5", "80", "u", "p", "true", "rtsp://a", "rtsp://b"}, "rtsp://u:p@a", "rtsp://u:p@b",
                     {{"recording_mode", "continuous"}, {"motion_enabled", "true"}, {"motion_cooldown_sec", "10"},
                      {"max_storage_usage", "0.9"}}};
    const auto changed = [&](const auto& edit) {
        State now = base;
        edit(now);
        const auto c = LiveConfig::compare(base, now);
        return std::string(c.camera ? "к" : "") + (c.recorder ? "з" : "") + (c.motion ? "д" : "");
    };
    CHECK(changed([](State&) {}).empty());
    CHECK(changed([](State& s) { s.camera[4] = "false"; s.main_url = s.sub_url = ""; }) == "к");
    CHECK(changed([](State& s) { s.sub_url = ""; }) == "к");
    CHECK(changed([](State& s) { s.settings["recording_mode"] = "motion"; }) == "з");
    CHECK(changed([](State& s) { s.settings["motion_enabled"] = "false"; }) == "д");
    CHECK(changed([](State& s) { s.settings["motion_cooldown_sec"] = "20"; }) == "зд");
    CHECK(changed([](State& s) { s.settings.erase("motion_enabled"); }) == "д");
    CHECK(changed([](State& s) { s.settings["motion_zones_detect"] = "[]"; }) == "д");
    // от порога заполнения диска запись не зависит, рвать её незачем
    CHECK(changed([](State& s) { s.settings["max_storage_usage"] = "0.5"; }).empty());
}

void test_live_clock() {
    for (const double drift : {0.0002, -0.0002}) {
        const double start = 1000, segment = 2, step = 0.2;
        LiveClock clock(start);
        double worst = 0;
        bool ok = true;
        for (int s = 0; s < 86400 / 2; ++s) {
            const double seen = start + (s + 1) * segment + 0.5 + (s * 7 % 10) * 0.1;
            for (double t = 0; t < segment - 0.01; t += step) {
                const double taken = s * segment + t;
                ok &= clock.feed(taken * (1 + drift), seen);
                worst = std::max(worst, std::abs(clock.time() - (start + taken)));
            }
        }
        CHECK(ok);
        CHECK(worst < 0.3);
        CHECK(clock.lag() > 3 && clock.lag() < 4);
        CHECK(!clock.feed(1.4, start + 86410));  // эфир начался заново
    }
}

// Дорожка звука обязана быть без дыр от начала до конца видео, что бы ни слала камера
void test_audio_gaps() {
    struct Result { double from = -1, to = 0, hole = 0; };
    // звук идёт в указанные промежутки (с), видео идёт ровно до video_sec
    const auto run = [](std::vector<std::pair<double, double>> sound, double video_sec) {
        AVCodecParameters* par = avcodec_parameters_alloc();
        par->codec_type = AVMEDIA_TYPE_AUDIO;
        par->codec_id = AV_CODEC_ID_PCM_ALAW;
        par->sample_rate = 8000;
        av_channel_layout_default(&par->ch_layout, 1);
        AudioTranscoder t;
        CHECK(t.init(par));
        avcodec_parameters_free(&par);
        Result r;
        const auto sink = [&](AVPacket* p) {
            const double at = p->pts * av_q2d(t.time_base()), len = 1024 * av_q2d(t.time_base());
            if (at < 0) return;
            if (r.from < 0) r.from = at;
            else r.hole = std::max(r.hole, std::abs(at - r.to));
            r.to = at + len;
        };
        AVPacket* pkt = av_packet_alloc();
        for (int ms = 0; ms < video_sec * 1000; ms += 20) {
            for (const auto& [a, b] : sound)
                if (ms >= a * 1000 && ms < b * 1000 && av_new_packet(pkt, 160) == 0) {
                    std::fill_n(pkt->data, 160, 0xD5);
                    t.push(pkt, ms * 1000LL, sink);
                    av_packet_unref(pkt);
                }
            if (ms % 40 == 0) t.keep_up(ms * 1000LL, sink);
        }
        av_packet_free(&pkt);
        t.finish(static_cast<std::int64_t>(video_sec * 1e6), sink);
        return r;
    };
    for (const auto& sound : std::vector<std::vector<std::pair<double, double>>>{
             {{0, 20}}, {}, {{0, 5}}, {{12, 20}}, {{0, 3}, {4, 6}, {13, 14}}}) {
        const auto r = run(sound, 20);
        CHECK(r.from >= 0 && r.from < 0.05);
        CHECK(r.hole < 0.001);
        CHECK(std::abs(r.to - 20) < 0.1);
    }
}

void test_dts() {
    // ровный поток не меняется
    DtsSmoother even(90000);
    bool untouched = true;
    for (int i = 0; i < 50; ++i) untouched &= even.shift(i * 6000) == 0;
    CHECK(untouched);

    // прыжок назад на полсекунды: метки растут, кадры не слипаются, время догоняется
    DtsSmoother s(90000);
    std::int64_t last = -1, min_gap = 1 << 30, shift = 0;
    for (int i = 0; i < 60; ++i) {
        const std::int64_t dts = i * 6000 - (i >= 20 ? 45000 : 0);
        shift = s.shift(dts);
        if (i) min_gap = std::min(min_gap, dts + shift - last);
        last = dts + shift;
    }
    CHECK(min_gap >= 3000);
    CHECK(shift == 0);

    // одинаковые метки подряд
    DtsSmoother same(1000);
    same.shift(5);
    CHECK(same.shift(5) == 1);
    CHECK(same.shift(5) == 2);
}

// Файл без строки в базе удаляется, только если видео в нём нет: ошибка здесь стоит архива
void test_probe_file() {
    const std::string dir = "/tmp/probe_test_" + std::to_string(getpid());
    const auto sh = [&](const std::string& cmd) { return std::system(("cd " + dir + " && " + cmd).c_str()) == 0; };
    std::system(("mkdir -p " + dir).c_str());
    // так же, как пишет SegmentWriter: фрагментами, без длительности в заголовке
    CHECK(sh("ffmpeg -v error -f lavfi -i testsrc=s=320x180:r=10:d=12 -f lavfi -i sine=d=12 -c:v libx264 -g 20 "
             "-c:a aac -movflags +frag_keyframe+empty_moov+default_base_moof+delay_moov ok.mp4"));
    CHECK(sh("head -c $(($(stat -c %s ok.mp4) * 2 / 3)) ok.mp4 > cut.mp4"));
    CHECK(sh("head -c 200 ok.mp4 > stub.mp4 && : > empty.mp4"));

    const auto probe = [&](const char* name) {
        media::VideoInfo info;
        const int rc = media::probe_file(dir + "/" + name, info, true);
        return rc == 0 ? info.duration : -1.0;
    };
    CHECK(probe("ok.mp4") > 11 && probe("ok.mp4") < 13);
    CHECK(probe("cut.mp4") > 5 && probe("cut.mp4") < 11);  // отключили питание
    CHECK(probe("stub.mp4") <= 0);
    CHECK(probe("empty.mp4") <= 0);

    // опорный кадр раз в 2 с, а фрагменты короче, как у камер с H.264+
    CHECK(sh("ffmpeg -v error -i ok.mp4 -c copy -movflags +frag_keyframe+empty_moov+default_base_moof+delay_moov "
             "-frag_duration 500000 short.mp4"));
    for (const char* name : {"/ok.mp4", "/short.mp4"}) {
        CHECK(std::abs(media::keyframe_before(dir + name, 5.3) - 4) < 0.15);
        CHECK(std::abs(media::keyframe_before(dir + name, 6.2) - 6) < 0.15);
        CHECK(media::keyframe_before(dir + name, 0.5) < 0.15);
    }
    CHECK(media::keyframe_before(dir + "/empty.mp4", 3) == 3);  // нечитаемый файл: как просили

    // опорный кадр в 2.333333 с: просмотр обязан начаться с него, а не с предыдущего
    CHECK(sh("ffmpeg -v error -f lavfi -i testsrc=s=320x180:r=30:d=6 -c:v libx264 -g 70 -sc_threshold 0 "
             "-movflags +frag_keyframe+empty_moov+default_base_moof+delay_moov third.mp4"));
    const double key = media::keyframe_before(dir + "/third.mp4", 2.5);
    CHECK(key > 2.3 && key < 2.4);
    media::ArchiveRange third;
    third.parts = {{dir + "/third.mp4", key, 3.3, 0, 6, 0}};
    CHECK(media::render(third, dir + "/list.txt", {dir + "/out.mp4"}, 30, "test"));
    CHECK(probe("out.mp4") > 0.7 && probe("out.mp4") < 1.3);

    // Склейка целого файла и куска: звук без дыр и до самого конца. Внутри фрагмента он лежит
    // после видео, и на границе ffmpeg бросал его недочитанным
    CHECK(sh("ffmpeg -v error -f lavfi -i testsrc=s=320x180:r=10:d=6 -f lavfi -i sine=d=6 -c:v libx264 -bf 0 -g 20 "
             "-c:a aac -movflags +frag_keyframe+empty_moov+default_base_moof+delay_moov av.mp4"));
    CHECK(std::abs(probe("av.mp4") - 6) < 0.01);  // вместе с последним кадром
    media::ArchiveRange joint;
    joint.parts = {{dir + "/av.mp4", 0, probe("av.mp4"), 0, 6, 0}, {dir + "/av.mp4", 0, 3.7, 0, 6, 0}};
    CHECK(media::render(joint, dir + "/list.txt", {dir + "/joint.mp4"}, 30, "test"));
    double ends[2] = {0, 0}, sound = 0, hole = 0;
    AVFormatContext* in = nullptr;
    if (avformat_open_input(&in, (dir + "/joint.mp4").c_str(), nullptr, nullptr) == 0) {
        AVPacket* pkt = av_packet_alloc();
        while (av_read_frame(in, pkt) >= 0) {
            const AVStream* st = in->streams[pkt->stream_index];
            const bool audio = st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO;
            const double at = static_cast<double>(pkt->dts) * av_q2d(st->time_base);
            // конец пакета не годится: mp4 растягивает последний перед дырой до следующего
            if (audio) hole = std::max(hole, at - std::exchange(sound, at));
            ends[audio] = at + static_cast<double>(pkt->duration) * av_q2d(st->time_base);
            av_packet_unref(pkt);
        }
        av_packet_free(&pkt);
        avformat_close_input(&in);
    }
    CHECK(hole < 0.1);
    CHECK(std::abs(ends[0] - 9.7) < 0.1 && std::abs(ends[1] - 9.7) < 0.1);

    // База молчит, и какие имена заняты, не спросить: обычное имя может принадлежать видео
    // с неподключённого диска
    if (avformat_open_input(&in, (dir + "/ok.mp4").c_str(), nullptr, nullptr) == 0) {
        db::Database down("");
        SegmentWriter writer(down, dir + "/rec");
        for (int i = 0; i < 2; ++i) CHECK(writer.open(in, 0, -1, 0));
        std::set<std::string> names;
        // рядом на миг появляется .check, которым рекордер проверяет диск
        for (const auto& f : std::filesystem::recursive_directory_iterator(dir + "/rec"))
            if (f.path().extension() == ".mp4") names.insert(std::filesystem::relative(f, dir + "/rec").generic_string());
        CHECK(!names.empty());
        for (const auto& name : names) CHECK(storage::is_segment(name) && name.find('_') != std::string::npos);
        writer.close();
        avformat_close_input(&in);
    }

    media::VideoInfo info;
    CHECK(media::probe_file(dir + "/ok.mp4", info) == 0 && info.format == "h264 320x180 aac 44100/1");
    std::system(("rm -rf " + dir).c_str());
}

void test_limit_bytes() {
    const auto make = [] {
        media::ArchiveRange r;
        r.parts = {{"a", 10, 110, 1000, 300, 100}, {"b", 0, 100, 1200, 100, 200}};
        return r;
    };
    auto r = make();
    r.limit_bytes(300);  // влезает целиком
    CHECK(r.parts.size() == 2 && r.next_wall == 0);

    r = make();
    r.limit_bytes(200);  // половина второго куска
    CHECK(r.parts.size() == 2 && r.parts[1].out == 50 && r.next_wall == 1250 && r.bytes() == 200);

    r = make();
    r.limit_bytes(50);  // половина первого, он начинается не с нуля
    CHECK(r.parts.size() == 1 && r.parts[0].out == 60 && r.next_wall == 1050);

    r = make();
    r.next_wall = 1300;  // дальше другой формат, но обрезали раньше
    r.limit_bytes(100);  // ровно первый кусок: огрызок второго не нужен
    CHECK(r.parts.size() == 1 && r.parts[0].out == 110 && r.next_wall == 1200);
}

void test_dates() {
    CHECK(api::clean_username("  Ваня ") == "Ваня");
    CHECK(api::clean_username(" \t").empty());
    std::string longest;
    for (int i = 0; i < 64; ++i) longest += "я";
    CHECK(api::clean_username(longest) == longest);
    CHECK(api::clean_username(longest + "я").empty());

    CHECK(api::valid_date_str("2026-02-28"));
    CHECK(api::valid_date_str("2028-02-29"));
    for (const char* bad : {"2026-02-29", "2026-13-01", "2026-00-10", "2026-1-1", "", "2026-01-0a", "1999-01-01"})
        CHECK(!api::valid_date_str(bad));

    const auto period = [](const std::string& q) {
        crow::request r;
        r.url_params = crow::query_string("/x?" + q);
        return api::period(r).has_value();
    };
    CHECK(period("from=1700000000000&to=1700000100000"));
    CHECK(!period("from=1700000100000&to=1700000000000"));  // конец раньше начала
    CHECK(!period("from=1700000000000&to=1800000000000"));  // больше 32 дней
    CHECK(!period("from=1700000000000"));
    CHECK(!period("from=abc&to=1700000100000"));
    CHECK(!period("from=99999999999999999999&to=99999999999999999999"));
}
}  // namespace

int main() {
    std::setbuf(stdout, nullptr);  // при падении не потерять, что уже проверено
    test_motion();
    test_rtsp();
    test_onvif_profiles();
    test_onvif_vendors();
    test_connection_sharing();
    test_camera_reload();
    test_segment_names();
    test_segment_index();
    test_live_config();
    test_live_clock();
    test_packet_tap();
    test_audio_gaps();
    test_dts();
    test_probe_file();
    test_crypto();
    test_process();
    test_limit_bytes();
    test_dates();
    std::printf("unit: %d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
