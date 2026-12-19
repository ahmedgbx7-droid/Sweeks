// Reading files (pdf, docx, html, canvas), syncing and watching folders.
#pragma once

// ============================================================================
// Reading files, syncing folders, watching folders
// ============================================================================

static std::mutex print_mu;  // not out_mutex: the panel already holds that while a command runs

static fs::path sources_path() { return sweeks_home() / "sources.json"; }

// Rules for one indexed folder: built-in defaults, then ~/.sweeks/ignore, then <folder>/.sweeksignore.
static sweeks_extract::IgnoreRules load_ignore_rules(const fs::path& root) {
    sweeks_extract::IgnoreRules r;
    r.add_defaults();
    r.add_line(".sweeksignore");
    r.add_file((sweeks_home() / "ignore").string());
    r.add_file((root / ".sweeksignore").string());
    return r;
}

static bool file_state_of(const fs::path& p, FileState& st) {
    std::error_code ec;
    const auto sz = fs::file_size(p, ec);
    if (ec) return false;
    const auto mt = fs::last_write_time(p, ec);
    if (ec) return false;
    st.size = static_cast<long long>(sz);
    st.mtime = static_cast<long long>(mt.time_since_epoch().count());
    return true;
}

// Reads one file and turns it into indexable text (pdf, docx and html are converted).
// Returns false for files that should be skipped; `why` may say why.
static bool read_indexable(const fs::path& p, std::string& text, std::string& why) {
    const std::string ext = sweeks_extract::lower_ascii(p.extension().string());
    std::error_code ec;
    {
        const fs::path canon = fs::canonical(p, ec);
        if (!ec && path_is_sensitive(canon.string())) { why = "protected path"; return false; }
        ec.clear();
    }
    const auto size = fs::file_size(p, ec);
    if (ec) return false;
    const uintmax_t limit = sweeks_extract::is_rich_ext(ext) ? 50u * 1024 * 1024 : MAX_FILE_READ;
    if (size > limit) { why = "file too large"; return false; }
    std::ifstream in(p, std::ios::binary);
    if (!in) return false;
    const std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (ext == ".canvas") {  // Obsidian canvas: JSON with text cards and links to notes
        try {
            const json c = json::parse(raw);
            std::string out;
            if (c.contains("nodes") && c["nodes"].is_array())
                for (const auto& n : c["nodes"]) {
                    if (n.contains("text") && n["text"].is_string()) out += n["text"].get<std::string>() + "\n\n";
                    else if (n.contains("file") && n["file"].is_string()) out += "[[" + n["file"].get<std::string>() + "]]\n\n";
                    else if (n.contains("url") && n["url"].is_string()) out += n["url"].get<std::string>() + "\n\n";
                }
            text = utf8_clean(out);
        } catch (...) { why = "canvas could not be read"; return false; }
        return !text.empty();
    }
    if (!sweeks_extract::extract_text(ext, raw, text, why)) return false;
    if (text.size() > MAX_FILE_READ * 4) text.resize(MAX_FILE_READ * 4);
    return !text.empty();
}

static bool save_sources() {
    json j;
    j["watch"] = json::object();
    json files = json::object();
    {
        std::lock_guard<std::mutex> lock(g_src_mu);
        for (const auto& r : g_watch_roots) j["watch"][r.first] = r.second;
        for (const auto& kv : g_files)
            files[kv.first] = json::array({kv.second.mtime, kv.second.size, kv.second.indexed ? 1 : 0});
    }
    j["files"] = std::move(files);
    return write_private_file(sources_path(), j.dump());
}

