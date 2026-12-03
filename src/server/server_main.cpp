#include "http_jobs.hpp"

#include <atomic>
#include <charconv>
#include <csignal>
#include <cstdlib>
#include <future>
#include <iostream>
#include <thread>

namespace {

using namespace std::chrono_literals;
volatile std::sig_atomic_t stopping = 0;

void stop_requested(int) { stopping = 1; }

class TerminationQueue {
public:
    pv::Termination request(pid_t pid) {
        std::future<pv::Termination> result;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (closed_ || pending_.size() >= 32)
                return pv::Termination::unavailable;
            auto& command = pending_.emplace_back();
            command.pid = pid;
            result = command.result.get_future();
        }
        return result.get();
    }

    void run(pv::DispatchLoop& loop) {
        std::deque<Command> commands;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            commands.swap(pending_);
        }
        for (auto& command : commands) {
            try {
                command.result.set_value(loop.terminate_worker(command.pid) ?
                    pv::Termination::accepted : pv::Termination::not_busy);
            } catch (const std::exception& error) {
                std::cerr << "Could not stop worker: " << error.what() << '\n';
                command.result.set_value(pv::Termination::unavailable);
            }
        }
    }

    void close() {
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = true;
        for (auto& command : pending_)
            command.result.set_value(pv::Termination::unavailable);
        pending_.clear();
    }

private:
    struct Command {
        pid_t pid = 0;
        std::promise<pv::Termination> result;
    };
    std::mutex mutex_;
    std::deque<Command> pending_;
    bool closed_ = false;
};

std::string password(const char* key) {
    const auto* value = std::getenv(key);
    if (!value || !*value)
        throw std::invalid_argument(std::string("missing password configuration: ") + key);
    return value;
}

int port_number(std::string_view input) {
    int port{};
    const auto end = input.data() + input.size();
    const auto result = std::from_chars(input.data(), end, port);
    if (result.ec != std::errc{} || result.ptr != end || port < 1 || port > 65535)
        throw std::invalid_argument("port must be between 1 and 65535");
    return port;
}

int serve(const std::filesystem::path& worker, int port) {
    // OpenCV reads its pixel cap before the upload decoder is used.
    if (setenv("OPENCV_IO_MAX_IMAGE_PIXELS", "33554432", 1) != 0)
        throw std::runtime_error("could not set image pixel limit");
    pv::Sessions sessions(password("PV_USER1_PASSWORD"), password("PV_USER2_PASSWORD"),
                          password("PV_ADMIN_PASSWORD"));
    for (const auto* key : {"PV_USER1_PASSWORD", "PV_USER2_PASSWORD", "PV_ADMIN_PASSWORD"})
        unsetenv(key);
    pv::DispatchLoop loop(worker);
    TerminationQueue commands;
    const auto start = pv::Clock::now();
    const std::map<std::uint64_t, std::string> owners;
    const auto view = [&] {
        return std::make_shared<const pv::ServerView>(
            pv::make_view(loop.scheduler(), loop.workers(), owners, start));
    };
    auto snapshot = view();
    httplib::Server server;
    server.new_task_queue = [] { return new httplib::ThreadPool(4); };
    server.set_payload_max_length(65 * 1024 * 1024);
    server.set_read_timeout(5);
    server.set_write_timeout(5);
    pv::register_login(server, sessions);
    pv::register_jobs(server, sessions, [&] { return std::atomic_load(&snapshot); },
                      [&](pid_t pid) { return commands.request(pid); });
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
        const auto source = [](std::uint64_t) -> const pv::Image& {
            throw std::logic_error("job storage adapter is not connected");
        };
        while (!stopping && !listener_done) {
            commands.run(loop);
            bool worker_exited = false;
            loop.step(20ms, source, [](pv::TileResult&&) {
                throw std::logic_error("job commit adapter is not connected");
            }, [&](const pv::WorkerExit& exit) {
                std::cerr << "Worker exited: " << exit.pid << '\n';
                worker_exited = true;
            });
            if (worker_exited)
                std::atomic_store(&snapshot, view());
        }
    } catch (...) {
        shutdown();
        throw;
    }
    shutdown();
    return listener_ok ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc < 2 || argc > 3)
            throw std::invalid_argument("usage: pv_server WORKER_EXECUTABLE [PORT]");
        std::signal(SIGINT, stop_requested);
        std::signal(SIGTERM, stop_requested);
        return serve(argv[1], argc == 3 ? port_number(argv[2]) : 8080);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
