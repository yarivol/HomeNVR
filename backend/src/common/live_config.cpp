#include "live_config.hpp"

#include <spdlog/spdlog.h>

#include <exception>
#include <utility>

#include "../camera/rtsp_url.hpp"
#include "crypto.hpp"

LiveConfig::LiveConfig(db::Database& db, std::string key_hex) : db_(db), key_hex_(std::move(key_hex)) {}

void LiveConfig::set_on_change(std::function<void(const Changed&)> fn) {
    std::lock_guard lock(refresh_mutex_);
    on_change_ = std::move(fn);
}

LiveConfig::State LiveConfig::read(const std::function<void(pqxx::work&)>& save) {
    struct Row {
        std::string ip, port, user, password, enabled, url;
        bool has_url, is_sub;
    };
    std::vector<Row> rows;
    State s;
    db_.tx([&](pqxx::work& w) {
        rows.clear();
        s = {};
        if (save) save(w);
        for (const auto& r : w.exec("SELECT c.ip_address, c.onvif_port::text, c.username, c.password_encrypted, "
                                    "c.enabled::text, COALESCE(p.rtsp_url_encrypted, ''), p.id IS NOT NULL, "
                                    "COALESCE(p.is_substream, false) "
                                    "FROM camera c LEFT JOIN camera_profiles p ON p.camera_id = c.id WHERE c.id = 1"))
            rows.push_back({r[0].as<std::string>(""), r[1].as<std::string>(""), r[2].as<std::string>(""),
                            r[3].as<std::string>(""), r[4].as<std::string>(""), r[5].as<std::string>(""),
                            r[6].as<bool>(), r[7].as<bool>()});
        // #>> '{}' — строка без кавычек JSON
        for (const auto& r : w.exec("SELECT key, COALESCE(value #>> '{}', '') FROM system_settings"))
            s.settings[r[0].as<std::string>()] = r[1].as<std::string>();
    });
    if (rows.empty()) return s;

    const Row& c = rows[0];
    const auto password = crypto::try_decrypt(c.password, key_hex_);
    std::string url[2];
    bool has[2] = {false, false}, readable = password.has_value();
    for (const auto& row : rows) {
        if (!row.has_url) continue;
        const auto plain = crypto::try_decrypt(row.url, key_hex_);
        has[row.is_sub] = true;
        url[row.is_sub] = plain.value_or("");
        readable = readable && plain;
    }
    if (!readable && !std::exchange(warned_, true))
        spdlog::error("camera: пароль и адреса потоков зашифрованы другим ключом (data/config/secret_key)");

    s.camera = {c.ip, c.port, c.user, password.value_or(""), c.enabled, url[0], url[1]};
    if (c.enabled != "true" || !password) return s;
    const auto ready = [&](const std::string& u) {
        return u.empty() ? std::string() : rtsp::with_credentials(u, c.user, *password);
    };
    s.main_url = ready(url[0]);
    s.sub_url = has[1] ? ready(url[1]) : s.main_url;
    return s;
}

LiveConfig::Changed LiveConfig::compare(const State& before, const State& now) {
    Changed c;
    c.camera = before.camera != now.camera || before.main_url != now.main_url || before.sub_url != now.sub_url;
    const auto differs = [&](const std::string& key) {
        const auto a = before.settings.find(key), b = now.settings.find(key);
        if (a == before.settings.end() || b == now.settings.end())
            return (a == before.settings.end()) != (b == now.settings.end());
        return a->second != b->second;
    };
    for (const char* key : {"recording_mode", "segment_duration_sec", "pre_buffer_sec", "motion_cooldown_sec"})
        c.recorder = c.recorder || differs(key);
    for (const auto* settings : {&before.settings, &now.settings})
        for (const auto& [key, value] : *settings)
            c.motion = c.motion || (key.rfind("motion_", 0) == 0 && differs(key));
    return c;
}

LiveConfig::Changed LiveConfig::change(const std::function<void(pqxx::work&)>& save) {
    std::lock_guard one(refresh_mutex_);
    State now = read(save);
    const Changed changed = compare(state_, now);  // state_ меняется только здесь
    {
        std::lock_guard lock(mutex_);
        state_ = std::move(now);
    }
    if (on_change_ && (changed.camera || changed.recorder || changed.motion)) on_change_(changed);
    return changed;
}

LiveConfig::Changed LiveConfig::try_refresh() {
    try {
        return refresh();
    } catch (const pqxx::broken_connection&) {  // о пропаже базы в логе уже есть
    } catch (const std::exception& e) {
        spdlog::error("settings: не прочитаны, действуют прежние: {}", e.what());
    }
    return {};
}

std::string LiveConfig::camera_url(bool prefer_sub) const {
    std::lock_guard lock(mutex_);
    return prefer_sub ? state_.sub_url : state_.main_url;
}

std::string LiveConfig::text(const std::string& key, const std::string& fallback) const {
    std::lock_guard lock(mutex_);
    const auto it = state_.settings.find(key);
    return it == state_.settings.end() ? fallback : it->second;
}

double LiveConfig::number(const std::string& key, double fallback) const {
    try {
        return std::stod(text(key, ""));
    } catch (const std::exception&) {
        return fallback;
    }
}

bool LiveConfig::flag(const std::string& key, bool fallback) const {
    const std::string value = text(key, "");
    return value.empty() ? fallback : value == "true";
}
