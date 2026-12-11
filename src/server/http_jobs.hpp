#pragma once

#include "parallelvision/http_auth.hpp"
#include "parallelvision/dispatch_loop.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

namespace pv {

struct JobView {
    std::string owner;
    nlohmann::json detail;
    std::vector<nlohmann::json> history;
};

struct ServerView {
    std::map<std::uint64_t, JobView> jobs;
    nlohmann::json queue;
    nlohmann::json workers;
    nlohmann::json scheduling;
    nlohmann::json pool;
    nlohmann::json fault_injection;
    nlohmann::json events = nlohmann::json::array();
};

struct Upload {
    Operation operation;
    Priority priority;
    Bytes encoded;
};

using Snapshot = std::function<std::shared_ptr<const ServerView>()>;
enum class Termination { accepted, not_busy, unavailable };

ServerView make_view(const Scheduler& scheduler, const std::vector<WorkerState>& workers,
                     const std::map<std::uint64_t, std::string>& owners, Clock::time_point start);
using SubmitJob = std::function<void(const Identity&, Upload&&, httplib::Response&)>;
using ReadJob = std::function<void(std::uint64_t, std::uint64_t, httplib::Response&)>;

void register_jobs(httplib::Server& server, Sessions& sessions, Snapshot snapshot,
                   std::function<Termination(pid_t)> terminate, SubmitJob submit = {}, ReadJob read = {},
                   std::function<bool(bool)> set_auto_fault = {});

} // namespace pv
