// Модульные тесты без внешних зависимостей: чистая логика, которую сложно
// проверить через API. Сборка: cmake -DHOMENVR_TESTS=ON, запуск: unit-tests
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <opencv2/imgproc.hpp>
#include <string>
#include <thread>

#include "../src/api/common.hpp"
#include "../src/camera/onvif_client.hpp"
#include "../src/camera/rtsp_url.hpp"
#include "../src/common/crypto.hpp"
#include "../src/common/process.hpp"
#include "../src/media/archive_range.hpp"
#include "../src/motion/motion_analyzer.hpp"
#include "../src/recorder/dts_smoother.hpp"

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
    CHECK(order({jpeg, small, empty, big, huge_jpeg}) == "BS");  // MJPEG и пустые не годятся
    CHECK(order({jpeg}) == "J");                                 // но лучше, чем ничего
    CHECK(order({empty}) == "E");
    CHECK(order({}).empty());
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
    test_motion();
    test_rtsp();
    test_onvif_profiles();
    test_dts();
    test_probe_file();
    test_crypto();
    test_process();
    test_limit_bytes();
    test_dates();
    std::printf("unit: %d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
