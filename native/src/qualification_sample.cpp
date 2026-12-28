#include "qualification.hpp"

#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <fstream>
#include <sstream>

#include "operations.hpp"
#include "record_json.hpp"
#include "running_api.hpp"

namespace ghn::qualification {
namespace {
using ai::fields;

std::string read_kernel(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::string bytes(65536, '\0');
    in.read(bytes.data(), bytes.size());
    check(in.eof() && !in.bad(), "kernel_counter_unavailable");
    bytes.resize(in.gcount());
    return bytes;
}

long long number(const std::string& text) {
    long long value = 0;
    const auto end = text.data() + text.size();
    auto result = std::from_chars(text.data(), end, value);
    check(result.ec == std::errc{} && result.ptr == end && value >= 0, "invalid_kernel_counter");
    return value;
}

Value get(RunningApi& service, const std::string& path) {
    auto reply = service.ask("GET", path);
    check(reply.status == 200, "service_snapshot_unavailable");
    return std::move(reply.body);
}

Value group(const fs::path& proc) {
    const auto entry = py_strip(read_kernel(proc / "cgroup"));
    if (!entry.starts_with("0::/") || !entry.ends_with(".service") || entry.find("..") != std::string::npos) return {};
    // Process counters exclude exited children. Retain separate unit totals
    // for a service running in its own cgroup v2, including its workers.
    const auto root = fs::path("/sys/fs/cgroup") / entry.substr(4);
    if (!fs::exists(root / "io.stat") || !fs::exists(root / "memory.current") || !fs::exists(root / "cpu.stat"))
        return {};
    std::istringstream cpu(read_kernel(root / "cpu.stat")), io(read_kernel(root / "io.stat"));
    std::string key, val;
    long long usage = -1, writes = 0;
    while (cpu >> key >> val)
        if (key == "usage_usec") usage = number(val);
    while (io >> val)
        if (val.starts_with("wbytes=")) {
            const auto bytes = number(val.substr(7));
            check(writes <= INT64_MAX - bytes, "invalid_kernel_counter");
            writes += bytes;
        }
    check(usage >= 0, "invalid_kernel_counter");
    return fields({{"cpu_us", usage},
                   {"write_bytes", writes},
                   {"memory_bytes", number(py_strip(read_kernel(root / "memory.current")))}});
}

void process_io(const fs::path& proc, Value& out) {
    std::istringstream io(read_kernel(proc / "io"));
    std::string name, value;
    while (io >> name >> value)
        if (name == "wchar:" || name == "write_bytes:" || name == "read_bytes:")
            out.set(name.substr(0, name.size() - 1), number(value));
    check(out.has("wchar") && out.has("write_bytes") && out.has("read_bytes"), "missing_process_io");
    long long descriptors = 0;
    for ([[maybe_unused]] const auto& fd : fs::directory_iterator(proc / "fd"))
        ++descriptors;
    out.set("descriptors", descriptors);
}

Value process(const Profile& profile, long long pid, bool publisher, Value& identity) {
    const auto proc = fs::path("/proc") / std::to_string(pid);
    check(pid > 1 && fs::equivalent(profile.package / "bin/ghimera-native", proc / "exe"), "changed_running_build");
    const auto command = read_kernel(proc / "cmdline");
    const auto args = split(command, '\0');
    if (publisher) {
        check(args.size() >= 4 && args[1] == "publish" && args[2] == "serve" && args[3] == profile.policy.path,
              "wrong_publisher");
    } else {
        const auto has = [&](const std::string& key) { return std::find(args.begin(), args.end(), key) != args.end(); };
        check(args.size() >= 2 && args[1] == "api" && has("--native-only") && has(profile.policy.path) &&
                  has(profile.socket),
              "wrong_collector");
        check(profile.kind == "rehearsal" ? has("--replay") : !has("--replay") && !has("--test-server"),
              "wrong_trial_kind");
        for (auto it = args.begin(); it != args.end(); ++it)
            if (*it == "--service" || *it == "--decisions")
                check(it + 1 != args.end() &&
                          std::find(profile.inputs.begin(), profile.inputs.end(), *(it + 1)) != profile.inputs.end(),
                      "unbound_input");
    }
    const auto stat = read_kernel(proc / "stat");
    const auto right = stat.rfind(')');
    check(right != std::string::npos, "invalid_process");
    const auto data = split(py_strip(stat.substr(right + 1)), ' ');
    check(data.size() >= 22, "invalid_process");
    identity.set(
        publisher ? "publisher_sha256" : "collector_sha256",
        hash(json::Array{pid, number(data[19]), sha256_hex(command), sha256_hex(read_kernel(proc / "cgroup"))}));
    auto out = fields({{"user_ticks", number(data[11])},
                       {"system_ticks", number(data[12])},
                       {"rss_pages", number(data[21])},
                       {"unit", group(proc)}});
    process_io(proc, out);
    return out;
}

Value hardware() {
    utsname names{};
    check(::uname(&names) == 0 && std::string_view(names.sysname) == "Linux", "unsupported_platform");
    auto pages = ::sysconf(_SC_PHYS_PAGES), bytes = ::sysconf(_SC_PAGESIZE), ticks = ::sysconf(_SC_CLK_TCK),
         cores = ::sysconf(_SC_NPROCESSORS_ONLN);
    check(pages > 0 && bytes > 0 && ticks > 0 && cores > 0, "hardware_unavailable");
    return fields({{"architecture", names.machine},
                   {"kernel", names.release},
                   {"logical_cpus", cores},
                   {"page_bytes", bytes},
                   {"physical_pages", pages},
                   {"ticks_per_second", ticks},
                   {"boot_sha256", sha256_hex(read_kernel("/proc/sys/kernel/random/boot_id"))},
                   {"host_sha256", sha256_hex(read_kernel("/etc/machine-id"))}});
}

Value volume(const Profile& profile, Value& identity) {
    struct statvfs v{};
    struct stat st{};
    const auto& path = profile.policy.state;
    check(!::statvfs(path.c_str(), &v) && !::stat(path.c_str(), &st) && v.f_frsize && !(v.f_flag & ST_RDONLY),
          "storage_unavailable");
    const auto device = std::to_string(major(st.st_dev)) + ":" + std::to_string(minor(st.st_dev));
    identity.set("state_volume_sha256", hash(json::Array{device, v.f_fsid, st.st_ino}));
    identity.set("fixed_inode_pool", v.f_files != 0);
    auto result = fields({{"free_bytes", v.f_bavail * v.f_frsize},
                          {"free_inodes", v.f_files ? Value(v.f_favail) : Value{}},
                          {"device_sectors_written", {}}});
    check(counter(result, "free_bytes") >= profile.free_bytes &&
              (!v.f_files || counter(result, "free_inodes") >= profile.free_inodes),
          "reserve_breached");
    const auto stats = fs::path("/sys/dev/block") / device / "stat";
    if (fs::exists(stats)) {
        std::istringstream row(read_kernel(stats));
        std::string token;
        for (int i = 0; i < 7; ++i)
            check(static_cast<bool>(row >> token), "invalid_device_stats");
        result.set("device_sectors_written", number(token));
    }
    return result;
}

Value sensors(const Profile& profile) {
    auto values = fields({{"temperature_millicelsius", {}}, {"power_microwatts", {}}, {"throttled", {}}});
    for (const auto& [key, path] : profile.sensors) {
        check(fs::canonical(path).string().starts_with("/sys/devices/"), "invalid_sensor");
        values.set(key, number(py_strip(read_kernel(path))));
    }
    return values;
}

Value workload(const Value& state, const Value& progress) {
    const auto& metrics = field(state, "metrics");
    const auto& outbox = field(metrics, "outbox");
    const auto& runs = field(metrics, "runs");
    const auto& publications = field(state, "publication");
    const auto& pending = field(publications, "states");
    const auto& research = field(state, "research");
    const auto& studies = field(research, "states");
    const auto& missions = field(field(state, "missions"), "states");
    check(!pending.integer("uncertain") && !pending.integer("held") && !missions.integer("held") &&
              !studies.integer("held"),
          "reconciliation_required");
    long long pressured = 0;
    if (const auto* volumes = publications.find("volumes"))
        for (const auto& volume : volumes->as_array()) {
            const auto reason = volume.str("reason");
            check(reason != "storage_reserve" && reason != "storage_inodes", "reserve_breached");
            pressured += field(volume, "pressure").as_bool();
        }
    const auto waiting = counter(runs, "queued");
    const auto active = counter(runs, "running");
    const auto queued = counter(outbox, "entries");
    const bool drained = field(state, "draining").as_bool() && !waiting && !active && !queued &&
                         field(publications, "queues_empty").as_bool() && !counter(research, "tasks") &&
                         !counter(research, "awaiting_settlement") && !studies.integer("queued") &&
                         !studies.integer("handoff_pending") && !studies.integer("recovering") &&
                         !studies.integer("running");
    return fields({{"activity", field(state, "activity")},
                   {"research_active", counter(research, "tasks")},
                   {"research_queued", studies.integer("queued")},
                   {"research_failures", studies.integer("failed")},
                   {"queued", waiting},
                   {"volumes_in_pressure", pressured},
                   {"running", active},
                   {"outbox", queued},
                   {"pending", counter(publications, "pending")},
                   {"pending_bytes", counter(publications, "pending_bytes")},
                   {"alerts", field(state, "alerts").size()},
                   {"drained", drained},
                   {"streams", field(progress, "streams")}});
}
}  // namespace

Value recorder_cost() {
    auto out = ops::resources();
    process_io("/proc/self", out);
    return out;
}

Observation observe(const Profile& profile) {
    check(profile.input_digest() == profile.pin.str("inputs_sha256"), "changed_inputs");
    RunningApi service(profile.socket, "");
    const auto manifest = get(service, "/manifest");
    const auto state = get(service, "/v1/operations");
    const auto progress = get(service, "/v1/operations/publication/checkpoints");
    const auto& catalog = field(state, "catalog");
    check(!field(catalog, "drift").as_bool(), "catalog_drift");
    const auto& process_info = field(field(state, "metrics"), "process");
    for (const auto& grant : profile.policy.grants) {
        const auto expires = parse_instant(grant.approval.expires_at);
        check(expires && *expires > now_seconds(), "grant_expired");
    }
    const auto approvals = progress.str("approval_sha256");
    check(approvals == profile.policy.approval_digest() &&
              progress.str("installation_sha256") == sha256_hex(profile.policy.installation()),
          "changed_authorization");
    auto pin = profile.pin;
    pin.set("hardware", hardware());
    pin.set("effective_config_sha256", hash(manifest));
    pin.set("catalog_sha256", hash(catalog));
    pin.set("approval_sha256", approvals);
    pin.set("installation_sha256", progress.str("installation_sha256"));
    pin.set("limits_sha256", hash(field(state, "limits")));
    if (const auto* scheduler = state.find("scheduler"))
        pin.set("scheduler_sha256", hash(field(*scheduler, "revision")));
    auto sample = workload(state, progress);
    sample.set("collector", process(profile, counter(process_info, "pid"), false, pin));
    sample.set("publisher", process(profile, profile.publisher_pid, true, pin));
    sample.set("storage", volume(profile, pin));
    sample.set("sensors", sensors(profile));
    return {std::move(pin), std::move(sample)};
}
}  // namespace ghn::qualification
