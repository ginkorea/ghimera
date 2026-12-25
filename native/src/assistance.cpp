#include "assistance.hpp"

#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <ostream>
#include <stdexcept>

#include "private_store.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "rx.hpp"
#include "state.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {

using ai::fields;
using json::Value;

namespace {

// What the person sees. The address goes without its query and user name, which can hold a secret.
Value shown(const Value& request) {
    auto url = url_split(request.str("final_url"));
    url.netloc = url.netloc.substr(url.netloc.rfind('@') + 1);
    url.query.clear();
    url.fragment.clear();
    url.has_query = url.has_fragment = false;
    return fields({{"reason", request.str("reason")}, {"source", url_unsplit(url)}, {"session_id", request.str("session_id")}, {"target_id", request.str("target_id")},
                   {"capture_id", request.str("capture_id")}, {"request_digest", record::digest(request)},
                   {"deadline_unix_seconds", *request.find("deadline_unix_seconds")}});
}

std::optional<std::string> decision(const std::string& said, const std::string& digest) {
    for (const std::string action : {"resume", "decline"}) if (py_strip(said) == action + " " + digest) return action;
    return std::nullopt;
}

class TerminalAssistant : public Assistant {
public:
    TerminalAssistant(const Value& table, int input, int output)
        : policy_(record::read("TerminalAssistanceConfig", table)), input_(input), output_(output) {
        if (!::isatty(input) || !::isatty(output)) throw std::runtime_error("human_assistance at a terminal needs one; use ghimera.assistance-directory/1 without");
    }

    void ask(const Value& request) override {
        digest_ = record::digest(request);
        wrong_ = 0;
        line_.clear();
        json::DumpOptions plain;
        plain.ensure_ascii = true;  // no control character or reversed text of a page reaches the terminal
        plain.space_after_separator = true;
        say("human_assistance:" + json::dump(shown(request), plain) + "\nAct in the selected browser, then reply: resume " + digest_ + " OR decline " + digest_ + "\n");
    }

    std::optional<std::string> answer() override {
        pollfd ready{input_, POLLIN, 0};
        if (::poll(&ready, 1, 0) <= 0) return std::nullopt;
        const auto most = static_cast<size_t>(policy_.integer("max_response_bytes"));
        std::string block(most + 1 - line_.size(), '\0');
        const auto n = ::read(input_, block.data(), block.size());
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) return std::nullopt;
        if (n <= 0) throw std::runtime_error("the terminal was closed");
        line_.append(block, 0, static_cast<size_t>(n));
        if (line_.size() > most) throw std::runtime_error("an answer over max_response_bytes");
        if (line_.find('\n') == std::string::npos) return std::nullopt;
        if (const auto action = decision(std::exchange(line_, {}), digest_)) return action;
        say("human_assistance_response_invalid\n");
        if (++wrong_ >= policy_.integer("max_response_attempts")) throw std::runtime_error("max_response_attempts answers that fit no request");
        return std::nullopt;
    }

private:
    void say(const std::string& text) const {
        for (size_t off = 0; off < text.size();) {
            const auto n = ::write(output_, text.data() + off, text.size() - off);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) throw std::runtime_error("the terminal takes no text");
            off += static_cast<size_t>(n);
        }
    }
    Value policy_;
    int input_, output_;
    std::string digest_, line_;
    long long wrong_ = 0;
};

constexpr long long kMostBytes = 64 * 1024;

// DIGEST.json is a request, DIGEST.answer what the person said to it.
class Inbox {
public:
    explicit Inbox(std::string directory) : directory_(std::move(directory)) {}

    struct Entry {
        std::string digest;
        Value request;
        std::optional<std::string> action;
        bool over() const { return request.find("deadline_unix_seconds")->as_number() <= now_seconds(); }
        std::string host() const { return url_host(request.str("source")); }
    };

    std::vector<Entry> all() const {
        std::vector<Entry> out;
        for (const auto& file : std::filesystem::directory_iterator(directory_)) {
            if (file.path().extension() != ".json") continue;
            auto one = entry(file.path().stem());
            if (one) out.push_back(std::move(*one));
        }
        std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
            return a.request.find("deadline_unix_seconds")->as_number() < b.request.find("deadline_unix_seconds")->as_number();
        });
        return out;
    }

    std::optional<Entry> entry(const std::string& digest) const {
        static const Regex form(R"(\A[0-9a-f]{64}\z)");
        if (!form.search(digest) || !path_exists(path(digest, ".json"))) return std::nullopt;
        Entry out{digest, json::parse(read_private_file(path(digest, ".json"), kMostBytes)), {}};
        if (path_exists(path(digest, ".answer"))) out.action = decision(read_private_file(path(digest, ".answer"), kMostBytes), digest);
        return out;
    }

    void put(const std::string& digest, const Value& request) const { write_file_atomic(path(digest, ".json"), json::dump(request) + "\n"); }
    void say(const std::string& digest, const std::string& action) const { write_file_atomic(path(digest, ".answer"), action + " " + digest + "\n"); }
    void drop(const std::string& digest) const {
        std::error_code error;
        for (const char* end : {".json", ".answer"}) std::filesystem::remove(path(digest, end), error);
    }

