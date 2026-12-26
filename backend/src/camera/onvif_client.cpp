#include "onvif_client.hpp"

#include <curl/curl.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <pugixml.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <sstream>

#include "../common/crypto.hpp"
#include "rtsp_url.hpp"

namespace {

bool is_named(pugi::xml_node node, const char* local_name) {
    const char* name = node.name();
    const char* colon = std::strchr(name, ':');
    return std::strcmp(colon ? colon + 1 : name, local_name) == 0;
}

// Ищет первый узел с данным local-name (игнорируя namespace-префикс). Обход
// средствами pugixml, без рекурсии: ответ приходит из сети, и на глубокой
// вложенности рекурсия переполнила бы стек
pugi::xml_node find_node(pugi::xml_node root, const char* local_name) {
    return root.find_node([&](pugi::xml_node n) { return is_named(n, local_name); });
}

std::vector<pugi::xml_node> find_all(pugi::xml_node root, const char* local_name) {
    struct Walker : pugi::xml_tree_walker {
        const char* name = nullptr;
        std::vector<pugi::xml_node> found;
        bool for_each(pugi::xml_node& n) override {
            if (is_named(n, name)) found.push_back(n);
            return true;
        }
    } walker;
    walker.name = local_name;
    root.traverse(walker);
    return std::move(walker.found);
}

std::string node_text(pugi::xml_node root, const char* local_name) {
    auto node = find_node(root, local_name);
    return node ? node.text().get() : "";
}

// Адреса некоторые камеры окружают пробелами и переводами строк
std::string node_url(pugi::xml_node root, const char* local_name) {
    const std::string s = node_text(root, local_name);
    const auto from = s.find_first_not_of(" \t\r\n");
    return from == std::string::npos ? "" : s.substr(from, s.find_first_of(" \t\r\n", from) - from);
}

// Названия дешёвые камеры отдают и не в UTF-8, а база и JSON другого не примут:
// непонятные байты заменяем на '?'
std::string node_title(pugi::xml_node root, const char* local_name) {
    std::string s = node_text(root, local_name);
    for (size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        const size_t len = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xF0 && c < 0xF5 ? 4 : 0;
        bool ok = len > 0 && i + len <= s.size();
        for (size_t k = 1; ok && k < len; ++k) ok = (static_cast<unsigned char>(s[i + k]) & 0xC0) == 0x80;
        if (ok && len > 2) {  // лишняя длина, суррогаты и всё, что больше U+10FFFF
            const auto next = static_cast<unsigned char>(s[i + 1]);
            ok = !(c == 0xE0 && next < 0xA0) && !(c == 0xED && next >= 0xA0) && !(c == 0xF0 && next < 0x90) &&
                 !(c == 0xF4 && next >= 0x90);
        }
        if (!ok) s[i] = '?';
        i += ok ? len : 1;
    }
    return s;
}

constexpr const char* kMediaNs = "http://www.onvif.org/ver10/media/wsdl";
constexpr const char* kGetProfiles = "<trt:GetProfiles xmlns:trt=\"http://www.onvif.org/ver10/media/wsdl\"/>";

// Самые длинные ответы (профили, варианты настроек) занимают десятки килобайт
constexpr size_t kMaxResponse = 4 * 1024 * 1024;

size_t curl_write(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    if (out->size() + size * nmemb > kMaxResponse) return 0;  // curl прервёт приём
    out->append(ptr, size * nmemb);
    return size * nmemb;
}

// L5 аудита: значения, вставляемые в SOAP-XML (username, токены профилей),
// экранируем — иначе спецсимволы ломают разметку / дают XML-инъекцию
std::string xml_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        switch (c) {
            case '&':  out += "&amp;";  break;
            case '<':  out += "&lt;";   break;
            case '>':  out += "&gt;";   break;
            case '\"': out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default:   out += c;
        }
    }
    return out;
}

