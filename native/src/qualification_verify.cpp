#include "qualification.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>

#include "maintenance.hpp"
#include "private_store.hpp"
#include "record_json.hpp"

namespace ghn::qualification {
namespace {
using ai::fields;
using publication::Manifest;

struct Head {
    long long sequence;
    long long period;
    std::string digest;
};

struct History {
    long long admitted = 0;
    std::vector<Head> heads;
};

void advance(History& history, const Value& position, long long period, bool settled) {
    const auto admitted = counter(position, "admitted"), through = counter(position, "through");
    check(through <= admitted && admitted >= history.admitted && (!settled || through == admitted), "unsettled_stream");
    history.admitted = admitted;
    const auto sha = field(position, "last_manifest_sha256").as_string();
    check(through ? publication::digest(sha) : sha.empty(), "invalid_checkpoint");
    auto& marks = history.heads;
    if (!marks.empty()) {
        check(through >= marks.back().sequence, "checkpoint_regressed");
        if (through == marks.back().sequence) {
            check(sha == marks.back().digest, "conflicting_checkpoint");
            return;
        }
    }
    marks.push_back({through, period, sha});
}

Value movement(const Value& first, const Value& last, std::initializer_list<const char*> keys) {
    auto result = Value::object();
    for (const auto key : keys) {
        const auto delta = counter(last, key) - counter(first, key);
        check(delta >= 0, "counter_regressed");
        result.set(key, delta);
    }
    return result;
}

Value process_usage(const Value& first, const Value& last) {
    auto result = movement(first, last, {"user_ticks", "system_ticks", "wchar", "read_bytes", "write_bytes"});
    const auto& unit = field(last, "unit");
    check(unit.is_null() == field(first, "unit").is_null(), "unit_changed");
    result.set("unit", unit.is_null() ? Value{} : movement(field(first, "unit"), unit, {"cpu_us", "write_bytes"}));
    return result;
}

struct Window {
    const Profile& profile;
    long long count = 0, boot = 0, wall = 0, last = 0, elapsed = 0, longest = 0;
    bool sealed = false;
    std::string session, previous;
    Value identity, initial, latest, peaks = Value::object(), lowest = Value::object();
    std::map<std::string, History> streams;

    explicit Window(const Profile& recipe) : profile(recipe) {}

    void peak(const std::string& key, long long value) {
        peaks.set(key, std::max(value, static_cast<long long>(peaks.integer(key))));
    }

    void sample(const Value& input, bool final) {
        const auto& disk = field(input, "storage");
        const bool fixed = field(identity, "fixed_inode_pool").as_bool();
        check(fixed != field(disk, "free_inodes").is_null(), "inode_reporting_changed");
        check(counter(disk, "free_bytes") >= profile.free_bytes &&
                  (!fixed || counter(disk, "free_inodes") >= profile.free_inodes),
              "reserve_breached");
        for (const auto key : {"free_bytes", "free_inodes"}) {
            if (field(disk, key).is_null())
                lowest.set(key, {});
            else
                lowest.set(key, std::min(counter(disk, key), static_cast<long long>(lowest.integer(key, INT64_MAX))));
        }
        for (const auto key : {"queued", "running", "outbox", "pending", "pending_bytes", "alerts", "research_active",
                               "research_queued", "research_failures", "volumes_in_pressure"})
            peak(key, counter(input, key));
        for (std::string actor : {"collector", "publisher"}) {
            const auto& values = field(input, actor);
            peak(actor + "_rss_pages", counter(values, "rss_pages"));
            peak(actor + "_descriptors", counter(values, "descriptors"));
            if (!field(values, "unit").is_null())
                peak(actor + "_unit_bytes", counter(field(values, "unit"), "memory_bytes"));
            if (count) process_usage(field(latest, actor), values);
        }
        for (const auto& [name, path] : profile.sensors)
            peak(name, counter(field(input, "sensors"), name));
        const auto& activity = field(input, "activity");
        for (std::string mode : {"standing", "mission"}) {
            const auto& runs = field(activity, mode);
            peak(mode + "_queue_ms_since_start", counter(runs, "max_queue_ms"));
            if (count)
                movement(field(field(latest, "activity"), mode), runs,
                         {"completed", "failed", "cancelled", "extraction_failures", "max_queue_ms"});
        }
        const bool drained = field(input, "drained").as_bool();
        if (!count || final) {
            check(drained == final, "invalid_drain_boundary");
            for (const auto key :
                 {"outbox", "pending", "pending_bytes", "running", "queued", "research_active", "research_queued"})
                check(!counter(input, key), "unsettled_boundary");
        }
        const auto& positions = field(input, "streams");
        check(positions.is_object() && positions.size() <= profile.receivers.size(), "wrong_stream_count");
        for (const auto& [key, entries] : streams)
            check(positions.has(key), "missing_stream");
        const auto period = count ? (count - 1) / (profile.period / profile.interval) : -1;
        for (const auto& [key, value] : positions.members()) {
            check(publication::digest(key), "invalid_stream");
            advance(streams[key], value, period, final || !count);
        }
    }

