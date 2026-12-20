// Document log on disk, file bookkeeping and the rules for what Sweeks may read.
#pragma once

// ============================================================================
// Persistence (~/.sweeks/docs.jsonl)
// ============================================================================
//
// Documents live in an append-only log. Adding, replacing or deleting one document
// appends one line, so a change costs the size of that document, not of the whole
// corpus. The full text of a document is NOT kept in memory: only its position in
// the log is. When more than half of the log is dead (replaced or deleted
// documents) and it is bigger than 8 MB, it is rewritten with the live lines.
//
// Line format:   <op> TAB <id as JSON string> [TAB <text as JSON string>] LF
//   op = A (add / replace), D (delete), C (clear everything)
//   An A line may carry a 4th field: the collection name as a JSON string.
//
// A line cut short by a crash is dropped (and truncated) on the next start.
//
// Every change is written to the file at once, so it survives the program being
// killed. Only the fsync (forcing the data out of the OS cache, which matters for a
// power loss or system crash) is batched: a background thread does it about a second
// after the last change. It also runs on exit, on SIGINT/SIGTERM and on "save".

static fs::path index_path() { return sweeks_home() / "docs.jsonl"; }
static fs::path legacy_index_path() { return sweeks_home() / "index.json"; }

// Mirror of the log's file descriptor, so a signal handler can fsync it (fsync is async-signal-safe).
static std::atomic<int> g_store_fd{-1};
static void store_fsync_from_signal() {
    const int fd = g_store_fd.load();
    if (fd >= 0) ::fsync(fd);
}

class DocStore {
public:
    ~DocStore() {
        {
            std::lock_guard<std::mutex> lock(m_mu);
            m_stop = true;
        }
        m_cv.notify_all();
        if (m_flusher.joinable()) m_flusher.join();
        if (m_fd >= 0) { ::fsync(m_fd); ::close(m_fd); g_store_fd = -1; m_fd = -1; }
    }

    // Replays the log and calls add(id, text, collection) once for every live document.
    template <class F>
    size_t load(F add) {
        std::lock_guard<std::mutex> lock(m_mu);
        scanLocked();
        size_t n = 0;
        if (!m_loc.empty()) {
            std::vector<std::pair<std::string, Loc>> live(m_loc.begin(), m_loc.end());
            std::sort(live.begin(), live.end(),
                      [](const auto& a, const auto& b) { return a.second.off < b.second.off; });
            for (const auto& kv : live) {
                std::string text, coll;
                if (readEntryLocked(kv.second, text, &coll)) { add(kv.first, std::move(text), std::move(coll)); ++n; }
            }
        }
        return n;
    }

    // Appends an add/replace record. With sync=false the caller must call sync() later.
    bool put(const std::string& id, const std::string& text,
             const std::string& collection = std::string(), bool sync = true) {
        std::lock_guard<std::mutex> lock(m_mu);
        std::string line = "A\t" + dumpStr(id) + "\t" + dumpStr(text);
        if (!collection.empty()) line += "\t" + dumpStr(collection);
        line += "\n";
        uint64_t off = 0;
        if (!appendLocked(line, off, sync)) return false;
        auto old = m_loc.find(id);
        if (old != m_loc.end()) m_dead += old->second.len;
        m_loc[id] = {off, line.size()};
        compactIfNeededLocked();
        return true;
    }

    bool remove(const std::string& id) {
        std::lock_guard<std::mutex> lock(m_mu);
        const std::string line = "D\t" + dumpStr(id) + "\n";
        uint64_t off = 0;
        if (!appendLocked(line, off, true)) return false;
        auto old = m_loc.find(id);
        if (old != m_loc.end()) { m_dead += old->second.len; m_loc.erase(old); }
        m_dead += line.size();
        compactIfNeededLocked();
        return true;
    }

    bool clear() {
        std::lock_guard<std::mutex> lock(m_mu);
        const std::string line = "C\t\"\"\n";
        uint64_t off = 0;
        if (!appendLocked(line, off, true)) return false;
        m_loc.clear();
        m_dead = m_size;  // everything before the clear line is dead
        compactIfNeededLocked();
        return true;
    }

