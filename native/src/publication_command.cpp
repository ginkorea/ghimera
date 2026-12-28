#include "publication_command.hpp"

#include <charconv>
#include <ostream>

#include "publication_worker.hpp"
#include "sink.hpp"
#include "publication_archive.hpp"
#include "publication_catalog.hpp"
#include "publication_migration.hpp"
#include "collector_lease.hpp"
#include "credentials.hpp"
#include "result_archive.hpp"
#include "record_json.hpp"
#include "spec.hpp"
#include "research_recipe.hpp"
#include "record_shapes.hpp"

namespace ghn::publication {
namespace {
long long decimal(const std::string& text) {
    long long number = 0;
    auto end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, number);
    require(result.ptr == end && result.ec == std::errc{} && number >= 0, "invalid_number");
    return number;
}

json::Value check_stream(const std::vector<std::string>& args) {
    require(args.size() >= 2 && args.size() % 2 == 0, "usage");
    long long after = 0, through = 0;
    std::string anchor;
    for (size_t i = 2; i < args.size(); i += 2) {
        if (args[i] == "--after")
            after = decimal(args[i + 1]);
        else if (args[i] == "--anchor") {
            require(anchor.empty() && digest(args[i + 1]), "invalid_anchor");
            anchor = args[i + 1];
        } else if (args[i] == "--through")
            through = decimal(args[i + 1]);
        else
            throw Refusal("usage");
    }
    std::filesystem::path root = std::filesystem::absolute(args[1]).lexically_normal();
    if (root.filename().empty()) root = root.parent_path();
    return verify_stream(root, after, through, anchor);
}
}  // namespace

