#include "http_jobs.hpp"
#include "parallelvision/recovery_controller.hpp"
#include "parallelvision/recovery_store.hpp"
#include "parallelvision/storage.hpp"

#include <atomic>
#include <charconv>
#include <csignal>
#include <cstdlib>
#include <future>
#include <iostream>
#include <limits>
#include <set>
#include <thread>

namespace {

using namespace std::chrono_literals;
using namespace pv;
using oslab::fs::ErrorCode;
using oslab::fs::FsError;
using nlohmann::json;
volatile std::sig_atomic_t stopping = 0;

void stop_requested(int) { stopping = 1; }

class CommandQueue {
public:
    template<class F>
    auto request(F work) -> std::optional<std::invoke_result_t<F>> {
        auto task = std::make_shared<std::packaged_task<std::invoke_result_t<F>()>>(std::move(work));
        auto result = task->get_future();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (closed_ || pending_.size() >= 32)
                return std::nullopt;
            pending_.emplace_back([task = std::move(task)] { (*task)(); });
        }
        try {
            return result.get();
        } catch (const std::future_error&) {
            return std::nullopt;
        }
    }

    void run() {
        std::deque<std::function<void()>> commands;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            commands.swap(pending_);
        }
        for (auto& command : commands)
            command();
    }

    void close() {
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = true;
        pending_.clear();
    }

private:
    std::mutex mutex_;
    std::deque<std::function<void()>> pending_;
    bool closed_ = false;
};

httplib::Response json_response(int status, const json& payload) {
    httplib::Response response;
    response.status = status;
    response.set_header("Cache-Control", "no-store");
    response.set_content(payload.dump(), "application/json");
    return response;
}

httplib::Response error_response(int status, const char* code) {
    return json_response(status, {{"error", code}});
}

const char* storage_error(const FsError& error) {
    return oslab::fs::error_name(error.code());
}

httplib::Response storage_response(const FsError& error) {
    switch (error.code()) {
        case ErrorCode::no_space: return error_response(507, storage_error(error));
        case ErrorCode::file_too_large: return error_response(413, storage_error(error));
        case ErrorCode::invalid_argument: return error_response(400, storage_error(error));
        default: return error_response(503, storage_error(error));
    }
}

std::string password(const char* key) {
    const auto* value = std::getenv(key);
    if (!value || !*value)
        throw std::invalid_argument(std::string("missing password configuration: ") + key);
    return value;
}

int bounded_number(std::string_view input, int min, int max, const char* label) {
    int number{};
    const auto end = input.data() + input.size();
    const auto result = std::from_chars(input.data(), end, number);
    if (result.ec != std::errc{} || result.ptr != end || number < min || number > max)
        throw std::invalid_argument(std::string("invalid ") + label);
    return number;
}

struct FaultInjection {
    Attempt failed;
    pid_t pid;
    Clock::time_point injected;
    std::optional<Clock::time_point> detected;
    std::optional<Attempt> redispatched;
    std::optional<Clock::time_point> dispatched;
    std::optional<pid_t> replacement_pid;
    std::optional<Attempt> recovered;
    std::optional<Clock::time_point> committed;
    std::string detection;
    std::string verification = "pending";
};

class JobService {
public:
    JobService(DispatchLoop& loop, oslab::fs::FileSystem& fs)
        : loop_(loop), storage_(fs), durable_(fs), recovery_(loop, [this](const TileResult& result) {
            try {
                storage_.store_tile(result);
                return true;
            } catch (const FsError& error) {
                commit_error_ = error.code();
                throw;
            }
        }) {
        for (const auto& entry : fs.list("/jobs")) {
            std::uint64_t id{};
            const auto* end = entry.name.data() + entry.name.size();
            const auto parsed = std::from_chars(entry.name.data(), end, id);
            if (entry.type != oslab::fs::NodeType::directory || !id ||
                parsed.ec != std::errc{} || parsed.ptr != end || std::to_string(id) != entry.name)
                continue;
            last_id_ = std::max(last_id_, id);
            try {
                restore(id);
            } catch (const std::exception& error) {
                std::cerr << "Skipping stored job " << id << ": " << error.what() << '\n';
            }
        }
    }

