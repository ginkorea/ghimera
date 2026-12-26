#include "attended.hpp"

#include <algorithm>
#include <random>
#include <set>

#include "browser_records.hpp"
#include "html.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "spec.hpp"
#include "strict.hpp"
#include "url.hpp"
#include "util.hpp"
#include "worker.hpp"

namespace ghn {

using ai::fields;
using json::Value;

namespace {

std::string fresh_id() {
    std::random_device entropy;
    std::string bytes;
    for (int i = 0; i < 16; ++i) bytes += static_cast<char>(entropy());
    return hex(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size());
}

std::vector<std::string> texts(const Value& record, const char* key) {
    std::vector<std::string> out;
    if (const auto* list = record.find(key)) for (const auto& one : list->as_array()) out.push_back(one.as_string());
    return out;
}

const Value* action_for(const Value& holder, const char* key, const std::string& url) {
    if (const auto* list = holder.find(key))
        for (const auto& one : list->as_array()) if (one.str("source_url") == url) return &one;
    return nullptr;
}

void add(Value& to, std::initializer_list<json::Member> more) {
    for (const auto& [key, value] : more) to.set(key, value);
}

// What Chromium shows in the tab when nothing says that it is an attachment.
bool shown_in_tab(const std::string& type) {
    static const std::set<std::string> other{"application/pdf", "application/xhtml+xml", "application/xml", "application/json", ""};
    return other.contains(type) || starts_with(type, "text/") || starts_with(type, "image/") || starts_with(type, "audio/") || starts_with(type, "video/") ||
           starts_with(type, "multipart/");
}

class Visit {
public:
    Visit(const Value& policy, Assistant* assistant, DevtoolsWire& wire, const std::string& url, double seconds,
          const std::function<bool(const std::string&)>& scope, BrowserAdmission* admission, const std::function<bool()>& cancelled, long long most,
          const PageReady* ready)
        : policy_(policy), assistant_(assistant), browser_(wire, seconds, cancelled), url_(url), scope_(scope), admission_(admission),
          cancelled_(cancelled), most_(most), capture_id_(fresh_id()), policy_digest_(record::digest(policy)), rules_(policy.find("navigation")),
          downloads_(policy.find("downloads")), ready_(ready) {
        browser_.on_event = [&](const auto& method, const auto& params, const auto& session) {
            if (session == session_) event(method, params);
        };
    }

    BrowserCapture run() {
        try {
            select();
            if (const auto* tor = policy_.find("tor_verification")) tor_ = through_tor(*tor);
            auto made = read();
            finish();
            browser::check_capture(made.evidence, policy_);
            browser::check_capture_body(made.body, made.evidence);
            made.bytes_read = bytes_;
            return made;
        } catch (...) {
            finish();
            throw;
        }
    }

    long long bytes() const { return bytes_; }
    json::Array helped() const { return helped_; }

private:
    struct Page {
        std::string dom, url, type;
        Value moves;
    };

    bool may_open(const std::string& url) const { return browser::permits(policy_, url) && scope_(url); }
    Value page_call(const std::string& method, Value params = Value::object()) { return browser_.call(method, std::move(params), session_); }

    // The tab the settings name, by its own number; no other tab is looked into.
    void select() {
        const auto target = policy_.str("target_id");
        const auto info = *browser_.call("Target.getTargetInfo", fields({{"targetId", target}})).find("targetInfo");
        if (info.str("targetId") != target || info.str("type") != "page") throw GhimeraRefused("adapter_contract", "human_browser.target_id is not an open tab");
        // An error page is what a site that could not be reached leaves behind.
        if (info.str("url") != "about:blank" && !starts_with(info.str("url"), "chrome-error://") && !browser::permits(policy_, info.str("url")))
            throw GhimeraRefused("out_of_scope", "the person's tab shows a page outside human_browser.origins");
        version_ = browser_.call("Browser.getVersion").str("product");
        session_ = browser_.call("Target.attachToTarget", fields({{"targetId", target}, {"flatten", true}})).str("sessionId");
        frame_ = page_call("Page.getFrameTree").find("frameTree")->find("frame")->str("id");
        page_call("Page.enable");
        page_call("Page.setLifecycleEventsEnabled", fields({{"enabled", true}}));
        page_call("Network.enable");  // gives each request the number that ties a redirect to it
    }