private:
    std::string path(const std::string& digest, const char* end) const { return directory_ + "/" + digest + end; }
    std::string directory_;
};

class DirectoryAssistant : public Assistant {
public:
    explicit DirectoryAssistant(const Value& table) : inbox_(record::read("AssistanceDirectoryConfig", table).str("directory")) {
        const auto directory = table.str("directory");
        if (!starts_with(directory, "/")) record::refuse("human_assistance.directory is an absolute path");
        State::prepare_directory(directory, true, "human_assistance.directory");
    }

    void ask(const Value& request) override {
        const auto one = shown(request);
        const auto host = url_host(one.str("source"));
        for (const auto& old : inbox_.all()) if (old.over() && old.host() == host) inbox_.drop(old.digest);
        digest_ = one.str("request_digest");
        inbox_.put(digest_, one);
    }

    std::optional<std::string> answer() override {
        const auto one = inbox_.entry(digest_);
        if (!one) throw std::runtime_error("the request was removed from human_assistance.directory");
        return one->action;
    }

    // A request nobody answered in time stays: the answer can still tell that the person has dealt with it.
    void ended(bool answered) override { if (answered) inbox_.drop(digest_); }

    bool cleared(const std::string& host) override {
        bool dealt = false;
        for (const auto& one : inbox_.all())
            if (one.over() && one.host() == host && one.action) {
                dealt |= *one.action == "resume";
                inbox_.drop(one.digest);
            }
        return dealt;
    }

private:
    Inbox inbox_;
    std::string digest_;
};

}  // namespace

std::unique_ptr<Assistant> terminal_assistant(const Value& table, int input, int output) {
    return std::make_unique<TerminalAssistant>(table, input, output);
}

std::unique_ptr<Assistant> open_assistant(const Value& table) {
    if (table.str("schema") == "ghimera.assistance-directory/1") return std::make_unique<DirectoryAssistant>(table);
    return terminal_assistant(table, STDIN_FILENO, STDERR_FILENO);
}

int assistance_command(const std::vector<std::string>& arguments, std::ostream& out, std::ostream& err) {
    static const char* usage =
        "ghimera-native assistance --dir DIR\n"
        "    lists what waits for a person: a login, a paywall or a human check in their own browser. DIR is the\n"
        "    directory in [human_assistance] of the --attended-browser file\n"
        "ghimera-native assistance --dir DIR --resume REQUEST | --decline REQUEST\n"
        "    --resume says that you have dealt with it there; REQUEST is its request_digest. After its deadline it\n"
        "    ends the collector's pause for that site instead\n";
    std::string directory, action, digest;
    for (size_t i = 0; i < arguments.size(); i += 2) {
        const auto& name = arguments[i];
        const bool decides = name == "--resume" || name == "--decline";
        if (i + 1 == arguments.size() || (!decides && name != "--dir") || (decides && !action.empty())) {
            err << usage;
            return 2;
        }
        (decides ? digest : directory) = arguments[i + 1];
        if (decides) action = name.substr(2);
    }
    if (directory.empty()) {
        err << usage;
        return 2;
    }
    try {
        check_private_directory(directory);
        const Inbox inbox(directory);
        if (action.empty()) {
            for (auto& one : inbox.all()) {
                one.request.set("state", one.action ? "answered" : one.over() ? "missed" : "waiting");
                out << json::dump(one.request) << "\n";
            }
            return 0;
        }
        const auto one = inbox.entry(digest);
        if (!one) throw std::invalid_argument("no such request; run without --" + action + " to see them");
        inbox.say(digest, action);
        out << (one->over() ? action == "resume" ? "the collector may ask " + one->host() + " again\n" : "noted\n" : action + " sent\n");
        return 0;
    } catch (const std::exception& e) {
        err << "assistance: " << e.what() << "\n";
        return 2;
    }
}

}  // namespace ghn
