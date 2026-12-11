#include "http_jobs.hpp"

#include <charconv>
#include <opencv2/core.hpp>
#include <stdexcept>

namespace pv {
namespace {

using nlohmann::json;
constexpr std::size_t max_image_bytes = 64 * 1024 * 1024;

template<class T>
std::optional<T> positive_id(const std::string& value) {
    T number{};
    const auto end = value.data() + value.size();
    const auto result = std::from_chars(value.data(), end, number);
    if (result.ec != std::errc{} || result.ptr != end || number <= 0)
        return std::nullopt;
    return number;
}

void reply(httplib::Response& res, int status, const json& body) {
    res.status = status;
    res.set_header("Cache-Control", "no-store");
    res.set_content(body.dump(), "application/json");
}

void error(httplib::Response& res, int status, const char* code) {
    reply(res, status, {{"error", code}});
}

const char* state_name(TileState state) {
    switch (state) {
        case TileState::ready: return "ready";
        case TileState::running: return "running";
        case TileState::committing: return "committing";
        case TileState::committed: return "committed";
        case TileState::failed: return "failed";
    }
    throw std::logic_error("invalid tile state");
}

const char* operation_name(Operation op) {
    switch (op) {
        case Operation::gray: return "gray";
        case Operation::invert: return "invert";
        case Operation::blur: return "blur";
    }
    throw std::logic_error("invalid operation");
}

std::optional<Upload> validate_upload(const httplib::Request& req, httplib::Response& res) {
    if (!req.is_multipart_form_data() || req.files.size() != 3 ||
        req.files.count("image") != 1 || req.files.count("priority") != 1 ||
        req.files.count("operation") != 1) {
        error(res, 400, "invalid_upload_fields");
        return std::nullopt;
    }
    const auto& image = req.files.find("image")->second.content;
    const auto& operation = req.files.find("operation")->second.content;
    const auto& priority = req.files.find("priority")->second.content;
    if (image.size() > max_image_bytes) {
        error(res, 413, "image_too_large");
        return std::nullopt;
    }
    if (image.empty() || (operation != "gray" && operation != "invert" && operation != "blur") ||
        (priority != "high" && priority != "normal")) {
        error(res, 400, "invalid_upload_values");
        return std::nullopt;
    }
    const auto op = operation == "gray" ? Operation::gray :
                    operation == "invert" ? Operation::invert : Operation::blur;
    return Upload{op, priority == "high" ? Priority::high : Priority::normal,
                  Bytes(image.begin(), image.end())};
}

json attempt_ref(Attempt attempt) {
    return {{"job_id", std::to_string(attempt.job_id)}, {"tile_id", std::to_string(attempt.tile_id)},
            {"attempt_id", std::to_string(attempt.attempt_id)}};
}

} // namespace

ServerView make_view(const Scheduler& scheduler, const std::vector<WorkerState>& workers,
                     const std::map<std::uint64_t, std::string>& owners, Clock::time_point start) {
    ServerView view;
    view.queue = json::array();
    view.workers = json::array();
    constexpr const char* policy_names[] = {"priority", "fcfs", "sjf", "aging"};
    view.scheduling = {{"policy", policy_names[static_cast<int>(scheduler.policy())]},
                       {"aging_after_ms", scheduler.aging_after().count()}};
    const auto steady_now = Clock::now();
    const auto system_now = std::chrono::system_clock::now();
    const auto epoch_ms = [steady_now, system_now](Clock::time_point value) {
        const auto translated = system_now +
            std::chrono::duration_cast<std::chrono::system_clock::duration>(
                value - steady_now
            );
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            translated.time_since_epoch()
        ).count();
    };
    const auto offset = [start](Clock::time_point value) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(value - start).count();
    };
    for (const auto& [id, job] : scheduler.jobs()) {
        JobView item{owners.at(id), {{"job_id", std::to_string(id)},
            {"priority", job.priority == Priority::high ? "high" : "normal"},
            {"operation", operation_name(job.operation)}, {"committed_tiles", job.committed},
            {"tile_count", job.tiles.size()}, {"tiles", json::array()}, {"error", job.failure},
            {"result_ready", false}}, {}};
        for (const auto& tile : job.tiles) {
            const auto tile_id = item.history.size() + 1;
            item.detail["tiles"].push_back({{"tile_id", std::to_string(tile_id)},
                {"x", tile.rect.x}, {"y", tile.rect.y}, {"width", tile.rect.width},
                {"height", tile.rect.height}, {"state", state_name(tile.state)}});
            auto attempts = json::array();
            for (const auto& record : tile.history) {
                auto entry = attempt_ref(record.id);
                entry["pid"] = record.pid;
                entry["enqueued_ms"] = offset(record.enqueued);
                entry["dispatched_ms"] = offset(record.dispatched);
                entry["ended_ms"] = record.ended ? json(offset(*record.ended)) : json(nullptr);
                entry["dispatched_epoch_ms"] = epoch_ms(record.dispatched);
                entry["ended_epoch_ms"] = record.ended
                    ? json(epoch_ms(*record.ended)) : json(nullptr);
                entry["outcome"] = record.outcome;
                attempts.push_back(std::move(entry));
            }
            item.history.push_back(std::move(attempts));
        }
        view.jobs.emplace(id, std::move(item));
    }
    const auto priority_name = [](Priority priority) {
        return priority == Priority::high ? "high" : "normal";
    };
    for (const auto& waiting : scheduler.waiting_tiles(steady_now)) {
        auto entry = attempt_ref(waiting.attempt);
        entry["wait_ms"] = waiting.waited.count();
        entry["original_priority"] = priority_name(waiting.original_priority);
        entry["effective_priority"] = priority_name(waiting.effective_priority);
        const auto policy = scheduler.policy();
        const bool uses_priority = policy == Policy::aging || policy == Policy::priority;
        if (!uses_priority)
            entry["effective_priority"] = nullptr;
        entry["promoted"] = waiting.original_priority != waiting.effective_priority;
        view.queue.push_back(std::move(entry));
    }
    for (const auto& worker : workers)
        view.workers.push_back({{"pid", worker.pid}, {"ready", worker.ready},
            {"stopping", worker.stopping},
            {"assignment", worker.assignment ? attempt_ref(*worker.assignment) : json(nullptr)}});
    return view;
}

