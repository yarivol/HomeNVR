#pragma once
#include <string>

namespace media {

// Видео уходит в браузер без перекодирования, а другие кодеки (MJPEG, MPEG-4)
// он не играет: вместо картинки был бы чёрный экран без объяснений
inline bool browser_plays(const std::string& codec) { return codec == "h264" || codec == "hevc"; }

inline std::string codec_title(const std::string& codec) {
    if (codec == "mjpeg") return "MJPEG";
    if (codec == "mpeg4") return "MPEG-4";
    return codec;
}

}  // namespace media
