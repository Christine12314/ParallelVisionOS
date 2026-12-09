#include "parallelvision/recovery_store.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

namespace pv::recovery {
namespace {

using json = nlohmann::json;
using oslab::fs::ErrorCode;
using oslab::fs::FsError;

struct Document {
    std::uint64_t job_id = 0;
    std::map<std::uint64_t, std::vector<DurableAttemptRecord>> histories;
    std::vector<DurableRecoveryEvent> events;
};

[[noreturn]] void corrupt(const std::string& message) {
    throw FsError(ErrorCode::corrupt, message);
}

void validate_attempt(const Attempt& attempt) {
    if (!attempt.job_id || !attempt.tile_id || !attempt.attempt_id)
        throw std::invalid_argument("attempt IDs must be nonzero");
}

std::uint64_t parse_id(const json& value) {
    if (!value.is_string())
        corrupt("recovery IDs must be decimal strings");
    const auto text = value.get<std::string>();
    std::uint64_t result = 0;
    const auto parsed = std::from_chars(
        text.data(), text.data() + text.size(), result
    );
    if (text.empty() || text.front() == '0' ||
        parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
        !result) {
        corrupt("invalid canonical recovery ID");
    }
    return result;
}

std::int64_t parse_time(const json& value) {
    if (!value.is_number_integer())
        corrupt("recovery timestamp must be integer epoch milliseconds");
    try {
        return value.get<std::int64_t>();
    } catch (const std::exception&) {
        corrupt("recovery timestamp is outside int64 range");
    }
}

pid_t parse_pid(const json& value) {
    if (!value.is_number_integer())
        corrupt("recovery PID must be an integer");
    try {
        const auto pid = value.get<std::int64_t>();
        if (pid < 0 || static_cast<std::uint64_t>(pid) >
                           static_cast<std::uint64_t>(
                               std::numeric_limits<pid_t>::max())) {
            corrupt("recovery PID is out of range");
        }
        return static_cast<pid_t>(pid);
    } catch (const FsError&) {
        throw;
    } catch (const std::exception&) {
        corrupt("invalid recovery PID");
    }
}

json encode_attempt(const Attempt& attempt) {
    return {
        {"job_id", std::to_string(attempt.job_id)},
        {"tile_id", std::to_string(attempt.tile_id)},
        {"attempt_id", std::to_string(attempt.attempt_id)}
    };
}

Attempt decode_attempt(const json& value) {
    if (!value.is_object())
        corrupt("recovery attempt must be an object");
    return {
        parse_id(value.at("job_id")),
        parse_id(value.at("tile_id")),
        parse_id(value.at("attempt_id"))
    };
}

json encode_document(const Document& document) {
    json tiles = json::array();
    for (const auto& [tile_id, history] : document.histories) {
        json attempts = json::array();
        for (const auto& record : history) {
            json item{
                {"id", encode_attempt(record.id)},
                {"pid", record.pid},
                {"reserved_ms", record.reserved_ms},
                {"outcome", record.outcome}
            };
            item["dispatched_ms"] = record.dispatched_ms
                ? json(*record.dispatched_ms) : json(nullptr);
            item["ended_ms"] = record.ended_ms
                ? json(*record.ended_ms) : json(nullptr);
            attempts.push_back(std::move(item));
        }
        tiles.push_back({
            {"tile_id", std::to_string(tile_id)},
            {"history", std::move(attempts)}
        });
    }

    json events = json::array();
    for (const auto& event : document.events) {
        json item{
            {"time_ms", event.time_ms},
            {"type", event.type},
            {"pid", event.pid},
            {"detail", event.detail}
        };
        item["attempt"] = event.attempt
            ? encode_attempt(*event.attempt) : json(nullptr);
        events.push_back(std::move(item));
    }
    return {
        {"schema_version", 1},
        {"job_id", std::to_string(document.job_id)},
        {"tiles", std::move(tiles)},
        {"events", std::move(events)}
    };
}

Document decode_document(const oslab::fs::Bytes& bytes,
                         std::uint64_t expected_job_id) {
    try {
        const auto root = json::parse(bytes.begin(), bytes.end());
        if (!root.is_object() ||
            !root.at("schema_version").is_number_integer() ||
            root.at("schema_version").get<int>() != 1) {
            corrupt("unsupported or invalid recovery schema");
        }

        Document document;
        document.job_id = parse_id(root.at("job_id"));
        if (document.job_id != expected_job_id)
            corrupt("recovery job ID does not match path");
        if (!root.at("tiles").is_array() || !root.at("events").is_array())
            corrupt("recovery tiles/events must be arrays");

        std::set<std::uint64_t> seen_tiles;
        for (const auto& tile : root.at("tiles")) {
            if (!tile.is_object() || !tile.at("history").is_array())
                corrupt("invalid recovery tile entry");
            const auto tile_id = parse_id(tile.at("tile_id"));
            if (!seen_tiles.insert(tile_id).second)
                corrupt("duplicate recovery tile ID");
            auto& history = document.histories[tile_id];

            std::uint64_t previous_attempt = 0;
            for (const auto& item : tile.at("history")) {
                if (!item.is_object())
                    corrupt("invalid durable attempt record");
                const auto attempt = decode_attempt(item.at("id"));
                if (attempt.job_id != expected_job_id ||
                    attempt.tile_id != tile_id ||
                    attempt.attempt_id <= previous_attempt) {
                    corrupt("recovery attempt IDs are inconsistent");
                }
                previous_attempt = attempt.attempt_id;
                DurableAttemptRecord record{
                    attempt,
                    parse_pid(item.at("pid")),
                    parse_time(item.at("reserved_ms")),
                    std::nullopt,
                    std::nullopt,
                    item.at("outcome").get<std::string>()
                };
                if (!item.at("dispatched_ms").is_null())
                    record.dispatched_ms = parse_time(item.at("dispatched_ms"));
                if (!item.at("ended_ms").is_null())
                    record.ended_ms = parse_time(item.at("ended_ms"));
                if (record.outcome.empty() ||
                    (record.dispatched_ms &&
                     (record.pid <= 0 ||
                      *record.dispatched_ms < record.reserved_ms)) ||
                    (record.ended_ms &&
                     *record.ended_ms <
                         record.dispatched_ms.value_or(record.reserved_ms)) ||
                    (record.ended_ms &&
                     (record.outcome == "reserved" ||
                      record.outcome == "running" ||
                      record.outcome == "committing"))) {
                    corrupt("invalid durable attempt state");
                }
                history.push_back(std::move(record));
            }
        }

        for (const auto& item : root.at("events")) {
            if (!item.is_object())
                corrupt("invalid durable recovery event");
            DurableRecoveryEvent event{
                parse_time(item.at("time_ms")),
                item.at("type").get<std::string>(),
                parse_pid(item.at("pid")),
                std::nullopt,
                item.at("detail").get<std::string>()
            };
            if (event.type.empty())
                corrupt("recovery event type is empty");
            if (!item.at("attempt").is_null()) {
                event.attempt = decode_attempt(item.at("attempt"));
                if (event.attempt->job_id != expected_job_id)
                    corrupt("event attempt belongs to a different job");
            }
            document.events.push_back(std::move(event));
        }
        return document;
    } catch (const FsError&) {
        throw;
    } catch (const std::exception& error) {
        corrupt(std::string("invalid recovery JSON: ") + error.what());
    }
}

Document read_document(oslab::fs::FileSystem& filesystem,
                       std::uint64_t job_id) {
    try {
        return decode_document(
            filesystem.read(RecoveryStore::path(job_id)), job_id
        );
    } catch (const FsError& error) {
        if (error.code() != ErrorCode::not_found)
            throw;
        return Document{job_id, {}, {}};
    }
}

void write_document(oslab::fs::FileSystem& filesystem,
                   const Document& document) {
    const auto encoded = encode_document(document).dump(2);
    const oslab::fs::Bytes bytes(encoded.begin(), encoded.end());
    filesystem.write_atomic(RecoveryStore::path(document.job_id), bytes);
}

std::vector<DurableAttemptRecord>& history_for(Document& document,
                                                std::uint64_t tile_id) {
    return document.histories[tile_id];
}

DurableAttemptRecord* find_attempt(Document& document, Attempt attempt) {
    const auto found = document.histories.find(attempt.tile_id);
    if (found == document.histories.end())
        return nullptr;
    const auto record = std::find_if(
        found->second.begin(), found->second.end(),
        [attempt](const auto& item) { return item.id == attempt; }
    );
    return record == found->second.end() ? nullptr : &*record;
}

void validate_event_attempt(std::uint64_t job_id,
                            const std::optional<Attempt>& attempt) {
    if (!attempt)
        return;
    validate_attempt(*attempt);
    if (attempt->job_id != job_id)
        throw std::invalid_argument("event attempt belongs to another job");
}

} // namespace

RecoveryStore::RecoveryStore(oslab::fs::FileSystem& filesystem)
    : filesystem_(filesystem) {}

std::string RecoveryStore::path(std::uint64_t job_id) {
    if (!job_id)
        throw std::invalid_argument("job ID must be nonzero");
    return "/jobs/" + std::to_string(job_id) + "/recovery.json";
}

std::int64_t RecoveryStore::to_epoch_ms(WallClock::time_point timestamp) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        timestamp.time_since_epoch()
    ).count();
}

