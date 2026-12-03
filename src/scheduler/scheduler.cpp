#include "parallelvision/scheduler.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace pv {

Scheduler::Scheduler(Policy policy, std::chrono::milliseconds aging_after)
    : policy_(policy), aging_after_(aging_after) {
    if (aging_after_.count() <= 0)
        throw std::invalid_argument("aging threshold must be positive");
}

void Scheduler::submit(std::uint64_t job, Priority priority, Operation operation,
                       int width, int height, Clock::time_point now) {
    if (!job || jobs_.count(job))
        throw std::invalid_argument("invalid or duplicate job ID");
    result_channels(operation); // Validate before publishing the job.
    ScheduledJob state{priority, operation, now, 0, {}};
    for (auto rect : split_image(width, height))
        state.tiles.push_back({rect, TileState::ready, 0, {}});
    const auto count = state.tiles.size();
    jobs_.emplace(job, std::move(state));
    for (std::size_t i = 1; i <= count; ++i)
        enqueue(job, i, now);
}

void Scheduler::enqueue(std::uint64_t job, std::uint64_t tile, Clock::time_point now) {
    const auto& state = jobs_.at(job);
    const auto rect = state.tiles.at(tile - 1).rect;
    const auto weight = state.operation == Operation::blur ? 9u : 1u;
    auto& queue = state.priority == Priority::high ? high_ : normal_;
    queue.push_back({job, tile, ++sequence_,
                     static_cast<std::uint64_t>(rect.width) * rect.height * weight, now});
}

bool Scheduler::before(const Ready& left, const Ready& right, Clock::time_point now) const {
    if (policy_ == Policy::aging) {
        const auto effective_high = [this, now](const Ready& item) {
            return jobs_.at(item.job).priority == Priority::high ||
                   now - item.enqueued >= aging_after_;
        };
        const auto left_high = effective_high(left);
        const auto right_high = effective_high(right);
        if (left_high != right_high)
            return left_high;
    }
    if (policy_ == Policy::sjf)
        return std::tie(left.cost, left.sequence) < std::tie(right.cost, right.sequence);
    return left.sequence < right.sequence;
}

const Scheduler::Ready* Scheduler::front(Clock::time_point now) const {
    if (policy_ == Policy::priority) {
        if (!high_.empty())
            return &high_.front();
        return normal_.empty() ? nullptr : &normal_.front();
    }
    const Ready* best = nullptr;
    for (const auto* queue : {&high_, &normal_}) {
        for (const auto& entry : *queue) {
            if (!best || before(entry, *best, now))
                best = &entry;
            if (policy_ != Policy::sjf)
                break;
        }
    }
    return best;
}

Attempt Scheduler::candidate(const Ready& entry) const {
    const auto attempt = jobs_.at(entry.job).tiles.at(entry.tile - 1).attempt;
    if (attempt == std::numeric_limits<std::uint64_t>::max())
        throw std::overflow_error("tile attempt IDs exhausted");
    return {entry.job, entry.tile, attempt + 1};
}

std::optional<Attempt> Scheduler::next(Clock::time_point now) const {
    const auto* entry = front(now);
    return entry ? std::optional<Attempt>(candidate(*entry)) : std::nullopt;
}

void Scheduler::dispatched(Attempt id, pid_t pid, Clock::time_point selected,
                           Clock::time_point now) {
    const auto* entry = front(selected);
    if (!entry || !(id == candidate(*entry)) || pid <= 0)
        throw std::logic_error("dispatch does not match the next ready tile");
    auto& job = jobs_.at(id.job_id);
    auto& tile = job.tiles.at(id.tile_id - 1);
    auto& queue = job.priority == Priority::high ? high_ : normal_;
    const auto it = std::find_if(queue.begin(), queue.end(), [entry](const auto& queued) {
        return &queued == entry;
    });
    tile.history.push_back({id, pid, entry->enqueued, now, std::nullopt, "running"});
    tile.attempt = id.attempt_id;
    tile.state = TileState::running;
    queue.erase(it);
}

ScheduledTile* Scheduler::find(Attempt id) {
    const auto job = jobs_.find(id.job_id);
    if (job == jobs_.end() || !id.tile_id || id.tile_id > job->second.tiles.size())
        return nullptr;
    auto& tile = job->second.tiles[id.tile_id - 1];
    return id.attempt_id && id.attempt_id == tile.attempt ? &tile : nullptr;
}

bool Scheduler::begin_commit(const TileResult& result) {
    auto* tile = find(result.attempt);
    if (!tile || tile->state != TileState::running || tile->history.back().pid != result.pid)
        return false;
    const auto& image = result.image;
    const auto channels = result_channels(jobs_.at(result.attempt.job_id).operation);
    if (image.width != tile->rect.width || image.height != tile->rect.height ||
        image.channels != channels ||
        image.pixels.size() != static_cast<std::size_t>(image.width) * image.height * channels)
        return false;
    tile->state = TileState::committing;
    return true;
}

bool Scheduler::committed(Attempt id, Clock::time_point now) {
    auto* tile = find(id);
    if (!tile || tile->state != TileState::committing)
        return false;
    tile->state = TileState::committed;
    tile->history.back().ended = now;
    tile->history.back().outcome = "committed";
    ++jobs_.at(id.job_id).committed;
    return true;
}

bool Scheduler::retry(Attempt id, pid_t pid, Clock::time_point now, std::string reason) {
    auto* tile = find(id);
    if (!tile || (tile->state != TileState::running && tile->state != TileState::committing) ||
        tile->history.back().pid != pid)
        return false;
    enqueue(id.job_id, id.tile_id, now);
    tile->history.back().ended = now;
    tile->history.back().outcome = std::move(reason);
    tile->state = TileState::ready;
    return true;
}

std::vector<Attempt> Scheduler::ready_order(Clock::time_point now) const {
    std::vector<const Ready*> entries;
    entries.reserve(ready_count());
    for (const auto* queue : {&high_, &normal_})
        for (const auto& entry : *queue)
            entries.push_back(&entry);
    if (policy_ != Policy::priority)
        std::sort(entries.begin(), entries.end(), [this, now](auto left, auto right) {
            return before(*left, *right, now);
        });
    std::vector<Attempt> order;
    order.reserve(entries.size());
    for (const auto* entry : entries)
        order.push_back(candidate(*entry));
    return order;
}

} // namespace pv
