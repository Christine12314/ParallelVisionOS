#include "parallelvision/http_auth.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>
#include <iostream>
#include <thread>

int main() {
    pv::Sessions sessions("local-one", "local-two", "local-admin");
    httplib::Server server;
    pv::register_login(server, sessions);
    server.Get("/test/identity", [&](const auto& request, auto& response) {
        if (auto identity = pv::authenticate_request(sessions, request, response))
            response.set_content(identity->username, "text/plain");
    });
    const auto port = server.bind_to_any_port("127.0.0.1");
    if (port <= 0)
        return 1;
    std::thread listener([&] { server.listen_after_bind(); });
    int status = 1;
    try {
        httplib::Client first("127.0.0.1", port), second("127.0.0.1", port);
        first.set_read_timeout(2);
        second.set_read_timeout(2);
        const auto bad = first.Get("/test/identity");
        const auto one = first.Post("/api/login", R"({"username":"user1","password":"local-one"})",
                                    "application/json");
        const auto two = second.Post("/api/login", R"({"username":"user2","password":"local-two"})",
                                     "application/json");
        if (bad && bad->status == 401 && one && two && one->status == 200 && two->status == 200) {
            const auto token_one = nlohmann::json::parse(one->body).at("token").get<std::string>();
            const auto token_two = nlohmann::json::parse(two->body).at("token").get<std::string>();
            const auto view_one = first.Get("/test/identity", {{"Authorization", "Bearer " + token_one}});
            const auto view_two = second.Get("/test/identity", {{"Authorization", "Bearer " + token_two}});
            if (token_one != token_two && view_one && view_two && view_one->status == 200 &&
                view_two->status == 200 && view_one->body == "user1" && view_two->body == "user2")
                status = 0;
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
    }
    server.stop();
    listener.join();
    return status;
}