void RecoveryStore::reserve_attempt(Attempt attempt,
                                    WallClock::time_point timestamp) {
    validate_attempt(attempt);
    auto document = read_document(filesystem_, attempt.job_id);
    auto& history = history_for(document, attempt.tile_id);
    if (std::any_of(history.begin(), history.end(), [attempt](const auto& item) {
            return item.id == attempt;
        })) {
        return;
    }
    const auto last_attempt = history.empty() ? 0 : history.back().id.attempt_id;
    if (last_attempt == std::numeric_limits<std::uint64_t>::max() ||
        attempt.attempt_id != last_attempt + 1) {
        throw std::logic_error("attempt reservation must be the next ID");
    }
    history.push_back({
        attempt, 0, to_epoch_ms(timestamp), std::nullopt, std::nullopt,
        "reserved"
    });
    write_document(filesystem_, document);
}

void RecoveryStore::mark_dispatched(Attempt attempt, pid_t pid,
                                    WallClock::time_point timestamp) {
    validate_attempt(attempt);
    if (pid <= 0)
        throw std::invalid_argument("dispatched PID must be positive");
    auto document = read_document(filesystem_, attempt.job_id);
    auto* record = find_attempt(document, attempt);
    if (!record)
        throw std::logic_error("cannot dispatch an unreserved attempt");
    if (record->dispatched_ms) {
        if (record->pid != pid)
            throw std::logic_error("attempt was dispatched to a different PID");
        return;
    }
    if (record->ended_ms)
        throw std::logic_error("cannot dispatch a finished attempt");
    record->pid = pid;
    record->dispatched_ms = to_epoch_ms(timestamp);
    record->outcome = "running";
    write_document(filesystem_, document);
}