    void finish() noexcept {
        browser_.tidy(policy_.find("cleanup_timeout_seconds")->as_number());
        try {
            end_moves();
            if (!session_.empty()) browser_.call("Target.detachFromTarget", fields({{"sessionId", session_}}));
        } catch (const std::exception&) {}  // the socket closes next, which ends the session too
    }

    BrowserCapture read() {
        if (downloads_) {
            const auto* action = action_for(*downloads_, "actions", url_);
            if (action || downloads_->has("navigation_content_types")) return file(action);
        }
        if (const auto* turn = action_for(policy_, "pagination", url_)) {
            const auto from = turn->str("navigation_url");
            begin_moves(from);
            open(from);
            const auto landing = assisted(from);
            end_moves();
            begin_moves(url_);
            click(turn->str("selector"), [&] { return shown_ == url_ && loaded_.contains(loader_); });
            return page(fields({{"action", *turn}, {"landing_navigation", landing.moves}, {"landing_dom", landing.dom}, {"landing_dom_sha256", sha256_hex(landing.dom)}}));
        }
        begin_moves(url_);
        open(url_);
        return page();
    }

    BrowserCapture page(Value turned = {}) {
        const auto seen = assisted(url_);
        auto evidence = said("ghimera.human-browser-evidence/1", "browser_dom", seen.url);
        add(evidence, {{"content_type", seen.type}, {"dom_sha256", sha256_hex(seen.dom)}, {"dom_bytes", static_cast<long long>(seen.dom.size())},
                                                {"collector_dom_bytes_read", bytes_}, {"assistance", helped_}});
        if (!seen.moves.is_null()) evidence.set("navigation", seen.moves);
        if (!turned.is_null()) evidence.set("pagination", std::move(turned));
        return {seen.dom, seen.type, record::read("HumanBrowserEvidence", evidence)};
    }

    // What every record of this visit says.
    Value said(const char* schema, const char* acquisition, const std::string& final_url) const {
        auto out = fields({{"schema", schema}, {"acquisition", acquisition}, {"capture_id", capture_id_}, {"request_url", url_}, {"final_url", final_url},
            {"session_id", policy_.str("session_id")}, {"target_id", policy_.str("target_id")}, {"policy_digest", policy_digest_},
            {"adapter_revision", policy_.str("adapter_revision")}, {"driver_version", browser::kDriver}, {"browser_version", version_},
            {"lifecycle", policy_.str("lifecycle")}, {"network_boundary", policy_.str("network_boundary")}, {"declared_route", policy_.str("declared_route")},
            {"route_verification", tor_.is_null() ? "operator_declaration_only" : "native_proxy_and_tor_probe"},
            {"browser_subresource_bytes", {}}, {"browser_subresource_requests", {}}});
        if (!tor_.is_null()) out.set("tor", tor_);
        return out;
    }

    // ── what the tab reports ──

    void event(const std::string& method, const Value& params) {
        if (method == "Page.frameNavigated") {
            const auto& frame = *params.find("frame");
            if (frame.str("id") != frame_) return;
            shown_ = frame.str("url") + frame.str("urlFragment");
            loader_ = frame.str("loaderId");
        } else if (method == "Page.navigatedWithinDocument") {
            if (params.str("frameId") == frame_) shown_ = params.str("url");
        } else if (method == "Page.lifecycleEvent") {
            if (params.str("frameId") == frame_ && params.str("name") == "DOMContentLoaded") loaded_.insert(params.str("loaderId"));
        } else if (method == "Network.responseReceived") {
            const auto& answer = *params.find("response");
            if (params.str("type") == "Document" && answer.str("url") == probe_) probed_ = record::read("TorNetworkReply", params);
        } else if (method == "Fetch.requestPaused") {
            stopped_ = params.str("requestId");
            try { paused(params); }
            catch (const DevtoolsError&) { throw; }
            catch (...) {
                // Kept for the visit, which is waiting for this page. The request goes nowhere and the tab stays where it was.
                if (!failure_) failure_ = std::current_exception();
                page_call("Fetch.failRequest", fields({{"requestId", stopped_}, {"errorReason", "Aborted"}}));
            }
            stopped_.clear();
        }
    }

    void go_on() { page_call("Fetch.continueRequest", fields({{"requestId", stopped_}})); }