    httplib::Response submit(const std::string& owner, const Upload& upload) {
        if (last_id_ == std::numeric_limits<std::uint64_t>::max())
            return error_response(503, "job_ids_exhausted");
        const auto id = ++last_id_;
        try {
            const auto manifest = storage_.create_job(id, owner, upload.operation, upload.priority,
                                                      upload.encoded);
            try {
                owners_.emplace(id, owner);
                loop_.scheduler().submit(id, manifest.priority, manifest.operation,
                                         manifest.width, manifest.height, Clock::now());
            } catch (...) {
                owners_.erase(id);
                storage_.discard_unsubmitted(id);
                throw;
            }
            return json_response(201, {{"job_id", std::to_string(id)}});
        } catch (const FsError& error) {
            return storage_response(error);
        }
    }

    httplib::Response read(std::uint64_t id, std::uint64_t tile) {
        try {
            const auto bytes = tile ? encode_png(storage_.read_tile(id, tile).result.image)
                                    : storage_.read_result(id);
            httplib::Response response;
            response.status = 200;
            response.set_header("Cache-Control", "private, no-store");
            if (!tile)
                response.set_header("Content-Disposition", "attachment; filename=job-" +
                                    std::to_string(id) + ".png");
            response.set_content(std::string(bytes.begin(), bytes.end()), "image/png");
            return response;
        } catch (const FsError& error) {
            return storage_response(error);
        }
    }

    void set_auto_fault(bool enabled) { auto_fault_enabled_ = enabled; }

    void step() {
        inject_fault();
        loop_.step(20ms, [&](std::uint64_t id) -> const Image& {
            if (source_id_ != id) {
                source_ = storage_.read_source(id);
                source_id_ = id;
            }
            return source_;
        }, [&](TileResult&& result) {
            const auto attempt = result.attempt;
            const auto pid = result.pid;
            const auto id = attempt.job_id;
            const auto first_event = recovery_.events().size();
            commit_error_.reset();
            const auto disposition = recovery_.on_result(std::move(result));
            if (disposition == ResultDisposition::committed || disposition == ResultDisposition::requeued)
                durable_.finish_attempt(attempt, pid,
                    disposition == ResultDisposition::committed ? "committed" : "commit_failed",
                    durable_time());
            persist_events(id, first_event);
            const auto fault = faults_.find(id);
            if (fault != faults_.end() && disposition == ResultDisposition::committed &&
                follows_injection(fault->second, attempt)) {
                fault->second.recovered = attempt;
                fault->second.committed = Clock::now();
            }
            if (disposition == ResultDisposition::requeued) {
                // C reports persistent storage failures. Remove D's immediate requeue
                // before this event loop can dispatch it again.
                fail(id, commit_error_ ? oslab::fs::error_name(*commit_error_) : "tile_storage_failed");
            } else if (disposition == ResultDisposition::committed) {
                const auto& job = loop_.scheduler().jobs().at(id);
                if (job.committed == job.tiles.size()) {
                    try {
                        storage_.finalize(id);
                        ready_.insert(id);
                        if (fault != faults_.end())
                            verify_result(id, job.operation, fault->second);
                    } catch (const FsError& error) {
                        fail(id, storage_error(error));
                    } catch (const std::exception& error) {
                        std::cerr << "Finalize failed for job " << id << ": " << error.what() << '\n';
                        fail(id, "finalize_failed");
                    }
                    release_source(id);
                }
            }
        }, [&](const WorkerExit& exit) {
            const auto first_event = recovery_.events().size();
            recovery_.on_worker_exit(exit);
            if (exit.assignment) {
                const auto& tile = loop_.scheduler().jobs().at(exit.assignment->job_id)
                                       .tiles.at(exit.assignment->tile_id - 1);
                if (!tile.history.empty() && tile.history.back().id == *exit.assignment &&
                    tile.history.back().ended)
                    durable_.finish_attempt(*exit.assignment, exit.pid,
                        tile.history.back().outcome, durable_time());
                persist_events(exit.assignment->job_id, first_event);
                const auto fault = faults_.find(exit.assignment->job_id);
                if (fault != faults_.end() && fault->second.pid == exit.pid &&
                    fault->second.failed == *exit.assignment) {
                    const auto& event = recovery_.events().at(first_event);
                    fault->second.detected = event.time;
                    fault->second.detection = event.type;
                }
            }
            if (exit.assignment && exit.assignment->attempt_id >= 3) {
                const auto& job = loop_.scheduler().jobs().at(exit.assignment->job_id);
                const auto& tile = job.tiles.at(exit.assignment->tile_id - 1);
                if (tile.state == TileState::ready && tile.attempt == exit.assignment->attempt_id)
                    fail(exit.assignment->job_id, "worker_retry_limit");
            }
        }, [&](std::uint64_t id, const std::exception& error) {
            std::cerr << "Cannot load source for job " << id << ": " << error.what() << '\n';
            fail(id, "source_read_failed");
        }, [&](Attempt attempt) {
            durable_.reserve_attempt(attempt, durable_time());
        }, [&](Attempt attempt, pid_t pid) {
            durable_.mark_dispatched(attempt, pid, durable_time());
            const auto fault = faults_.find(attempt.job_id);
            if (fault != faults_.end() && !fault->second.redispatched &&
                follows_injection(fault->second, attempt)) {
                fault->second.redispatched = attempt;
                fault->second.dispatched = Clock::now();
                fault->second.replacement_pid = pid;
            }
        });
    }

