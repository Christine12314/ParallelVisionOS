#include "../src/server/http_jobs.hpp"

#include <iostream>
#include <stdexcept>
#include <thread>

namespace {
using nlohmann::json;

json expected(const httplib::Result& result, int code) {
    if (!result || result->status != code)
        throw std::runtime_error("expected HTTP " + std::to_string(code) +
            (result ? ", received " + std::to_string(result->status) + ": " + result->body : ", no response"));
    return json::parse(result->body);
}

httplib::Headers login(httplib::Client& client, const char* user, const char* password) {
    const auto request = json{{"username", user}, {"password", password}};
    const auto result = expected(client.Post("/api/login", request.dump(), "application/json"), 200);
    return {{"Authorization", "Bearer " + result.at("token").get<std::string>()}};
}

void check(bool ok, const char* message) {
    if (!ok)
        throw std::runtime_error(message);
}
}

int main() {
    pv::Sessions sessions("local-one", "local-two", "local-admin");
    pv::Scheduler scheduler;
    const auto now = pv::Clock::now();
    scheduler.submit(1, pv::Priority::high, pv::Operation::gray, 1, 1, now);
    scheduler.submit(2, pv::Priority::normal, pv::Operation::invert, 1, 1, now);
    const auto attempt = *scheduler.next(now);
    scheduler.dispatched(attempt, 123, now, now);
    const auto view = std::make_shared<const pv::ServerView>(
        pv::make_view(scheduler, {{123, attempt, true, false}}, {{1, "user1"}, {2, "user2"}}, now));
    std::atomic<int> terminate_count{0};

    httplib::Server server;
    pv::register_login(server, sessions);
    pv::register_jobs(server, sessions, [&] { return view; }, [&](pid_t pid) {
        ++terminate_count;
        return pid == 123 ? pv::Termination::accepted : pv::Termination::not_busy;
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
        expected(first.Get("/api/jobs"), 401);
        const auto one = login(first, "user1", "local-one");
        const auto two = login(second, "user2", "local-two");
        const auto admin = login(first, "admin", "local-admin");
        const auto jobs_one = expected(first.Get("/api/jobs", one), 200).at("jobs");
        const auto jobs_two = expected(second.Get("/api/jobs", two), 200).at("jobs");
        check(jobs_one.size() == 1 && jobs_one[0].at("job_id") == "1", "user1 list isolation");
        check(jobs_two.size() == 1 && jobs_two[0].at("job_id") == "2", "user2 list isolation");
        expected(first.Get("/api/jobs/1", one), 200);
        expected(second.Get("/api/jobs/1", two), 404);
        expected(second.Get("/api/jobs/1/download", two), 404);
        expected(first.Get("/api/jobs/1/download", one), 503);
        expected(second.Get("/api/jobs/1/tiles/1/history", two), 404);
        expected(first.Get("/api/jobs/1/tiles/2/history", one), 404);
        const auto history = expected(first.Get("/api/jobs/1/tiles/1/history", one), 200).at("attempts");
        check(history.size() == 1 && history[0].at("pid") == 123, "attempt history does not reflect scheduler");
        check(history[0].at("dispatched_epoch_ms").is_number_integer() &&
                  history[0].at("ended_epoch_ms").is_null(),
              "live history lacks absolute dispatch/end timestamps");
        expected(first.Get("/api/admin/state", one), 403);
        const auto state = expected(first.Get("/api/admin/state", admin), 200);
        check(state.at("jobs").size() == 2 && state.at("queue")[0].at("job_id") == "2",
              "incorrect administrator snapshot");

        expected(first.Post("/api/admin/workers/123/terminate", one, "", "text/plain"), 403);
        expected(first.Post("/api/admin/workers/0/terminate", admin, "", "text/plain"), 400);
        check(terminate_count == 0, "invalid or unauthorized termination reached the dispatcher");
        expected(first.Post("/api/admin/workers/456/terminate", admin, "", "text/plain"), 409);
        expected(first.Post("/api/admin/workers/123/terminate", admin, "", "text/plain"), 202);
        expected(first.Post("/api/jobs", one, "{}", "application/json"), 400);
        httplib::MultipartFormDataItems upload{{"image", "invalid", "image.png", "image/png"},
                                              {"priority", "normal", "", ""},
                                              {"operation", "gray", "", ""}};
        expected(first.Post("/api/jobs", one, upload), 400);
        const auto png = pv::encode_png({1, 1, 3, {0, 0, 0}});
        upload[0].content.assign(png.begin(), png.end());
        expected(first.Post("/api/jobs", one, upload), 503);
        status = 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
    }
    server.stop();
    listener.join();
    return status;
}
