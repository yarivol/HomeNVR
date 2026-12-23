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

// Ищет первый узел с данным local-name (игнорируя namespace-префикс)
pugi::xml_node find_node(pugi::xml_node root, const char* local_name) {
    for (pugi::xml_node node : root.children()) {
        const char* name = node.name();
        const char* colon = std::strchr(name, ':');
        const char* local = colon ? colon + 1 : name;
        if (std::strcmp(local, local_name) == 0) return node;
        if (auto found = find_node(node, local_name)) return found;
    }
    return {};
}

std::vector<pugi::xml_node> find_all(pugi::xml_node root, const char* local_name) {
    std::vector<pugi::xml_node> out;
    for (pugi::xml_node node : root.children()) {
        const char* name = node.name();
        const char* colon = std::strchr(name, ':');
        const char* local = colon ? colon + 1 : name;
        if (std::strcmp(local, local_name) == 0) out.push_back(node);
        auto nested = find_all(node, local_name);
        out.insert(out.end(), nested.begin(), nested.end());
    }
    return out;
}

std::string node_text(pugi::xml_node root, const char* local_name) {
    auto node = find_node(root, local_name);
    return node ? node.text().get() : "";
}

constexpr const char* kMediaNs = "http://www.onvif.org/ver10/media/wsdl";
constexpr const char* kGetProfiles = "<trt:GetProfiles xmlns:trt=\"http://www.onvif.org/ver10/media/wsdl\"/>";

size_t curl_write(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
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
        return a.width * a.height > b.width * b.height;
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

    out.manufacturer = node_text(doc, "Manufacturer");
    out.model        = node_text(doc, "Model");
    out.firmware     = node_text(doc, "FirmwareVersion");
    out.serial       = node_text(doc, "SerialNumber");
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
        p.name  = node_text(profile, "Name");
        p.token = profile.attribute("token").value();
        if (auto vec = find_node(profile, "VideoEncoderConfiguration")) {
            p.vec_token = vec.attribute("token").value();
            p.encoding = node_text(vec, "Encoding");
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

    out_uri = pick_stream_url(node_text(doc, "Uri"));
    return !out_uri.empty();
}

bool OnvifClient::get_video_encoder_config(const std::string& profile_token, VideoEncoderConfig& out) {
    if (!resolve_media_url()) return false;

    // узнаём token encoder-конфигурации нужного профиля
    std::vector<OnvifProfile> profiles;
    if (!get_profiles(profiles)) return false;
    std::string vec_token;
    for (const auto& p : profiles)
        if (p.token == profile_token) { vec_token = p.vec_token; break; }

    const std::string resp = request(media_url_,
        "<trt:GetVideoEncoderConfigurations xmlns:trt=\"http://www.onvif.org/ver10/media/wsdl\"/>");
    if (resp.empty()) return false;

    pugi::xml_document doc;
    if (!doc.load_string(resp.c_str())) return false;

    for (auto& cfg : find_all(doc, "Configurations")) {
        if (!vec_token.empty() && vec_token != cfg.attribute("token").value()) continue;

        out.token    = cfg.attribute("token").value();
        out.encoding = node_text(cfg, "Encoding");
        out.quality  = static_cast<int>(node_text(cfg, "Quality").empty()
                                            ? 0 : std::atof(node_text(cfg, "Quality").c_str()));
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
    return false;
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
        if (auto node = find_node(parent, local))
            node.text().set(std::to_string(value).c_str());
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

    // SOAP fault = камера отклонила изменение
    if (resp.find("Fault") != std::string::npos) {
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

    media_url_ = node_text(doc, "XAddr");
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
    if (at.empty() || at.substr(0, at.rfind(':')) == ip_) return reported;

    const std::string own = rtsp::with_host(reported, ip_);
    std::string forwarded = own;  // порт снаружи может быть другим
    const std::string own_at = rtsp::authority(own);
    forwarded.replace(forwarded.find(own_at), own_at.size(), ip_ + ":" + std::to_string(port_));
    // открытого порта мало: за ним может оказаться роутер. Нужен ответ камеры
    for (const auto& url : {forwarded, own})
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
    const std::string resp = send(device_url_,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\"><s:Body>"
        "<tds:GetSystemDateAndTime xmlns:tds=\"http://www.onvif.org/ver10/device/wsdl\"/>"
        "</s:Body></s:Envelope>");
    if (resp.empty()) {
        reachable_ = false;
        return;
    }
    pugi::xml_document doc;
    if (!doc.load_string(resp.c_str())) return;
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
    return send(url, build_envelope(body));
}

std::string OnvifClient::send(const std::string& url, const std::string& envelope) {
    CURL* curl = curl_easy_init();
    if (!curl) return "";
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
    }
    if (rc != CURLE_OK) {
        spdlog::warn("onvif request failed: {}", curl_easy_strerror(rc));
        response.clear();
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return response;
}