static void load_sources() {
    std::ifstream in(sources_path());
    if (!in) return;
    try {
        json j = json::parse(in);
        std::lock_guard<std::mutex> lock(g_src_mu);
        if (j.contains("watch") && j["watch"].is_object()) {
            for (auto it = j["watch"].begin(); it != j["watch"].end(); ++it)
                g_watch_roots[it.key()] = it.value().is_string() ? it.value().get<std::string>() : std::string();
        } else if (j.contains("watch") && j["watch"].is_array()) {  // written by 0.2/0.3: no collections
            for (const auto& r : j["watch"]) if (r.is_string()) g_watch_roots[r.get<std::string>()] = std::string();
        }
        if (j.contains("files") && j["files"].is_object())
            for (auto it = j["files"].begin(); it != j["files"].end(); ++it) {
                if (!it.value().is_array() || it.value().size() < 3) continue;
                FileState st;
                st.mtime = it.value()[0].get<long long>();
                st.size = it.value()[1].get<long long>();
                st.indexed = it.value()[2].get<int>() != 0;
                g_files[it.key()] = st;
            }
    } catch (...) {
        std::cerr << "[Sweeks] sources.json is damaged, all files will be checked again\n";
        std::lock_guard<std::mutex> lock(g_src_mu);
        g_files.clear();
    }
}

struct SyncResult { size_t added = 0, updated = 0, removed = 0, skipped = 0, unchanged = 0; };

static std::string default_collection_for(const std::string& root) {
    std::string name = fs::path(root).filename().string();
    while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) name.pop_back();
    size_t st = 0;
    while (st < name.size() && (name[st] == ' ' || name[st] == '\t')) ++st;
    name = name.substr(st);
    if (name.size() > 100) name.resize(100);
    return name;
}

static std::string normalize_root(const fs::path& p) {
    std::error_code ec;
    fs::path a = fs::absolute(p, ec).lexically_normal();
    std::string s = a.string();
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    return s;
}

// Brings the index in line with a folder: new and changed files are (re)indexed by up to
// 4 threads, files that vanished are removed, unchanged files are not even opened.
// force = read every file again.
static SyncResult sync_root(Bm25Index& index, const std::string& root_str, bool force,
                            const std::string& collection = std::string()) {
    SyncResult res;
    const fs::path root(root_str);
    std::error_code ec;
    if (!fs::is_directory(root, ec)) return res;  // missing folder (unmounted?): never delete anything for it

    const auto rules = load_ignore_rules(root);
    struct Item { std::string id; FileState st; };
    std::vector<Item> found;
    for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) { ec.clear(); continue; }
        std::error_code e2;
        const bool is_dir = it->is_directory(e2);
        const std::string rel = fs::relative(it->path(), root, e2).generic_string();
        if (rel.empty()) continue;
        if (rules.ignored(rel, is_dir)) { if (is_dir) it.disable_recursion_pending(); continue; }
        if (is_dir || !it->is_regular_file(e2)) continue;
        FileState st;
        if (!file_state_of(it->path(), st)) continue;
        found.push_back({it->path().string(), st});
    }

    std::vector<Item> todo;
    std::set<std::string> seen;
    {
        std::lock_guard<std::mutex> lock(g_src_mu);
        for (auto& f : found) {
            seen.insert(f.id);
            auto old = g_files.find(f.id);
            if (!force && old != g_files.end() && old->second.mtime == f.st.mtime && old->second.size == f.st.size) {
                ++res.unchanged;
                continue;
            }
            todo.push_back(f);
        }
    }

    std::atomic<size_t> next{0}, added{0}, updated{0}, skipped{0};
    auto worker = [&]() {
        for (;;) {
            const size_t i = next.fetch_add(1);
            if (i >= todo.size()) return;
            Item& f = todo[i];
            std::string text, why;
            bool was_indexed = false;
            {
                std::lock_guard<std::mutex> lock(g_src_mu);
                auto old = g_files.find(f.id);
                was_indexed = old != g_files.end() && old->second.indexed;
            }
            if (read_indexable(f.id, text, why)) {
                auto prepared = Bm25Index::prepare(f.id, text, collection);
                commit_doc(index, f.id, text, &prepared, /*sync=*/false, collection);
                f.st.indexed = true;
                (was_indexed ? updated : added)++;
                std::lock_guard<std::mutex> lock(print_mu);
                std::cout << "  " << (was_indexed ? "updated: " : "indexed: ") << f.id
                          << " (" << text.size() << " bytes)\n" << std::flush;
            } else {
                if (was_indexed) commit_delete(index, f.id);
                f.st.indexed = false;
                ++skipped;
                if (!why.empty()) {
                    std::lock_guard<std::mutex> lock(print_mu);
                    std::cout << "  skipped: " << f.id << " (" << why << ")\n" << std::flush;
                }
            }
            std::lock_guard<std::mutex> lock(g_src_mu);
            g_files[f.id] = f.st;
        }
    };
    const size_t hw = std::max<size_t>(1, std::thread::hardware_concurrency());
    const size_t n_threads = std::min<size_t>({4, hw, std::max<size_t>(1, todo.size() / 4)});
    if (n_threads <= 1) worker();
    else {
        std::vector<std::thread> pool;
        for (size_t t = 0; t < n_threads; ++t) pool.emplace_back(worker);
        for (auto& th : pool) th.join();
    }
    res.added = added; res.updated = updated; res.skipped = skipped;

    // Files that were indexed from this folder earlier and are gone (or now ignored).
    std::vector<std::pair<std::string, bool>> gone;
    {
        std::lock_guard<std::mutex> lock(g_src_mu);
        const std::string prefix = root_str + "/";
        for (auto it = g_files.lower_bound(prefix); it != g_files.end() && it->first.compare(0, prefix.size(), prefix) == 0;) {
            if (seen.count(it->first)) { ++it; continue; }
            gone.push_back({it->first, it->second.indexed});
            it = g_files.erase(it);
        }
    }
    for (const auto& g : gone) {
        if (g.second && commit_delete(index, g.first)) {
            ++res.removed;
            std::lock_guard<std::mutex> lock(print_mu);
            std::cout << "  removed: " << g.first << "\n" << std::flush;
        }
    }

    if (res.added || res.updated || res.removed || res.skipped || !gone.empty()) {
        g_store.sync();
        save_sources();
    }
    return res;
}

