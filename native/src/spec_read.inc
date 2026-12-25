// Included by spec.cpp inside its anonymous namespace: how pages are read beyond the plain reader,
// which pictures are taken, and what counts as the same page. Every setting is optional and left out
// of the canonical form when absent, so existing recipes keep their digest.

json::Value read_reading(Model& model, Extraction& x) {
    const auto& where = model.where();
    if (model.get("default_encoding")) {
        x.default_encoding = model.str("default_encoding", "");
        if (!known_encoding(x.default_encoding)) refuse(where + ".default_encoding", "names a text encoding, like shift_jis or euc-kr");
    }
    if (model.get("generic_body")) {
        x.generic_body = model.strs("generic_body");
        if (x.generic_body.empty()) refuse(where + ".generic_body", "names at least one selector");
        check_selectors(x.generic_body, where + ".generic_body");
    }
    if (model.get("excluded_tags")) {
        x.excluded_tags.emplace(model.strs("excluded_tags"));
        static const Regex tag(R"(\A[a-z][a-z0-9]*\z)");
        for (const auto& name : *x.excluded_tags)
            if (!tag.search(name)) refuse(where + ".excluded_tags", "names tags in lower case, like aside");
    }
    if (model.get("max_links")) x.max_links = static_cast<int>(model.integer("max_links", 200, 1, 10000));
    if (model.get("max_input_bytes")) x.max_input_bytes = model.integer("max_input_bytes", 0, 1024, 1LL << 30);
    if (model.get("max_text_chars")) x.max_text_chars = static_cast<int>(model.integer("max_text_chars", 0, 100, 10'000'000));
    if (model.get("link_words")) x.link_words = model.boolean("link_words", false);
    if (model.get("record_reading")) x.record_reading = model.boolean("record_reading", false);
    if (model.get("all_date_forms")) x.all_date_forms = model.boolean("all_date_forms", false);
    if (model.get("relocate_min_percent")) {
        x.relocate_min_percent = static_cast<int>(model.integer("relocate_min_percent", 65, 1, 100));
        if (x.title.empty() && x.published.empty() && x.body.empty() && x.author.empty())
            refuse(where + ".relocate_min_percent", "needs a title, published, author or body selector to find again");
    }
    if (model.get("selector_miss_limit")) x.selector_miss_limit = static_cast<int>(model.integer("selector_miss_limit", 0, 1, 10000));
    if (const auto* raw = model.get("detect_language")) {
        Model lm(*raw, where + ".detect_language");
        LanguageRules rules;
        if (lm.get("languages")) {
            rules.languages = lm.strs("languages");
            const auto& known = known_languages();
            for (const auto& code : rules.languages)
                if (std::find(known.begin(), known.end(), code) == known.end() || std::count(rules.languages.begin(), rules.languages.end(), code) > 1)
                    refuse(lm.where() + ".languages", "names each candidate once, out of " + join(known, " "));
            if (rules.languages.size() < 2) refuse(lm.where() + ".languages", "names at least two candidates");
        }
        rules.max_chars = static_cast<int>(lm.integer("max_chars", rules.max_chars, 1, 1'000'000));
        rules.min_chars = static_cast<int>(lm.integer("min_chars", rules.min_chars, 1, 1'000'000));
        if (rules.min_chars > rules.max_chars) refuse(lm.where() + ".min_chars", "is no more than max_chars");
        rules.min_confidence = lm.flt("min_confidence", rules.min_confidence, 0.0, true, 1.0);
        rules.min_margin = lm.flt("min_margin", rules.min_margin, 0.0, true, 1.0);
        lm.finish();
        model.put("detect_language", lm.out());
        x.detect_language = std::move(rules);
    }
    if (const auto* raw = model.get("strong_reader")) {
        Model sm(*raw, where + ".strong_reader");
        StrongReader s;
        s.always = sm.literal("when", "thin", {"thin", "always"}) == "always";
        s.min_text_chars = static_cast<int>(sm.integer("min_text_chars", 400, 1, 1'000'000));
        s.dynamic = sm.literal("threshold_type", "dynamic", {"fixed", "dynamic"}) == "dynamic";
        s.threshold = sm.flt("threshold", 0.35, 0.0, true, 1.0);
        s.min_words = static_cast<int>(sm.integer("min_words", 0, 0, 1000));
        s.keep_links = sm.boolean("keep_links", false);
        s.timeout_seconds = sm.flt("timeout_seconds", 10.0, 0.0, false, 600.0);
        sm.finish();
        model.put("strong_reader", sm.out());
        x.strong_reader = s;
    }
    return model.out();
}

void check_reading(const json::Value& raw, const Extraction& x, const Site& s, const std::string& w, bool v2, bool publisher) {
    for (const char* key : {"default_encoding", "generic_body", "excluded_tags", "max_links", "link_words", "max_input_bytes", "max_text_chars",
                            "record_reading", "all_date_forms", "relocate_min_percent", "selector_miss_limit", "strong_reader", "detect_language"}) {
        if (!raw.has(key)) continue;
        if (!v2) refuse(w + "." + key, "requires ghimera.watch/2");
        if (std::string(key) == "default_encoding") continue;
        if (publisher) refuse(w + "." + key, "is for ordinary watches; publisher watches have their own article reader");
        if ((s.thread || s.conversation) && std::string(key) != "detect_language") refuse(w + "." + key, "is for pages, not threads");
    }
    if (!x.excluded_tags) return;
    for (const auto& name : *x.excluded_tags)
        if (name == "html" || name == "body") refuse(w + ".excluded_tags", "cannot name " + name + ", which holds the whole page");
}

void check_words(const std::vector<std::string>& words, const std::string& where) {
    for (const auto& word : words) if (py_strip(word).empty()) refuse(where, "holds an empty word");
}

