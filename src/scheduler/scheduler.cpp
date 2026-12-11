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
    result_channels(operation); // Validate before publishing the job.
    ScheduledJob state{priority, operation, now, 0, {}, {}};
    for (auto rect : split_image(width, height))
        state.tiles.push_back({rect, TileState::ready, 0, {}});
    insert_ready_job(job, std::move(state), now);
}

void Scheduler::insert_ready_job(std::uint64_t id, ScheduledJob job, Clock::time_point now) {
    if (!id || jobs_.count(id))
        throw std::invalid_argument("invalid or duplicate job ID");
    auto& queue = job.priority == Priority::high ? high_ : normal_;
    const auto original_size = queue.size();
    const auto& tiles = jobs_.emplace(id, std::move(job)).first->second.tiles;
    try {
        for (std::size_t i = 0; i < tiles.size(); ++i)
            if (tiles[i].state == TileState::ready)
                enqueue(id, i + 1, now);
    } catch (...) {
        while (queue.size() > original_size)
            queue.pop_back();
        jobs_.erase(id);
        throw;
    }
}

void Scheduler::resume_job(std::uint64_t id, Priority priority, Operation operation,
                           const std::vector<TileRect>& rects,
                           const std::vector<RecoveredTile>& recovered, Clock::time_point now) {
    if (rects.empty() || rects.size() != recovered.size())
        throw std::invalid_argument("stored tile state does not match manifest");
    result_channels(operation);
    ScheduledJob job{priority, operation, now, 0, {}, {}};
    job.tiles.reserve(rects.size());
    for (std::size_t i = 0; i < rects.size(); ++i) {
        const auto [committed, last_attempt] = recovered[i];
        if (!committed && last_attempt == std::numeric_limits<std::uint64_t>::max())
            throw std::overflow_error("tile attempt IDs exhausted");
        job.tiles.push_back({rects[i], committed ? TileState::committed : TileState::ready,
                             last_attempt, {}});
        job.committed += committed;
    }
    insert_ready_job(id, std::move(job), now);
}

void Scheduler::restore_job(std::uint64_t id, Priority priority, Operation operation,
                            const std::vector<TileRect>& rects, const std::vector<bool>& committed,
                            std::string failure, Clock::time_point now) {
    if (rects.size() != committed.size())
        throw std::invalid_argument("stored tile state does not match manifest");
    ScheduledJob job{priority, operation, now, 0, {}, std::move(failure)};
    for (std::size_t i = 0; i < rects.size(); ++i) {
        job.tiles.push_back({rects[i], committed[i] ? TileState::committed : TileState::failed, 0, {}});
        job.committed += committed[i];
    }
    if (!jobs_.emplace(id, std::move(job)).second)
        throw std::logic_error("duplicate stored job");
}

void Scheduler::fail_job(std::uint64_t id, std::string reason, Clock::time_point now) {
    auto& job = jobs_.at(id);
    job.failure = std::move(reason);
    for (auto* queue : {&high_, &normal_}) {
        queue->erase(std::remove_if(queue->begin(), queue->end(), [id](const auto& item) {
            return item.job == id;
        }), queue->end());
    }
    for (auto& tile : job.tiles) {
        if (tile.state == TileState::committed)
            continue;
        tile.state = TileState::failed;
        if (!tile.history.empty() && !tile.history.back().ended) {
            tile.history.back().ended = now;
            tile.history.back().outcome = job.failure;
        }
    }
}

void Scheduler::enqueue(std::uint64_t job, std::uint64_t tile, Clock::time_point now) {
    const auto& state = jobs_.at(job);
    const auto rect = state.tiles.at(tile - 1).rect;
    const auto weight = state.operation == Operation::blur ? 9u : 1u;
    auto& queue = state.priority == Priority::high ? high_ : normal_;
    queue.push_back({job, tile, ++sequence_,
                     static_cast<std::uint64_t>(rect.width) * rect.height * weight, now});
}

Priority Scheduler::effective_priority(const Ready& entry, Clock::time_point now) const {
    if (policy_ == Policy::aging && now - entry.enqueued >= aging_after_)
        return Priority::high;
    return jobs_.at(entry.job).priority;
}

bool Scheduler::before(const Ready& left, const Ready& right, Clock::time_point now) const {
    if (policy_ == Policy::aging) {
        const auto left_priority = effective_priority(left, now);
        const auto right_priority = effective_priority(right, now);
        if (left_priority != right_priority)
            return left_priority == Priority::high;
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

std::vector<const Scheduler::Ready*> Scheduler::ordered_entries(Clock::time_point now) const {
    std::vector<const Ready*> entries;
    entries.reserve(ready_count());
    for (const auto* queue : {&high_, &normal_})
        for (const auto& entry : *queue)
            entries.push_back(&entry);
    if (policy_ != Policy::priority)
        std::sort(entries.begin(), entries.end(), [this, now](auto left, auto right) {
            return before(*left, *right, now);
        });
    return entries;
}

std::vector<WaitingTile> Scheduler::waiting_tiles(Clock::time_point now) const {
    const auto entries = ordered_entries(now);
    std::vector<WaitingTile> tiles;
    tiles.reserve(entries.size());
    for (const auto* entry : entries)
        tiles.push_back({candidate(*entry),
            std::chrono::duration_cast<std::chrono::milliseconds>(now - entry->enqueued),
            jobs_.at(entry->job).priority, effective_priority(*entry, now)});
    return tiles;
}

std::vector<Attempt> Scheduler::ready_order(Clock::time_point now) const {
    const auto entries = ordered_entries(now);
    std::vector<Attempt> order;
    order.reserve(entries.size());
    for (const auto* entry : entries)
        order.push_back(candidate(*entry));
    return order;
}

} // namespace pv