    void read(const std::string& line, const std::string& expected) {
        check(!sealed && !line.empty() && line.size() + 1 <= max_sample_bytes, "unexpected_sample");
        const auto data = json::parse(line);
        publication::unique_fields(data);
        check(data.str("schema") == "ghimera.qualification-sample/1" && counter(data, "sequence") == count &&
                  field(data, "previous_sha256").as_string() == previous && data.str("plan_sha256") == expected,
              "broken_sequence");
        const auto time = counter(data, "boot_ms");
        const auto at = counter(data, "unix_ms");
        const auto& reading = field(data, "sample");
        if (!count) {
            identity = field(data, "plan");
            check(hash(identity) == expected, "changed_plan");
            for (const auto& [key, value] : profile.pin.members())
                check(field(identity, key) == value, "profile_mismatch");
            check(publication::digest(identity.str("approval_sha256")) &&
                      publication::digest(identity.str("installation_sha256")),
                  "missing_authorization");
            session = data.str("session");
            check(publication::digest(session), "invalid_session");
            boot = last = time;
            wall = at;
            initial = reading;
        } else {
            check(!data.has("plan") && data.str("session") == session, "joined_runs");
            check(time > last && time - last <= 1000 * profile.gap, "sample_gap");
        }
        const auto due = count * 1000 * profile.interval;
        elapsed = time - boot;
        check(elapsed >= due && elapsed < due + 1000 * profile.interval && at >= wall &&
                  at - wall >= elapsed - 2000 - elapsed / 1000 && at - wall <= elapsed + 2000 + elapsed / 1000,
              "clock_discontinuity");
        longest = std::max(longest, time - last);
        last = time;
        const bool final = field(data, "sealed").as_bool();
        check(!final || elapsed >= profile.seconds * 1000, "short_window");
        check(elapsed < (profile.seconds + profile.drain + profile.interval) * 1000, "drain_timeout");
        sample(reading, final);
        sealed = final;
        latest = reading;
        previous = sha256_hex(line + "\n");
        ++count;
    }

