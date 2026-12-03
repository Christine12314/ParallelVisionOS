#pragma once

#include <chrono>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

namespace pv {

enum class Role { user, administrator };

struct Identity {
    std::string username;
    Role role;
    bool can_access(const std::string& owner) const {
        return role == Role::administrator || username == owner;
    }
};

class Sessions {
public:
    // Supply passwords at process startup from local configuration.
    Sessions(std::string user1_password, std::string user2_password, std::string admin_password);
    std::optional<std::string> login(const std::string& username, const std::string& password);
    std::optional<Identity> authenticate(const std::string& token);

private:
    using Clock = std::chrono::steady_clock;
    struct Entry { Identity identity; Clock::time_point expires; };

    const std::unordered_map<std::string, std::string> passwords_;
    std::mutex mutex_;
    std::unordered_map<std::string, Entry> tokens_;
};

} // namespace pv
