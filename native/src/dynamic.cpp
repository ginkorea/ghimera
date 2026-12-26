#include "dynamic.hpp"

#include <set>
#include "devtools.hpp"
#include "html.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "worker.hpp"
#include "refusals.hpp"
#include "state.hpp"
#include "url.hpp"

namespace ghn {
namespace {
using ai::fields;
using json::Value;

// Isolated Chromium world. All site values are data arguments. A mutation can
// replace the same anchor several times before the page becomes quiet.
constexpr auto observe = R"JS(async (p, advance, limit) => {
    const rows = [], seen = new Set(), encoder = new TextEncoder(), previous = new Set(p.previous);
    let bytes = 0, changed = performance.now(), overflow = false;
    const visible = el => el.getClientRects().length && getComputedStyle(el).visibility === 'visible';
    const read = (root, context) => {
        if (!root || overflow) return;
        for (const row of root.querySelectorAll(p.rows)) {
            const a = row.matches('a[href]') ? row : row.querySelector('a[href]');
            if (!a || !visible(a) || !/^https?:$/.test(a.protocol) || a.username || a.password) continue;
            const value = {url:a.href, text:a.textContent, html:row.outerHTML, context};
            const key = JSON.stringify(value);
            if (seen.has(key)) continue;
            bytes += encoder.encode(key).length;
            if (bytes > limit || rows.length >= p.max_rows) { overflow = true; break; }
            seen.add(key);
            rows.push(value);
            changed = performance.now();
        }
    };
    const sample = () => {
        read(document, 'main');
        if (p.shadow) read(document.querySelector(p.shadow)?.shadowRoot, 'shadow');
        if (p.frame) {
            const frame = document.querySelector(p.frame);
            if (frame instanceof HTMLIFrameElement && frame.hasAttribute('srcdoc') &&
                frame.contentDocument?.URL === 'about:srcdoc') read(frame.contentDocument, 'frame');
        }
    };
    const status = () => {
        if (document.querySelector('[aria-busy="true"]')) return 'busy';
        if (!p.control) {
            const el = p.container ? document.querySelector(p.container) : document.scrollingElement;
            return el && el.clientHeight ? '' : 'missing_container';
        }
        const button = document.querySelector(p.control);
        if (!button) return 'missing_control';
        if (!(button instanceof HTMLButtonElement) || button.form || button.hasAttribute('formaction') ||
            button.hasAttribute('popovertarget') || button.hasAttribute('commandfor')) return 'unsafe_control';
        if (button.disabled || button.getAttribute('aria-disabled') === 'true') return 'exhausted';
        return visible(button) ? '' : 'missing_control';
    };
    const observer = new MutationObserver(sample);
    observer.observe(document, {subtree:true, childList:true, attributes:true, characterData:true});
    const start = performance.now();
    let stop = '';
    try {
        if (advance) {
            stop = status();
            if (!stop && p.control) document.querySelector(p.control).click();
            if (!stop && !p.control) {
                const el = p.container ? document.querySelector(p.container) : document.scrollingElement;
                el.scrollBy({top:Math.max(1, Math.floor(el.clientHeight * 0.85)), behavior:'instant'});
            }
        }
        do {
            sample();
            if (stop || overflow) break;
            const state = status(), now = performance.now();
            if (now - start >= p.wait_ms) { stop = state || (rows.length ? '' : 'empty'); break; }
            if (state !== 'busy' && rows.length && now - changed >= p.settle_ms &&
                (!advance || rows.some(r => !previous.has(r.url + '\n' + r.text)) || state === 'exhausted')) {
                stop = state;
                break;
            }
            await new Promise(done => setTimeout(done, 25));
        } while (true);
    } finally { observer.disconnect(); }
    return {rows, stop, overflow, url:location.href, at:Date.now()};
})JS";

std::string escape(const std::string& text) {
    std::string out;
    for (char c : text) {
        switch (c) {
        case '&':
            out += "&amp;";
            break;
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '"':
            out += "&quot;";
            break;
        default:
            out += c;
        }
    }
    return out;
}