PictureReading read_picture_reading(const json::Value& raw, const std::string& where, json::Value& out) {
    Model m(raw, where);
    PictureReading r;
    r.words = m.boolean("words", true);
    r.fallback_languages = m.strs("fallback_languages");
    r.language_routes = json::Value::object();
    if (const auto* routes = m.get("language_routes")) {
        if (!routes->is_object()) refuse(where + ".language_routes", "is a table: a page's language, and the Tesseract languages for it");
        Model each(*routes, where + ".language_routes");
        for (const auto& [language, _] : routes->members())
            if (each.strs(language).empty()) refuse(where + ".language_routes." + language, "names at least one Tesseract language");
        r.language_routes = each.out();
    }
    m.put("language_routes", r.language_routes);
    if (r.words && r.fallback_languages.empty()) refuse(where + ".fallback_languages", "names the Tesseract languages for a page whose language has no route");
    r.min_word_confidence = m.flt("min_word_confidence", 30, 0, true, 100);
    r.page_segmentation = static_cast<int>(m.integer("page_segmentation", 11, 1, 13));
    r.max_pixels = m.integer("max_pixels", 20000000, 1, 200000000);
    r.max_words = static_cast<int>(m.integer("max_words", 1000, 1, 100000));
    r.max_chars = static_cast<int>(m.integer("max_chars", 20000, 1, 1000000));
    m.finish();
    out = m.out();
    return r;
}

PictureRules read_pictures(const json::Value& raw, const std::string& where, json::Value& out) {
    Model m(raw, where);
    PictureRules p;
    p.best_size = m.boolean("best_size", true);
    p.srcset_attributes = {"data-srcset", "srcset"};
    p.url_attributes = {"data-src", "src"};
    p.image_types = {"image/jpeg", "image/png", "image/gif", "image/webp", "image/avif", "image/heic", "image/bmp"};
    const auto list = [&](const char* key, std::vector<std::string>& values, const char* pattern) {
        if (!m.get(key)) return;
        values = m.strs(key);
        if (values.empty() || std::set<std::string>(values.begin(), values.end()).size() != values.size())
            refuse(where + "." + key, "names each value once, at least one");
        for (const auto& value : values) if (!Regex(pattern).search(value)) refuse(where + "." + key, "holds an unreadable name: " + value);
    };
    list("srcset_attributes", p.srcset_attributes, R"(\A[a-z][a-z0-9-]*\z)");
    list("url_attributes", p.url_attributes, R"(\A[a-z][a-z0-9-]*\z)");
    list("image_types", p.image_types, R"(\Aimage/[a-z0-9.+-]+\z)");
    p.all_declared = m.literal("picture_media", "all_declared", {"all_declared", "unconditional_only"}) == "all_declared";
    p.max_attribute_chars = static_cast<int>(m.integer("max_attribute_chars", 16384, 1, 1 << 20));
    p.max_variants = static_cast<int>(m.integer("max_variants", 32, 1, 1000));
    p.max_picture_sources = static_cast<int>(m.integer("max_picture_sources", 8, 1, 100));
    p.max_declared_width = static_cast<int>(m.integer("max_declared_width", 4096, 1, 100000));
    p.max_declared_density = m.flt("max_declared_density", 3.0, 0.0, false, 100.0);
    p.min_width = static_cast<int>(m.integer("min_width", 0, 0, 100000));
    p.min_height = static_cast<int>(m.integer("min_height", 0, 0, 100000));
    p.wanted_words = m.strs("wanted_words");
    p.skip_words = m.strs("skip_words");
    check_words(p.wanted_words, where + ".wanted_words");
    check_words(p.skip_words, where + ".skip_words");
    if (const auto* reading = m.get("reading")) {
        json::Value rules;
        p.reading = read_picture_reading(*reading, where + ".reading", rules);
        m.put("reading", rules);
    }
    m.finish();
    out = m.out();
    return p;
}

SamePage read_duplicates(const json::Value& raw, json::Value& out) {
    Model m(raw, "duplicates");
    SamePage d;
    d.tracking_parameters = m.strs("tracking_parameters");
    d.tracking_prefixes = m.strs("tracking_prefixes");
    for (const auto* values : {&d.tracking_parameters, &d.tracking_prefixes})
        for (const auto& value : *values)
            if (value.empty() || value != ascii_lower(value) || value != py_strip(value) || value.find_first_of("&=?#") != std::string::npos ||
                std::count(values->begin(), values->end(), value) != 1)
                refuse("duplicates", "tracking rules are lower-case parameter names, each once, like fbclid or utm_");
    if (m.get("copies")) {
        d.copies = m.literal("copies", "", {"mark", "hold"});
        d.shingle_chars = static_cast<int>(m.integer("shingle_chars", 5, 1, 32));
        d.max_hamming_distance = static_cast<int>(m.integer("max_hamming_distance", 3, 0, 8));
        d.min_near_chars = static_cast<int>(m.integer("min_near_chars", 100, 1, 1'000'000));
        d.min_length_ratio = m.flt("min_length_ratio", 0.9, 0.0, false, 1.0);
        d.max_index_documents = static_cast<int>(m.integer("max_index_documents", 5000, 1, 50000));
        d.max_text_chars = static_cast<int>(m.integer("max_text_chars", 100000, 1, 10'000'000));
        if (m.get("canonical_link")) d.canonical_link = m.boolean("canonical_link", false);
    }
    if (d.copies.empty() && d.tracking_parameters.empty() && d.tracking_prefixes.empty())
        refuse("duplicates", "names tracking_parameters, tracking_prefixes or copies");
    m.finish();
    out = m.out();
    d.revision = sha256_hex(canonical_bytes(out));
    return d;
}
