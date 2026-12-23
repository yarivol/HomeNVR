-- HomeNVR — миграция 003: индексы для большого архива.
-- За полгода набирается четверть миллиона записей. Без индексов поиск по имени файла
-- и удаление старого видео каждый раз перебирали таблицу целиком.

CREATE INDEX IF NOT EXISTS idx_recordings_file_path ON recordings (file_path);
CREATE INDEX IF NOT EXISTS idx_motion_events_recording ON motion_events (recording_id);
