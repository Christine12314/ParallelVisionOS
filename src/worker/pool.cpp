#include "protocol.hpp"
#include "dynamic_policy.hpp"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sched.h>
#include <stdexcept>
#include <system_error>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char** environ;

namespace pv {
namespace {
constexpr std::size_t maximum_count = 8;
constexpr std::size_t baseline = 4;

std::system_error os_error(const char* operation, int code = errno) {
    return {code, std::generic_category(), operation};
}

class Fd {
public:
    explicit Fd(int fd = -1) noexcept : fd_(fd) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : fd_(other.fd_) { other.fd_ = -1; }
    Fd& operator=(Fd&& other) noexcept {
        if (this != &other) {
            close();
            fd_ = other.fd_;
            other.fd_ = -1;
        }
        return *this;
    }
    ~Fd() { close(); }
    int get() const noexcept { return fd_; }
    void close() noexcept {
        if (fd_ >= 0)
            ::close(fd_);
        fd_ = -1;
    }
private:
    int fd_;
};

class SpawnActions {
public:
    SpawnActions() { check(posix_spawn_file_actions_init(&actions_)); }
    ~SpawnActions() { posix_spawn_file_actions_destroy(&actions_); }
    const posix_spawn_file_actions_t* for_socket(int socket) {
        check(posix_spawn_file_actions_adddup2(&actions_, socket, ipc::worker_socket));
        check(posix_spawn_file_actions_addclosefrom_np(&actions_, ipc::worker_socket + 1));
        return &actions_;
    }
private:
    static void check(int code) {
        if (code)
            throw os_error("posix_spawn file actions", code);
    }
    posix_spawn_file_actions_t actions_;
};

struct Child {
    Fd socket;
    pid_t pid = -1;
    bool ready = false;
    std::optional<Attempt> attempt;
    int width = 0;
    int height = 0;
    int channels = 0;
    ExitReason exit_reason = ExitReason::process_exit;
    Bytes outgoing;
    std::size_t sent = 0;
    ipc::Reader incoming;
    Clock::time_point spawned_at = Clock::now();
    double waiting_ms = 0;
    Clock::time_point idle_since{};
};

double milliseconds(Clock::duration duration) {
    return std::chrono::duration<double, std::milli>(duration).count();
}

void smooth(double& estimate, double observation) {
    estimate = estimate > 0 ? 0.75 * estimate + 0.25 * observation : observation;
}

void signal_child(pid_t pid) {
    if (kill(pid, SIGKILL) == -1 && errno != ESRCH)
        throw os_error("kill worker");
}
} // namespace

class WorkerPool::Impl {
public:
    Impl(std::filesystem::path path, std::size_t count, std::chrono::milliseconds delay)
        : executable(std::filesystem::absolute(path)), target(count), delay_arg(std::to_string(delay.count())) {
        if (!count || count > maximum_count || delay.count() < 0 || delay.count() > 30000)
            throw std::invalid_argument("worker count or demo delay out of range");
        children.reserve(maximum_count);
        size_history.reserve(120);
    }
    ~Impl() {
        for (auto& child : children) {
            child.socket.close();
            kill(child.pid, SIGKILL);
        }
        for (const auto& child : children)
            while (waitpid(child.pid, nullptr, 0) == -1 && errno == EINTR) {}
    }

    pid_t spawn() {
        if (children.size() >= target)
            throw std::logic_error("worker pool already at target");
        int sockets[2];
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == -1)
            throw os_error("socketpair");
        Fd parent(sockets[0]), peer(sockets[1]);
        const int flags = fcntl(parent.get(), F_GETFL);
        if (flags == -1 || fcntl(parent.get(), F_SETFL, flags | O_NONBLOCK) == -1)
            throw os_error("set worker socket nonblocking");
        Fd inherited(fcntl(peer.get(), F_DUPFD_CLOEXEC, ipc::worker_socket + 1));
        if (inherited.get() == -1)
            throw os_error("duplicate worker socket");
        SpawnActions actions;
        char* argv[] = {executable.data(), delay_arg.data(), nullptr};
        Child child;
        const int code = posix_spawn(&child.pid, executable.c_str(),
                                     actions.for_socket(inherited.get()), nullptr, argv, environ);
        if (code)
            throw os_error("posix_spawn worker", code);
        const auto pid = child.pid;
        child.socket = std::move(parent);
        children.push_back(std::move(child));
        return pid;
    }

    void stop(Child& child, ExitReason reason) {
        signal_child(child.pid);
        child.exit_reason = reason;
        child.socket.close();
    }

