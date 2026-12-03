#include "parallelvision/http_auth.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>
#include <string_view>

namespace pv {
namespace {

using nlohmann::json;

void write_json(httplib::Response& response, int status, const json& payload) {
    response.status = status;
    response.set_header("Cache-Control", "no-store");
    response.set_content(payload.dump(), "application/json");
}

} // namespace

void register_login(httplib::Server& server, Sessions& sessions) {
    server.Post("/api/login", [&sessions](const httplib::Request& request,
                                          httplib::Response& response) {
        if (request.body.size() > 4096) {
            write_json(response, 413, {{"error", "login_body_too_large"}});
            return;
        }
        const auto payload = json::parse(request.body, nullptr, false);
        if (!payload.is_object() || !payload.contains("username") || !payload.contains("password") ||
            !payload["username"].is_string() || !payload["password"].is_string()) {
            write_json(response, 400, {{"error", "invalid_login_body"}});
            return;
        }
        const auto username = payload["username"].get<std::string>();
        const auto token = sessions.login(username, payload["password"].get_ref<const std::string&>());
        if (!token) {
            write_json(response, 401, {{"error", "invalid_credentials"}});
            return;
        }
        write_json(response, 200, {{"token", *token}, {"username", username},
                                   {"role", username == "admin" ? "admin" : "user"}});
    });
}

std::optional<Identity> authenticate_request(Sessions& sessions,
                                             const httplib::Request& request,
                                             httplib::Response& response) {
    const auto header = request.get_header_value("Authorization");
    constexpr std::string_view prefix = "Bearer ";
    if (header.compare(0, prefix.size(), prefix) == 0) {
        if (auto identity = sessions.authenticate(header.substr(prefix.size())))
            return identity;
    }
    response.set_header("WWW-Authenticate", "Bearer");
    write_json(response, 401, {{"error", "invalid_session"}});
    return std::nullopt;
}

} // namespace pv