// Indexes a file, or syncs a folder (only what changed since last time).
static SyncResult index_path(Bm25Index& index, const fs::path& p, bool force = false) {
    std::error_code ec;
    if (fs::is_regular_file(p, ec)) {
        const std::string id = normalize_root(p);
        std::string text, why;
        SyncResult r;
        if (read_indexable(id, text, why)) {
            commit_doc(index, id, text);
            FileState st; st.indexed = true; file_state_of(id, st);
            { std::lock_guard<std::mutex> lock(g_src_mu); g_files[id] = st; }
            save_sources();
            ++r.added;
            std::cout << "  indexed: " << id << " (" << text.size() << " bytes)\n";
        } else {
            std::cout << "  skipped: " << id << (why.empty() ? "" : " (" + why + ")") << "\n";
            ++r.skipped;
        }
        return r;
    }
    if (fs::is_directory(p, ec)) return sync_root(index, normalize_root(p), force);
    std::cout << "  not a file or directory: " << p.string() << "\n";
    return SyncResult();
}

static std::atomic<bool> g_stop_watch{false};
static std::atomic<int> g_watch_interval{5};

// Polls the watched folders; only changed files are touched, so an idle pass is cheap.
static void watch_loop(Bm25Index* index) {
    while (!g_stop_watch) {
        std::vector<std::pair<std::string, std::string>> roots;
        {
            std::lock_guard<std::mutex> lock(g_src_mu);
            roots.assign(g_watch_roots.begin(), g_watch_roots.end());  // (folder, collection)
        }
        for (const auto& r : roots) {
            if (g_stop_watch) break;
            sync_root(*index, r.first, false, r.second);
        }
        for (int s = 0; s < g_watch_interval * 10 && !g_stop_watch; ++s)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}
