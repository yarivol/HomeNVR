#include "discovery.hpp"

#include "../common/crypto.hpp"
#include "rtsp_url.hpp"

namespace discovery {

std::optional<Stream> resolve(OnvifClient& onvif, const OnvifProfile& profile) {
    std::string uri;
    if (!onvif.get_stream_uri(profile.token, uri) || !rtsp::valid_url(uri)) return std::nullopt;
    return Stream{rtsp::strip_credentials(uri), profile.width, profile.height};
}

Result find_streams(const std::string& ip, int port, const std::string& user, const std::string& pass) {
    Result res;
    if (ip.empty()) return res;
    OnvifClient onvif(ip, port, user, pass);
    res.onvif = onvif.get_device_information(res.device);
    // часть камер не отдаёт device info, но профили отдаёт — пробуем в любом случае
    if (!onvif.get_profiles(res.profiles)) {
        res.rejected = onvif.rejected();
        return res;
    }
    res.onvif = true;

    // запись — самый крупный профиль, движение и live — самый мелкий (ТЗ §73.3)
    // Выключенный профиль камера показывает в списке, но адреса не даёт: берём следующий
    auto first = res.profiles.begin();
    while (first != res.profiles.end() && !(res.main = resolve(onvif, *first))) ++first;
    if (!res.main) {
        res.rejected = onvif.rejected();
        return res;
    }
    for (auto last = res.profiles.end() - 1; last != first && !res.sub; --last) {
        res.sub = resolve(onvif, *last);
        if (res.sub && res.sub->url == res.main->url) res.sub.reset();
    }
    return res;
}

void save_url(pqxx::work& w, const std::string& key_hex, bool is_sub, const std::string& url,
              int width, int height) {
    w.exec_params("DELETE FROM camera_profiles WHERE camera_id=1 AND is_substream=$1", is_sub);
    if (url.empty()) return;
    w.exec_params(
        "INSERT INTO camera_profiles (camera_id, profile_name, is_substream, rtsp_url_encrypted, width, height) "
        "VALUES (1, $1, $2, $3, NULLIF($4, 0), NULLIF($5, 0))",
        is_sub ? "sub" : "main", is_sub, crypto::encrypt(url, key_hex), width, height);
}

std::string snapshot(pqxx::work& w) {
    return w.exec("SELECT COALESCE((SELECT c::text FROM camera c WHERE id=1), '') || "
                  "COALESCE((SELECT string_agg(p::text, ' ' ORDER BY id) FROM camera_profiles p), '')")[0][0]
        .as<std::string>();
}

void save(pqxx::work& w, const std::string& key_hex, const Result& r, bool keep_sub) {
    if (r.main) save_url(w, key_hex, false, r.main->url, r.main->width, r.main->height);
    if (r.main && !keep_sub)
        save_url(w, key_hex, true, r.sub ? r.sub->url : "", r.sub ? r.sub->width : 0,
                 r.sub ? r.sub->height : 0);
    if (r.onvif)
        w.exec_params("UPDATE camera SET manufacturer=$1, model=$2, updated_at=now() WHERE id=1",
                      r.device.manufacturer, r.device.model);
}

}  // namespace discovery