void register_jobs(httplib::Server& server, Sessions& sessions, Snapshot snapshot,
                   std::function<Termination(pid_t)> terminate, SubmitJob submit, ReadJob read,
                   std::function<bool(bool)> set_auto_fault) {
    const auto admin = [&sessions](const auto& req, auto& res) {
        const auto identity = authenticate_request(sessions, req, res);
        if (!identity)
            return false;
        if (identity->role == Role::administrator)
            return true;
        error(res, 403, "administrator_required");
        return false;
    };
    server.Get("/api/jobs", [&sessions, snapshot](const auto& req, auto& res) {
        const auto identity = authenticate_request(sessions, req, res);
        if (!identity)
            return;
        auto jobs = json::array();
        const auto view = snapshot();
        for (const auto& [id, item] : view->jobs) {
            if (identity->can_access(item.owner)) {
                auto summary = item.detail;
                summary.erase("tiles");
                jobs.push_back(std::move(summary));
            }
        }
        reply(res, 200, {{"jobs", jobs}});
    });

    const auto job_route = [&sessions, snapshot](const auto& req, auto& res, auto handle) {
        const auto identity = authenticate_request(sessions, req, res);
        if (!identity)
            return;
        const auto id = positive_id<std::uint64_t>(req.matches[1].str());
        if (!id) {
            error(res, 400, "invalid_job_id");
            return;
        }
        const auto view = snapshot();
        const auto entry = view->jobs.find(*id);
        if (entry == view->jobs.end() || !identity->can_access(entry->second.owner)) {
            error(res, 404, "job_not_found");
            return;
        }
        handle(entry->second, *id);
    };
    server.Get(R"(/api/jobs/([^/]+))", [job_route](const auto& req, auto& res) {
        job_route(req, res, [&](const JobView& job, auto) { reply(res, 200, job.detail); });
    });
    server.Get(R"(/api/jobs/([^/]+)/tiles/history)", [job_route](const auto& req, auto& res) {
        job_route(req, res, [&](const JobView& job, auto) {
            reply(res, 200, {{"history", job.history}});
        });
    });
    server.Get(R"(/api/jobs/([^/]+)/tiles/([^/]+)/history)", [job_route](const auto& req, auto& res) {
        job_route(req, res, [&](const JobView& job, auto) {
            const auto id = positive_id<std::uint64_t>(req.matches[2].str());
            if (!id)
                error(res, 400, "invalid_tile_id");
            else if (*id > job.history.size())
                error(res, 404, "tile_not_found");
            else
                reply(res, 200, {{"attempts", job.history.at(*id - 1)}});
        });
    });
    server.Get(R"(/api/jobs/([^/]+)/download)", [job_route, read](const auto& req, auto& res) {
        job_route(req, res, [&](const JobView& job, auto id) {
            if (!read)
                error(res, 503, "result_storage_unavailable");
            else if (!job.detail.at("result_ready").get<bool>())
                error(res, 409, "result_not_ready");
            else
                read(id, 0, res);
        });
    });
    server.Get(R"(/api/jobs/([^/]+)/tiles/([^/]+)/pixels)", [job_route, read](const auto& req, auto& res) {
        job_route(req, res, [&](const JobView& job, auto id) {
            const auto tile = positive_id<std::uint64_t>(req.matches[2].str());
            if (!tile)
                error(res, 400, "invalid_tile_id");
            else if (*tile > job.history.size())
                error(res, 404, "tile_not_found");
            else if (job.detail.at("tiles").at(*tile - 1).at("state") != "committed")
                error(res, 409, "tile_not_committed");
            else if (!read)
                error(res, 503, "result_storage_unavailable");
            else
                read(id, *tile, res);
        });
    });
    server.Post("/api/jobs", [&sessions, submit](const auto& req, auto& res) {
        const auto identity = authenticate_request(sessions, req, res);
        if (!identity)
            return;
        auto upload = validate_upload(req, res);
        if (!upload)
            return;
        try {
            decode_image(upload->encoded);
        } catch (const cv::Exception&) {
            error(res, 400, "invalid_image");
            return;
        } catch (const std::invalid_argument&) {
            error(res, 400, "invalid_image");
            return;
        }
        if (submit)
            submit(*identity, std::move(*upload), res);
        else
            error(res, 503, "job_storage_unavailable");
    });
    server.Get("/api/admin/state", [admin, snapshot](const auto& req, auto& res) {
        if (!admin(req, res))
            return;
        const auto view = snapshot();
        auto jobs = json::array();
        for (const auto& [id, item] : view->jobs) {
            auto job = item.detail;
            job["owner"] = item.owner;
            jobs.push_back(std::move(job));
        }
        reply(res, 200, {{"jobs", jobs}, {"queue", view->queue}, {"workers", view->workers},
                         {"events", view->events}, {"scheduling", view->scheduling},
                         {"pool", view->pool}, {"fault_injection", view->fault_injection}});
    });
    server.Post("/api/admin/fault-injection", [admin, set_auto_fault](const auto& req, auto& res) {
        if (!admin(req, res))
            return;
        const auto body = json::parse(req.body, nullptr, false);
        if (!body.is_object() || body.size() != 1 || !body.contains("enabled") ||
            !body["enabled"].is_boolean()) {
            error(res, 400, "invalid_fault_injection_setting");
            return;
        }
        const auto enabled = body["enabled"].template get<bool>();
        if (!set_auto_fault || !set_auto_fault(enabled)) {
            error(res, 503, "scheduler_unavailable");
            return;
        }
        reply(res, 200, {{"enabled", enabled}});
    });
    server.Post(R"(/api/admin/workers/([^/]+)/terminate)", [admin, terminate](const auto& req, auto& res) {
        if (!admin(req, res))
            return;
        const auto pid = positive_id<pid_t>(req.matches[1].str());
        if (!pid) {
            error(res, 400, "invalid_pid");
            return;
        }
        switch (terminate(*pid)) {
            case Termination::accepted: reply(res, 202, {{"pid", *pid}}); break;
            case Termination::not_busy: error(res, 409, "worker_not_busy"); break;
            case Termination::unavailable: error(res, 503, "scheduler_unavailable"); break;
        }
    });
}

} // namespace pv