    std::shared_ptr<const ServerView> snapshot() const {
        const auto workers = loop_.workers();
        auto view = make_view(loop_.scheduler(), workers, owners_, start_);
        for (auto& [id, job] : view.jobs)
            job.detail["worker_count"] = workers.size();

        const auto epoch_ms = [&](Clock::time_point time) {
            return recovery::RecoveryStore::to_epoch_ms(wall_start_ + (time - start_));
        };
        auto changes = json::array();
        for (const auto& change : loop_.pool_size_history())
            changes.push_back({{"epoch_ms", epoch_ms(change.time)}, {"current", change.current},
                {"target", change.target}, {"reason", change.reason},
                {"queued_tiles", change.queued_tiles}});
        view.pool = {{"current", workers.size()}, {"target", loop_.target_count()},
            {"dynamic", loop_.dynamic_workers_enabled()}, {"changes", std::move(changes)},
            {"epoch_ms", epoch_ms(Clock::now())}};

        auto injections = json::array();
        for (const auto& [id, fault] : faults_) {
            const auto time = [&](const auto& value) -> json {
                return value ? json(epoch_ms(*value)) : json(nullptr);
            };
            const auto attempt_id = [](const auto& value) -> json {
                return value ? json(std::to_string(value->attempt_id)) : json(nullptr);
            };
            injections.push_back({{"job_id", std::to_string(id)},
                {"tile_id", std::to_string(fault.failed.tile_id)}, {"pid", fault.pid},
                {"failed_attempt", std::to_string(fault.failed.attempt_id)},
                {"injected_epoch_ms", epoch_ms(fault.injected)},
                {"detected_epoch_ms", time(fault.detected)}, {"detection", fault.detection},
                {"redispatched_attempt", attempt_id(fault.redispatched)},
                {"redispatched_epoch_ms", time(fault.dispatched)},
                {"redispatched_pid", fault.replacement_pid ? json(*fault.replacement_pid) : json(nullptr)},
                {"recovered_attempt", attempt_id(fault.recovered)},
                {"recovered_epoch_ms", time(fault.committed)},
                {"recovery_ms", fault.committed ? json(std::chrono::duration_cast<
                    std::chrono::milliseconds>(*fault.committed - fault.injected).count()) : json(nullptr)},
                {"verification", fault.verification},
                {"job_error", view.jobs.at(id).detail.at("error")}});
        }
        view.fault_injection = {{"enabled", auto_fault_enabled_}, {"count", faults_.size()},
                                {"injections", std::move(injections)}};
        for (const auto id : ready_)
            view.jobs.at(id).detail["result_ready"] = true;
        for (const auto& [id, state] : recovered_) {
            auto& job = view.jobs.at(id);
            for (std::size_t i = 0; i < state.tiles.size(); ++i) {
                auto old = json::array();
                for (const auto& record : state.tiles[i].history) {
                    json entry{{"job_id", std::to_string(id)},
                        {"tile_id", std::to_string(i + 1)},
                        {"attempt_id", std::to_string(record.id.attempt_id)},
                        {"pid", record.pid}, {"reserved_epoch_ms", record.reserved_ms},
                        {"outcome", record.outcome}};
                    entry["dispatched_epoch_ms"] = record.dispatched_ms
                        ? json(*record.dispatched_ms) : json(nullptr);
                    entry["ended_epoch_ms"] = record.ended_ms
                        ? json(*record.ended_ms) : json(nullptr);
                    old.push_back(std::move(entry));
                }
                old.insert(old.end(), job.history[i].begin(), job.history[i].end());
                job.history[i] = std::move(old);
            }
            for (const auto& event : state.events) {
                json item{{"type", event.type}, {"pid", event.pid},
                    {"detail", event.detail}, {"epoch_ms", event.time_ms}};
                if (event.attempt) {
                    item["job_id"] = std::to_string(id);
                    item["tile_id"] = std::to_string(event.attempt->tile_id);
                    item["attempt_id"] = std::to_string(event.attempt->attempt_id);
                }
                view.events.push_back(std::move(item));
            }
        }
        const auto& events = recovery_.events();
        for (std::size_t i = events.size() > 100 ? events.size() - 100 : 0; i < events.size(); ++i) {
            const auto& event = events[i];
            json item{{"type", event.type}, {"pid", event.pid}, {"detail", event.detail},
                {"time_ms", std::chrono::duration_cast<std::chrono::milliseconds>(event.time - start_).count()}};
            if (event.attempt) {
                item["job_id"] = std::to_string(event.attempt->job_id);
                item["tile_id"] = std::to_string(event.attempt->tile_id);
                item["attempt_id"] = std::to_string(event.attempt->attempt_id);
            }
            view.events.push_back(std::move(item));
        }
        return std::make_shared<const ServerView>(std::move(view));
    }

private:
    static bool follows_injection(const FaultInjection& fault, Attempt attempt) {
        return fault.detected && fault.detection == "worker_exit_requeued" &&
            fault.failed.tile_id == attempt.tile_id && fault.failed.attempt_id < attempt.attempt_id;
    }

