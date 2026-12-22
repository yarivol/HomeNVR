#pragma once
// Работа с RTSP URL: логин и пароль камеры хранятся отдельно и подставляются
// в адрес только в момент подключения.
#include <cctype>
#include <cstdio>
#include <string>

namespace rtsp {

// только rtsp:// и rtsps:// — URL уходит в ffmpeg/libav (L6 аудита)
inline bool valid_url(const std::string& u) {
    return u.rfind("rtsp://", 0) == 0 || u.rfind("rtsps://", 0) == 0;
}

inline std::string percent_encode(const std::string& s) {
    std::string out;
    for (const unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~') {
            out += static_cast<char>(c);
        } else {
            char buf[4];
            std::snprintf(buf, sizeof(buf), "%%%02X", c);
            out += buf;
        }
    }
    return out;
}

// позиция '@', отделяющей user:pass от хоста; npos — credentials в URL нет
inline size_t userinfo_end(const std::string& url) {
    const auto scheme = url.find("://");
    if (scheme == std::string::npos) return std::string::npos;
    const auto path = url.find('/', scheme + 3);
    const auto at = url.rfind('@', path == std::string::npos ? std::string::npos : path);
    return at == std::string::npos || at < scheme + 3 ? std::string::npos : at;
}

inline std::string strip_credentials(const std::string& url) {
    const auto at = userinfo_end(url);
    if (at == std::string::npos) return url;
    return url.substr(0, url.find("://") + 3) + url.substr(at + 1);
}

// Подставляет логин/пароль, если в самом URL их нет
inline std::string with_credentials(const std::string& url, const std::string& user,
                                    const std::string& pass) {
    if (user.empty() || userinfo_end(url) != std::string::npos) return url;
    const auto scheme = url.find("://");
    if (scheme == std::string::npos) return url;
    return url.substr(0, scheme + 3) + percent_encode(user) + ":" + percent_encode(pass) + "@" +
           url.substr(scheme + 3);
}

}  // namespace rtsp