bool can_connect(const std::string& host_port) {
    CURL* curl = curl_easy_init();
    if (!curl) return false;
    curl_easy_setopt(curl, CURLOPT_URL, ("http://" + host_port).c_str());
    curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 1L);
    curl_easy_setopt(curl, CURLOPT_NOPROXY, "*");  // камера в локальной сети, прокси из Docker ей не нужен
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 3L);
    const bool ok = curl_easy_perform(curl) == CURLE_OK;
    curl_easy_cleanup(curl);
    return ok;
}

}  // namespace

void arrange_profiles(std::vector<OnvifProfile>& profiles) {
    // если подходящих не осталось, лучше взять хоть что-то
    const auto keep = [&](auto&& good) {
        if (std::any_of(profiles.begin(), profiles.end(), good))
            std::erase_if(profiles, [&](const OnvifProfile& p) { return !good(p); });
    };
    keep([](const OnvifProfile& p) { return p.width > 0 && p.height > 0; });
    keep([](const OnvifProfile& p) { return p.encoding != "JPEG" && p.encoding != "MPEG4"; });
    std::stable_sort(profiles.begin(), profiles.end(), [](const OnvifProfile& a, const OnvifProfile& b) {
        return std::pair(a.width * a.height, a.bitrate) > std::pair(b.width * b.height, b.bitrate);
    });
}

OnvifClient::OnvifClient(std::string ip, int port, std::string username, std::string password)
    : ip_(std::move(ip)),
      port_(port),
      username_(std::move(username)),
      password_(std::move(password)),
      device_url_("http://" + ip_ + ":" + std::to_string(port_) + "/onvif/device_service") {}

bool OnvifClient::get_device_information(OnvifDeviceInfo& out) {
    const std::string resp = request(device_url_, "<tds:GetDeviceInformation xmlns:tds=\"http://www.onvif.org/ver10/device/wsdl\"/>");
    if (resp.empty()) return false;

    pugi::xml_document doc;
    if (!doc.load_string(resp.c_str())) return false;

    out.manufacturer = node_title(doc, "Manufacturer");
    out.model        = node_title(doc, "Model");
    out.firmware     = node_title(doc, "FirmwareVersion");
    out.serial       = node_title(doc, "SerialNumber");
    spdlog::info("onvif device: {} {}", out.manufacturer, out.model);
    return !out.manufacturer.empty() || !out.model.empty();
}

bool OnvifClient::get_profiles(std::vector<OnvifProfile>& out) {
    if (!resolve_media_url()) return false;

    const std::string resp = request(media_url_, kGetProfiles);
    if (resp.empty()) return false;

    pugi::xml_document doc;
    if (!doc.load_string(resp.c_str())) return false;

    for (auto& profile : find_all(doc, "Profiles")) {
        OnvifProfile p;
        p.name  = node_title(profile, "Name");
        p.token = profile.attribute("token").value();
        if (auto vec = find_node(profile, "VideoEncoderConfiguration")) {
            p.vec_token = vec.attribute("token").value();
            p.encoding = node_text(vec, "Encoding");
            p.bitrate = find_node(vec, "BitrateLimit").text().as_int();
        }
        if (auto res = find_node(profile, "Resolution")) {
            p.width  = find_node(res, "Width").text().as_int();
            p.height = find_node(res, "Height").text().as_int();
        }
        out.push_back(std::move(p));
    }
    arrange_profiles(out);
    spdlog::info("onvif profiles: {}", out.size());
    return !out.empty();
}

bool OnvifClient::get_stream_uri(const std::string& profile_token, std::string& out_uri) {
    if (!resolve_media_url()) return false;

    const std::string tok = xml_escape(profile_token);
    const std::string body =
        "<trt:GetStreamUri xmlns:trt=\"http://www.onvif.org/ver10/media/wsdl\">"
        "<trt:StreamSetup>"
        "<tt:Stream xmlns:tt=\"http://www.onvif.org/ver10/schema\">RTP-Unicast</tt:Stream>"
        "<tt:Transport xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
        "<tt:Protocol>RTSP</tt:Protocol></tt:Transport>"
        "</trt:StreamSetup>"
        "<trt:ProfileToken>" + tok + "</trt:ProfileToken>"
        "</trt:GetStreamUri>";

    const std::string resp = request(media_url_, body);
    if (resp.empty()) return false;

    pugi::xml_document doc;
    if (!doc.load_string(resp.c_str())) return false;

    out_uri = pick_stream_url(node_url(doc, "Uri"));
    return !out_uri.empty();
}