void check_document(const std::string& html) {
    if (const auto barrier = html_barrier("text/html", html); !barrier.empty())
        throw GhimeraRefused(barrier, "dynamic listing reached an access boundary");
}
}  // namespace

json::Value dynamic_evidence(const std::string& html, const std::string& source) {
    static constexpr std::string_view tag = "<!--ghimera.dynamic/1 ";
    const auto start = html.rfind(tag);
    if (start == std::string::npos || !html.ends_with("-->"))
        throw std::invalid_argument("missing dynamic observation trace");
    const auto offset = start + tag.size();
    auto trace = json::parse(record::unpack_standard(html.substr(offset, html.size() - offset - 3)));
    if (trace.str("schema") != "ghimera.dynamic/1" || trace.str("source_sha256") != source ||
        trace.str("stop").empty() || !trace.has("batches") || !trace.has("versions"))
        throw std::invalid_argument("invalid dynamic observation trace");
    std::set<std::string> versions;
    for (const auto& row : trace.find("versions")->as_array())
        if (!versions.insert(sha256_hex(row.str("url") + "\n" + row.str("text"))).second)
            throw std::invalid_argument("duplicate dynamic version");
    std::set<std::string> seen;
    long long action = 0;
    for (const auto& batch : trace.find("batches")->as_array()) {
        const auto n = batch.integer("action", -1);
        if (n < action || n > trace.integer("actions") || !batch.has("observed") || !batch.has("at_ms"))
            throw std::invalid_argument("invalid dynamic action order");
        action = n;
        const auto before = seen.size();
        for (const auto& key : batch.find("observed")->as_array())
            seen.insert(key.as_string());
        if (batch.integer("new", -1) != static_cast<long long>(seen.size() - before))
            throw std::invalid_argument("dynamic batch yield mismatch");
    }
    if (seen != versions) throw std::invalid_argument("dynamic evidence mismatch");
    return trace;
}

std::string DynamicCapture::key(const std::string& scope, const std::string& url) {
    return sha256_hex(scope + "\n" + url);
}

bool DynamicCapture::attach(State& state, const std::string& scope, const std::string& url, const std::string& body) {
    const auto key = DynamicCapture::key(scope, url);
    source = sha256_hex(body);
    bool gap = false;
    if (auto saved = state.control_get("dynamic", key)) {
        auto prior = json::parse(*saved);
        auto* held = prior.find("trace");
        if (!held || sha256_hex(record::unpack(prior.str("source"))) != held->str("source_sha256") ||
            sha256_hex(json::dump(*held)) != prior.str("sha256") || held->str("schema") != "ghimera.dynamic/1" ||
            !held->has("versions") || !held->has("batches"))
            throw std::runtime_error("invalid dynamic checkpoint");
        if (held->str("run") == run || held->str("stop").empty()) {
            if (held->str("revision") == revision && held->str("source_sha256") == source) {
                trace = std::move(*held);
                trace.set("run", run);
            } else if (held->str("run") == run) {
                throw std::runtime_error("dynamic checkpoint source or revision changed");
            } else
                gap = true;
        }
    }
    checkpoint = [&state, key, packed = record::pack(body)](const Value& value) {
        state.control_set(
            "dynamic", key,
            json::dump(fields({{"sha256", sha256_hex(json::dump(value))}, {"trace", value}, {"source", packed}})));
    };
    return gap;
}