void RecoveryStore::finish_attempt(Attempt attempt, pid_t pid,
                                   std::string outcome,
                                   WallClock::time_point timestamp) {
    validate_attempt(attempt);
    if (pid < 0 || outcome.empty())
        throw std::invalid_argument("invalid attempt completion");
    auto document = read_document(filesystem_, attempt.job_id);
    auto* record = find_attempt(document, attempt);
    if (!record)
        throw std::logic_error("cannot finish an unreserved attempt");
    if (record->ended_ms) {
        if (record->pid == pid && record->outcome == outcome)
            return;
        throw std::logic_error("attempt already finished differently");
    }
    if (record->pid > 0 && pid > 0 && record->pid != pid)
        throw std::logic_error("attempt completion PID does not match");
    if (pid > 0)
        record->pid = pid;
    record->ended_ms = to_epoch_ms(timestamp);
    record->outcome = std::move(outcome);
    write_document(filesystem_, document);
}

void RecoveryStore::append_event(std::uint64_t job_id,
                                 DurableRecoveryEvent event) {
    if (!job_id)
        throw std::invalid_argument("job ID must be nonzero");
    if (event.type.empty() || event.pid < 0)
        throw std::invalid_argument("invalid recovery event");
    validate_event_attempt(job_id, event.attempt);
    auto document = read_document(filesystem_, job_id);
    document.events.push_back(std::move(event));
    write_document(filesystem_, document);
}

void RecoveryStore::append_event(std::uint64_t job_id,
                                 WallClock::time_point timestamp,
                                 std::string type, pid_t pid,
                                 std::optional<Attempt> attempt,
                                 std::string detail) {
    if (type.empty() || pid < 0)
        throw std::invalid_argument("invalid recovery event");
    if (!job_id)
        throw std::invalid_argument("job ID must be nonzero");
    validate_event_attempt(job_id, attempt);
    auto document = read_document(filesystem_, job_id);
    document.events.push_back({
        to_epoch_ms(timestamp), std::move(type), pid, attempt,
        std::move(detail)
    });
    write_document(filesystem_, document);
}