int command(const std::vector<std::string>& args, const std::atomic<bool>& stop, std::ostream& out) {
    std::string code;
    try {
        if (!args.empty() && args.front() == "archive-verify") {
            require(args.size() == 3 || (args.size() == 5 && args[3] == "--restore"), "usage");
            namespace fs = std::filesystem;
            auto root = fs::absolute(args[1]).lexically_normal();
            const auto restore = args.size() == 5 ? fs::absolute(args[4]).lexically_normal() : fs::path{};
            out << json::dump(read_archive(root, args[2], restore)) << '\n';
            return 0;
        }
        if (!args.empty() && args.front() == "verify") {
            out << json::dump(check_stream(args)) << '\n';
            return 0;
        }
        if (!args.empty() && (args[0] == "archive" || args[0] == "retire" || args[0] == "archive-receipts")) {
            require(args.size() == 4 ||
                        (args.size() == 6 && args[0] != "archive-receipts" && args[4] == "--apply" && digest(args[5])),
                    "usage");
            const auto p = Policy::load(args[1]);
            const auto after = decimal(args[3]);
            if (args[0] == "archive-receipts") {
                State db(p.state, false, true);
                Ledger(db).check(p);
                out << json::dump(Catalog(db).receipts(args[2], after)) << '\n';
            } else {
                const auto operation = args[0] == "retire" ? retire_pass : archive_pass;
                out << json::dump(operation(p, args[2], after, args.size() == 6 ? args[5] : "", {}, {})) << '\n';
            }
            return 0;
        }
        if (!args.empty() && args[0] == "reclaim") {
            require(args.size() >= 4, "usage");
            std::size_t next = 4;
            CredentialBindings bindings;
            if (args.size() >= 6 && args[4] == "--bindings") {
                bindings = read_credentials(json::parse(research::bounded_file(args[5], 1 << 20)));
                next += 2;
            }
            require(args.size() == next ||
                        (args.size() == next + 2 && args[next] == "--apply" && digest(args[next + 1])),
                    "usage");
            const OfflineBindings scope(std::move(bindings));
            const auto token = args.size() == next ? "" : args[next + 1];
            out << json::dump(reclaim(Policy::load(args[1]), args[2], decimal(args[3]), token)) << '\n';
            return 0;
        }
        if (!args.empty() && args[0] == "transfer") {
            require(args.size() == 3 || (args.size() == 5 && args[3] == "--apply"), "usage");
            out << json::dump(transfer(Policy::load(args[1]), args[2], args.size() == 5 ? args[4] : "")) << '\n';
            return 0;
        }
        require(args.size() == 2 || (args.size() == 3 && (args[0] == "approve" || args[0] == "reconcile")), "usage");
        if (args[0] == "watch") {
            const auto watch = load_spec_file(args[1]);
            out << json::dump(ai::fields({{"mode", "standing"},
                                          {"source", watch.record_source},
                                          {"subject", watch.watch_id},
                                          {"revision", watch.digest}}))
                << '\n';
            return 0;
        }
        if (args[0] == "recipe") {
            const auto recipe = research::Recipe::load(args[1], 1 << 24);
            out << json::dump(ai::fields(
                       {{"mode", "research"}, {"source", "research"}, {"revision", record::digest(recipe.record)}}))
                << '\n';
            return 0;
        }
        if (args[0] == "request") {
            const auto request = watch_request_from_value(json::parse(bounded_read(args[1], 1 << 20)));
            out << json::dump(ai::fields({{"mode", "request"},
                                          {"source", request.spec.record_source},
                                          {"subject", request.spec.watch_id},
                                          {"revision", request.spec.digest}}))
                << '\n';
            return 0;
        }
        const auto p = Policy::load(args[1]);
        if (args[0] == "serve" || args[0] == "run" || (args[0] == "reconcile" && args.size() == 3))
            return work(p, args[0], args.size() == 3 ? args[2] : "", stop, out);
        auto response = ai::fields({{"ok", true}, {"producer", p.producer}});
        if (args[0] == "prepare") {
            CollectorLease lease;
            lease.acquire(p.state, false);
            response = p.prepare();
            require(!std::filesystem::exists(p.state / ".ghimera-grants") ||
                        std::filesystem::is_regular_file(p.state / "watch-state.sqlite3"),
                    "missing_queue");
            State state(p.state);
            Ledger(state).install(p);
        } else if (args[0] == "review")
            response = p.review();
        else if ((args[0] == "approve" && args.size() == 3) || args[0] == "check" || args[0] == "status") {
            State state(p.state, false, true);
            Ledger ledger(state);
            ledger.check(p);
            if (args[0] == "approve") {
                CollectorLease lease;
                lease.acquire(p.state, false);
                p.approve(args[2]);
            } else if (args[0] == "check")
                p.check_active();
            else
                response.set("publication", inspection(p, state));
        } else
            throw Refusal("usage");
        out << json::dump(response) << '\n';
        return 0;
    } catch (const Refusal& e) {
        code = e.what();
    } catch (const SinkRefused& e) {
        code = identifier(e.code()) ? e.code() : "publication_failed";
    } catch (const std::exception&) {
        // The wire parser and store may carry file names, private fields or addresses.
        code = "invalid_publication";
    }
    auto error = ai::fields({{"ok", false}, {"reason", code}});
    if (code == "usage")
        error.set(
            "usage",
            "publish watch|recipe|request FILE | verify STREAM [--after N [--anchor SHA256]] [--through N] | "
            "archive|retire CONFIG DESTINATION AFTER [--apply SHA256] | archive-receipts CONFIG DESTINATION AFTER | "
            "archive-verify STREAM SHA256 [--restore PRIVATE_STREAM] | prepare|review|check|status CONFIG | "
            "approve CONFIG SHA256 | transfer CONFIG SOURCE [--apply SHA256] | run|serve CONFIG | "
            "reconcile CONFIG DELIVERY_ID | reclaim CONFIG DESTINATION AFTER [--bindings FILE] [--apply SHA256]");
    out << json::dump(error) << '\n';
    return 1;
}
}  // namespace ghn::publication
