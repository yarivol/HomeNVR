#pragma once
// WebSocket-хаб: хранит подключения и рассылает события (ТЗ §41).
#include <crow.h>

#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

class WsHub {
public:
    // token — сессия, с которой подключились
    void add(crow::websocket::connection* conn, std::string token) {
        std::lock_guard lock(mutex_);
        conns_[conn] = std::move(token);
    }

    void remove(crow::websocket::connection* conn) {
        std::lock_guard lock(mutex_);
        conns_.erase(conn);
    }

    size_t size() const {
        std::lock_guard lock(mutex_);
        return conns_.size();
    }

    // event — имя события ("camera.connected"), payload — JSON-объект строкой
    void broadcast(const std::string& event, const std::string& payload = "{}") {
        const std::string msg = "{\"event\":\"" + event + "\",\"data\":" + payload + "}";
        std::lock_guard lock(mutex_);
        for (const auto& [conn, token] : conns_) conn->send_text(msg);
    }

    std::unordered_set<std::string> tokens() const {
        std::lock_guard lock(mutex_);
        std::unordered_set<std::string> out;
        for (const auto& [conn, token] : conns_) out.insert(token);
        return out;
    }

    // Человек вышел, его отключили или сменили ему пароль: события ему больше не положены
    void drop(const std::string& token) {
        std::lock_guard lock(mutex_);
        for (auto it = conns_.begin(); it != conns_.end();) {
            if (it->second != token) {
                ++it;
                continue;
            }
            it->first->close("session is over");
            it = conns_.erase(it);
        }
    }

private:
    mutable std::mutex mutex_;
    std::unordered_map<crow::websocket::connection*, std::string> conns_;
};