bool OnvifClient::get_video_encoder_config(const std::string& profile_token, VideoEncoderConfig& out) {
    if (!resolve_media_url()) return false;

    pugi::xml_document profiles, doc;
    if (!profiles.load_string(request(media_url_, kGetProfiles).c_str())) return false;
    pugi::xml_node own;  // кодировщик, как он описан в самом профиле
    for (const auto& p : find_all(profiles, "Profiles"))
        if (profile_token == p.attribute("token").value()) {
            own = find_node(p, "VideoEncoderConfiguration");
            break;
        }
    const std::string own_token = own.attribute("token").value();
    if (!doc.load_string(request(media_url_,
            "<trt:GetVideoEncoderConfigurations xmlns:trt=\"http://www.onvif.org/ver10/media/wsdl\"/>").c_str()))
        doc.reset();  // оборванный ответ: половину настроек камере возвращать нельзя

    // не все камеры говорят, какой кодировщик у профиля; угадывать можно, только если он один
    const auto configs = find_all(doc, "Configurations");
    pugi::xml_node cfg;
    for (const auto& c : configs)
        if (own_token.empty() ? configs.size() == 1 : own_token == c.attribute("token").value()) cfg = c;
    if (!cfg) cfg = own;  // а часть камер не отдаёт их списком
    if (!cfg) return false;

    out.token    = cfg.attribute("token").value();
    out.encoding = node_text(cfg, "Encoding");
    out.quality  = static_cast<int>(std::atof(node_text(cfg, "Quality").c_str()));
    if (auto res = find_node(cfg, "Resolution")) {
        out.width  = find_node(res, "Width").text().as_int();
        out.height = find_node(res, "Height").text().as_int();
    }
    if (auto rc = find_node(cfg, "RateControl")) {
        out.fps          = find_node(rc, "FrameRateLimit").text().as_int();
        out.bitrate_kbps = find_node(rc, "BitrateLimit").text().as_int();
    }

    // при Set нужно вернуть ПОЛНУЮ конфигурацию. Готовим сразу элемент
    // запроса: в ответе это <trt:Configurations>, а Set ждёт
    // <trt:Configuration>; префиксы (tt: и др.) объявлены на конверте
    // ответа — без переноса xmlns запрос был бы невалидным XML
    pugi::xml_document tmp;
    auto node = tmp.append_copy(cfg);
    node.set_name("trt:Configuration");
    for (pugi::xml_node up = cfg; up; up = up.parent())
        for (const auto& attr : up.attributes())
            if (std::strncmp(attr.name(), "xmlns", 5) == 0 && !node.attribute(attr.name()))
                node.append_attribute(attr.name()).set_value(attr.value());
    if (!node.attribute("xmlns:trt")) node.append_attribute("xmlns:trt");
    node.attribute("xmlns:trt").set_value(kMediaNs);
    std::ostringstream oss;
    node.print(oss, "", pugi::format_raw);
    out.raw_xml = oss.str();
    spdlog::info("onvif video config: {}x{} fps={} bitrate={} kbps ({})",
                 out.width, out.height, out.fps, out.bitrate_kbps, out.encoding);
    return !out.token.empty();
}

