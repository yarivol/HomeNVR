#include "password_hash.hpp"

#include <argon2.h>
#include <openssl/rand.h>

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace auth {

namespace {
// Параметры argon2id: баланс безопасность/нагрузка для домашнего сервера
constexpr std::uint32_t kTimeCost   = 3;
constexpr std::uint32_t kMemoryKiB  = 64 * 1024;  // 64 МБ
constexpr std::uint32_t kThreads    = 2;
constexpr std::uint32_t kSaltLen    = 16;
constexpr std::uint32_t kHashLen    = 32;
constexpr size_t kEncodedLen        = 256;
}  // namespace

std::string hash_password(const std::string& password) {
    const auto length = std::count_if(password.begin(), password.end(), [](unsigned char c) {
        return (c & 0xC0) != 0x80;
    });
    if (length < 8)
        throw std::invalid_argument("Пароль слишком короткий (минимум 8 символов)");
    if (length > 128 || password.size() > kMaxPasswordBytes)
        throw std::invalid_argument("Пароль слишком длинный (максимум 128 символов)");

    unsigned char salt[kSaltLen];
    if (RAND_bytes(salt, kSaltLen) != 1)
        throw std::runtime_error("RAND_bytes failed");

    std::vector<char> encoded(kEncodedLen);
    const int rc = argon2id_hash_encoded(
        kTimeCost, kMemoryKiB, kThreads,
        password.data(), password.size(),
        salt, kSaltLen, kHashLen,
        encoded.data(), encoded.size());
    if (rc != ARGON2_OK)
        throw std::runtime_error(std::string("argon2 failed: ") + argon2_error_message(rc));

    return std::string(encoded.data());
}

bool verify_password(const std::string& encoded_hash, const std::string& password) {
    if (password.empty() || password.size() > kMaxPasswordBytes) return false;
    return argon2id_verify(encoded_hash.c_str(), password.data(), password.size()) == ARGON2_OK;
}

}  // namespace auth