RecoveryState RecoveryStore::load(std::uint64_t job_id,
                                  std::size_t tile_count) {
    if (!job_id || !tile_count)
        throw std::invalid_argument("job ID and tile count must be nonzero");
    const auto document = read_document(filesystem_, job_id);
    RecoveryState state;
    state.job_id = job_id;
    state.tiles.resize(tile_count);
    state.events = document.events;
    for (const auto& [tile_id, history] : document.histories) {
        if (!tile_id || tile_id > tile_count)
            corrupt("recovery tile ID is outside the manifest");
        auto& tile = state.tiles.at(static_cast<std::size_t>(tile_id - 1));
        tile.history = history;
        if (!history.empty())
            tile.last_attempt = history.back().id.attempt_id;
    }
    for (const auto& event : state.events) {
        if (event.attempt && event.attempt->tile_id > tile_count)
            corrupt("recovery event tile ID is outside the manifest");
    }
    return state;
}

RecoveryState RecoveryStore::reconcile(
    const storage::RecoveryJob& storage_job,
    WallClock::time_point timestamp) {
    const auto job_id = storage_job.manifest.job_id;
    const auto tile_count = storage_job.manifest.tiles.size();
    if (!job_id || !tile_count)
        throw std::invalid_argument("storage recovery job is incomplete");

    auto state = load(job_id, tile_count);
    std::vector<std::optional<Attempt>> committed(tile_count);
    std::vector<bool> missing(tile_count, false);

    for (const auto attempt : storage_job.committed) {
        validate_attempt(attempt);
        if (attempt.job_id != job_id || attempt.tile_id > tile_count)
            corrupt("C committed tile identity is outside the manifest");
        auto& slot = committed.at(static_cast<std::size_t>(attempt.tile_id - 1));
        if (slot)
            corrupt("C returned duplicate committed tile IDs");
        slot = attempt;
    }
    for (const auto tile_id : storage_job.missing) {
        if (!tile_id || tile_id > tile_count)
            corrupt("C missing tile ID is outside the manifest");
        const auto index = static_cast<std::size_t>(tile_id - 1);
        if (missing.at(index) || committed.at(index))
            corrupt("C recovery tile classifications overlap or duplicate");
        missing[index] = true;
    }
    for (std::size_t i = 0; i < tile_count; ++i) {
        if (!committed[i] && !missing[i])
            corrupt("C omitted a tile recovery classification");
    }

    const auto now_ms = to_epoch_ms(timestamp);
    auto document = read_document(filesystem_, job_id);
    for (std::size_t i = 0; i < tile_count; ++i) {
        auto& recovered = state.tiles[i];
        auto& history = history_for(document, i + 1);
        if (committed[i]) {
            const auto persisted_attempt = committed[i]->attempt_id;
            recovered.committed = true;
            recovered.last_attempt = std::max(
                recovered.last_attempt, persisted_attempt
            );

            const auto committed_record = std::find_if(
                history.begin(), history.end(),
                [&](const auto& record) {
                    return record.id == *committed[i];
                }
            );
            if (committed_record == history.end() &&
                (history.empty() ||
                 history.back().id.attempt_id < persisted_attempt)) {
                history.push_back({
                    *committed[i], 0, now_ms, std::nullopt, now_ms,
                    "committed_recovered"
                });
            }

            if (!history.empty() && !history.back().ended_ms) {
                history.back().ended_ms = std::max(now_ms,
                    history.back().dispatched_ms.value_or(history.back().reserved_ms));
                history.back().outcome = "committed_recovered";
            }
            state.events.push_back({
                now_ms, "tile_committed_recovered",
                committed[i]->attempt_id ==
                        (history.empty() ? 0 : history.back().id.attempt_id)
                    ? history.back().pid : 0,
                *committed[i],
                "C committed tile is authoritative"
            });
        } else {
            recovered.committed = false;
            if (!history.empty() && !history.back().ended_ms) {
                history.back().ended_ms = std::max(now_ms,
                    history.back().dispatched_ms.value_or(history.back().reserved_ms));
                history.back().outcome = "interrupted_by_restart";
            }
            state.events.push_back({
                now_ms, "tile_missing_reconciled", 0, std::nullopt,
                "C reports tile " + std::to_string(i + 1) + " missing"
            });
        }
        recovered.history = history;
        if (!history.empty())
            recovered.last_attempt = std::max(
                recovered.last_attempt, history.back().id.attempt_id
            );
    }

    document.events = state.events;
    write_document(filesystem_, document);
    state.reconciled = true;
    return state;
}

std::vector<pv::RecoveredTile> scheduler_tiles(const RecoveryState& state) {
    if (!state.reconciled)
        throw std::logic_error(
            "scheduler state requires C-verified reconciliation"
        );
    std::vector<pv::RecoveredTile> result;
    result.reserve(state.tiles.size());
    for (const auto& tile : state.tiles)
        result.push_back({tile.committed, tile.last_attempt});
    return result;
}

} // namespace pv::recovery