    // Forces everything written so far onto disk right now.
    bool sync() {
        std::lock_guard<std::mutex> lock(m_mu);
        m_dirty = false;
        return m_fd < 0 || ::fsync(m_fd) == 0;
    }

    // Original text of a live document, read back from the log.
    bool get(const std::string& id, std::string& text, std::string* collection = nullptr) const {
        std::lock_guard<std::mutex> lock(m_mu);
        auto it = m_loc.find(id);
        return it != m_loc.end() && readEntryLocked(it->second, text, collection);
    }

    // Forces a rewrite of the log with only the live documents.
    bool compact() {
        std::lock_guard<std::mutex> lock(m_mu);
        return compactLocked();
    }

    uint64_t fileSize() const { std::lock_guard<std::mutex> lock(m_mu); return m_size; }
    uint64_t deadBytes() const { std::lock_guard<std::mutex> lock(m_mu); return m_dead; }

private:
    struct Loc { uint64_t off = 0; uint64_t len = 0; };  // len includes the trailing newline

    static std::string dumpStr(const std::string& s) {
        return json(s).dump(-1, ' ', false, json::error_handler_t::replace);
    }

    // Reads the log once, keeping only the position of each live document.
    void scanLocked() {
        m_loc.clear();
        m_dead = 0;
        m_size = 0;
        if (m_fd >= 0) { ::close(m_fd); g_store_fd = -1; m_fd = -1; }
        const fs::path p = index_path();
        std::ifstream in(p, std::ios::binary);
        uint64_t good_end = 0, off = 0;
        if (in) {
            std::string line;
            while (std::getline(in, line)) {
                const uint64_t len = line.size() + 1;
                const bool had_newline = !in.eof();
                const size_t t1 = line.find('\t');
                bool ok = had_newline && t1 == 1;
                std::string id;
                if (ok) {
                    const size_t t2 = line.find('\t', t1 + 1);
                    const std::string id_json = line.substr(t1 + 1, t2 == std::string::npos ? std::string::npos : t2 - t1 - 1);
                    try { id = json::parse(id_json).get<std::string>(); } catch (...) { ok = false; }
                    if (ok && line[0] == 'A' && t2 == std::string::npos) ok = false;
                    if (ok && line[0] != 'A' && line[0] != 'D' && line[0] != 'C') ok = false;
                }
                if (!ok) {
                    if (!had_newline) break;  // torn last line: cut it off below
                    m_dead += len;            // damaged line in the middle: skip it
                    off += len; good_end = off;
                    continue;
                }
                if (line[0] == 'A') {
                    auto old = m_loc.find(id);
                    if (old != m_loc.end()) m_dead += old->second.len;
                    m_loc[id] = {off, len};
                } else if (line[0] == 'D') {
                    auto old = m_loc.find(id);
                    if (old != m_loc.end()) { m_dead += old->second.len; m_loc.erase(old); }
                    m_dead += len;
                } else {  // C
                    for (const auto& kv : m_loc) m_dead += kv.second.len;
                    m_loc.clear();
                    m_dead += len;
                }
                off += len; good_end = off;
            }
        }
        in.close();
        std::error_code ec;
        if (fs::exists(p, ec) && fs::file_size(p, ec) > good_end) ::truncate(p.c_str(), static_cast<off_t>(good_end));
        m_size = good_end;
    }

