#include "qualification.hpp"

#include <set>
#include <sstream>
#include <time.h>

#include "item.hpp"
#include "private_store.hpp"
#include "record_json.hpp"
#include "strict.hpp"

namespace ghn::qualification {
using ai::fields;

const Value& field(const Value& object, std::string_view key) {
    const auto* value = object.find(key);
    check(value, "missing_field");
    return *value;
}

long long counter(const Value& object, const std::string& key) {
    const auto& value = field(object, key);
    check(value.is_int() && value.as_int() >= 0, "invalid_counter");
    return value.as_int();
}

std::string hash(const Value& object) {
    return ai::content_digest_of(object);
}

long long milliseconds(clockid_t clock) {
    timespec t{};
    check(clock_gettime(clock, &t) == 0, "clock_unavailable");
    return 1000LL * t.tv_sec + t.tv_nsec / 1000000;
}

std::string file_digest(const fs::path& path, long long limit) {
    refuse_symlinks(path);
    const auto bytes = fs::file_size(path);
    check(bytes <= static_cast<uintmax_t>(limit), "file_too_large");
    return sha256_file(publication::open_member(path, static_cast<long long>(bytes)).get(), bytes);
}

namespace {
fs::path absolute_path(const std::string& text) {
    const fs::path path(text);
    check(text.find('\0') == std::string::npos && path.is_absolute() && path.lexically_normal() == path &&
              !path.filename().empty(),
          "invalid_path");
    return path;
}

bool package_member(const std::string& name) {
    constexpr auto allowed = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.@+/";
    return name.size() <= 1024 && name.find_first_not_of(allowed) == std::string::npos &&
           name.find("..") == std::string::npos && fs::path(name).lexically_normal().generic_string() == name;
}

void sensor(const std::string& key, const fs::path& path) {
    check(key == "temperature_millicelsius" || key == "power_microwatts" || key == "throttled", "unknown_sensor");
    check(path.string().starts_with("/sys/") && fs::canonical(path).string().starts_with("/sys/devices/"),
          "invalid_sensor");
}
}  // namespace

// The installed file set and the original archive have separate commitments.
// Operators compare both to the independently retained package manifest.
Value Profile::binaries() const {
    const auto list = package / "SHA256SUMS";
    refuse_symlinks(list);
    const auto text = publication::bounded_read(list, 1 << 20);
    std::istringstream in(text);
    std::string line, executable;
    std::set<std::string> entries;
    while (std::getline(in, line)) {
        check(line.size() > 66 && line.substr(64, 2) == "  ", "invalid_package_manifest");
        const auto name = line.substr(66);
        const auto expected = line.substr(0, 64);
        check(publication::digest(expected) && package_member(name) &&
                  (name.starts_with("deploy/") || name.starts_with("bin/") || name.starts_with("lib/")) &&
                  entries.insert(name).second,
              "invalid_package_member");
        check(file_digest(package / name, 2LL << 30) == expected, "changed_package_member");
        if (name == "bin/ghimera-native") executable = expected;
    }
    check(!executable.empty() && !entries.empty() && fs::equivalent(package / "bin/ghimera-native", "/proc/self/exe"),
          "wrong_verifier_build");
    for (const auto dir : {"bin", "lib", "deploy"}) {
        refuse_symlinks(package / dir);
        for (const auto& item : fs::recursive_directory_iterator(package / dir)) {
            check(!item.is_symlink() && (item.is_directory() ||
                                         (item.is_regular_file() &&
                                          entries.contains(item.path().lexically_relative(package).generic_string()))),
                  "unlisted_package_member");
        }
    }
    return fields({{"version", kVersion},
                   {"binary_sha256", executable},
                   {"manifest_sha256", sha256_hex(text)},
                   {"package_sha256", file_digest(artifact, 4LL << 30)}});
}

std::string Profile::input_digest() const {
    auto pins = Value::array();
    for (const auto& path : inputs)
        pins.push(file_digest(path, 16LL << 20));
    return hash(pins);
}

Value Profile::limits() const {
    auto load = Value::object();
    for (const auto& [name, count] : minimum)
        load.set(name, count);
    return fields({{"kind", kind},
                   {"seconds", seconds},
                   {"interval_seconds", interval},
                   {"max_gap_seconds", gap},
                   {"drain_seconds", drain},
                   {"load_period_seconds", period},
                   {"minimum", load},
                   {"reserve_bytes", free_bytes},
                   {"reserve_inodes", free_inodes}});
}

Profile Profile::load(const fs::path& path) {
    Profile profile{};
    profile.file = absolute_path(fs::absolute(path).lexically_normal());
    refuse_symlinks(profile.file);
    const auto raw = json::parse(read_private_file(profile.file, 1 << 20));
    publication::unique_fields(raw);
    strict::Model config(raw, "qualification");
    config.literal("schema", "", {"ghimera.qualification-profile/1"}, true);
    profile.kind = config.literal("kind", "", {"rehearsal", "live"}, true);
    const bool live = profile.kind == "live";
    profile.package = absolute_path(config.str("package", "", true));
    profile.artifact = absolute_path(config.str("artifact", "", true));
    profile.socket = absolute_path(config.str("socket", "", true));
    profile.bundle = absolute_path(config.str("bundle", "", true));
    profile.publisher_pid = config.integer("publisher_pid", 0, 2, 1LL << 30);
    profile.policy = publication::Policy::load(absolute_path(config.str("publication", "", true)));
    profile.inputs = {profile.file, profile.policy.path};
    for (const auto& file : config.strs("inputs"))
        profile.inputs.push_back(absolute_path(file));
    check(profile.inputs.size() > 2 && profile.inputs.size() <= 258, "invalid_profile_inputs");
    profile.seconds = config.integer("seconds", live ? 86400 : 15, live ? 86400 : 3, 604800);
    profile.interval = config.integer("interval_seconds", live ? 30 : 1, 1, 300);
    profile.gap =
        config.integer("max_gap_seconds", 2 * profile.interval, profile.interval + 1, 2 * profile.interval + 1);
    profile.drain = config.integer("drain_seconds", live ? 600 : 15, 1, 3600);
    profile.period = config.integer("load_period_seconds", live ? 3600 : profile.seconds, profile.interval * 3, 3600);
    check(profile.seconds % profile.period == 0 && profile.period % profile.interval == 0 &&
              (profile.seconds + profile.drain) / profile.interval <= 100000,
          "unaligned_periods");
    profile.free_bytes = config.integer("reserve_bytes", 0, 1);
    profile.free_inodes = config.integer("reserve_inodes", 0, 1);
    const auto* load = config.get("minimum");
    check(load, "missing_minimum");
    strict::Model minimum(*load, "minimum");
    for (const auto mode : {"standing", "mission", "research"})
        profile.minimum[mode] = minimum.integer(mode, 0, 1, 1000000000);
    minimum.finish();
    const auto* targets = config.get("recipients");
    check(targets && targets->is_object() && !targets->members().empty() && targets->size() <= 64,
          "missing_recipients");
    for (const auto& [key, target] : targets->members()) {
        check(profile.policy.destinations.contains(key), "unknown_recipient");
        const auto stream = absolute_path(target.as_string());
        check(stream.filename() == key && stream.parent_path().filename() == profile.policy.producer, "wrong_stream");
        profile.receivers.emplace(key, stream);
    }
    for (const auto& grant : profile.policy.grants)
        check(profile.receivers.contains(grant.destination), "missing_recipient");
    if (const auto* values = config.get("sensors")) {
        check(values->is_object(), "invalid_sensors");
        for (const auto& [key, value] : values->members()) {
            const auto input = absolute_path(value.as_string());
            sensor(key, input);
            profile.sensors.emplace(key, input);
        }
    }
    config.finish();
    profile.pin = fields({{"schema", "ghimera.qualification-plan/1"},
                          {"limits", profile.limits()},
                          {"inputs_sha256", profile.input_digest()},
                          {"build", profile.binaries()}});
    return profile;
}
}  // namespace ghn::qualification