    void receive(Child& child, PoolEvents& events) {
        ipc::Frame frame{};
        switch (child.incoming.read(child.socket.get(), frame)) {
            case ipc::ReadStatus::pending: return;
            case ipc::ReadStatus::closed: child.socket.close(); return;
            case ipc::ReadStatus::frame: break;
        }
        if (!child.ready && frame.kind == ipc::Kind::ready && frame.attempt == Attempt{} &&
            frame.payload.empty()) {
            child.ready = true;
            child.idle_since = Clock::now();
            smooth(startup_ms, milliseconds(child.idle_since - child.spawned_at));
            return;
        }
        if (!child.attempt || !(frame.attempt == *child.attempt) || !child.outgoing.empty())
            throw std::runtime_error("unsolicited IPC result");
        auto image = ipc::parse_result(std::move(frame));
        if (image.width != child.width || image.height != child.height || image.channels != child.channels)
            throw std::runtime_error("result shape does not match assignment");
        events.results.push_back({*child.attempt, child.pid, std::move(image)});
        child.idle_since = Clock::now();
        smooth(wait_per_tile_ms, child.waiting_ms);
        child.attempt.reset();
    }

    void record_size(const char* reason, std::size_t queued = 0) {
        if (size_history.size() == size_history.capacity())
            size_history.erase(size_history.begin());
        size_history.push_back({Clock::now(), children.size(), target, reason, queued});
    }

    void reap(PoolEvents& events) {
        for (auto it = children.begin(); it != children.end();) {
            if (it->socket.get() >= 0) {
                ++it;
                continue;
            }
            int status = 0;
            pid_t reaped;
            do {
                reaped = waitpid(it->pid, &status, WNOHANG);
            } while (reaped == -1 && errno == EINTR);
            if (reaped == -1)
                throw os_error("waitpid worker");
            if (!reaped) {
                ++it;
                continue;
            }
            events.exits.push_back({it->pid, it->attempt, it->exit_reason, status});
            const auto reason = it->exit_reason;
            it = children.erase(it);
            record_size(reason == ExitReason::scaled_down ? "scaled_down_reaped" : "worker_reaped");
        }
    }

    std::vector<Child> children;
    std::vector<PoolSizeChange> size_history;
    std::filesystem::path::string_type executable;
    std::size_t target;
    std::string delay_arg;
    std::optional<DynamicPolicy> policy;
    std::size_t busy_samples = 0;
    std::size_t idle_samples = 0;
    std::optional<Clock::time_point> last_sample;
    std::optional<Clock::time_point> last_resize;
    double startup_ms = 0;
    double wait_per_tile_ms = 0;
};

WorkerPool::WorkerPool(std::filesystem::path path, std::size_t count, std::chrono::milliseconds delay)
    : impl_(std::make_unique<Impl>(std::move(path), count, delay)) {
    for (std::size_t i = 0; i < count; ++i)
        impl_->spawn();
    impl_->record_size("initial");
}

WorkerPool::~WorkerPool() = default;

std::vector<WorkerState> WorkerPool::snapshot() const {
    std::vector<WorkerState> states;
    states.reserve(impl_->children.size());
    for (const auto& child : impl_->children)
        states.push_back({child.pid, child.attempt, child.ready, child.socket.get() < 0});
    return states;
}

bool WorkerPool::dispatch(pid_t pid, const TileTask& task) {
    for (auto& child : impl_->children) {
        if (child.pid != pid || !child.ready || child.attempt || child.socket.get() < 0)
            continue;
        child.outgoing = ipc::task_frame(task);
        child.sent = 0;
        child.width = task.rect.width;
        child.height = task.rect.height;
        child.channels = result_channels(task.operation);
        child.attempt = task.attempt;
        child.waiting_ms = 0;
        return true;
    }
    return false;
}

PoolEvents WorkerPool::poll_once(std::chrono::milliseconds timeout) {
    PoolEvents events;
    events.results.reserve(impl_->children.size());
    events.exits.reserve(impl_->children.size());
    auto wait = std::clamp<long long>(timeout.count(), 0, INT_MAX);
    std::array<pollfd, maximum_count> fds{};
    std::size_t count = 0;
    for (const auto& child : impl_->children) {
        short interest = POLLIN;
        if (!child.outgoing.empty())
            interest |= POLLOUT;
        fds[count++] = {child.socket.get(), interest, 0};
        if (child.socket.get() < 0)
            wait = std::min(wait, 25LL);
    }
    const auto before_poll = Clock::now();
    const auto active = poll(fds.data(), count, static_cast<int>(wait));
    const auto waited_ms = milliseconds(Clock::now() - before_poll);
    if (active == -1 && errno != EINTR)
        throw os_error("poll workers");
    // Count time the parent actually waits for already-sent work. Time spent
    // making tiles or synchronously committing results is a parent bottleneck,
    // not evidence that more compute workers would help.
    for (auto& child : impl_->children)
        if (child.attempt && child.outgoing.empty() && child.socket.get() >= 0)
            child.waiting_ms += waited_ms;
    for (std::size_t i = 0; active > 0 && i < count; ++i) {
        const auto flags = fds[i].revents;
        if (!flags)
            continue;
        auto& child = impl_->children[i];
        try {
            // Drain a complete buffered result before handling HUP.
            if (flags & (POLLIN | POLLHUP | POLLERR))
                impl_->receive(child, events);
            if (child.socket.get() >= 0 && (flags & POLLOUT) && !child.outgoing.empty() &&
                ipc::send_bytes(child.socket.get(), child.outgoing, child.sent))
                child.outgoing.clear();
            if (child.socket.get() >= 0 && (flags & (POLLERR | POLLNVAL)))
                impl_->stop(child, ExitReason::ipc_error);
            if (child.socket.get() >= 0 && (flags & POLLHUP))
                impl_->receive(child, events); // validate any tail, then observe EOF
        } catch (const std::runtime_error&) {
            impl_->stop(child, ExitReason::ipc_error);
        } catch (const std::invalid_argument&) {
            impl_->stop(child, ExitReason::ipc_error);
        }
    }
    impl_->reap(events);
    return events;
}