    Value usage() const {
        auto report =
            fields({{"peaks", peaks}, {"minimum_free", lowest}, {"sensors_observed", profile.sensors.size()}});
        for (auto actor : {"collector", "publisher"})
            report.set(actor, process_usage(field(initial, actor), field(latest, actor)));
        for (auto mode : {"standing", "mission"}) {
            const auto& end = field(field(latest, "activity"), mode);
            auto runs = movement(field(field(initial, "activity"), mode), end,
                                 {"completed", "failed", "cancelled", "extraction_failures"});
            check(counter(runs, "completed") > 0, "no_collection_activity");
            runs.set("last_completed_ms", counter(end, "last_completed_ms"));
            report.set(mode, std::move(runs));
        }
        const auto& disk = field(latest, "storage");
        if (field(disk, "device_sectors_written").is_number())
            report.set("shared_device", movement(field(initial, "storage"), disk, {"device_sectors_written"}));
        return report;
    }
};

void read_log(Window& window, const fs::path& path, const std::string& expected, const std::string& sha) {
    const auto source = open_private_file(path, O_RDONLY, max_log_bytes);
    check(static_cast<bool>(source), "missing_log");
    std::string pending;
    struct stat data{};
    check(::fstat(source.get(), &data) == 0 && data.st_size >= 0 && data.st_size <= max_log_bytes, "report_capacity");
    const int fd = ::dup(source.get());
    check(fd >= 0, "missing_log");
    File input(::fdopen(fd, "rb"), std::fclose);
    if (!input) {
        ::close(fd);
        throw Refused("missing_log");
    }
    Sha256 digest;
    read_exact(input.get(), data.st_size, [&](std::string_view chunk) {
        check(digest.update(chunk), "digest_failed");
        while (!chunk.empty()) {
            const auto end = chunk.find('\n');
            pending.append(chunk.substr(0, end));
            check(pending.size() < max_sample_bytes, "oversize_sample");
            if (end == std::string_view::npos) break;
            window.read(pending, expected);
            pending.clear();
            chunk.remove_prefix(end + 1);
        }
    });
    check(digest.finish() == sha, "log_digest_mismatch");
    check(window.sealed && pending.empty(), "incomplete_log");
}

Value audit(const Window& window) {
    const auto& bundle = window.profile.bundle;
    const auto proof = ops::maintenance({"bundle", "audit", bundle});
    const auto& publication = field(proof, "publication");
    check(proof.str("database") == "ok" && publication.str("producer") == window.profile.policy.producer &&
              !counter(proof, "pending_deliveries") && !counter(proof, "pending_events") &&
              !counter(proof, "checkpoints") && !counter(proof, "partial_transfers") &&
              !counter(publication, "pending") && !counter(publication, "removing") &&
              counter(publication, "verified") == counter(publication, "checked_local") &&
              field(proof, "publication_checkpoints") == field(window.latest, "streams"),
          "incomplete_local_audit");
    const auto approval = json::parse(read_private_file(bundle / "state/.ghimera-grants", 1 << 20));
    publication::unique_fields(approval);
    check(hash(approval) == window.identity.str("approval_sha256"), "changed_authorization");
    check(publication::digest(proof.str("sha256")), "missing_inventory");
    return fields({{"installation_inventory_sha256", proof.str("sha256")},
                   {"checked_local", counter(publication, "checked_local")},
                   {"checked_receipts", counter(proof, "checked_receipts")}});
}

void approval(const Profile& profile, const Manifest& item) {
    const auto& grants = profile.policy.grants;
    check(std::any_of(grants.begin(), grants.end(),
                      [&](const Manifest& rule) {
                          return rule.approval == item.approval && rule.destination == item.destination &&
                                 rule.mode == item.mode && rule.source == item.source &&
                                 rule.revision == item.revision &&
                                 (rule.subject.empty() || rule.subject == item.subject);
                      }),
          "unapproved_delivery");
}

Value delivered(const Window& window) {
    const auto& profile = window.profile;
    using Counts = std::map<std::string, long long>;
    std::vector<Counts> load(profile.seconds / profile.period);
    auto totals = Value::object();
    auto checkpoints = Value::object();
    for (const auto& [destination, root] : profile.receivers) {
        const auto key = sha256_hex(profile.policy.producer + "/" + destination);
        auto found = window.streams.find(key);
        const auto finish = found == window.streams.end() ? 0 : found->second.admitted;
        const auto dir = root / "complete";
        if (!finish) {
            check(!fs::exists(dir) || fs::is_empty(dir), "unaccounted_stream");
            continue;
        }
        const auto& marks = found->second.heads;
        auto mark = marks.begin();
        if (mark != marks.end() && !mark->sequence) ++mark;
        const auto observe = [&](const Manifest& m, const std::string& digest, const publication::Counts& evidence) {
            check(mark != marks.end() && m.sequence <= mark->sequence &&
                      m.installation_sha256 == window.identity.str("installation_sha256"),
                  "recipient_mismatch");
            if (mark->period >= 0) {
                approval(profile, m);
                if (mark->period < static_cast<long long>(load.size())) ++load[mark->period][m.mode];
                auto mode = totals.has(m.mode) ? field(totals, m.mode) : Value::object();
                mode.set("deliveries", mode.integer("deliveries") + 1);
                mode.set("records", mode.integer("records") + evidence.records);
                mode.set("originals", mode.integer("originals") + evidence.originals);
                mode.set("relationships", mode.integer("relationships") + evidence.relationships);
                mode.set("citations", mode.integer("citations") + evidence.citations);
                mode.set("media", mode.integer("media") + evidence.media);
                mode.set("bindings", mode.integer("bindings") + evidence.bindings);
                totals.set(m.mode, std::move(mode));
            }
            if (m.sequence == mark->sequence) {
                check(digest == mark->digest, "recipient_checkpoint_mismatch");
                ++mark;
            }
        };
        // The local audit already checked the unique delivery keys and the full
        // chain. Bound receiver memory with disjoint, digest-anchored ranges.
        long long after = 0;
        std::string anchor;
        while (after < finish) {
            const auto through = finish - after > 10000 ? after + 10000 : 0;
            const auto verified = publication::verify_stream(root, after, through, anchor, observe);
            check(verified.integer("through") == (through ? through : finish), "recipient_mismatch");
            after = verified.integer("through");
            anchor = verified.str("last_manifest_sha256");
        }
        check(mark == marks.end(), "missing_receipt");
        checkpoints.set(key, fields({{"through", finish}, {"last_manifest_sha256", anchor}}));
    }
    check(checkpoints.size() == window.streams.size(), "unexpected_stream");
    auto minimum = Value::object();
    for (const auto& [mode, required] : profile.minimum) {
        long long least = INT64_MAX;
        for (auto& period : load)
            least = std::min(least, period[mode]);
        check(least >= required, "insufficient_load");
        minimum.set(mode, least);
    }
    return fields({{"modes", totals},
                   {"checkpoints", checkpoints},
                   {"periods", load.size()},
                   {"least_verified_in_period", minimum}});
}
}  // namespace

Value verify(const Profile& profile, const fs::path& log, const std::string& expected, const std::string& log_sha) {
    Window window(profile);
    read_log(window, log, expected, log_sha);
    auto activity = window.usage();
    Value evidence, local;
    try {
        local = audit(window);
    } catch (const Refused&) {
        throw;
    } catch (const std::exception&) {
        throw Refused("offline_audit_failed");
    }
    try {
        evidence = delivered(window);
    } catch (const Refused&) {
        throw;
    } catch (const std::exception&) {
        throw Refused("recipient_verification_failed");
    }
    return fields({{"schema", "ghimera.qualification-report/1"},
                   {"kind", profile.kind},
                   {"status", "verified_observations"},
                   {"plan_sha256", expected},
                   {"log_sha256", log_sha},
                   {"plan", window.identity},
                   {"started_unix_ms", window.wall},
                   {"elapsed_ms", window.elapsed},
                   {"samples", window.count},
                   {"max_gap_ms", window.longest},
                   {"activity", activity},
                   {"audit", local},
                   {"recipient", evidence},
                   {"unobserved_editions", "unknown"},
                   {"physical_pass", false},
                   {"deployment_approved", false}});
}
}  // namespace ghn::qualification
