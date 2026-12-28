#include "state_handoff.hpp"

#include <sys/stat.h>
#include <algorithm>

#include "bluesky_state.hpp"
#include "collector_lease.hpp"
#include "compat/handoff.hpp"
#include "first_alert_state.hpp"
#include "owner_post_import.hpp"
#include "publisher_state.hpp"
#include "spec.hpp"
#include "state.hpp"
#include "telegram.hpp"
#include "util.hpp"
#include "youtube_import.hpp"

namespace ghn {
namespace {
namespace prior = compat::handoff;
using json::Value;

struct Options {
    bool exporting = false, preview = false;
    std::string directory, output, writer, shard;
    std::vector<std::string> inputs;
};

struct Access {
    CollectorLease lease;
    std::optional<State> db;

    explicit Access(const Options& options) {
        if (!options.preview) {
            lease.acquire(options.directory, !options.exporting);
            db.emplace(options.directory, false, options.exporting);
        }
    }

    State* target() { return db ? &*db : nullptr; }
};

Value video_channel(const Options& args) {
    const auto& inputs = args.inputs;
    const auto spec = load_spec_file(inputs[0]);
    const auto videos = read_file(inputs[1]);
    const auto quota = read_file(inputs[2]);
    const auto comments = inputs.size() == 4 ? read_file(inputs[3]) : "";
    if (inputs.size() == 4 && comments.empty()) throw std::invalid_argument("empty video comment state file");
    Access state(args);
    const auto now = now_seconds();
    if (!args.exporting) return import_youtube_state(spec, args.writer, videos, comments, quota, state.target(), now);
    auto packet = export_youtube_state(spec, args.writer, videos, comments, quota, *state.db, now);
    if (::mkdir(args.output.c_str(), 0700) != 0) throw std::runtime_error("cannot create new video rollback directory");
    auto files = Value::object();
    auto write = [&](const std::string& suffix, const Value& value) {
        const auto name = prior::video_file + args.writer + suffix + ".json";
        const auto bytes = json::dump(value) + "\n";
        if (!create_exclusive(args.output + "/" + name, bytes))
            throw std::runtime_error("rollback file already exists");
        files.set(name, sha256_hex(bytes));
    };
    write(".state", packet.videos);
    write("-comments.state", packet.comments);
    write(".quota", packet.quota);
    auto receipt = Value::object();
    receipt.set("schema", prior::video_export);
    receipt.set("files", std::move(files));
    if (!create_exclusive(args.output + "/receipt.json", json::dump(receipt) + "\n"))
        throw std::runtime_error("rollback receipt already exists");
    return receipt;
}

Value owner_post(const Options& args) {
    const auto recipe = load_spec_file(args.inputs[0]);
    const auto writer = read_file(args.inputs[2]);
    Access state(args);
    if (args.exporting)
        return export_owner_post_state(recipe, args.inputs[1], writer, *state.db, args.directory, args.output,
                                       now_seconds());
    return import_owner_post_state(recipe, args.inputs[1], writer, state.target(), now_seconds());
}

Value snapshot_receipt(const Options& args, const Spec& spec, const char* schema, const Value& snapshot,
                       bool group = false) {
    const auto bytes = json::dump(snapshot) + "\n";
    if (!create_exclusive(args.output, bytes, 0600)) throw std::runtime_error("rollback file already exists");
    auto receipt = Value::object();
    receipt.set("schema", schema);
    if (group)
        receipt.set("source", spec.record_source);
    else
        receipt.set("watch_id", spec.watch_id);
    if (!args.shard.empty()) receipt.set("site_id", args.shard);
    receipt.set("sha256", sha256_hex(bytes));
    return receipt;
}

Value publishers(const Options& args) {
    const auto snapshot = read_file(args.inputs.front());
    std::vector<Spec> recipes;
    for (size_t i = 1; i < args.inputs.size(); ++i)
        recipes.push_back(load_spec_file(args.inputs[i]));
    Access state(args);
    if (!args.exporting) return import_publisher_state(recipes, snapshot, state.target(), now_seconds());
    return snapshot_receipt(args, recipes.front(), "ghimera.publisher-state-export/1",
                            export_publisher_state(recipes, snapshot, *state.db, now_seconds()), true);
}

Value stream(const Options& args) {
    const auto spec = load_spec_file(args.inputs[0]);
    const auto snapshot = read_file(args.inputs[1]);
    Access state(args);
    if (!args.exporting) return import_bluesky_state(spec, snapshot, state.target(), now_seconds(), args.shard);
    return snapshot_receipt(args, spec, prior::stream_export,
                            export_bluesky_state(spec, snapshot, *state.db, now_seconds(), args.shard));
}

Value channels(const Options& args) {
    const auto spec = load_spec_file(args.inputs[0]);
    const auto snapshot = read_file(args.inputs[1]);
    Access state(args);
    if (!args.exporting) return import_telegram_state(spec, snapshot, state.target(), now_seconds());
    return snapshot_receipt(args, spec, prior::channel_export,
                            export_telegram_state(spec, snapshot, *state.db, now_seconds()));
}

Value alerts(const Options& args) {
    const auto spec = load_spec_file(args.inputs[0]);
    const auto snapshot = read_file(args.inputs[1]);
    Access state(args);
    if (!args.exporting) return import_first_alert_state(spec, snapshot, state.target(), now_seconds());
    return snapshot_receipt(args, spec, "ghimera.first-alert-state-export/1",
                            export_first_alert_state(spec, snapshot, *state.db, now_seconds()));
}

enum class Selector { none, writer, shard };
struct Handler {
    std::string_view name, alias;
    Value (*run)(const Options&);
    const char* inputs;
    size_t minimum = 2, maximum = 2;
    Selector selector = Selector::none;
};

constexpr Handler formats[] = {
    {"video-channel", prior::video, video_channel, "--writer NAME RECIPE VIDEO_STATE QUOTA_STATE [COMMENT_STATE]", 3, 4,
     Selector::writer},
    {"owner-post", prior::posts, owner_post, "RECIPE SQLITE_SNAPSHOT WRITER_SNAPSHOT", 3, 3},
    {"atproto-stream", prior::stream, stream, "[--shard SITE] RECIPE SNAPSHOT", 2, 2, Selector::shard},
    {"mtproto-channels", prior::channels, channels, "RECIPE SNAPSHOT"},
    {"first-alert", {}, alerts, "RECIPE SNAPSHOT"},
    {"publisher", {}, publishers, "SNAPSHOT RECIPE...", 2, 0},
};
}  // namespace

std::optional<Value> state_handoff(std::string_view command, std::span<char* const> arguments) {
    constexpr std::string_view load = "import-", save = "export-", suffix = "-state";
    const bool exporting = command.starts_with(save);
    if (!exporting && !command.starts_with(load)) return {};
    auto format = command.substr(exporting ? save.size() : load.size());
    if (!format.ends_with(suffix) || format.size() == suffix.size()) return {};
    format.remove_suffix(suffix.size());
    const auto handler =
        std::ranges::find_if(formats, [&](const Handler& h) { return h.name == format || h.alias == format; });
    if (handler == std::end(formats)) return {};

    Options args;
    args.exporting = exporting;
    for (size_t i = 0; i < arguments.size(); ++i) {
        const std::string option = arguments[i];
        auto value = [&]() {
            if (++i == arguments.size()) throw std::invalid_argument(option + " needs a value");
            return arguments[i];
        };
        if (option == "--dry-run" && !exporting)
            args.preview = true;
        else if (option == "--state")
            args.directory = value();
        else if (option == "--out" && exporting)
            args.output = value();
        else if (option == "--shard" && handler->selector == Selector::shard)
            args.shard = value();
        else if (option == "--writer" && handler->selector == Selector::writer)
            args.writer = value();
        else if (option.starts_with("--"))
            throw std::invalid_argument("unknown state handoff option");
        else
            args.inputs.push_back(option);
    }
    if (args.inputs.size() < handler->minimum || (handler->maximum && args.inputs.size() > handler->maximum) ||
        (handler->selector == Selector::writer && args.writer.empty()) || (!args.preview && args.directory.empty()) ||
        (exporting && args.output.empty()))
        throw std::invalid_argument("usage: " + std::string(command) +
                                    (exporting ? " --state DIR --out NEW_PATH " : " (--state DIR | --dry-run) ") +
                                    handler->inputs);
    return handler->run(args);
}
}  // namespace ghn
