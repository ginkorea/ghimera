#include "try.hpp"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <iostream>
#include <set>

#include "documents.hpp"
#include "docx.hpp"
#include "fetch.hpp"
#include "html.hpp"
#include "json.hpp"
#include "pace.hpp"
#include "policy.hpp"
#include "profiles.hpp"
#include "reader_policy.hpp"
#include "record_json.hpp"
#include "runner.hpp"
#include "robots_entry.hpp"
#include "site_discovery.hpp"
#include "rx.hpp"
#include "search.hpp"
#include "spec.hpp"
#include "state.hpp"
#include "store_command.hpp"
#include "url.hpp"
#include "util.hpp"
#include "sealed_browser.hpp"
#include "dynamic.hpp"
#include "attended.hpp"
#include "worker.hpp"

namespace ghn {

namespace {

const char* kUsage =
    "ghimera-native try FILE [options]\n"
    "ghimera-native try --discover NAME URL [--record-source SOURCE] [--page URL=FILE | --replay DIR | --decisions FILE]\n"
    "  --discover         propose a disabled catalog from HTML, declared feeds and sitemaps\n"
    "  --record-source ID match the discovery URL to the recorded source decision (web_news)\n"
    "  Reads a few pages and prints what the config would collect. Stores and sends nothing.\n\n"
    "  --page URL=FILE    use a page you saved, for this address (repeat it; no network is used)\n"
    "  --replay DIR       use pages saved earlier with --save\n"
    "  --decisions FILE   which sites may be read; needed to read live pages (repeatable)\n"
    "  --profile NAME     try the sites selected by a catalog profile against saved responses\n"
    "  --json             structured content preview for saved responses\n"
    "  --site ID          only this site of the file\n"
    "  --window N         select a discovery window of 64 feeds and 64 sitemaps (first window is 1)\n"
    "  --pages N          listing and discovery pages per site for saved previews (3, within recipe limits)\n"
    "  --items N          pages or threads to read for each site (3)\n"
    "  --save DIR         keep the pages read, to try again without the network\n"
    "  --worker \"CMD\"     the Python worker, for JavaScript pages, search, PDFs and languages\n"
    "  --detect-languages tell the language of a page that the config leaves open, without the worker\n"
    "  --browser FILE     a sealed Chromium of the collector's own, for JavaScript pages without the worker\n"
    "  --attended-browser FILE  the browser you keep open, for sites read through it\n"
    "  --documents FILE   read PDF and Word files without Python (ghimera.native-documents/1)\n"
    "  --search FILE      the search engines to ask, for search seeds (the live site only)\n"
    "  --store FILE       the store of kept pages that one of them searches\n"
    "  --tor-proxy URL    this machine's Tor, like socks5h://127.0.0.1:9050\n"
    "  --test-server ADDRESS:PORT  your own test server on a private address; then nothing else is contacted (repeatable)\n";

// Keeps what was fetched, so a config that matched nothing can be told why.
class Watched : public Transport {
public:
    explicit Watched(Transport& inner) : inner_(inner) {}
    Response get(const FetchRequest& request) override {
        auto response = inner_.get(request);
        std::lock_guard<std::mutex> lock(mu_);
        if (pages_.size() < 60 && response.body.size() < 4 * 1024 * 1024) pages_[request.url] = response;
        return response;
    }
    bool text_streams() const override { return inner_.text_streams(); }
    StreamOpen open_text_stream(const StreamRequest& request) override { return inner_.open_text_stream(request); }
    std::string impersonation(const std::string& profile) const override { return inner_.impersonation(profile); }
    const std::map<std::string, Response>& pages() const { return pages_; }

private:
    Transport& inner_;
    std::mutex mu_;
    std::map<std::string, Response> pages_;
};

struct Folder {  // a private folder that goes when the trial ends
    std::string path;
    Folder() {
        auto name = (std::filesystem::temp_directory_path() / "ghimera-try-XXXXXX").string();
        if (!mkdtemp(name.data())) throw std::runtime_error("cannot make a temporary folder");
        path = name;
    }
    ~Folder() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    Folder(const Folder&) = delete;
    Folder& operator=(const Folder&) = delete;
};

std::string guess_type(const std::string& file, const std::string& body) {
    if (ends_with(ascii_lower(file), ".pdf") || starts_with(body, "%PDF")) return "application/pdf";
    if (ends_with(ascii_lower(file), ".docx")) return docs::kDocxType;
    if (ends_with(ascii_lower(file), ".csv")) return "text/csv";
    if (ends_with(ascii_lower(file), ".txt")) return "text/plain; charset=utf-8";
    const auto start = body.find_first_not_of(" \t\r\n\xEF\xBB\xBF");
    if (start == std::string::npos) return "text/html";
    if (body[start] == '{' || body[start] == '[') return "application/json";
    const auto head = ascii_lower(body.substr(start, 300));
    if (starts_with(head, "<?xml") || starts_with(head, "<rss") || starts_with(head, "<feed")) {
        return head.find("<html") == std::string::npos ? "application/xml" : "text/html";
    }
    return "text/html";
}

void save_pages(const std::string& folder, const std::vector<std::pair<std::string, std::string>>& pages) {
    std::filesystem::create_directories(folder + "/bodies");
    std::string index;
    int number = 0;
    for (const auto& [url, file] : pages) {
        const auto body = read_file(file);
        const auto name = std::to_string(number++);
        write_file_atomic(folder + "/bodies/" + name, body);
        auto line = json::Value::object();
        line.set("url", url);
        line.set("status", 200);
        line.set("body", name);
        auto headers = json::Value::object();
        headers.set("content-type", guess_type(file, body));
        line.set("headers", headers);
        index += json::dump(line) + "\n";
    }
    write_file_atomic(folder + "/index.jsonl", index);
}

std::string toml_text(const std::string& value) { return json::dump(json::Value(value)); }

// Saved pages touch no site, so the trial grants itself leave to read them.
std::string leave_to_read(const Spec& spec) {
    std::string out = "schema = \"ghimera.decisions/1\"\n";
    int number = 0;
    std::set<std::string> ids;
    for (const auto& site : spec.sites) {
        auto id = site.terms_decision.empty() ? "try." + std::to_string(number++) : site.terms_decision;
        if (!ids.insert(id).second) continue;
        std::set<std::string> hosts;
        for (const auto& other : spec.sites) {
            if (other.site_id != site.site_id && other.terms_decision != site.terms_decision) continue;
            if (site.terms_decision.empty() && other.site_id != site.site_id) continue;
            for (const auto& host : other.hosts) hosts.insert(host);
            for (const auto& seed : other.seeds) hosts.insert(url_host(seed.url));
        }
        std::string list;
        for (const auto& host : hosts) list += (list.empty() ? "" : ", ") + toml_text(host);
        out += "[[decision]]\nid = " + toml_text(id) + "\nsources = [" + toml_text(spec.record_source) + "]\nhosts = [" + list +
               "]\ndecision = \"collect\"\nrobots = \"obey\"\n";
    }
    return out;
}

std::string many(long long n, const std::string& one) { return std::to_string(n) + " " + one + (n == 1 ? "" : "s"); }

std::string one_line(const std::string& text, size_t length) {
    const auto flat = collapse(text);
    return py_len(flat) > length ? py_prefix(flat, length) + "…" : flat;
}

std::string when(const json::Value& item, const char* field) {
    const auto text = item.str(field);
    return text.empty() ? "no time" : replace_all(text.substr(0, 16), "T", " ");
}

// What to do about a refusal, in the words of the config.
std::string advice(const std::string& reason, const std::string& detail) {
    static const std::map<std::string, std::string> known{
        {"terms_undecided", "No decision covers this site yet. Add the host to the decisions file."},
        {"terms_refused", "The decisions file says not to collect this site."},
        {"robots_disallowed", "The site's robots.txt refuses this page, and no override is recorded."},
        {"robots_wait", "The site's robots.txt could not be read, so nothing else was asked for."},
        {"out_of_scope", "The address is outside the site's hosts. Add the host if it belongs to the site."},
        {"redirect_out_of_scope", "The page moved to an address outside the site's hosts or stop rules."},
        {"blocked", "The site turned the collector away. That is recorded, and the site is left alone."},
        {"throttled", "The site asked for fewer requests. Raise min_delay in [pace]."},
        {"list_unavailable", "The list page did not open. Check the seed address."},
        {"item_unavailable", "The page did not open."},
        {"list_unreadable", "The seed is not what its kind says. Check kind."},
        {"sitemap_unreadable", "The sitemap could not be read."},
        {"tor_unavailable", "This site is read through Tor, and no Tor answered. Check --tor-proxy."},
        {"tor_out_of_scope", "The site's tor settings leave this address out."},
        {"port_not_allowed", "The address uses a port the site's ports setting leaves out."},
        {"content_type_unwanted", "This is not one of the kinds of file in content_types."},
        {"session_unavailable", "The site's session is not in the environment."},
        {"search_unavailable", "Search needs --search with a file of search engines, or --worker with a search provider."},
        {"search_limit", "The day's searches are used up."},
        {"attended_browser_unavailable", "This site is read through a person's open browser. Add --attended-browser, or --worker with one attached."},
        {"thread_has_no_posts", "Nothing on the thread's page matched thread.post with an id and a body."},
        {"extraction_failed", "The page opened, but could not be read."},
        {"binary_document", "The address is a file, not a page, so nothing was kept."},
        {"selector_stopped_matching", "A selector found nothing on the last ten pages."},
        {"selectors_set_aside", "The site's own selectors found nothing on too many pages in a row, so the general reader took over."},
        {"seeds_skipped", "The site has more seeds than max_pages_per_run, so some are never read. Raise it."},
        {"fetch_failed", "The site could not be reached."},
    };
    const auto found = known.find(reason);
    auto text = found == known.end() ? replace_all(reason, "_", " ") + "." : found->second;
    if (!detail.empty() && (found == known.end() || reason == "extraction_failed" || reason == "binary_document" || reason == "session_unavailable" ||
                            reason == "fetch_failed" || reason == "item_unavailable" || reason == "list_unreadable" || reason == "blocked" || reason == "robots_disallowed" || reason == "robots_wait" ||
                            reason == "content_type_unwanted" || reason == "tor_unavailable" || reason == "search_failed"))
        text += " (" + one_line(detail, 160) + ")";
    return text;
}

struct Notes {
    std::vector<std::string> lines;
    void add(const std::string& line) {
        if (std::find(lines.begin(), lines.end(), line) == lines.end()) lines.push_back(line);
    }
};

void show_thread(const json::Value& item, const std::vector<const json::Value*>& posts, const Site& site, std::ostream& out,
                 Notes& notes) {
    const auto& conversation = *item.find("conversation");
    out << "\n  Thread: " << one_line(item.str("title"), 90) << "\n  " << item.str("url") << "\n  "
        << many(conversation.integer("post_count"), "post") << (conversation.find("complete")->as_bool() ? "" : " so far, more pages to read") << "\n";
    size_t shown = 0, timeless = 0, nameless = 0, answers = 0, counted = 0;
    for (const auto* post : posts) {
        const auto* author = post->find("author");
        const auto& context = *post->find("context");
        const auto* replies = context.find("replies_to");
        std::string to;
        for (const auto& n : replies->as_array()) to += (to.empty() ? "answers " : ", ") + std::to_string(n.as_int());
        const auto name = author ? author->str("name", author->str("id")) : "";
        timeless += post->str("published_at").empty();
        nameless += name.empty();
        answers += !to.empty();
        const auto* record = post->find("provider_record")->find("post");
        const auto* counts = record ? record->find("counts") : nullptr;
        counted += counts != nullptr;
        if (shown++ >= 8) continue;
        out << "    " << context.integer("n") << "  " << when(*post, "published_at") << "  " << (name.empty() ? "(no name)" : one_line(name, 24));
        if (!to.empty()) out << "  " << to;
        if (counts) for (const auto& [key, value] : counts->members()) out << "  " << key << " " << value.as_int();
        out << "\n       " << one_line(post->str("text"), 110) << "\n";
    }
    if (posts.size() > 8) out << "    and " << posts.size() - 8 << " more\n";
    if (!site.thread || posts.empty()) return;
    const auto total = many(static_cast<long long>(posts.size()), "post");
    const auto& t = *site.thread;
    if (timeless) notes.add(std::to_string(timeless) + " of " + total + " have no time. " + (t.time.empty() ? "Add thread.time." : "Check thread.time."));
    if (nameless == posts.size() && t.anonymous.empty()) notes.add(t.author.empty() ? "No post has an author. Add thread.author if the site shows names." : "No post has an author. Check thread.author.");
    if (posts.size() > 5 && !answers) notes.add("No post answers another. Check thread.replies_to, thread.parent or thread.numbered if the site has replies.");
    if (!t.counts.empty() && !counted) notes.add("No counts were read. Check thread.counts.");
}

void show_page(const json::Value& item, const Site& site, std::ostream& out, Notes& notes) {
    const auto text = item.str("text");
    out << "\n  " << (item.str("title").empty() ? "(no title)" : one_line(item.str("title"), 90)) << "\n  " << item.str("url") << "\n  "
        << when(item, "published_at") << ", " << (item.str("language").empty() ? "language not known" : item.str("language")) << ", "
        << many(static_cast<long long>(py_len(text)), "character");
    if (const auto* author = item.find("author"); author && !author->str("name").empty()) out << ", by " << one_line(author->str("name"), 40);
    out << "\n    " << one_line(text, 160) << "\n";
    if (item.str("title").empty()) notes.add("A page has no title. Check extraction.title.");
    if (item.str("published_at").empty()) notes.add("A page has no date. Add extraction.published, or published_pattern for a date in the text.");
    if (py_len(text) < 80 && item.find("watch")->str("extraction") != "records") notes.add("A page gave very little text. Check extraction.body; the page may need JavaScript (render_html).");
    (void)site;
}

// Why nothing came of a list: show the links that were there.
void explain_list(const Site& site, const Watched& net, std::ostream& out, Notes& notes) {
    for (const auto& seed : site.seeds) {
        if (seed.kind != "list") continue;
        const auto page = net.pages().find(seed.url);
        if (page == net.pages().end() || page->second.status != 200) continue;
        HtmlDoc doc(decode_body(page->second.body, page->second.header("content-type"), nullptr, site.extraction.default_encoding));
        const auto links = anchors(doc, page->second.final_url);
        size_t followed = 0;
        std::vector<std::string> others;
        for (const auto& [url, text] : links) {
            if (std::any_of(site.follow.begin(), site.follow.end(), [&](const auto& p) { return Regex(p).search(url).has_value(); })) ++followed;
            else if (site.allows(url_host(url)) && others.size() < 12) others.push_back(url);
        }
        if (followed) continue;
        if (links.empty()) {
            notes.add("The list page " + seed.url + " has no links. It may need JavaScript (render_html), or it is a feed.");
            continue;
        }
        notes.add("No link on " + seed.url + " matches follow. The page has " + many(static_cast<long long>(links.size()), "link") + "; some are listed above.");
        out << "\n  Links on " << seed.url << " that follow could match:\n";
        for (const auto& url : others) out << "    " << url << "\n";
    }
}

void explain_thread(const Site& site, const Watched& net, Notes& notes) {
    if (!site.thread || site.thread->json) return;
    const auto& t = *site.thread;
    for (const auto& [url, response] : net.pages()) {
        const bool is_thread = std::any_of(site.follow.begin(), site.follow.end(), [&](const auto& p) { return Regex(p).search(url).has_value(); }) ||
            std::any_of(site.seeds.begin(), site.seeds.end(), [&](const auto& seed) { return seed.kind == "item" && seed.url == url; });
        if (!is_thread || response.status != 200) continue;
        HtmlDoc doc(decode_body(response.body, response.header("content-type"), nullptr, site.extraction.default_encoding));
        std::vector<xmlNode*> rows;
        for (const auto& hit : doc.select(t.post)) if (hit.node) rows.push_back(hit.node);
        if (rows.empty()) {
            notes.add("thread.post (" + t.post + ") matches nothing on " + url + ".");
            continue;
        }
        const auto matches = [&](const char* name, const ThreadField& field) {
            if (field.selector.empty()) return;
            const auto hits = std::count_if(rows.begin(), rows.end(), [&](auto* row) { return !doc.select(field.selector, row).empty(); });
            if (!hits) notes.add(std::string("thread.") + name + " (" + field.selector + ") matches nothing inside the " +
                                 many(static_cast<long long>(rows.size()), "post") + " on " + url + ".");
        };
        matches("id", t.id);
        matches("body", t.body);
        matches("time", t.time);
        matches("author", t.author);
    }
}

}  // namespace

int try_command(const std::vector<std::string>& arguments, std::ostream& out, std::vector<SiteTrial>* trials) {
    std::string file, replay, save, only, worker_command, tor, search_file, store_file, browser_file, attended_file, documents_file;
    std::vector<std::string> decision_files, test_servers;
    std::vector<std::pair<std::string, std::string>> pages;
    int items = 3;
    std::optional<int> page_limit, window;
    bool detect_languages = false, structured = false;
    std::string profile, discovery_id, landing, record_source;
    json::Value draft;
    for (size_t i = 0; i < arguments.size(); ++i) {
        const auto& a = arguments[i];
        const auto next = [&]() -> const std::string& {
            if (i + 1 >= arguments.size()) throw std::runtime_error(a + " needs a value");
            return arguments[++i];
        };
        if (a == "--help" || a == "-h") { out << kUsage; return 0; }
        else if (a == "--page") {
            // An address can hold "=", a file name rarely does: split at the last one.
            const auto& pair = next();
            const auto at = pair.rfind('=');
            if (at == std::string::npos || !starts_with(pair, "http")) throw std::runtime_error("--page is ADDRESS=FILE");
            pages.emplace_back(pair.substr(0, at), pair.substr(at + 1));
        }
        else if (a == "--replay") replay = next();
        else if (a == "--save") save = next();
        else if (a == "--decisions") decision_files.push_back(next());
        else if (a == "--discover") {
            if (!discovery_id.empty()) throw SpecError("use --discover once");
            discovery_id = next();
            landing = next();
            if (discovery_id.empty()) throw SpecError("--discover needs a site name");
        }
        else if (a == "--record-source") record_source = next();
        else if (a == "--profile") profile = next();
        else if (a == "--json") structured = true;
        else if (a == "--site") only = next();
        else if (a == "--window") {
            const auto& number = next();
            if (!Regex(R"(\A[0-9]{1,6}\z)").search(number) || std::stoi(number) < 1)
                throw SpecError("--window requires a positive discovery window number");
            window = std::stoi(number);
        }
        else if (a == "--pages") {
            const auto& number = next();
            if (!Regex(R"(\A[0-9]{1,3}\z)").search(number) || std::stoi(number) < 1 || std::stoi(number) > 200)
                throw SpecError("--pages is a number from 1 to 200");
            page_limit = std::stoi(number);
        }
        else if (a == "--items") items = std::clamp(std::stoi(next()), 1, 50);
        else if (a == "--worker") worker_command = next();
        else if (a == "--detect-languages") detect_languages = true;
        else if (a == "--browser") browser_file = next();
        else if (a == "--attended-browser") attended_file = next();
        else if (a == "--documents") documents_file = next();
        else if (a == "--search") search_file = next();
        else if (a == "--store") store_file = next();
        else if (a == "--tor-proxy") tor = next();
        else if (a == "--test-server") test_servers.push_back(next());
        else if (starts_with(a, "--")) throw std::runtime_error("unknown option " + a);
        else if (file.empty()) file = a;
        else throw std::runtime_error("try reads one file at a time");
    }
    const bool discover = !discovery_id.empty();
    if (window && !discover) throw SpecError("--window requires --discover");
    if (discover) {
        if (!file.empty() || !profile.empty() || !only.empty() || structured || trials || !worker_command.empty() ||
            !browser_file.empty() || !attended_file.empty() || !documents_file.empty() || !search_file.empty() ||
            !store_file.empty() || !tor.empty() || !save.empty() || detect_languages)
            throw SpecError("--discover takes one public landing page, with --page, --replay or --decisions");
        if (public_http_origin(landing).empty() || !is_authored_http_url(landing) || landing.find_first_of("?#") != std::string::npos)
            throw SpecError("--discover requires a public HTTP(S) URL on a standard port without a query, credentials or fragment");
        landing = canonical_url(landing);
        draft = profiles::starter(discovery_id, landing, "item", record_source.empty() ? "web_news" : record_source);
        draft.find("sites")->find(discovery_id)->set("robots", ai::fields({{"crawl_delay", true}}));
    } else if (!record_source.empty()) throw SpecError("--record-source goes with --discover");
    else if (file.empty()) { out << kUsage; return 2; }
    Spec spec;
    try {
        if (discover) {
            // Try the ordinary standing reader under the deployment's recorded decisions.
            // Only the landing response is evidence for the proposed reader configuration.
            auto trial = draft;
            trial.find("profiles")->find("monitor")->set("options", ai::fields({{"max_redirects", 0}, {"max_body_bytes", 4 * 1024 * 1024 - 1}}));
            spec = profiles::compile(trial).plans.at("monitor").spec;
        }
        else if (profile.empty()) spec = load_spec_file(file);
        else {
            auto catalog = profiles::compile(profiles::read(file));
            if (!catalog.plans.contains(profile)) throw SpecError("select a profile listed by profiles preview FILE");
            spec = std::move(catalog.plans.at(profile).spec);
        }
    } catch (const std::exception& e) {
        out << "This config can't be used yet:\n  " << e.what() << "\n";
        return 2;
    }
    if (!only.empty()) {
        std::erase_if(spec.sites, [&](const Site& site) { return site.site_id != only; });
        if (spec.sites.empty()) { out << "There is no site " << only << " in this file.\n"; return 2; }
    }
    const bool saved = !pages.empty() || !replay.empty();
    if (page_limit && (!saved || discover)) throw SpecError("--pages requires a saved preview of a recipe");
    if (!saved && (structured || !profile.empty())) throw SpecError("catalog and JSON previews require --page or --replay");
    if (saved && !search_file.empty()) throw std::runtime_error("--search asks search engines, so it goes with the live site, not saved pages");
    if (saved && !attended_file.empty()) throw std::runtime_error("--attended-browser opens the live site, not saved pages");
    if (!pages.empty() && !replay.empty()) throw std::runtime_error("use --page or --replay, not both");
    if (!saved && decision_files.empty()) {
        out << "The config is readable. To try it on the live site, name the file that says which sites may be read:\n"
               "  --decisions FILE\nOr try a page you saved from your browser:\n  --page ADDRESS=FILE\n";
        return 2;
    }
    for (auto& site : spec.sites) {  // a look, not a collection
        site.max_pages_per_run = std::min(site.max_pages_per_run, page_limit.value_or(3));
        site.backfill_pages_per_run = 0;
        site.max_items_per_run = std::min(site.max_items_per_run, items);
        if (site.thread) site.thread->pages_per_visit = std::min(site.thread->pages_per_visit, 2);
    }
    Folder folder;
    Decisions decisions;
    for (const auto& path : decision_files) decisions.load_file(path);
    if (decision_files.empty()) decisions.load_toml(leave_to_read(spec));
    State state(folder.path + "/state", true);
    std::unique_ptr<Transport> source, recorder;
    std::unique_ptr<Pacer> pacer;
    if (saved) {
        if (!pages.empty()) save_pages(replay = folder.path + "/pages", pages);
        source = std::make_unique<ReplayTransport>(replay);
        auto offset = std::make_shared<std::atomic<double>>(0.0);
        pacer = std::make_unique<Pacer>(state, 6, [offset] { return now_seconds() + offset->load(); },
                                        [offset](double s) { offset->fetch_add(s); });
    } else {
        auto curl = std::make_unique<CurlTransport>();
        for (const auto& address : test_servers) curl->declare_test_server(address);
        source = std::move(curl);
        pacer = std::make_unique<Pacer>(state);
        if (!save.empty()) recorder = std::make_unique<RecordingTransport>(*source, save);
    }
    Watched net(recorder ? *recorder : *source);
    std::unique_ptr<Worker> worker;
    if (!worker_command.empty()) worker = std::make_unique<Worker>(py_split(worker_command));
    CurlServiceWire services;
    std::unique_ptr<Searcher> search;
    if (!search_file.empty()) search = std::make_unique<Searcher>(load_search_file(search_file, tor, store_file.empty() ? nullptr : corpus::open_library(store_file)), services);
    RunnerOptions options;
    options.search = search.get();
    options.egress = "try";
    options.tor_proxy = saved && tor.empty() ? "socks5h://127.0.0.1:9050" : tor;
    options.worker = worker.get();
    std::unique_ptr<SealedBrowser> browser;
    std::unique_ptr<AttendedBrowser> attended;
    if (!browser_file.empty()) options.browser = (browser = open_sealed_browser(browser_file)).get();
    if (!attended_file.empty()) options.attended = (attended = open_attended_browser(attended_file)).get();
    std::unique_ptr<docs::Documents> documents;
    if (!documents_file.empty()) documents = docs::load_documents(documents_file);
    options.documents = documents.get();
    options.robots = std::make_shared<RobotsCache>();
    options.site_workers = 1;
    if (detect_languages) options.detect_language.emplace();
    Runner runner(net, state, *pacer, decisions, options);
    const auto result = runner.run(spec, utc_stamp(now_seconds()));
    if (discover) {
        const auto& refusals = result.receipt.find("refusals")->as_array();
        const auto page = net.pages().find(landing);
        if (!refusals.empty() || page == net.pages().end()) {
            out << "Discovery stopped: " << (refusals.empty() ? "response unavailable" : refusals.front().str("reason")) << "\n";
            return 1;
        }
        const auto origin = public_http_origin(landing);
        const auto policy = options.robots->entries.find(origin);
        const auto& site = spec.sites.front();
        auto gate = decisions.gate(spec.record_source, url_host(landing), site.terms_decision);
        ReaderPolicy(spec, site).constrain(gate, site, options);
        const auto robots = net.pages().find(origin + "/robots.txt");
        const auto unrestricted = RobotsRules::allow_all();
        if (!gate.ok || (!gate.api_terms && policy == options.robots->entries.end()))
            throw SpecError("discovery requires the landing page's source decision and robots policy");
        const auto& rules = gate.robots_override || gate.api_terms ? unrestricted : policy->second->rules;
        auto sources = discover_sources(landing, page->second,
            robots == net.pages().end() ? nullptr : &robots->second, rules);
        const auto offset = 64U * (window.value_or(1) - 1);
        if (offset && offset >= std::max(sources.feeds.size(), sources.sitemaps.size()))
            throw SpecError("no further declarations at that discovery window");
        if (offset + 64 < std::max(sources.feeds.size(), sources.sitemaps.size()))
            std::cerr << "More declarations available. Review --window " << window.value_or(1) + 1 << " separately.\n";
        for (auto* urls : {&sources.feeds, &sources.sitemaps}) {
            if (urls->size() > 64) std::sort(urls->begin(), urls->end());
            urls->erase(urls->begin(), urls->begin() + std::min<size_t>(offset, urls->size()));
            if (urls->size() > 64) urls->resize(64);
        }
        auto proposal = profiles::discovery_draft(std::move(draft), discovery_id, sources);
        out << json::dump(proposal, {.sort_keys = true}) << "\n";
        return 0;
    }

    if (structured) {
        // Content is explicitly requested from a local fixture. Keep transport,
        // session data, response headers and free-form diagnostics out of it.
        auto display = [](const std::string& url) {
            if (!is_authored_http_url(url)) return std::string();
            return url.substr(0, url.find_first_of("?#"));
        };
        json::Array rows, links, errors;
        for (const auto& item : result.items) {
            auto row = ai::fields({{"site", item.find("watch")->str("site_id")}, {"url", display(item.str("url"))}});
            for (auto key : {"item_id", "item_kind", "title", "text", "language", "published_at", "version"})
                if (const auto* v = item.find(key)) row.set(key, *v);
            if (auto thread = item.find("thread")) {
                row.set("root_id", thread->str("root_id"));
                row.set("parent_id", thread->str("parent_id"));
            }
            if (const auto* provider = item.find("provider_record"))
                if (const auto* pictures = provider->find("pictures")) row.set("pictures", static_cast<long long>(pictures->size()));
            rows.push_back(std::move(row));
        }
        std::set<std::string> seen;
        for (const auto& [url, response] : net.pages()) {
            if (response.content_type() != "text/html" || response.body.empty()) continue;
            HtmlDoc doc(decode_body(response.body, response.header("content-type")));
            for (const auto& [target, label] : anchors(doc, url)) {
                if (links.size() >= 200) break;
                const auto shown = display(target);
                if (!shown.empty() && seen.insert(shown).second)
                    links.push_back(ai::fields({{"from", display(url)}, {"url", shown}, {"label", py_prefix(label, 200)}}));
            }
        }
        auto observations = json::Value::array();
        for (const auto& site : spec.sites) {
            if (!site.dynamic) continue;
            for (const auto& seed : site.seeds) {
                if (seed.kind != "list") continue;
                const auto key = DynamicCapture::key("\n"+spec.watch_id+"\n"+site.site_id, seed.url);
                const auto saved = state.control_get("dynamic",key);
                if (!saved) continue;
                const auto checkpoint = json::parse(*saved);
                const auto& trace = *checkpoint.find("trace");
                observations.push(ai::fields({{"site",site.site_id},{"actions",trace.integer("actions")},
                    {"versions",trace.find("versions")->size()},{"stop",trace.str("stop","interrupted")}}));
                for (const auto& row : trace.find("versions")->as_array()) {
                    if (links.size() >= 200) break;
                    const auto target = display(row.str("url"));
                    if (!target.empty() && seen.insert(target).second)
                        links.push_back(ai::fields({{"from",display(seed.url)},{"url",target},
                            {"label",py_prefix(row.str("text"),200)},{"context",row.str("context")}}));
                }
            }
        }
        for (const auto& refusal : result.receipt.find("refusals")->as_array()) errors.push_back(refusal.str("reason"));
        auto preview = ai::fields({{"schema", "ghimera.site-preview/1"}, {"items", rows}, {"links", links},
                                   {"refusals", errors}, {"coverage", *result.receipt.find("coverage")}});
        if (observations.size()) preview.set("dynamic", std::move(observations));
        out << json::dump(preview) << "\n";
        return rows.empty() ? 1 : 0;
    }
    out << spec.title << "\n" << (saved ? "Read from saved pages." : "Read from the live site.") << " Nothing was stored or sent.\n";
    bool clean = true;
    for (const auto& site : spec.sites) {
        Notes notes;
        std::vector<const json::Value*> threads, single;
        std::map<std::string, std::vector<const json::Value*>> posts;
        for (const auto& item : result.items) {
            const auto& watch = *item.find("watch");
            if (watch.str("site_id") != site.site_id && watch.str("site_id") != site.site_id + ".grounded" &&
                watch.str("site_id") != site.site_id + ".elsewhere") continue;
            if (!watch.str("watch_item_id").empty()) posts[watch.str("watch_item_id")].push_back(&item);
            else (item.has("conversation") ? threads : single).push_back(&item);
        }
        size_t post_count = 0;
        for (const auto& [_, list] : posts) post_count += list.size();
        out << "\n" << site.site_id << "\n  ";
        if (threads.empty() && single.empty()) out << "Would collect nothing.\n";
        else {
            out << "Would collect ";
            if (!threads.empty()) out << many(static_cast<long long>(threads.size()), "thread") << " with " << many(static_cast<long long>(post_count), "post");
            if (!threads.empty() && !single.empty()) out << " and ";
            if (!single.empty()) out << many(static_cast<long long>(single.size()), "item");
            out << " from these pages.\n";
        }
        for (const auto* thread : threads) show_thread(*thread, posts[thread->str("item_id")], site, out, notes);
        for (size_t i = 0; i < single.size() && i < 8; ++i) show_page(*single[i], site, out, notes);
        if (single.size() > 8) out << "\n  and " << single.size() - 8 << " more\n";
        if (threads.empty() && single.empty()) explain_list(site, net, out, notes);
        explain_thread(site, net, notes);
        if (const auto* counts = result.receipt.find("sites")->find(site.site_id))
            if (const auto dropped = counts->integer("not_kept"))
                out << "\n  " << many(dropped, "page") << " read and left out by keep.\n";
        SiteTrial trial{.site_id = site.site_id, .items = single.size(), .threads = threads.size(), .comments = post_count};
        const auto dated = [&](const json::Value& item) {
            const auto date = item.str("published_at").substr(0, 10);
            if (date.empty()) { ++trial.undated; return; }
            if (trial.oldest.empty() || date < trial.oldest) trial.oldest = date;
            trial.newest = std::max(trial.newest, date);
        };
        for (const auto* item : single) dated(*item);
        for (const auto& [_, list] : posts) for (const auto* post : list) dated(*post);
        std::map<std::string, int> refused;
        for (const auto& refusal : result.receipt.find("refusals")->as_array()) {
            const auto host = refusal.str("host");
            const bool ours = spec.sites.size() == 1 || site.allows(host) ||
                std::any_of(site.seeds.begin(), site.seeds.end(), [&](const auto& seed) { return url_host(seed.url) == host; });
            if (!ours) continue;
            // A saved trial holds only some pages; the ones left out are not the config's fault.
            const auto address = refusal.str("url");
            if (saved && refusal.str("reason") == "item_unavailable" && !net.pages().empty()) {
                const auto page = net.pages().find(address);
                if (page != net.pages().end() && page->second.status == 404) { ++refused["This page was not among the saved ones."]; continue; }
            }
            const bool robots_txt = ends_with(address, "/robots.txt");
            ++refused[robots_txt ? "The site's robots.txt could not be read (" + one_line(refusal.str("detail"), 160) + ")." :
                                   advice(refusal.str("reason"), refusal.str("detail"))];
        }
        for (const auto& [address, page] : net.pages()) {
            if (url_split(address).path != "/robots.txt" || !site.allows(url_host(address)) || page.status == 200 ||
                page.status == 404 || page.status == 410) continue;
            const bool refused_it = page.status == 401 || page.status == 403;
            notes.add("The site's robots.txt could not be read (HTTP " + std::to_string(page.status) + "). " +
                      (!refused_it ? "Until it can be, it counts as refusing." :
                       site.robots.closed_when_refused ? "It counts as closing the site, as robots.when_refused says." :
                       "It counts as having no rules; set robots = { when_refused = \"closed\" } to stay out instead."));
        }
        trial.look = notes.lines;
        trial.refused.assign(refused.begin(), refused.end());
        if (trials) trials->push_back(std::move(trial));
        for (const auto& [text, times] : refused) notes.add(text + (times > 1 ? " " + std::to_string(times) + " times." : ""));
        if (!notes.lines.empty()) {
            clean = false;
            out << "\n  To look at:\n";
            for (const auto& line : notes.lines) out << "  - " << line << "\n";
        } else if (threads.empty() && single.empty()) {
            clean = false;
        }
    }
    return clean ? 0 : 1;
}

}  // namespace ghn