    void inject_fault() {
        if (!auto_fault_enabled_)
            return;
        for (const auto& worker : loop_.workers()) {
            if (!worker.assignment || worker.stopping || worker.assignment->attempt_id != 1)
                continue;
            const auto attempt = *worker.assignment;
            if (faults_.count(attempt.job_id))
                continue;
            if (loop_.terminate_worker(worker.pid)) {
                FaultInjection fault{};
                fault.failed = attempt;
                fault.pid = worker.pid;
                fault.injected = Clock::now();
                faults_.emplace(attempt.job_id, std::move(fault));
                break;
            }
        }
    }

    void verify_result(std::uint64_t id, Operation operation, FaultInjection& fault) {
        try {
            const auto expected = encode_png(serial_image(storage_.read_source(id), operation));
            fault.verification = storage_.read_result(id) == expected ? "matched" : "mismatch";
        } catch (const std::exception& error) {
            std::cerr << "Cannot verify injected job " << id << ": " << error.what() << '\n';
            fault.verification = "error";
        }
    }

    void restore(std::uint64_t id) {
        const auto recovered = storage_.inspect_recovery(id);
        if (!recovered)
            return;
        const auto& manifest = recovered->manifest;
        auto complete = recovered->result_ready;
        std::string failure = complete ? "" : "interrupted";
        auto state = durable_.reconcile(*recovered, durable_time());

        if (!complete && recovered->missing.empty()) {
            try {
                storage_.finalize(id);
                complete = true;
                failure.clear();
            } catch (const FsError& error) {
                std::cerr << "Cannot finalize recovered job " << id << ": " << error.what() << '\n';
                failure = storage_error(error);
            }
        }
        owners_.emplace(id, manifest.owner);
        loop_.scheduler().resume_job(id, manifest.priority, manifest.operation, manifest.tiles,
                                    recovery::scheduler_tiles(state), Clock::now());
        recovered_.emplace(id, std::move(state));
        if (recovered->missing.empty() && !complete)
            fail(id, failure.c_str());
        if (complete)
            ready_.insert(id);
    }