    bool openLocked() {
        if (m_fd >= 0) return true;
        const fs::path p = index_path();
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
        ::chmod(p.parent_path().c_str(), 0700);
        m_fd = ::open(p.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (m_fd >= 0) ::fchmod(m_fd, 0600);
        g_store_fd = m_fd;
        return m_fd >= 0;
    }

    // Marks the log as written but not yet fsynced and wakes the background flusher.
    void markDirtyLocked() {
        m_dirty = true;
        if (!m_flusher.joinable()) m_flusher = std::thread([this]() { flushLoop(); });
        m_cv.notify_one();
    }

    // Waits for a change, lets further changes pile up for FLUSH_DELAY_MS, then fsyncs once.
    void flushLoop() {
        std::unique_lock<std::mutex> lk(m_mu);
        for (;;) {
            m_cv.wait(lk, [this]() { return m_dirty || m_stop; });
            if (m_stop) return;
            m_cv.wait_for(lk, std::chrono::milliseconds(FLUSH_DELAY_MS), [this]() { return m_stop; });
            if (m_stop) return;  // the destructor does the last fsync
            if (!m_dirty) continue;
            m_dirty = false;
            const int fd = m_fd >= 0 ? ::dup(m_fd) : -1;
            if (fd < 0) continue;
            lk.unlock();  // fsync can be slow; do not block writers meanwhile
            ::fsync(fd);
            ::close(fd);
            lk.lock();
        }
    }

    bool appendLocked(const std::string& line, uint64_t& off, bool sync) {
        if (!openLocked()) return false;
        off = m_size;
        size_t done = 0;
        while (done < line.size()) {
            const ssize_t n = ::write(m_fd, line.data() + done, line.size() - done);
            if (n <= 0) {
                // Undo a partial write so the log never has a half line in the middle.
                ::ftruncate(m_fd, static_cast<off_t>(m_size));
                return false;
            }
            done += static_cast<size_t>(n);
        }
        if (sync) markDirtyLocked();  // the data is already in the file; only the fsync waits
        m_size += line.size();
        return true;
    }

    bool readLineLocked(const Loc& loc, std::string& line) const {
        std::ifstream in(index_path(), std::ios::binary);
        if (!in) return false;
        in.seekg(static_cast<std::streamoff>(loc.off));
        line.assign(loc.len, '\0');
        in.read(&line[0], static_cast<std::streamsize>(loc.len));
        if (static_cast<uint64_t>(in.gcount()) != loc.len) return false;
        if (!line.empty() && line.back() == '\n') line.pop_back();
        return true;
    }

    // Fields are separated by raw tabs; JSON strings never contain a raw tab.
    bool readEntryLocked(const Loc& loc, std::string& text, std::string* collection) const {
        std::string line;
        if (!readLineLocked(loc, line)) return false;
        const size_t t1 = line.find('\t');
        if (t1 == std::string::npos) return false;
        const size_t t2 = line.find('\t', t1 + 1);
        if (t2 == std::string::npos) return false;
        const size_t t3 = line.find('\t', t2 + 1);
        try {
            text = json::parse(line.substr(t2 + 1, t3 == std::string::npos ? std::string::npos : t3 - t2 - 1)).get<std::string>();
            if (collection) {
                collection->clear();
                if (t3 != std::string::npos) *collection = json::parse(line.substr(t3 + 1)).get<std::string>();
            }
        } catch (...) { return false; }
        return true;
    }

    void compactIfNeededLocked() {
        if (m_dead < 8u * 1024 * 1024 || m_dead * 2 < m_size) return;
        compactLocked();
    }

    bool compactLocked() {
        const fs::path p = index_path();
        const fs::path tmp = p.string() + ".tmp";
        std::vector<std::pair<std::string, Loc>> live(m_loc.begin(), m_loc.end());
        std::sort(live.begin(), live.end(),
                  [](const auto& a, const auto& b) { return a.second.off < b.second.off; });
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        std::unordered_map<std::string, Loc> new_loc;
        uint64_t pos = 0;
        for (const auto& kv : live) {
            std::string line;
            if (!readLineLocked(kv.second, line)) continue;
            line.push_back('\n');
            out.write(line.data(), static_cast<std::streamsize>(line.size()));
            new_loc[kv.first] = {pos, line.size()};
            pos += line.size();
        }
        out.flush();
        if (!out) { out.close(); ::unlink(tmp.c_str()); return false; }
        out.close();
        {
            const int fd = ::open(tmp.c_str(), O_RDONLY);
            if (fd >= 0) { ::fsync(fd); ::close(fd); }
        }
        ::chmod(tmp.c_str(), 0600);
        if (m_fd >= 0) { ::close(m_fd); g_store_fd = -1; m_fd = -1; }
        if (::rename(tmp.c_str(), p.c_str()) != 0) { ::unlink(tmp.c_str()); return false; }
        m_loc = std::move(new_loc);
        m_size = pos;
        m_dead = 0;
        return true;
    }

    static constexpr int FLUSH_DELAY_MS = 1000;  // how long changes may wait for their fsync

    mutable std::mutex m_mu;
    std::condition_variable m_cv;
    std::thread m_flusher;   // started on the first change
    bool m_dirty = false;    // written to the file but not fsynced yet
    bool m_stop = false;
    int m_fd = -1;
    std::unordered_map<std::string, Loc> m_loc;
    uint64_t m_size = 0;
    uint64_t m_dead = 0;
};

static DocStore g_store;
// Serializes "change the in-memory index + append to the log" so both stay in the same order.
static std::mutex g_write_mu;

// What Sweeks knows about each file it read from disk (key = document id = absolute path),
// so a folder can be synced again without reading files that did not change.
// indexed == false: the file was looked at but has nothing to index (binary, scanned pdf, ...).
struct FileState {
    long long mtime = 0;
    long long size = 0;
    bool indexed = false;
};
static std::mutex g_src_mu;  // never held while calling commit_*
static std::map<std::string, FileState> g_files;
static std::map<std::string, std::string> g_watch_roots;  // folder -> collection it is filed under

// ---------------------------------------------------------------------------
// What Sweeks may read from disk
//
// 1. Protected files are never read, whoever asks (a tool call, a watched folder
//    or the panel): key and credential files, ssh/gpg/cloud config folders,
//    the token folders of Sweeks and Dibs, /proc, /sys, /dev. Paths are resolved
//    first (symlinks, "..") so a link cannot point around the rule. This is a
//    seatbelt against leaking secrets into the index, not a sandbox.
// 2. Paths given by an AI client (sweeks_index "path") must also be inside an
//    allowed folder: a --allow-path folder or a watched folder. When none of
//    those exist, any non-protected path is allowed (the old behaviour).
// ---------------------------------------------------------------------------
static std::vector<std::string> g_allow_paths;  // canonical folders from --allow-path / SWEEKS_ALLOW_PATHS

static bool path_within(const std::string& path, const std::string& root) {
    if (root.empty()) return false;
    if (path == root) return true;
    const std::string prefix = root.back() == '/' ? root : root + "/";
    return path.compare(0, prefix.size(), prefix) == 0;
}

static bool path_is_sensitive(const std::string& canon) {
    static const char* const dirs[] = {".ssh", ".gnupg", ".aws", ".kube", ".docker", ".dibs", ".dibs-github",
                                       ".sweeks", ".password-store"};
    static const char* const names[] = {".netrc", ".git-credentials", ".npmrc", ".pypirc", "id_rsa", "id_dsa",
                                        "id_ecdsa", "id_ed25519", "shadow", "master.passwd"};
    static const char* const exts[] = {".pem", ".key", ".p12", ".pfx", ".kdbx", ".jks", ".keystore", ".gpg", ".asc"};
    for (const char* r : {"/proc", "/sys", "/dev"}) if (path_within(canon, r)) return true;
    std::error_code ec;
    const fs::path home = fs::canonical(sweeks_home(), ec);
    if (!ec && path_within(canon, home.string())) return true;
    const fs::path fp(canon);
    for (const auto& part : fp) {
        const std::string c = part.string();
        for (const char* d : dirs) if (c == d) return true;
    }
    const std::string name = fp.filename().string();
    if (name == ".env" || name.compare(0, 5, ".env.") == 0) return true;
    for (const char* n : names) if (name == n) return true;
    std::string ext = fp.extension().string();
    for (auto& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    for (const char* e : exts) if (ext == e) return true;
    return false;
}

// For paths named by an AI client. Fills `why` when refused.
static bool tool_path_allowed(const std::string& raw, std::string& why) {
    std::error_code ec;
    const fs::path canon = fs::canonical(raw, ec);
    if (ec) { why = "file not found"; return false; }
    if (path_is_sensitive(canon.string())) { why = "protected path"; return false; }
    std::vector<std::string> roots = g_allow_paths;
    {
        std::lock_guard<std::mutex> lock(g_src_mu);
        for (const auto& r : g_watch_roots) roots.push_back(r.first);
    }
    if (roots.empty()) return true;
    for (const auto& r : roots) {
        std::error_code rec;
        const fs::path rc = fs::canonical(r, rec);
        if (!rec && path_within(canon.string(), rc.string())) return true;
    }
    why = "outside the folders Sweeks may read, see --allow-path";
    return false;
}

static bool commit_doc(Bm25Index& index, const std::string& id, const std::string& text,
                       Bm25Index::PreparedDoc* prepared = nullptr, bool sync = true,
                       const std::string& collection = std::string()) {
    std::lock_guard<std::mutex> lock(g_write_mu);
    const std::string coll = prepared ? prepared->collection : collection;
    if (prepared) index.commit(std::move(*prepared));
    else index.addDocument(id, text, coll);
    return g_store.put(id, text, coll, sync);
}

static bool read_indexable(const fs::path& p, std::string& text, std::string& why);  // defined below

static bool commit_delete(Bm25Index& index, const std::string& id) {
    std::lock_guard<std::mutex> lock(g_write_mu);
    if (!index.removeDocument(id)) return false;
    g_store.remove(id);
    return true;
}

static bool commit_clear(Bm25Index& index) {
    std::lock_guard<std::mutex> lock(g_write_mu);
    index.clear();
    {
        std::lock_guard<std::mutex> sl(g_src_mu);
        g_files.clear();  // otherwise unchanged files would never be indexed again
    }
    return g_store.clear();
}

// Loads the log into the index. An index.json from an older version is imported
// once into the new log and kept as index.json.migrated.
static void load_index(Bm25Index& index) {
    std::error_code ec;
    if (!fs::exists(index_path(), ec) && fs::exists(legacy_index_path(), ec)) {
        std::ifstream in(legacy_index_path());
        try {
            json j = json::parse(in);
            size_t n = 0;
            if (j.contains("documents") && j["documents"].is_array()) {
                for (const auto& d : j["documents"]) {
                    if (!d.contains("id") || !d["id"].is_string()) continue;
                    if (!d.contains("text") || !d["text"].is_string()) continue;
                    g_store.put(d["id"].get<std::string>(), d["text"].get<std::string>(), std::string(), false);
                    ++n;
                }
            }
            g_store.sync();
            const fs::path done = legacy_index_path().string() + ".migrated";
            fs::rename(legacy_index_path(), done, ec);
            std::cerr << "[Sweeks] Imported " << n << " document(s) from the old index.json\n";
        } catch (const std::exception& e) {
            std::cerr << "[Sweeks] Could not import old index.json: " << e.what() << "\n";
        }
    }
    // Chunking and tokenizing is the slow part and needs no lock, so documents are
    // prepared in small parallel batches (at most 4 threads, to keep RAM low) and
    // then committed in the order they appear in the log.
    struct LoadItem {
        std::string id, text, coll;
        Bm25Index::PreparedDoc prep;
    };
    std::vector<LoadItem> batch;
    size_t batch_bytes = 0;
    auto flush_batch = [&]() {
        if (batch.empty()) return;
        const size_t hw = std::max<size_t>(1, std::thread::hardware_concurrency());
        const size_t nt = std::min<size_t>({size_t(4), hw, batch.size()});
        std::atomic<size_t> next{0};
        std::mutex err_mu;
        std::exception_ptr err;  // an exception must not escape a thread: it is rethrown after the join
        auto work = [&]() {
            try {
                for (;;) {
                    const size_t i = next.fetch_add(1);
                    if (i >= batch.size()) break;
                    LoadItem& b = batch[i];
                    b.prep = Bm25Index::prepare(b.id, b.text, b.coll);
                    std::string().swap(b.text);
                }
            } catch (...) {
                std::lock_guard<std::mutex> lk(err_mu);
                if (!err) err = std::current_exception();
                next = batch.size();  // stop the other threads
            }
        };
        std::vector<std::thread> pool;
        for (size_t t = 1; t < nt; ++t) pool.emplace_back(work);
        work();
        for (auto& t : pool) t.join();
        if (err) std::rethrow_exception(err);
        for (auto& b : batch) index.commit(std::move(b.prep));
        batch.clear();
        batch_bytes = 0;
    };
    const size_t n = g_store.load([&](const std::string& id, std::string text, std::string coll) {
        batch_bytes += text.size();
        batch.push_back(LoadItem{id, std::move(text), std::move(coll), {}});
        if (batch.size() >= 64 || batch_bytes >= (size_t(2) << 20)) flush_batch();
    });
    flush_batch();
    if (n) std::cerr << "[Sweeks] Loaded " << n << " document(s) from " << index_path().string() << "\n";
}

// ============================================================================
