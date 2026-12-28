#include "qualification.hpp"

#include <fcntl.h>
#include <sys/random.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <ostream>
#include <thread>

#include "private_store.hpp"
#include "record_json.hpp"

namespace ghn::qualification {
using ai::fields;
namespace {
std::string random_id() {
    std::array<unsigned char, 32> nonce{};
    check(::getrandom(nonce.data(), nonce.size(), 0) == static_cast<ssize_t>(nonce.size()), "entropy_unavailable");
    return hex(nonce.data(), nonce.size());
}

Value error(const std::string& code) {
    return fields({{"schema", "ghimera.qualification-refusal/1"}, {"ok", false}, {"reason", code}});
}

Value run(const std::vector<std::string>& args, const std::atomic<bool>& stop) {
    check((args.size() == 2 && args[0] == "plan") || (args.size() == 4 && args[0] == "record") ||
              (args.size() == 5 && args[0] == "verify"),
          "usage");
    auto profile = Profile::load(args[1]);
    if (args[0] == "plan") {
        auto identity = observe(profile).identity;
        const auto pin = hash(identity);
        return fields({{"plan", std::move(identity)}, {"plan_sha256", pin}});
    }
    check(publication::digest(args[2]), "invalid_plan_digest");
    auto log = fs::absolute(args[3]).lexically_normal();
    refuse_symlinks(log.parent_path());
    check_private_directory(log.parent_path());
    if (args[0] == "record") return capture(profile, log, args[2], stop);
    check(publication::digest(args[4]), "invalid_log_digest");
    return verify(profile, log, args[2], args[4]);
}
}  // namespace

Value capture(const Profile& profile, const fs::path& log, const std::string& expected, const std::atomic<bool>& stop) {
    const auto session = random_id();
    auto reading = observe(profile);
    check(hash(reading.identity) == expected, "changed_plan");
    const auto first = milliseconds(CLOCK_BOOTTIME);
    const auto wall = milliseconds(CLOCK_REALTIME);
    const auto end = first + 1000 * profile.seconds;
    const auto deadline = end + 1000 * profile.drain;
    const auto interval = 1000 * profile.interval;
    for (const auto key : {"queued", "running", "research_active", "research_queued", "pending", "outbox"})
        check(!counter(reading.sample, key), "unsettled_boundary");
    check(!field(reading.sample, "drained").as_bool(), "invalid_drain_boundary");
    Descriptor sink(::open(log.c_str(), O_WRONLY | O_EXCL | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600));
    check(static_cast<bool>(sink), "new_log_required");
    Sha256 digest;
    std::string previous;
    long long total = 0, seq = 0, last = first;
    while (!stop.load()) {
        const auto due = first + seq * interval;
        if (seq) {
            while (!stop.load()) {
                const auto left = due - milliseconds(CLOCK_BOOTTIME);
                if (left <= 0) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(std::min(left, 250LL)));
            }
            check(!stop.load(), "interrupted");
            reading = observe(profile);
        }
        const auto now = seq ? milliseconds(CLOCK_BOOTTIME) : first;
        const auto at = seq ? milliseconds(CLOCK_REALTIME) : wall;
        check(hash(reading.identity) == expected, "changed_plan");
        check(now >= due && now < due + interval && now - last <= 1000 * profile.gap, "sample_gap");
        check(now < deadline + interval, "drain_timeout");
        const bool done = now >= end && field(reading.sample, "drained").as_bool();
        auto row = fields({{"schema", "ghimera.qualification-sample/1"},
                           {"session", session},
                           {"sequence", seq},
                           {"boot_ms", now},
                           {"unix_ms", at},
                           {"plan_sha256", expected},
                           {"previous_sha256", previous},
                           {"sample", std::move(reading.sample)},
                           {"sealed", done}});
        if (!seq) row.set("plan", reading.identity);
        auto line = json::dump(row) + "\n";
        total += static_cast<long long>(line.size());
        check(line.size() <= max_sample_bytes && total <= max_log_bytes, "report_capacity");
        check(!stop.load(), "interrupted");
        write_and_sync(sink.get(), line);
        if (!seq) sync_directory(log.parent_path());
        check(digest.update(line), "digest_failed");
        previous = sha256_hex(line);
        last = now;
        ++seq;
        if (done) {
            check(profile.binaries() == field(reading.identity, "build"), "changed_build");
            const auto sha = digest.finish();
            check(file_digest(log, max_log_bytes) == sha, "changed_log");
            return fields({{"schema", "ghimera.qualification-record/1"},
                           {"kind", profile.kind},
                           {"plan_sha256", expected},
                           {"log_sha256", sha},
                           {"log_bytes", total},
                           {"recorder", recorder_cost()},
                           {"samples", seq},
                           {"elapsed_ms", now - first},
                           {"offline_verification_required", true}});
        }
    }
    throw Refused("interrupted");
}

int command(const std::vector<std::string>& args, const std::atomic<bool>& stop, std::ostream& out) {
    try {
        out << json::dump(run(args, stop)) << '\n';
        return 0;
    } catch (const Refused& e) {
        auto result = error(e.what());
        if (result.str("reason") == "usage")
            result.set("usage", "qualification plan PROFILE | record PROFILE PLAN_SHA256 LOG | verify PROFILE "
                                "PLAN_SHA256 LOG LOG_SHA256");
        out << json::dump(result) << '\n';
    } catch (const std::exception&) {
        out << json::dump(error("invalid_or_unavailable_input")) << '\n';
    }
    return 1;
}
}  // namespace ghn::qualification