    void release_source(std::uint64_t id) {
        if (source_id_ == id) {
            source_ = {};
            source_id_ = 0;
        }
    }

    void persist_events(std::uint64_t job_id, std::size_t first) {
        const auto& events = recovery_.events();
        for (std::size_t i = first; i < events.size(); ++i) {
            const auto& event = events[i];
            durable_.append_event(job_id, durable_time(), event.type,
                                  event.pid, event.attempt, event.detail);
        }
    }

    recovery::WallClock::time_point durable_time() const {
        return wall_start_ + std::chrono::duration_cast<recovery::WallClock::duration>(
            Clock::now() - start_);
    }

    void fail(std::uint64_t id, const char* error) {
        loop_.scheduler().fail_job(id, error, Clock::now());
        release_source(id);
    }

    DispatchLoop& loop_;
    storage::JobStorage storage_;
    recovery::RecoveryStore durable_;
    RecoveryController recovery_;
    std::map<std::uint64_t, recovery::RecoveryState> recovered_;
    std::optional<ErrorCode> commit_error_;
    Clock::time_point start_ = Clock::now();
    recovery::WallClock::time_point wall_start_ = recovery::WallClock::now();
    std::map<std::uint64_t, std::string> owners_;
    std::set<std::uint64_t> ready_;
    bool auto_fault_enabled_ = false;
    std::map<std::uint64_t, FaultInjection> faults_;
    std::uint64_t last_id_ = 0, source_id_ = 0;
    Image source_{};
};

Policy configured_policy(const char* value) {
    const std::string_view name = value ? value : "priority";
    if (name == "priority") return Policy::priority;
    if (name == "fcfs") return Policy::fcfs;
    if (name == "sjf") return Policy::sjf;
    if (name == "aging") return Policy::aging;
    throw std::invalid_argument("PV_SCHEDULE_POLICY must be priority, fcfs, sjf, or aging");
}