std::string collect_dynamic(Devtools& browser, const std::string& session, const std::string& frame,
                            const std::string& url, std::string initial, long long limit, DynamicCapture& capture) {
    check_document(initial);
    const auto& p = capture.policy;
    auto args = fields({{"rows", p.rows},
                        {"control", p.control},
                        {"container", p.container},
                        {"frame", p.frame},
                        {"shadow", p.shadow},
                        {"max_rows", p.max_rows},
                        {"settle_ms", p.settle_ms},
                        {"wait_ms", p.wait_ms},
                        {"previous", json::Array{}}});
    auto& trace = capture.trace;
    const bool resume = trace.is_object();
    if (!resume)
        trace = fields({{"schema", "ghimera.dynamic/1"},
                        {"source_sha256", capture.source},
                        {"run", capture.run},
                        {"revision", capture.revision},
                        {"initial_sha256", sha256_hex(initial)},
                        {"action", p.action},
                        {"actions", 0},
                        {"versions", json::Array{}},
                        {"batches", json::Array{}},
                        {"stop", ""}});
    int actions = static_cast<int>(trace.integer("actions"));
    std::set<std::string> identities;
    std::string links;
    const auto project = [&](const Value& row) {
        const auto target = row.str("url");
        if (identities.insert(sha256_hex(target + "\n" + row.str("text"))).second) {
            links += "<a href=\"" + escape(target) + "\">" + escape(row.str("text")) + "</a>\n";
            return true;
        }
        return false;
    };
    for (const auto& row : trace.find("versions")->as_array())
        project(row);
    if (resume) {
        if (trace.find("batches")->size() >= static_cast<size_t>(2 * p.max_actions + 2))
            throw GhimeraRefused("bound_exceeded", "dynamic replay limit reached");
        trace.set("resumed", true);
        if (trace.str("initial_sha256") != sha256_hex(initial)) trace.set("initial_changed", true);
    }
    int idle = 0;
    const int replay = actions;
    int steps = 0;
    bool advance = false;
    std::string stop = trace.str("stop");
    const auto save = [&] {
        if (capture.checkpoint) capture.checkpoint(trace);
    };
    while (stop.empty()) {
        if (advance) {
            if (actions >= p.max_actions) {
                stop = "action_limit";
                break;
            }
            trace.set("actions", ++actions);
            save();  // An interrupted click is still charged.
        }
        auto batch = in_page(browser, session, frame, observe, {args, advance, limit}, false);
        if (batch.str("url") != url) throw GhimeraRefused("out_of_scope", "dynamic listing moved");
        const auto doc = read_document(browser, session, frame, limit, true);
        if (doc.str("url") != url) throw GhimeraRefused("out_of_scope", "dynamic document moved");
        if (!doc.find("complete")->as_bool()) throw GhimeraRefused("bound_exceeded", "dynamic DOM too large");
        check_document(record::unpack_standard(doc.str("text")));
        json::Array previous, observed;
        const auto before = identities.size();
        stop = batch.str("stop");
        if (batch.find("overflow")->as_bool()) stop = "batch_limit";
        for (auto& row : batch.find("rows")->as_array()) {
            previous.emplace_back(row.str("url") + "\n" + row.str("text"));
            const auto identity = sha256_hex(row.str("url") + "\n" + row.str("text"));
            if (identities.size() >= static_cast<size_t>(p.max_rows) && !identities.contains(identity)) {
                stop = "row_limit";
                break;
            }
            observed.emplace_back(identity);
            if (project(row)) trace.find("versions")->push(std::move(row));
        }
        args.set("previous", std::move(previous));
        trace.find("batches")->push(fields({{"action", actions},
                                            {"at_ms", batch.integer("at")},
                                            {"advance", advance},
                                            {"observed", std::move(observed)},
                                            {"new", identities.size() - before}}));
        if (advance && ++steps > replay && identities.size() == before)
            ++idle;
        else
            idle = 0;
        if (stop.empty() && idle >= p.max_idle) stop = "no_progress";
        if (stop.empty() && actions >= p.max_actions) stop = "action_limit";
        if (json::dump(trace).size() + links.size() + initial.size() > static_cast<size_t>(limit))
            throw GhimeraRefused("bound_exceeded", "dynamic evidence exceeds max_rendered_bytes");
        advance = true;
    }
    trace.set("stop", stop);
    save();
    // Keep original DOM and observations separable under the existing RenderResult digest.
    const auto end = initial.rfind("</body>");
    initial.insert(end == std::string::npos ? initial.size() : end,
                   "<section data-ghimera=\"observations\">" + links + "</section>");
    initial += "<!--ghimera.dynamic/1 " + base64_encode(json::dump(trace)) + "-->";
    if (initial.size() > static_cast<size_t>(limit))
        throw GhimeraRefused("bound_exceeded", "dynamic projection exceeds max_rendered_bytes");
    return initial;
}
}  // namespace ghn
