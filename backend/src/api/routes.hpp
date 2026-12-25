#pragma once
// Регистрация всех API-роутов (ТЗ §40).
// Каждый защищённый endpoint проверяет сессию и роль (ТЗ §67).
#include <crow.h>

#include <functional>

#include "../camera/camera_manager.hpp"
#include "../db/database.hpp"

class LiveConfig;
class StorageManager;
class SegmentRecorder;
class Exporter;
class LiveStream;

namespace api {

// После сохранения настроек вызывается LiveConfig::try_refresh: она переподключит всех, кого
// касается изменение. reload_streams — переподключить всех, хотя настройки прежние: сменился
// сам поток или камера только что начала принимать пароль.

void register_auth_routes(crow::SimpleApp& app, db::Database& db);
void register_setup_routes(crow::SimpleApp& app, db::Database& db, const std::string& key_hex,
                           LiveConfig& settings);
void register_camera_routes(crow::SimpleApp& app, db::Database& db, const std::string& key_hex,
                            CameraManager& cam, LiveStream& live, LiveConfig& settings,
                            const std::function<void()>& reload_streams);
void register_storage_routes(crow::SimpleApp& app, db::Database& db, StorageManager& storage,
                             const SegmentRecorder& recorder);
void register_events_routes(crow::SimpleApp& app, db::Database& db,
                            const std::string& thumbnails_path);
void register_stream_routes(crow::SimpleApp& app, db::Database& db, Exporter& exporter,
                            const SegmentRecorder& recorder,
                            const std::string& live_path, const std::string& hls_path,
                            const std::string& recordings_path);
void register_admin_routes(crow::SimpleApp& app, db::Database& db, LiveConfig& settings,
                           const std::string& logs_path);

}  // namespace api