int serve(const std::filesystem::path& worker, const std::string& disk, int port, int delay,
          Policy policy, int aging_after_ms) {
    if (setenv("OPENCV_IO_MAX_IMAGE_PIXELS", "33554432", 1) != 0)
        throw std::runtime_error("could not set image pixel limit");
    Sessions sessions(password("PV_USER1_PASSWORD"), password("PV_USER2_PASSWORD"),
                      password("PV_ADMIN_PASSWORD"));
    for (const auto* key : {"PV_USER1_PASSWORD", "PV_USER2_PASSWORD", "PV_ADMIN_PASSWORD"})
        unsetenv(key);
    oslab::fs::FileSystem fs(disk);
    DispatchLoop loop(worker, policy, std::chrono::milliseconds(delay),
                      std::chrono::milliseconds(aging_after_ms));
    if (const auto* dynamic = std::getenv("PV_DYNAMIC_WORKERS")) {
        if (std::string_view(dynamic) != "1")
            throw std::invalid_argument("PV_DYNAMIC_WORKERS must be 1 when set");
        loop.enable_dynamic_workers();
    }
    JobService jobs(loop, fs);
    CommandQueue commands;
    auto snapshot = jobs.snapshot();
    const auto publish = [&] { std::atomic_store(&snapshot, jobs.snapshot()); };

    httplib::Server server;
    server.new_task_queue = [] { return new httplib::ThreadPool(4); };
    server.set_payload_max_length(65 * 1024 * 1024);
    server.set_read_timeout(5);
    server.set_write_timeout(5);
    if (!server.set_mount_point("/", "web"))
        throw std::runtime_error("run pv_server from the repository root with web/ present");
    register_login(server, sessions);
    register_jobs(server, sessions, [&] { return std::atomic_load(&snapshot); },
        [&](pid_t pid) {
            return commands.request([&, pid] {
                return loop.terminate_worker(pid) ? Termination::accepted : Termination::not_busy;
            }).value_or(Termination::unavailable);
        },
        [&](const Identity& identity, Upload&& upload, httplib::Response& response) {
            auto result = commands.request([&, owner = identity.username, data = std::move(upload)] {
                auto reply = jobs.submit(owner, data);
                if (reply.status == 201)
                    publish();
                return reply;
            });
            response = result ? std::move(*result) : error_response(503, "scheduler_unavailable");
        },
        [&](std::uint64_t id, std::uint64_t tile, httplib::Response& response) {
            auto result = commands.request([&, id, tile] { return jobs.read(id, tile); });
            response = result ? std::move(*result) : error_response(503, "scheduler_unavailable");
        },
        [&](bool enabled) {
            return commands.request([&, enabled] {
                jobs.set_auto_fault(enabled);
                publish();
                return true;
            }).value_or(false);
        });

    if (!server.bind_to_port("127.0.0.1", port))
        throw std::runtime_error("could not bind local server port");

    std::atomic<bool> listener_done{false};
    bool listener_ok = false;
    std::thread listener([&] {
        listener_ok = server.listen_after_bind();
        listener_done = true;
    });
    const auto shutdown = [&] {
        commands.close();
        while (!listener_done && !server.is_running())
            std::this_thread::sleep_for(1ms);
        if (!listener_done)
            server.stop();
        listener.join();
    };
    std::cout << "Listening on http://127.0.0.1:" << port << std::endl;
    try {
        auto next_publish = Clock::now();
        while (!stopping && !listener_done) {
            commands.run();
            jobs.step();
            if (Clock::now() >= next_publish) {
                publish();
                next_publish = Clock::now() + 100ms;
            }
        }
    } catch (...) {
        shutdown();
        throw;
    }
    shutdown();
    fs.close();
    return listener_ok ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc < 3 || argc > 4)
            throw std::invalid_argument("usage: pv_server WORKER_EXECUTABLE DISK_IMAGE [PORT]");
        std::signal(SIGINT, stop_requested);
        std::signal(SIGTERM, stop_requested);
        const auto* delay = std::getenv("PV_WORKER_DELAY_MS");
        const auto* aging = std::getenv("PV_AGING_AFTER_MS");
        return serve(argv[1], argv[2], argc == 4 ? bounded_number(argv[3], 1, 65535, "port") : 8080,
                     delay ? bounded_number(delay, 0, 30000, "worker delay") : 0,
                     configured_policy(std::getenv("PV_SCHEDULE_POLICY")),
                     aging ? bounded_number(aging, 1, 300000, "aging threshold") : 2000);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