    // The tab's own page stops here before each request and each redirect, and where a file is wanted also
    // before its answer is shown. Frames inside the page are the person's browser's business.
    void paused(const Value& params) {
        const auto& request = *params.find("request");
        if (params.str("frameId") != frame_) return go_on();
        if (params.has("responseStatusCode") || params.has("responseErrorReason")) {
            const auto status = params.integer("responseStatusCode");
            std::string type, disposition;
            if (const auto* headers = params.find("responseHeaders"))
                for (const auto& one : headers->as_array()) {
                    const auto name = ascii_lower(one.str("name"));
                    if (name == "content-type") type = one.str("value");
                    if (name == "content-disposition") disposition = ascii_lower(one.str("value"));
                }
            const auto plain = browser::essence(type);
            const bool attached = starts_with(py_strip(disposition), "attachment");
            const auto* shown = downloads_->find("inline");
            const auto formats = shown ? texts(*shown, "content_types") : std::vector<std::string>{};
            const bool in_page = !clicked_ && !attached && std::find(formats.begin(), formats.end(), plain) != formats.end();
            const bool wanted = clicked_ ? plain != "text/html" && plain != "application/xhtml+xml" : in_page || attached || !shown_in_tab(plain);
            if (ready_ && wanted) throw GhimeraRefused("content_type_unwanted", "page_ready requires an HTML page");
            if (!wanting_ || status != 200 || !wanted) return go_on();
            return take(params, request.str("url"), type, in_page);
        }
        if (!rules_) return go_on();
        if (failure_) throw GhimeraRefused("fetch_failed", "the visit has already ended");
        const auto url = request.str("url"), from = params.str("redirectedRequestId");
        const auto hop = fields({{"url", url}, {"request_id", stopped_}, {"redirected_from", from.empty() ? Value() : Value(from)}, {"frame_id", frame_}, {"network_id", params.str("networkId")}});
        if (hops_.empty()) {
            if (url != root_ || !from.empty()) throw GhimeraRefused("adapter_contract", "the tab asked for another page than the collector did");
        } else {
            if (ready_) throw GhimeraRefused("out_of_scope", "page_ready requires the original URL without redirection");
            const auto& last = hops_.back();
            const auto again = std::any_of(hops_.begin(), hops_.end(), [&](const auto& one) { return one.str("url") == url; });
            if (from != last.str("request_id") || hop.str("network_id") != last.str("network_id") || again)
                throw GhimeraRefused("fetch_failed", "the page moved on by itself, or in a circle");
            if (static_cast<long long>(hops_.size()) > rules_->integer("max_redirects"))
                throw GhimeraRefused("fetch_failed", "over human_browser.navigation.max_redirects");
        }
        if (hop.str("network_id").empty()) throw GhimeraRefused("adapter_contract", "a link with a download attribute leaves no trace that could be checked; name the file's address without a selector");
        if (!may_open(url)) throw GhimeraRefused("out_of_scope", "the browser was to leave the pages it may open");
        const auto asked = Devtools::Clock::now();
        admission_->admit(url, !hops_.empty(), rules_->find("admission_timeout_seconds")->as_number());
        browser_.extend(Devtools::Clock::now() - asked);  // the host's pace is no fault of the page
        hops_.push_back(hop);
        go_on();
    }

    // The bytes of the answer as the tab receives them. Nothing is asked for twice, and nothing lands on the person's disk.
    void take(const Value& params, const std::string& url, const std::string& type, bool in_page) {
        const auto most = downloads_->integer("max_file_bytes"), step = downloads_->integer("read_chunk_bytes");
        const auto limit = std::min<long long>(most, most_ - bytes_ - 1);
        if (limit <= 0) throw GhimeraRefused("bound_exceeded", "no room is left for a file");
        const auto stream = page_call("Fetch.takeResponseBodyAsStream", fields({{"requestId", stopped_}})).str("stream");
        std::string body;
        for (bool more = true; more;) {
            const auto part = page_call("IO.read", fields({{"handle", stream}, {"size", std::min<long long>(step, limit - static_cast<long long>(body.size()) + 1)}}));
            const auto* coded = part.find("base64Encoded");
            body += coded && coded->as_bool() ? record::unpack_standard(part.str("data")) : part.str("data");
            const auto* end = part.find("eof");
            more = !(end && end->as_bool()) && static_cast<long long>(body.size()) <= limit;
        }
        page_call("IO.close", fields({{"handle", stream}}));
        bytes_ += static_cast<long long>(body.size());
        if (static_cast<long long>(body.size()) > limit) throw GhimeraRefused("bound_exceeded", bound_detail("human_browser.downloads.max_file_bytes", static_cast<double>(body.size()), static_cast<double>(limit)));
        if (body.empty()) throw GhimeraRefused("extraction_failed", "the file is empty");
        // A document that the tab shows is handed on to it; a download ends here.
        if (in_page) page_call("Fetch.fulfillRequest", fields({{"requestId", stopped_}, {"responseCode", 200}, {"responseHeaders", *params.find("responseHeaders")}, {"body", base64_encode(body)}}));
        else page_call("Fetch.failRequest", fields({{"requestId", stopped_}, {"errorReason", "Aborted"}}));
        taken_ = Taken{std::move(body), url, type, in_page};
    }