bool OnvifClient::get_video_encoder_options(const std::string& profile_token,
                                            const std::string& config_token,
                                            const std::string& encoding, VideoEncoderOptions& out) {
    if (!resolve_media_url()) return false;

    const std::string body =
        "<trt:GetVideoEncoderConfigurationOptions xmlns:trt=\"http://www.onvif.org/ver10/media/wsdl\">"
        "<trt:ConfigurationToken>" + xml_escape(config_token) + "</trt:ConfigurationToken>"
        "<trt:ProfileToken>" + xml_escape(profile_token) + "</trt:ProfileToken>"
        "</trt:GetVideoEncoderConfigurationOptions>";

    const std::string resp = request(media_url_, body);
    if (resp.empty()) return false;

    pugi::xml_document doc;
    if (!doc.load_string(resp.c_str())) return false;

    // Варианты перечислены отдельно для каждого кодека, и первым идёт JPEG: без
    // разбора по кодеку предлагались бы чужие разрешения и частота. Битрейт лежит
    // во втором блоке с тем же именем, внутри Extension
    std::vector<pugi::xml_node> sections;
    if (!encoding.empty()) sections = find_all(doc, encoding.c_str());
    // для H.265 в этой версии ONVIF раздела нет, ближе всего к нему H.264
    if (sections.empty()) sections = find_all(doc, "H264");
    if (sections.empty()) sections.push_back(doc);

    // поддерживаемые разрешения
    for (const auto& section : sections)
        for (auto& res : find_all(section, "ResolutionsAvailable")) {
            const std::pair size{find_node(res, "Width").text().as_int(), find_node(res, "Height").text().as_int()};
            if (size.first > 0 && size.second > 0 &&
                std::find(out.resolutions.begin(), out.resolutions.end(), size) == out.resolutions.end())
                out.resolutions.push_back(size);
        }
    // диапазоны FPS / битрейта / качества (IntRange: Min/Max)
    auto range = [&](const char* name) -> std::pair<int, int> {
        for (const auto& section : sections)
            if (auto fr = find_node(section, name))
                return {find_node(fr, "Min").text().as_int(), find_node(fr, "Max").text().as_int()};
        return {0, 0};
    };
    const auto fps_r = range("FrameRateRange");
    out.fps_min = fps_r.first; out.fps_max = fps_r.second;
    const auto br_r = range("BitrateRange");
    out.bitrate_min = br_r.first; out.bitrate_max = br_r.second;
    if (auto q = find_node(doc, "QualityRange")) {  // общий для всех кодеков
        out.quality_min = find_node(q, "Min").text().as_int();
        out.quality_max = find_node(q, "Max").text().as_int();
    }

    return !out.resolutions.empty() || out.fps_max > 0;
}

bool OnvifClient::set_video_encoder_config(const VideoEncoderConfig& cfg) {
    if (!resolve_media_url()) return false;
    if (cfg.raw_xml.empty()) return false;

    // модифицируем сохранённый XML конфигурации: подставляем новые значения
    pugi::xml_document doc;
    if (!doc.load_string(cfg.raw_xml.c_str())) return false;
    auto root = doc.first_child();

    auto set_child_int = [](pugi::xml_node parent, const char* local, int value) {
        // прежнее значение возвращаем камере, как она его написала: 30.0 или 4294967295
        const auto node = find_node(parent, local);
        if (node && node.text().as_int() != value) node.text().set(std::to_string(value).c_str());
    };
    if (auto res = find_node(root, "Resolution")) {
        set_child_int(res, "Width", cfg.width);
        set_child_int(res, "Height", cfg.height);
    }
    if (auto rc = find_node(root, "RateControl")) {
        set_child_int(rc, "FrameRateLimit", cfg.fps);
        set_child_int(rc, "BitrateLimit", cfg.bitrate_kbps);
    }
    // Quality не трогаем: это дробное число, в raw_xml оно уже есть как было

    std::ostringstream oss;
    root.print(oss, "", pugi::format_raw);

    const std::string body =
        "<trt:SetVideoEncoderConfiguration xmlns:trt=\"http://www.onvif.org/ver10/media/wsdl\">"
        + oss.str() +
        "<trt:ForcePersistence>true</trt:ForcePersistence>"
        "</trt:SetVideoEncoderConfiguration>";

    const std::string resp = request(media_url_, body);
    if (resp.empty()) return false;

    // SOAP fault или вовсе не ответ на запрос = камера отклонила изменение
    if (resp.find("SetVideoEncoderConfigurationResponse") == std::string::npos) {
        spdlog::warn("onvif set video config rejected by camera");
        return false;
    }
    spdlog::info("onvif video config set: {}x{} fps={} bitrate={} kbps",
                 cfg.width, cfg.height, cfg.fps, cfg.bitrate_kbps);
    return true;
}

