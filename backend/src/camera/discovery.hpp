#pragma once
// Автонастройка камеры (ТЗ §27): по IP/логину/паролю находит через ONVIF
// адреса основного и дополнительного потоков.
#include <optional>
#include <string>

#include "../db/database.hpp"
#include "onvif_client.hpp"

namespace discovery {

struct Stream {
    std::string url;  // без логина и пароля
    int width = 0, height = 0;
};

struct Result {
    bool onvif = false;
    bool rejected = false;  // потоков нет, потому что не подошёл логин или пароль
    OnvifDeviceInfo device;
    std::vector<OnvifProfile> profiles;
    std::optional<Stream> main, sub;
};

std::optional<Stream> resolve(OnvifClient& onvif, const OnvifProfile& profile);

Result find_streams(const std::string& ip, int port, const std::string& user, const std::string& pass);

// Записывает (или удаляет, если url пуст) RTSP-адрес профиля
void save_url(pqxx::work& w, const std::string& key_hex, bool is_sub, const std::string& url,
              int width = 0, int height = 0);

// Всё, что известно о камере, одной строкой. Поиск идёт секунды, и камеру за это время могли
// настроить с другого устройства: найденное сохраняем, только если ничего не изменилось
std::string snapshot(pqxx::work& w);

// Сохраняет найденные потоки и сведения об устройстве
void save(pqxx::work& w, const std::string& key_hex, const Result& r, bool keep_sub = false);

}  // namespace discovery