    // ── moving the tab ──

    void begin_moves(const std::string& root) {
        if (!may_open(root)) throw GhimeraRefused("out_of_scope", "a page outside what the browser may open");
        root_ = root;
        hops_.clear();
        if (!rules_ && !downloads_) return;
        if (const auto* tor = policy_.find("tor_verification")) check_switches(*tor);
        auto stages = json::Array{};
        if (rules_) stages.push_back(fields({{"resourceType", "Document"}, {"requestStage", "Request"}}));
        if (downloads_) stages.push_back(fields({{"resourceType", "Document"}, {"requestStage", "Response"}}));
        stopping_ = true;
        page_call("Fetch.enable", fields({{"patterns", std::move(stages)}}));
    }

    void end_moves() {
        if (!std::exchange(stopping_, false)) return;
        if (!stopped_.empty()) page_call("Fetch.failRequest", fields({{"requestId", std::exchange(stopped_, {})}, {"errorReason", "Aborted"}}));
        page_call("Fetch.disable");
    }

    Value moves(const std::string& final_url) const {
        if (!rules_) return {};
        if (hops_.empty() || hops_.back().str("url") != final_url) throw GhimeraRefused("adapter_contract", "the page shown is not the one the browser was sent to");
        return record::read("BrowserNavigationEvidence", fields({
            {"schema", "ghimera.browser-navigation-evidence/1"}, {"adapter_revision", rules_->str("adapter_revision")}, {"policy_digest", record::digest(*rules_)},
            {"browser_policy_digest", policy_digest_}, {"target_id", policy_.str("target_id")}, {"request_url", root_}, {"final_url", final_url}, {"hops", hops_},
            {"observation", "admitted_before_main_frame_request"}, {"browser_subresource_requests", {}}}));
    }

    void wait(const std::function<bool()>& done) {
        browser_.until([&] { return failure_ || done(); });
        if (failure_) std::rethrow_exception(failure_);
    }

    void open(const std::string& url) {
        const auto asked = browser_.post("Page.navigate", fields({{"url", url}}), session_);
        std::optional<Value> answer;
        browser_.until([&] { return (answer = browser_.reply(asked)).has_value(); });
        if (failure_) std::rethrow_exception(failure_);
        if (taken_) return;
        if (const auto why = answer->str("errorText"); !why.empty()) throw GhimeraRefused("fetch_failed", "the browser says " + why);
        wait([&, loader = answer->str("loaderId")] { return loaded_.contains(loader); });
    }

    // Clicks the one element the settings name, by calling its click(), and waits for what comes of it.
    void click(const std::string& selector, const std::function<bool()>& done) {
        for (;;) {
            const auto found = in_page(browser_, session_, frame_, R"~(selector => {
                const all = document.querySelectorAll(selector);
                if (all.length === 1) { all[0].scrollIntoView({block: 'center'}); all[0].click(); }
                return all.length;
            })~", {selector}).as_int();
            if (found == 1) return wait(done);
            if (found > 1) throw GhimeraRefused("adapter_contract", "the selector " + selector + " fits " + std::to_string(found) + " elements");
            browser_.pause(0.1);
        }
    }

    // ── reading ──

    // Watch a source-published marker in the original tab. The navigation guard remains active.
    // At expiry read once to distinguish missing content from a login, paywall or human check.
    Value snapshot(long long allowed) {
        if (!ready_) return read_document(browser_, session_, frame_, allowed, false);
        if (hops_.size() != 1 || hops_.front().str("url") != url_)
            throw GhimeraRefused("out_of_scope", "page_ready requires the exact page without redirects");
        const auto until = Devtools::Clock::now() + std::chrono::duration<double>(ready_->timeout_seconds);
        for (;;) {
            const auto left = std::chrono::duration<double>(until - Devtools::Clock::now()).count();
            const bool wait = left > 0 && browser_.left() > 0.25;
            auto seen = read_document(browser_, session_, frame_, allowed, false, ready_->element_id, wait);
            if (failure_) std::rethrow_exception(failure_);
            if (seen.str("url") != url_) throw GhimeraRefused("out_of_scope", "the tab left the page_ready URL");
            if (!seen.has("waiting")) return seen;
            const auto remaining = std::chrono::duration<double>(until - Devtools::Clock::now()).count();
            if (remaining > 0) browser_.pause(std::min(0.2, remaining));
            if (failure_) std::rethrow_exception(failure_);
        }
    }