bool WorkerPool::terminate_worker(pid_t pid) {
    for (auto& child : impl_->children)
        if (child.pid == pid && child.attempt && child.socket.get() >= 0) {
            impl_->stop(child, ExitReason::terminated);
            return true;
        }
    return false;
}

pid_t WorkerPool::spawn_worker() {
    const auto pid = impl_->spawn();
    impl_->record_size("replacement_spawned");
    return pid;
}
const std::vector<PoolSizeChange>& WorkerPool::size_history() const noexcept {
    return impl_->size_history;
}
bool WorkerPool::dynamic_enabled() const noexcept { return impl_->policy.has_value(); }
std::size_t WorkerPool::target_count() const noexcept { return impl_->target; }

void WorkerPool::enable_dynamic(DynamicPolicy policy) {
    if (!policy.maximum) {
        cpu_set_t cpus;
        CPU_ZERO(&cpus);
        const auto available = sched_getaffinity(0, sizeof(cpus), &cpus) == 0
            ? static_cast<std::size_t>(CPU_COUNT(&cpus)) : std::thread::hardware_concurrency();
        policy.maximum = std::clamp<std::size_t>(available, baseline, maximum_count);
    }
    if (impl_->target < baseline || policy.maximum < impl_->target ||
        policy.maximum > maximum_count || !policy.samples || policy.period.count() <= 0 ||
        policy.cooldown.count() < 0 || policy.idle_timeout.count() < 0 ||
        policy.minimum_backlog.count() < 0)
        throw std::invalid_argument("invalid dynamic worker policy");
    impl_->policy = policy;
    impl_->busy_samples = impl_->idle_samples = 0;
    impl_->last_sample.reset();
    impl_->last_resize.reset();
}

void WorkerPool::sample_load(std::size_t queued, Clock::time_point now) {
    auto& p = *impl_;
    if (!p.policy || (p.last_sample && now - *p.last_sample < p.policy->period))
        return;
    p.last_sample = now;
    const bool stable = p.children.size() == p.target &&
        std::all_of(p.children.begin(), p.children.end(), [](const auto& child) {
            return child.ready && child.socket.get() >= 0;
        });
    std::size_t busy = 0, cold_idle = 0;
    double active_wait_ms = 0;
    for (const auto& child : p.children) {
        if (child.attempt) {
            ++busy;
            active_wait_ms += child.waiting_ms;
        } else if (child.ready && child.socket.get() >= 0 &&
                   now - child.idle_since >= p.policy->idle_timeout) {
            ++cold_idle;
        }
    }
    // Unfinished work supplies a lower bound before the first slow tile returns.
    // This is unhidden worker/IPC waiting time, not total wall-clock latency.
    const auto service = std::max(p.wait_per_tile_ms, busy ? active_wait_ms / busy : 0.0);
    const auto desired = detail::growth_target(p.target, p.policy->maximum, queued,
        service, p.startup_ms, static_cast<double>(p.policy->minimum_backlog.count()));
    const bool grow = stable && busy == p.target && desired > p.target;
    const bool shrink = stable && !queued && cold_idle && p.target > baseline;
    p.busy_samples = grow ? p.busy_samples + (p.busy_samples < p.policy->samples) : 0;
    p.idle_samples = shrink ? p.idle_samples + (p.idle_samples < p.policy->samples) : 0;
    if (p.last_resize && now - *p.last_resize < p.policy->cooldown)
        return;
    const auto previous_target = p.target;
    if (p.busy_samples == p.policy->samples) {
        // Grow in a bounded batch; rollback only a failed launch, retaining any
        // workers already created. Failure to optimize must not fail a job.
        while (p.target < desired) {
            ++p.target;
            try {
                p.spawn();
            } catch (const std::system_error&) {
                --p.target;
                break;
            }
        }
    } else if (p.idle_samples == p.policy->samples) {
        // Retire only long-idle children, retaining the four-worker floor and
        // all in-flight attempts. The normal reap path still owns waitpid.
        for (auto it = p.children.rbegin(); it != p.children.rend() && p.target > baseline; ++it) {
            if (it->ready && !it->attempt && it->socket.get() >= 0 &&
                now - it->idle_since >= p.policy->idle_timeout) {
                p.stop(*it, ExitReason::scaled_down);
                --p.target;
            }
        }
    } else {
        return;
    }
    p.busy_samples = p.idle_samples = 0;
    p.last_resize = now;
    if (p.target != previous_target)
        p.record_size(p.target > previous_target ? "sustained_backlog" : "idle_timeout", queued);
}
} // namespace pv
