#pragma once
// Минимальный ONVIF-клиент (ТЗ §27): device info, профили, RTSP URI.
// Реализован ровно то, что нужно системе — полный ONVIF не цель.
#include <optional>
#include <string>
#include <vector>

struct OnvifDeviceInfo {
    std::string manufacturer;
    std::string model;
    std::string firmware;
    std::string serial;
};

struct OnvifProfile {
    std::string name;
    std::string token;
    std::string vec_token;   // token VideoEncoderConfiguration этого профиля
    std::string encoding;    // H264 / JPEG / MPEG4; H.265 старые камеры не указывают
    int width = 0;
    int height = 0;
    int bitrate = 0;
};

// Оставляет профили, которые годятся для записи и просмотра, самый крупный первым, а из
// одинаковых по размеру тот, у которого выше битрейт. Камеры отдают их в любом порядке,
// вперемешку с MJPEG и профилями без видео.
void arrange_profiles(std::vector<OnvifProfile>& profiles);

// Текущая конфигурация видеокодировщика (ТЗ §29, §45)
struct VideoEncoderConfig {
    std::string token;        // config token (обязателен для Set)
    std::string encoding;     // H264 / H265 / JPEG
    int width = 0;
    int height = 0;
    int quality = 0;
    int fps = 0;              // FrameRateLimit
    int bitrate_kbps = 0;     // BitrateLimit
    std::string raw_xml;      // готовый элемент <trt:Configuration> для полного resend при Set
};

// Доступные варианты настроек (GetVideoEncoderConfigurationOptions)
struct VideoEncoderOptions {
    std::vector<std::pair<int, int>> resolutions;  // width x height
    int fps_min = 0, fps_max = 0;
    int bitrate_min = 0, bitrate_max = 0;          // kbps
    int quality_min = 0, quality_max = 0;
};

class OnvifClient {
public:
    OnvifClient(std::string ip, int port, std::string username, std::string password);

    bool get_device_information(OnvifDeviceInfo& out);
    // от самого крупного кадра к самому мелкому, включая профили без адреса
    bool get_profiles(std::vector<OnvifProfile>& out);
    bool get_stream_uri(const std::string& profile_token, std::string& out_uri);

    // Видео-настройки (ТЗ §29): чтение текущей конфигурации, опций и запись.
    // set — шлёт ПОЛНУЮ конфигурацию (ONVIF требует), изменённые поля подставлены.
    bool get_video_encoder_config(const std::string& profile_token, VideoEncoderConfig& out);
    bool get_video_encoder_options(const std::string& profile_token, const std::string& config_token,
                                   const std::string& encoding, VideoEncoderOptions& out);
    bool set_video_encoder_config(const VideoEncoderConfig& cfg);

    // хотя бы один запрос отклонён из-за логина или пароля
    bool rejected() const { return rejected_; }

private:
    // SOAP-запрос с WS-Security UsernameToken (PasswordDigest)
    std::string request(const std::string& url, const std::string& body);
    // HTTP POST готового конверта; nullopt — камера не на связи
    std::optional<std::string> send(const std::string& url, const std::string& envelope);
    void sync_clock();
    // Камера может сообщать о себе адрес, по которому её не достать (сменился IP,
    // проброшен порт). Хост из настроек точно рабочий, поэтому он пробуется первым
    std::string pick_media_url(const std::string& reported);
    std::string pick_stream_url(const std::string& reported) const;
    // URL media-сервиса из GetCapabilities (кэшируется)
    bool resolve_media_url();
    std::string build_envelope(const std::string& body) const;

    std::string ip_;
    int port_;
    std::string username_;
    std::string password_;
    std::string device_url_;
    std::string media_url_;
    long long clock_offset_ = 0;  // часы камеры минус наши, сек
    bool clock_synced_ = false;
    bool reachable_ = true;
    bool rejected_ = false;
};