    Page document() {
        const auto allowed = std::min<long long>(policy_.integer("max_dom_bytes"), most_ - bytes_);
        if (allowed <= 0) throw GhimeraRefused("bound_exceeded", "no room is left for a page");
        const auto seen = snapshot(allowed);
        Page out{record::unpack_standard(seen.str("text")), seen.str("url"), seen.str("content_type"), {}};
        bytes_ += static_cast<long long>(out.dom.size());
        if (!may_open(out.url)) throw GhimeraRefused("out_of_scope", "the tab shows a page outside what the browser may open");
        if (!seen.find("complete")->as_bool()) throw GhimeraRefused("bound_exceeded", "over human_browser.max_dom_bytes=" + std::to_string(allowed));
        if (out.type != "text/html" && out.type != "application/xhtml+xml") throw GhimeraRefused("content_type_unwanted", "the tab shows " + py_prefix(out.type, 80));
        if (out.dom.empty()) throw GhimeraRefused("extraction_failed", "the page is empty");
        if (ready_ && (!seen.has("ready") || !seen.find("ready")->as_bool()) && html_barrier(out.type, out.dom).empty())
            throw GhimeraRefused("extraction_failed", "page_ready.element_id did not appear within the allowed time");
        return out;
    }

    // The page once no wall stands before it. A wall is the person's to pass, in their own browser, and only
    // when the settings say that they may be asked.
    Page assisted(const std::string& root) {
        for (;;) {
            auto seen = document();
            seen.moves = moves(seen.url);
            const auto wall = html_barrier(seen.type, seen.dom);
            if (wall.empty()) return seen;
            end_moves();
            if (admission_) admission_->yield();
            help(wall, seen);
            // What the person's browser did meanwhile is theirs. A checked browser opens the page afresh.
            if (rules_) {
                begin_moves(root);
                open(root);
            } else {
                begin_moves(root);
                if (page_call("Page.getFrameTree").find("frameTree")->find("frame")->str("url") != url_defrag(seen.url)) open(root);
            }
        }
    }

    void help(const std::string& wall, const Page& seen) {
        const auto reasons = texts(policy_, "assistance_reasons");
        if (!assistant_ || std::find(reasons.begin(), reasons.end(), wall) == reasons.end() ||
            static_cast<long long>(helped_.size()) >= policy_.integer("max_assistance_attempts")) throw GhimeraRefused(wall, "seen in the person's browser");
        const auto seconds = policy_.find("assistance_timeout_seconds")->as_number();
        auto asked = fields({{"schema", "ghimera.browser-assistance/1"}, {"capture_id", capture_id_}, {"attempt", static_cast<long long>(helped_.size()) + 1},
            {"request_url", url_}, {"final_url", seen.url}, {"session_id", policy_.str("session_id")}, {"target_id", policy_.str("target_id")},
            {"policy_digest", policy_digest_}, {"reason", wall}, {"observed_dom_sha256", sha256_hex(seen.dom)},
            {"observed_dom_bytes", static_cast<long long>(seen.dom.size())}, {"deadline_unix_seconds", now_seconds() + seconds}});
        if (!seen.moves.is_null()) asked.set("navigation", seen.moves);
        const auto request = record::read("BrowserAssistanceRequest", asked);
        const auto note = [&](const std::string& action) { helped_.push_back(fields({{"request", request}, {"action", action}})); };
        const auto began = Devtools::Clock::now();
        std::optional<std::string> action;
        try {
            assistant_->ask(request);
            while (!(action = assistant_->answer()) && Devtools::Clock::now() - began < std::chrono::duration<double>(seconds)) {
                if (cancelled_ && cancelled_()) {
                    note("cancelled");
                    assistant_->ended(true);
                    throw DevtoolsCancelled();
                }
                browser_.pump(0.2);
            }
            assistant_->ended(action.has_value());
        } catch (const DevtoolsError&) {
            if (helped_.empty() || !(*helped_.back().find("request") == request)) note("cancelled");
            throw;
        } catch (const std::exception& e) {
            note("assistance_failed");
            throw GhimeraRefused("source_session_unavailable", std::string("nobody could be asked: ") + e.what());
        }
        browser_.extend(Devtools::Clock::now() - began);
        note(action.value_or("timeout"));
        if (action != "resume") throw GhimeraRefused(wall, action ? "the person declined" : "nobody answered in time");
    }