bool OnvifClient::resolve_media_url() {
    if (!media_url_.empty()) return true;

    const std::string resp = request(device_url_, "<tds:GetCapabilities xmlns:tds=\"http://www.onvif.org/ver10/device/wsdl\"><tds:Category>Media</tds:Category></tds:GetCapabilities>");
    if (resp.empty()) return false;

    pugi::xml_document doc;
    if (!doc.load_string(resp.c_str())) return false;

    // просим только Media, но часть камер отдаёт весь список, и первый адрес в нём чужой
    const auto media = find_node(doc, "Media");
    media_url_ = node_url(media ? media : doc, "XAddr");
    if (media_url_.empty()) {
        // запасной вариант для камер, не отдающих capabilities
        media_url_ = "http://" + ip_ + ":" + std::to_string(port_) + "/onvif/media_service";
        spdlog::warn("onvif: capabilities empty, fallback media url");
    }
    media_url_ = pick_media_url(media_url_);
    return true;
}

std::string OnvifClient::pick_media_url(const std::string& reported) {
    const std::string at = rtsp::authority(reported);
    const auto colon = at.rfind(':');
    const bool same_host = at.substr(0, colon) == ip_;
    const std::string port = colon == std::string::npos ? "80" : at.substr(colon + 1);
    if (at.empty() || (same_host && port == std::to_string(port_))) return reported;

    const std::string own = rtsp::with_host(reported, ip_);
    std::string forwarded = own;  // порт снаружи может быть другим
    const std::string own_at = rtsp::authority(own);
    forwarded.replace(forwarded.find(own_at), own_at.size(), ip_ + ":" + std::to_string(port_));
    // открытого порта мало: за ним может оказаться роутер. Нужен ответ камеры
    // Адрес верный, а порт другой: у части камер медиа и правда на отдельном порту, поэтому
    // сначала верим камере
    for (const auto& url : same_host ? std::vector{own, forwarded} : std::vector{forwarded, own})
        if (request(url, kGetProfiles).find("GetProfilesResponse") != std::string::npos) return url;
    return reported;
}

std::string OnvifClient::pick_stream_url(const std::string& reported) const {
    const std::string at = rtsp::authority(reported);
    const auto colon = at.rfind(':');
    if (at.empty() || at.substr(0, colon) == ip_) return reported;
    const std::string port = colon == std::string::npos ? ":554" : at.substr(colon);
    return can_connect(ip_ + port) ? rtsp::with_host(reported, ip_) : reported;
}

// Камеры отвергают запросы, если их часы расходятся с нашими (а у камеры без
// NTP часы врут почти всегда). Время камеры отдаётся без авторизации.
void OnvifClient::sync_clock() {
    if (clock_synced_) return;
    clock_synced_ = true;
    const auto resp = send(device_url_,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\"><s:Body>"
        "<tds:GetSystemDateAndTime xmlns:tds=\"http://www.onvif.org/ver10/device/wsdl\"/>"
        "</s:Body></s:Envelope>");
    if (!resp) {
        reachable_ = false;
        return;
    }
    pugi::xml_document doc;
    if (!doc.load_string(resp->c_str())) return;
    const auto utc = find_node(doc, "UTCDateTime");
    if (!utc) return;
    auto num = [&](const char* name) { return find_node(utc, name).text().as_int(); };
    std::tm t{};
    t.tm_year = num("Year") - 1900;
    t.tm_mon = num("Month") - 1;
    t.tm_mday = num("Day");
    t.tm_hour = num("Hour");
    t.tm_min = num("Minute");
    t.tm_sec = num("Second");
    if (t.tm_year < 70) return;
    clock_offset_ = static_cast<long long>(timegm(&t)) - static_cast<long long>(std::time(nullptr));
    if (std::llabs(clock_offset_) > 60)
        spdlog::warn("onvif: часы камеры расходятся с сервером на {} с", clock_offset_);
}

