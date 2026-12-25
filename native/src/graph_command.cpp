#include "graph_command.hpp"

#include <map>
#include <optional>

#include "chars.hpp"
#include "graph_jobs.hpp"
#include "spec.hpp"
#include "strict.hpp"
#include "util.hpp"

namespace ghn {
const char* const kGraphUsage = "usage: graph check|show|names|questions|decide [--on YYYY-MM-DD] [--log ROWS.jsonl] RECIPE.toml RUN_ID [DECISION.json]";

namespace graph {
namespace {

Value table(const std::string& path) {
    const std::string text = read_file(path);
    return ends_with(path, ".toml") ? toml_to_json(text) : json::parse(text);
}

// A decision as a person writes it: evidence is a page and the words on it.
Value decision_from(const Value& raw, const ResearchGraph& graph) {
    strict::Model m(raw, "decision");
    m.literal("operation", "", {"merge", "split", "retract"}, true);
    m.strs("members");
    m.strs("retracts");
    m.str("authority", "", true);
    m.str("reason", "", true);
    m.str("revision", "1");
    for (const char* key : {"valid_from", "valid_to"})
        if (const Value* day = m.get(key)) m.put(key, *day);
    const Value* given = m.get("evidence");
    m.finish();
    if (!given || !given->is_array() || !given->size()) strict::refuse("decision.evidence", "is a list of tables with page and quote");
    Array evidence;
    for (size_t i = 0; i < given->size(); ++i) {
        strict::Model e(given->as_array()[i], "decision.evidence[" + std::to_string(i) + "]");
        const std::string page = e.str("page", "", true), quote = e.str("quote", "", true);
        const long long nth = e.integer("occurrence", 0, 0);
        e.finish();
        const Value* node = graph.find(page);
        if (!node || !has(*node, "text")) strict::refuse(e.where() + ".page", "is no page of this graph");
        const auto& text = str(*node, "text");
        size_t found = quote.empty() ? std::string::npos : text.find(quote);
        for (long long n = 0; n < nth && found != std::string::npos; ++n) found = text.find(quote, found + quote.size());
        if (found == std::string::npos) strict::refuse(e.where() + ".quote", "is not on that page");
        const size_t start = py_len(text.substr(0, found));
        evidence.push_back(text_evidence(page, str(*node, "content_sha256"), text, start, start + py_len(quote), at(*node, "pdf_reading")));
    }
    m.put("evidence", evidence);
    return m.out();
}

// Each name with what it is called, where it is and which names it is one with.
void show_names(const ResearchGraph& graph, const Value& on, std::ostream& out) {
    const auto roles = strings(at(graph.config(), "identity_resolution"), "roles");
    const Value view = resolve_identities(graph.nodes(), graph.decisions(), on);
    for (const auto& identity : list(view, "identities")) {
        if (!contains(roles, str(*graph.find(str(identity, "representative")), "role"))) continue;
        Value line = identity;
        Array names;
        for (const auto& id : strings(identity, "members")) names.push_back(at(*graph.find(id), "label"));
        line.set("names", names);
        out << json::dump(line) << "\n";
    }
    out << json::dump(object({{"as_of", on}, {"active_decision_ids", at(view, "active_decision_ids")}, {"omitted_temporal_decisions", at(view, "omitted_temporal_decisions")}})) << "\n";
}

void show_questions(const Value& recipe, const ResearchGraph& graph, std::ostream& out) {
    const Value& context = at(at(recipe, "research"), "graph_context");
    if (!has(context, "identity")) throw SpecError("the questions need [research.graph_context.identity] in the recipe");
    const Value policy = record("GraphPlanning", context, "research.graph_context");
    Array nodes, claims;
    for (const auto& n : graph.nodes())
        if (contains(strings(policy, "entity_roles"), str(n, "role"))) nodes.push_back(n);
    for (const auto& e : graph.edges())
        if (contains(strings(policy, "relation_rules"), str(e, "rule"))) claims.push_back(e);
    const Value view = identity_questions(at(policy, "identity"), nodes, claims);
    for (Value group : list(view, "groups")) {
        Array names;
        for (const auto& id : strings(group, "node_ids")) names.push_back(at(*graph.find(id), "label"));
        group.set("names", names);
        out << json::dump(group) << "\n";
    }
    for (const auto& dispute : list(view, "disputes")) out << json::dump(dispute) << "\n";
    Value rest = view;
    rest.erase("groups"), rest.erase("disputes");
    out << json::dump(rest) << "\n";
}

int run(const std::vector<std::string>& arguments, std::ostream& out) {
    std::vector<std::string> plain;
    std::map<std::string, std::string> options;
    for (size_t i = 0; i < arguments.size(); ++i) {
        if (arguments[i] != "--on" && arguments[i] != "--log") plain.push_back(arguments[i]);
        else if (++i < arguments.size()) options[arguments[i - 1]] = arguments[i];
        else throw std::invalid_argument(kGraphUsage);
    }
    const std::string what = plain.empty() ? "" : plain[0];
    if (!contains({"check", "show", "names", "questions", "decide"}, what) || plain.size() != (what == "decide" ? 4u : 3u) || (options.count("--on") && what != "names"))
        throw std::invalid_argument(kGraphUsage);
    const Value raw = table(plain[1]), config = record("Graph", raw.has("graph") ? at(raw, "graph") : raw, "graph");
    std::optional<Recipe> recipe;
    std::optional<RunLog> log;
    ResearchGraph::Proof proof;
    if (options.count("--log")) {
        Array rows;
        for (const auto& line : split(read_file(options["--log"]), '\n'))
            if (!line.empty()) rows.push_back(json::parse(line));
        recipe.emplace(raw), log.emplace(rows), proof = identity_proof(*recipe, *log);
    }
    DirectoryGraphSink sink(config, plain[2]);
    ResearchGraph graph(config, plain[2], sink, proof);
    graph.read();
    if (graph.nodes().empty()) throw Refused("graph_sink_failed", "there is no graph of run " + plain[2] + " in graph.sink_path");
    if (what == "show") out << json::dump(graph.snapshot()) << "\n";
    if (options.count("--on")) record("Day", object({{"day", options["--on"]}}), "--on");
    if (what == "names") show_names(graph, options.count("--on") ? Value(options["--on"]) : Value(), out);
    if (what == "questions") show_questions(raw, graph, out);
    if (what == "decide") out << json::dump(graph.decide(decision_from(table(plain[3]), graph))) << "\n";
    if (what == "check")
        out << json::dump(object({{"run_id", graph.run_id()}, {"config_digest", graph.config_digest()}, {"checkpoint", graph.checkpoint()}, {"nodes", graph.nodes().size()},
                                  {"edges", graph.edges().size()}, {"identity_decisions", graph.decisions().size()}})) << "\n";
    return 0;
}

}  // namespace
}  // namespace graph

int graph_command(const std::vector<std::string>& arguments, std::ostream& out) { return graph::run(arguments, out); }

}  // namespace ghn