    // A file, by a click on the page the settings name or by its address. What turns out to be a page is read as one.
    BrowserCapture file(const Value* action) {
        const bool by_click = action && record::given(*action, "selector");
        const auto from = action ? action->str("navigation_url") : url_;
        Page landing;
        if (by_click) {
            begin_moves(from);
            open(from);
            landing = assisted(from);
            end_moves();
        }
        const auto before = bytes_;
        begin_moves(url_);
        wanting_ = true;
        clicked_ = action != nullptr;
        const auto last = loader_;
        if (by_click) click(action->str("selector"), [&] { return taken_ || (loader_ != last && loaded_.contains(loader_)); });
        else open(url_);
        wanting_ = false;
        if (!taken_) {
            if (action) throw GhimeraRefused("fetch_failed", "a page came where the settings expect a file");
            return page();
        }
        const auto chain = moves(taken_->url);
        if (!may_open(taken_->url)) throw GhimeraRefused("out_of_scope", "the file came from outside what the browser may open");
        const auto formats = action ? std::vector{action->str("content_type")} : texts(taken_->in_page ? *downloads_->find("inline") : *downloads_, taken_->in_page ? "content_types" : "navigation_content_types");
        std::string type, seen;
        for (const auto& one : formats)
            if (seen.empty() && !(seen = browser::media_seen(taken_->body, one)).empty()) type = one;
        if (seen.empty()) throw GhimeraRefused("content_type_unwanted", "the file is not in a format the settings name");
        const auto size = static_cast<long long>(taken_->body.size());
        auto evidence = taken_->in_page ? said("ghimera.browser-response-evidence/1", "browser_response", taken_->url)
                                        : said("ghimera.browser-download-evidence/1", "browser_download", taken_->url);
        add(evidence, {{"content_type", type}, {"media_observation", seen}, {"file_sha256", sha256_hex(taken_->body)}, {"file_bytes", size},
                                                {"collector_file_bytes_read", size}});
        if (!chain.is_null()) evidence.set("navigation", chain);
        if (taken_->in_page) {
            const auto shown = page_call("Page.getFrameTree").find("frameTree")->find("frame")->str("url");
            add(evidence, {{"document_url", shown}, {"response_adapter_revision", browser::kResponseStream}, {"browser_fetch_bytes", {}},
                                                    {"navigation_status", 200}, {"navigation_content_type", taken_->type}, {"response_status", 200},
                                                    {"response_content_type", taken_->type}});
            return {std::move(taken_->body), type, record::read("BrowserResponseEvidence", evidence)};
        }
        add(evidence, {{"navigation_url", from}, {"initiator_url", by_click ? Value(landing.url) : Value()}, {"download_adapter_revision", browser::kResponseStream},
                                                {"browser_download_bytes", {}}, {"collector_dom_bytes_read", before}, {"assistance", helped_}});
        if (!landing.moves.is_null()) evidence.set("landing_navigation", landing.moves);
        return {std::move(taken_->body), type, record::read("BrowserDownloadEvidence", evidence)};
    }

    // ── Tor ──

    void check_switches(const Value& tor) {
        try {
            const auto line = browser_.call("Browser.getBrowserCommandLine");
            const auto* arguments = line.find("arguments");
            browser::check_tor_switches(arguments ? *arguments : Value(), tor);
        } catch (const DevtoolsCancelled&) { throw; }
        catch (const DevtoolsTimeout&) { throw; }
        catch (const DevtoolsError&) { throw GhimeraRefused("tor_unavailable", "the browser does not say how it was started; start it with --enable-automation"); }
        catch (const record::RecordError& e) { throw GhimeraRefused("tor_unavailable", e.what()); }
    }