std::string OnvifClient::build_envelope(const std::string& body) const {
    // WS-Security UsernameToken с PasswordDigest:
    // Digest = Base64( SHA1( nonce + created + password ) )
    unsigned char nonce[16];
    RAND_bytes(nonce, sizeof(nonce));

    char created[32];
    const std::time_t now = std::time(nullptr) + static_cast<std::time_t>(clock_offset_);
    // gmtime_r — потокобезопасно (OnvifClient создаётся per-request в потоках Crow)
    std::tm tm_buf{};
    std::strftime(created, sizeof(created), "%Y-%m-%dT%H:%M:%SZ", gmtime_r(&now, &tm_buf));

    std::string digest_input;
    digest_input.append(reinterpret_cast<char*>(nonce), sizeof(nonce));
    digest_input += created;
    digest_input += password_;

    unsigned char sha[SHA_DIGEST_LENGTH];
    SHA1(reinterpret_cast<const unsigned char*>(digest_input.data()), digest_input.size(), sha);

    const std::string nonce_b64  = crypto::base64_encode(nonce, sizeof(nonce));
    const std::string digest_b64 = crypto::base64_encode(sha, sizeof(sha));

    return
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\">"
        "<s:Header>"
        "<wsse:Security xmlns:wsse=\"http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-secext-1.0.xsd\">"
        "<wsse:UsernameToken>"
        "<wsse:Username>" + xml_escape(username_) + "</wsse:Username>"
        "<wsse:Password Type=\"http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-username-token-profile-1.0#PasswordDigest\">" +
            digest_b64 + "</wsse:Password>"
        "<wsse:Nonce>" + nonce_b64 + "</wsse:Nonce>"
        "<wsu:Created xmlns:wsu=\"http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-utility-1.0.xsd\">" +
            std::string(created) + "</wsu:Created>"
        "</wsse:UsernameToken>"
        "</wsse:Security>"
        "</s:Header>"
        "<s:Body>" + body + "</s:Body>"
        "</s:Envelope>";
}

std::string OnvifClient::request(const std::string& url, const std::string& body) {
    sync_clock();
    // камера не ответила даже на запрос времени — не ждём таймаут на каждом вызове
    if (!reachable_) return "";
    return send(url, build_envelope(body)).value_or("");
}

std::optional<std::string> OnvifClient::send(const std::string& url, const std::string& envelope) {
    CURL* curl = curl_easy_init();
    if (!curl) return std::nullopt;
    std::string response;

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, envelope.c_str());
    curl_easy_setopt(curl, CURLOPT_NOPROXY, "*");  // камера в локальной сети, прокси из Docker ей не нужен
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);  // таймауты DNS без SIGALRM — мы многопоточные
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/soap+xml; charset=utf-8");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);

    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    // Часть камер вместо WS-Security требует HTTP Digest. Включаем его только в
    // ответ на 401: с CURLAUTH_DIGEST curl сначала шлёт POST с пустым телом, и
    // обычная камера отвечает на него ошибкой разбора XML
    if (rc == CURLE_OK && status == 401 && !username_.empty()) {
        response.clear();
        curl_easy_setopt(curl, CURLOPT_HTTPAUTH, static_cast<long>(CURLAUTH_DIGEST));
        curl_easy_setopt(curl, CURLOPT_USERNAME, username_.c_str());
        curl_easy_setopt(curl, CURLOPT_PASSWORD, password_.c_str());
        rc = curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    }
    if (rc == CURLE_OK && (status == 401 || response.find("NotAuthorized") != std::string::npos)) rejected_ = true;
    if (rc != CURLE_OK) {
        spdlog::warn("onvif request failed: {}", curl_easy_strerror(rc));
        response.clear();
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    if (rc == CURLE_COULDNT_RESOLVE_HOST || rc == CURLE_COULDNT_CONNECT || rc == CURLE_OPERATION_TIMEDOUT)
        return std::nullopt;
    return response;
}
