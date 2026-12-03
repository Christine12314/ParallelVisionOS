#include "parallelvision/sessions.hpp"

#include <array>
#include <cerrno>
#include <stdexcept>
#include <system_error>
#include <sys/random.h>

namespace pv {
namespace {

std::string new_token() {
    std::array<unsigned char, 32> bytes{};
    for (std::size_t offset = 0; offset < bytes.size();) {
        const auto count = getrandom(bytes.data() + offset, bytes.size() - offset, 0);
        if (count == -1 && errno == EINTR)
            continue;
        if (count <= 0)
            throw std::system_error(count == 0 ? EIO : errno, std::generic_category(), "getrandom");
        offset += static_cast<std::size_t>(count);
    }
    constexpr char digits[] = "0123456789abcdef";
    std::string token;
    token.reserve(bytes.size() * 2);
    for (const auto byte : bytes) {
        token += digits[byte >> 4];
        token += digits[byte & 15];
    }
    return token;
}

} // namespace

Sessions::Sessions(std::string user1, std::string user2, std::string admin)
    : passwords_{{"user1", std::move(user1)}, {"user2", std::move(user2)},
                 {"admin", std::move(admin)}} {
    for (const auto& entry : passwords_)
        if (entry.second.empty())
            throw std::invalid_argument("all three account passwords must be configured");
}

std::optional<std::string> Sessions::login(const std::string& username,
                                           const std::string& password) {
    const auto account = passwords_.find(username);
    if (account == passwords_.end() || account->second != password)
        return std::nullopt;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = Clock::now();
    for (auto it = tokens_.begin(); it != tokens_.end();) {
        if (it->second.expires <= now)
            it = tokens_.erase(it);
        else
            ++it;
    }
    auto token = new_token();
    while (tokens_.count(token))
        token = new_token();
    const auto role = username == "admin" ? Role::administrator : Role::user;
    tokens_.emplace(token, Entry{{username, role}, now + std::chrono::hours(8)});
    return token;
}

std::optional<Identity> Sessions::authenticate(const std::string& token) {
    if (token.size() != 64)
        return std::nullopt;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto entry = tokens_.find(token);
    if (entry == tokens_.end())
        return std::nullopt;
    if (entry->second.expires <= Clock::now()) {
        tokens_.erase(entry);
        return std::nullopt;
    }
    return entry->second.identity;
}

} // namespace pv
