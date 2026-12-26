#pragma once
// Настройки, по которым система работает прямо сейчас: адреса потоков камеры и system_settings.
// Лежат в памяти, и только здесь их сверяют с базой. Когда каждый модуль читал их сам, база,
// пропавшая сразу после сохранения, оставляла запись на прежних: выключенная камера писалась
// дальше, а очистка могла удалить архив, который просили не трогать.
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "../db/database.hpp"

class LiveConfig {
public:
    struct State {
        std::vector<std::string> camera;  // всё, от чего зависит подключение к камере
        std::string main_url, sub_url;    // пусто: камера не настроена или выключена
        std::map<std::string, std::string> settings;
    };
    // Кого касается изменение
    struct Changed {
        bool camera = false, recorder = false, motion = false;
    };
    static Changed compare(const State& before, const State& now);

    LiveConfig(db::Database& db, std::string key_hex);
    void set_on_change(std::function<void(const Changed&)> fn);

    // Перечитать из базы и применить то, что изменилось. Исключение: база не ответила
    Changed refresh() { return change({}); }
    // Сохранить и сразу применить. Новые настройки читаются в той же транзакции: иначе база, пропавшая
    // сразу после сохранения, ответила бы «Сохранено», а работало бы всё по-старому. Исключение: не сохранилось
    Changed change(const std::function<void(pqxx::work&)>& save);
    // Сверка с базой без исключений: она повторяется каждые несколько секунд
    Changed try_refresh();

    // Адрес потока с логином и паролем, его нельзя писать в лог. prefer_sub: второй поток, если он есть
    std::string camera_url(bool prefer_sub) const;
    std::string text(const std::string& key, const std::string& fallback) const;
    double number(const std::string& key, double fallback) const;
    bool flag(const std::string& key, bool fallback) const;

private:
    State read(const std::function<void(pqxx::work&)>& save);

    db::Database& db_;
    const std::string key_hex_;
    std::mutex refresh_mutex_;  // сверка по одной. Сами настройки в это время доступны
    std::function<void(const Changed&)> on_change_;
    bool warned_ = false;  // ключ шифрования не подходит

    mutable std::mutex mutex_;
    State state_;
};