    Value through_tor(const Value& tor) {
        probe_ = tor.str("probe_url");
        if (!scope_(probe_)) throw GhimeraRefused("tor_unavailable", "the site's hosts leave out the one of tor_verification.probe_url");
        begin_moves(probe_);
        open(probe_);
        const auto most = std::min<long long>(tor.integer("max_probe_bytes"), most_ - bytes_);
        const auto seen = in_page(browser_, session_, frame_, R"~(cap => {
            const bytes = new TextEncoder().encode(document.body ? document.body.innerText : '');
            return {url: document.URL, text: btoa(String.fromCharCode(...bytes.subarray(0, Math.min(cap, 65536)))), complete: bytes.length <= Math.min(cap, 65536)};
        })~", {most});
        const auto body = record::unpack_standard(seen.str("text"));
        bytes_ += static_cast<long long>(body.size());
        const auto chain = seen.str("url") == probe_ ? moves(probe_) : Value();
        end_moves();
        if (chain.is_null() || !seen.find("complete")->as_bool() || probed_.is_null()) throw GhimeraRefused("tor_unavailable", "the Tor probe gave no whole answer of its own");
        try {
            const auto proof = record::read("BrowserTorEvidence", fields({{"policy", tor}, {"target_id", policy_.str("target_id")}, {"probe_sha256", sha256_hex(body)},
                {"probe_body", body}, {"native_proxy_flags_verified", true}, {"navigation", chain}, {"network", probed_}}));
            browser::check_tor_proof(proof);
            return proof;
        } catch (const record::RecordError& e) { throw GhimeraRefused("tor_unavailable", e.what()); }
    }

    struct Taken {
        std::string body, url, type;
        bool in_page;
    };

    const Value& policy_;
    Assistant* assistant_;
    Devtools browser_;
    std::string url_;
    const std::function<bool(const std::string&)>& scope_;
    BrowserAdmission* admission_;
    const std::function<bool()>& cancelled_;
    long long most_, bytes_ = 0;
    std::string capture_id_, policy_digest_;
    const Value *rules_, *downloads_;
    const PageReady* ready_;
    std::string session_, frame_, version_, shown_, loader_, root_, stopped_, probe_;
    std::set<std::string> loaded_;
    json::Array hops_, helped_;
    std::optional<Taken> taken_;
    std::exception_ptr failure_;
    bool stopping_ = false, wanting_ = false, clicked_ = false;
    Value tor_, probed_;
};

}  // namespace

AttendedBrowser::AttendedBrowser(const Value& policy, std::unique_ptr<Assistant> assistant, Connect connect, const Value* page_ready)
    : policy_(browser::human_policy(policy)), assistant_(std::move(assistant)), connect_(std::move(connect)) {
    if (policy_.str("adapter") != "devtools")
        record::refuse("human_browser.adapter is \"devtools\" here; patchright_cdp and patchright_page belong to the Python worker (--worker with --attended-browser)");
    if (through_tor() && !policy_.has("tor_verification")) throw GhimeraRefused("tor_unavailable", "declared_route = \"tor\" needs [human_browser.tor_verification]");
    if (!assistant_ && !policy_.find("assistance_reasons")->as_array().empty())
        throw GhimeraRefused("source_session_unavailable", "human_browser.assistance_reasons needs [human_assistance], which says how a person is asked");
    if (page_ready) {
        if (!guarded() || through_tor()) strict::refuse("page_ready", "requires a direct browser with [human_browser.navigation]");
        if (!page_ready->is_array() || !page_ready->size() || page_ready->size() > 128)
            strict::refuse("page_ready", "supply 1 to 128 [[page_ready]] rules");
        for (const auto& entry : page_ready->as_array()) {
            strict::Model rule(entry, "page_ready");
            const auto url = rule.str("url", "", true);
            const auto id = rule.str("element_id", "", true);
            const double seconds = rule.flt("timeout_seconds", 0, 0, false, 30);
            rule.finish();
            if (!std::isfinite(seconds) || seconds >= policy_.find("timeout_seconds")->as_number())
                strict::refuse("page_ready.timeout_seconds", "use a finite wait shorter than human_browser.timeout_seconds");
            const auto parts = url_split(url);
            if (!browser::permits(policy_, url) || parts.has_fragment || parts.has_query ||
                action_for(policy_, "pagination", url) || (policy_.has("downloads") && action_for(*policy_.find("downloads"), "actions", url)))
                strict::refuse("page_ready.url", "use a permitted page without query, fragment, pagination or download action");
            if (id.empty() || id.size() > 128 || id.find_first_of(" \t\r\n\f") != std::string::npos)
                strict::refuse("page_ready.element_id", "use a nonempty HTML id of at most 128 bytes without spaces");
            if (!ready_.emplace(url, PageReady{id, seconds}).second) strict::refuse("page_ready.url", "duplicate page");
        }
    }
    if (!connect_)
        connect_ = [url = policy_.str("control_endpoint"), seconds = std::min(10.0, policy_.find("timeout_seconds")->as_number()),
                    most = static_cast<size_t>(std::max(policy_.integer("max_dom_bytes") * 4 / 3, policy_.has("downloads") ? policy_.find("downloads")->integer("read_chunk_bytes") * 4 / 3 : 0)) + 1048576](
                       const auto& cancelled) { return socket_wire(url, seconds, most, cancelled); };
}

BrowserCapture AttendedBrowser::capture(const std::string& url, long long max_bytes, double seconds, const std::function<bool(const std::string&)>& scope,
                                        BrowserAdmission* admission, const std::function<bool()>& cancelled) {
    const auto refuse = [](const std::string& code, const std::string& why, long long bytes = 0, json::Array helped = {}, bool stopped = false) {
        throw CaptureRefused(code, why, bytes, std::move(helped), stopped);
    };
    if (guarded() && !admission) refuse("adapter_contract", "a checked browser needs someone to check its moves");
    if (!browser::permits(policy_, url) || !scope(url)) refuse("out_of_scope", "human_browser.origins leave this page out");
    seconds = std::min(seconds, policy_.find("timeout_seconds")->as_number());
    const auto* downloads = policy_.find("downloads");
    const auto* tor = policy_.find("tor_verification");
    const auto pages = policy_.integer("max_assistance_attempts") + 1 + (action_for(policy_, "pagination", url) ? 1 : 0);
    const auto most = std::min<long long>(max_bytes, policy_.integer("max_dom_bytes") * pages + (downloads ? downloads->integer("max_file_bytes") + 1 : 0) + (tor ? tor->integer("max_probe_bytes") : 0));
    // Another page can hold the tab for as long as a person needs, so this wait is not in `seconds`.
    std::unique_lock tab(tab_, std::defer_lock);
    while (!tab.try_lock_for(std::chrono::milliseconds(200))) if (cancelled && cancelled()) refuse("fetch_failed", "stopped", 0, {}, true);
    std::unique_ptr<DevtoolsWire> wire;
    try { wire = connect_(cancelled); }
    catch (const DevtoolsError& e) { refuse("source_session_unavailable", e.what()); }
    const auto ready = ready_.find(url);
    Visit visit(policy_, assistant_.get(), *wire, url, seconds, scope, admission, cancelled, most,
                ready == ready_.end() ? nullptr : &ready->second);
    try {
        return visit.run();
    } catch (const DevtoolsCancelled&) {
        refuse("fetch_failed", "stopped", visit.bytes(), visit.helped(), true);
    } catch (const DevtoolsTimeout&) {
        refuse("fetch_failed", "the person's browser did not finish within " + json::python_float(seconds) + " seconds", visit.bytes(), visit.helped());
    } catch (const DevtoolsError& e) {
        refuse("adapter_contract", e.what(), visit.bytes(), visit.helped());
    } catch (const record::RecordError& e) {
        refuse("adapter_contract", e.what(), visit.bytes(), visit.helped());
    } catch (const GhimeraRefused& e) {
        refuse(e.code(), e.detail(), visit.bytes(), visit.helped());
    }
    throw std::logic_error("unreachable");
}

std::unique_ptr<AttendedBrowser> open_attended_browser(const std::string& path) {
    const auto file = toml_to_json(read_file(path));
    const auto* help = file.find("human_assistance");
    const auto* ready = file.find("page_ready");
    if (!file.has("human_browser") || file.size() != 1u + (help != nullptr) + (ready != nullptr))
        record::refuse("an --attended-browser file holds [human_browser], optional [[page_ready]] and optional [human_assistance]");
    const auto& table = *file.find("human_browser");
    const auto* reasons = table.is_object() ? table.find("assistance_reasons") : nullptr;
    const bool asks = reasons && reasons->is_array() && reasons->size();
    if (help && !asks) record::refuse("[human_assistance] is for human_browser.assistance_reasons, which names none");
    return std::make_unique<AttendedBrowser>(table, help ? open_assistant(*help) : nullptr, AttendedBrowser::Connect{}, ready);
}

}  // namespace ghn
