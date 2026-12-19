// Sweeks — MCP RAG server (BM25 + chunking + persistence)
// Single-file build: main.cpp + CMakeLists.txt

#include <iostream>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <deque>
#include <unordered_map>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <csignal>
#include <ctime>
#include <chrono>
#include <mutex>
#include <thread>
#include <atomic>
#include <random>
#include <iomanip>
#include <filesystem>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <termios.h>
#include <sys/wait.h>
#include <cerrno>
#include <regex>
#include <nlohmann/json.hpp>
#include <httplib.h>
#include "extract.hpp"

using json = nlohmann::json;
namespace fs = std::filesystem;

static constexpr const char* SWEEKS_VERSION = "0.5.0";
static constexpr size_t      CHUNK_SIZE     = 800;   // bytes
static constexpr size_t      CHUNK_OVERLAP  = 100;   // bytes
static constexpr size_t      MAX_FILE_READ  = 10 * 1024 * 1024; // 10 MB

// ============================================================================
// Small utilities
// ============================================================================

static std::string trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    size_t i = 0;
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    return s.substr(i);
}

static std::string to_lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

static std::string truncate_utf8(const std::string& s, size_t max) {
    if (s.size() <= max) return s;
    size_t n = max;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    return s.substr(0, n);
}

static std::string utf8_clean(const std::string& s) {
    std::string out; out.reserve(s.size());
    size_t i = 0; const size_t n = s.size();
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        size_t len = 0;
        if (c < 0x80) len = 1;
        else if (c >= 0xC2 && c <= 0xDF) len = 2;
        else if (c >= 0xE0 && c <= 0xEF) len = 3;
        else if (c >= 0xF0 && c <= 0xF4) len = 4;
        bool ok = len > 0 && i + len <= n;
        for (size_t k = 1; ok && k < len; ++k)
            if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) ok = false;
        if (ok && len == 3) {
            const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
            if ((c == 0xE0 && c1 < 0xA0) || (c == 0xED && c1 >= 0xA0)) ok = false;
        }
        if (ok && len == 4) {
            const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
            if ((c == 0xF0 && c1 < 0x90) || (c == 0xF4 && c1 >= 0x90)) ok = false;
        }
        if (ok) { out.append(s, i, len); i += len; }
        else { out += "\xEF\xBF\xBD"; ++i; }
    }
    return out;
}

static json text_content(const std::string& text) {
    return json::array({json{{"type", "text"}, {"text", utf8_clean(text)}}});
}

static fs::path sweeks_home() {
    const char* custom = std::getenv("SWEEKS_HOME");
    if (custom && *custom) return fs::path(custom);
    const char* home = std::getenv("HOME");
    return fs::path((home && *home) ? home : ".") / ".sweeks";
}

static bool write_private_file(const fs::path& p, const std::string& data) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    ::chmod(p.parent_path().c_str(), 0700);
    // Write to a temp file, flush it to disk, then rename over the target.
    // A crash in the middle leaves the old file intact instead of a half-written one.
    const fs::path tmp = p.string() + ".tmp";
    const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    fchmod(fd, 0600);
    size_t off = 0;
    while (off < data.size()) {
        const ssize_t n = ::write(fd, data.data() + off, data.size() - off);
        if (n <= 0) { close(fd); ::unlink(tmp.c_str()); return false; }
        off += static_cast<size_t>(n);
    }
    ::fsync(fd);
    close(fd);
    if (::rename(tmp.c_str(), p.c_str()) != 0) { ::unlink(tmp.c_str()); return false; }
    return true;
}

static std::string read_file_or_error(const std::string& path) {
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (!ec && size > MAX_FILE_READ)
        return "Error: file too large (" + std::to_string(size) + " bytes, limit 10 MB).";
    std::ifstream in(path, std::ios::binary);
    if (!in) return "Error: could not open file.";
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

static std::string generate_token() {
    unsigned char buf[32];
    bool ok = false;
    if (FILE* f = std::fopen("/dev/urandom", "rb")) {
        ok = std::fread(buf, 1, sizeof(buf), f) == sizeof(buf);
        std::fclose(f);
    }
    if (!ok) { std::random_device rd; for (auto& b : buf) b = static_cast<unsigned char>(rd() & 0xff); }
    static const char* hex = "0123456789abcdef";
    std::string t;
    for (unsigned char b : buf) { t += hex[b >> 4]; t += hex[b & 15]; }
    return t;
}

// Same as the main token but stored in ~/.sweeks/read_token (created on first use).
static std::string load_or_create_read_token() {
    const fs::path p = sweeks_home() / "read_token";
    std::ifstream in(p);
    std::string t;
    if (in && std::getline(in, t)) {
        t = trim(t);
        if (t.size() >= 32) return t;
    }
    t = generate_token();
    if (!write_private_file(p, t + "\n"))
        std::cerr << "[Sweeks] WARNING: could not save the read-only token.\n";
    return t;
}

static std::string load_or_create_token(bool rotate) {
    const fs::path p = sweeks_home() / "token";
    if (!rotate) {
        std::ifstream in(p);
        std::string t;
        if (in && std::getline(in, t)) {
            t = trim(t);
            if (t.size() >= 32) return t;
        }
    }
    const std::string t = generate_token();
    if (!write_private_file(p, t + "\n"))
        std::cerr << "[Sweeks] WARNING: could not save the token.\n";
    return t;
}

static bool safe_equals(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    return diff == 0;
}

static long long unix_now() {
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

static std::string format_duration(long long s) {
    if (s < 0) s = 0;
    const long long h = s / 3600, m = (s % 3600) / 60, sec = s % 60;
    std::string out;
    if (h) out += std::to_string(h) + "h ";
    if (h || m) out += std::to_string(m) + "m ";
    out += std::to_string(sec) + "s";
    return out;
}

// ============================================================================
// Text helpers: UTF-8 decoding and Arabic normalization
// ============================================================================

static std::u32string utf8_decode(const std::string& s) {
    std::u32string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        char32_t cp = 0xFFFD;
        size_t len = 1;
        if (c < 0x80) { cp = c; }
        else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) { cp = ((c & 0x1F) << 6) | (s[i+1] & 0x3F); len = 2; }
        else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) { cp = ((c & 0x0F) << 12) | ((s[i+1] & 0x3F) << 6) | (s[i+2] & 0x3F); len = 3; }
        else if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) { cp = ((c & 0x07) << 18) | ((s[i+1] & 0x3F) << 12) | ((s[i+2] & 0x3F) << 6) | (s[i+3] & 0x3F); len = 4; }
        out.push_back(cp);
        i += len;
    }
    return out;
}

static void utf8_append(std::string& out, char32_t cp) {
    if (cp < 0x80) out.push_back(static_cast<char>(cp));
    else if (cp < 0x800) { out.push_back(static_cast<char>(0xC0 | (cp >> 6))); out.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
    else if (cp < 0x10000) { out.push_back(static_cast<char>(0xE0 | (cp >> 12))); out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F))); out.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
    else { out.push_back(static_cast<char>(0xF0 | (cp >> 18))); out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F))); out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F))); out.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
}

// Punctuation and symbols outside ASCII that must split words (Arabic comma,
// semicolon, question mark, guillemets, general punctuation, CJK punctuation...).
static bool is_non_ascii_separator(char32_t c) {
    return (c >= 0x80 && c <= 0xBF && c != 0xAA && c != 0xB5 && c != 0xBA) || c == 0xD7 || c == 0xF7 ||
           c == 0x060C || c == 0x061B || c == 0x061F || (c >= 0x066A && c <= 0x066D) || c == 0x06D4 ||
           (c >= 0x2000 && c <= 0x206F) || (c >= 0x3000 && c <= 0x303F) ||
           c == 0xFEFF || c == 0xFFFD;
}

// Returns 0 when the character must be dropped, otherwise the normalized char.
static char32_t normalize_char(char32_t c) {
    if ((c >= 0x064B && c <= 0x065F) || c == 0x0670 || c == 0x0640) return 0;  // diacritics, tatweel
    if (c == 0x0623 || c == 0x0625 || c == 0x0622 || c == 0x0671) return 0x0627;  // alef variants -> ا
    if (c == 0x0629) return 0x0647;                                                // ة -> ه
    if (c == 0x0649) return 0x064A;                                                // ى -> ي
    if (c >= 0x0660 && c <= 0x0669) return U'0' + (c - 0x0660);                    // Arabic-Indic digits
    if (c >= 0x06F0 && c <= 0x06F9) return U'0' + (c - 0x06F0);                    // Persian digits
    return c;
}

// ----------------------------------------------------------------------------
// Arabic stopwords and light stemming
// ----------------------------------------------------------------------------

// Flip either switch to false to index and search plain normalized words.
static constexpr bool ARABIC_STEMMING  = true;
static constexpr bool ARABIC_STOPWORDS = true;

static bool is_arabic_cp(char32_t c) { return c >= 0x0600 && c <= 0x06FF; }

// Applies the same normalization as the tokenizer, so the stopword list below
// can be written in natural spelling (أ, إ, ة, ى ...).
static std::string normalize_word(const std::string& w) {
    std::string out;
    for (char32_t c : utf8_decode(w)) {
        const char32_t n = normalize_char(c);
        if (n != 0) utf8_append(out, n);
    }
    return out;
}

// Very common function words. "على" is left out on purpose: once ى becomes ي
// it is spelled exactly like the name "علي".
static const std::set<std::string>& arabic_stopwords() {
    static const std::set<std::string> words = [] {
        static const char* const raw[] = {
            "في", "من", "إلى", "عن", "مع", "بين", "عند", "عندما", "منذ", "خلال", "حتى",
            "بعد", "قبل", "حيث", "هنا", "هناك",
            "هذا", "هذه", "ذلك", "تلك", "هؤلاء", "أولئك", "الذي", "التي", "الذين",
            "هو", "هي", "هم", "هما", "نحن", "أنا", "أنت", "أنتم",
            "كان", "كانت", "كانوا", "يكون", "تكون", "ليس", "ليست",
            "لا", "لم", "لن", "ما", "ماذا", "لماذا", "كيف", "متى", "أين", "هل", "أي",
            "أن", "إن", "أو", "ثم", "لكن", "قد", "كل", "كما", "إذا", "إذ", "إلا",
            "أيضا", "فقط", "كذلك", "لذلك", "هكذا", "سوف",
            "له", "لها", "لهم", "به", "بها", "بهم", "منه", "منها", "فيه", "فيها",
            "عنه", "عنها", "عليه", "عليها",
        };
        std::set<std::string> s;
        for (const char* w : raw) s.insert(normalize_word(w));
        return s;
    }();
    return words;
}

static bool u32_has_prefix(const std::u32string& w, const std::u32string& p) {
    return w.size() >= p.size() && w.compare(0, p.size(), p) == 0;
}
static bool u32_has_suffix(const std::u32string& w, const std::u32string& s) {
    return w.size() >= s.size() && w.compare(w.size() - s.size(), s.size(), s) == 0;
}

// Light stemmer for words that are already normalized (ا for every alef,
// ه for ة, ي for ى). It removes at most one prefix and one suffix and never
// leaves fewer than 3 letters, so الكتاب / والكتاب / كتابها / الكتب all meet
// their root form. Index and query go through the same function, so a rare
// over-merge costs a little precision but never hides a match.
static std::string stem_arabic(std::u32string w) {
    static const std::u32string prefixes[] = { U"وال", U"بال", U"كال", U"فال", U"لل", U"ال" };
    bool stripped = false;
    for (const auto& p : prefixes) {
        if (u32_has_prefix(w, p) && w.size() >= p.size() + 3) {
            w.erase(0, p.size());
            stripped = true;
            break;
        }
    }
    // A lone leading و (and) is only removed when 4+ letters remain: وزن / وقت stay intact.
    if (!stripped && w.size() >= 5 && w[0] == U'و') { w.erase(0, 1); stripped = true; }

    // One-letter prefixes (ب ل ك ف س) are NOT stripped on their own: they are
    // often root letters (كتاب, سيبراني, بالأمس-style words), and stripping them
    // made كتاب and كتابها stem differently. They are only handled together with
    // ال in the list above. A leftover article after a lone و is removed here.
    if (stripped && w.size() >= 5 && u32_has_prefix(w, U"ال")) w.erase(0, 2);

    // A word that still starts with ال (too short to strip it, like الله) is left alone.
    const bool short_with_article = !stripped && u32_has_prefix(w, U"ال");
    static const std::u32string suffixes[] = {
        U"تين", U"تان", U"ها", U"هم", U"هن", U"كم", U"نا", U"ان", U"ات", U"ون", U"ين",
        U"وا", U"ته", U"تي", U"يه", U"ه", U"ي" };
    for (const auto& s : suffixes) {
        if (short_with_article) break;
        if (u32_has_suffix(w, s) && w.size() >= s.size() + 3) {
            w.erase(w.size() - s.size());
            break;
        }
    }
    std::string out;
    for (char32_t c : w) utf8_append(out, c);
    return out;
}

// ============================================================================
// BM25 index (chunked)
// ============================================================================

struct Chunk {
    std::string doc_id;
    std::string chunk_id;
    std::string text;
    std::unordered_map<std::string, int> term_freq;
    int length = 0;
    bool deleted = false;
    std::string collection;  // "" = default collection
};

struct SearchResult {
    std::string doc_id;
    std::string chunk_id;
    std::string text;
    double score = 0;
};

struct SearchOptions {
    std::string id_contains;  // keep only documents whose id contains this text (case-insensitive)
    std::string ext;          // keep only documents whose id ends with this extension
    std::string collection;   // keep only documents of this collection ("" = all)
    bool fuzzy = true;        // match close spellings of words not in the index
};

class Bm25Index {
public:
    Bm25Index(double k1 = 1.5, double b = 0.75) : m_k1(k1), m_b(b) {}

    // A document already split into chunks and tokenized. Building it needs no lock,
    // so several threads can prepare documents while one at a time commits them.
    struct PreparedDoc {
        std::string id;
        std::string collection;
        std::vector<Chunk> chunks;
    };

    // Markdown and source code are cut at headings / top-level definitions and the
    // blocks are packed up to CHUNK_SIZE, so a function is not split in the middle
    // when it fits. Everything else (and oversized blocks) uses the plain chunker.
    static std::vector<std::string> chunkDocument(const std::string& id, const std::string& text) {
        const auto blocks = sweeks_extract::structural_blocks(id, text);
        if (blocks.size() < 2) return chunkText(text, CHUNK_SIZE, CHUNK_OVERLAP);
        std::vector<std::string> out;
        std::string cur;
        auto flush = [&]() {
            if (cur.find_first_not_of(" \t\r\n") != std::string::npos) out.push_back(cur);
            cur.clear();
        };
        for (const auto& b : blocks) {
            if (b.size() > CHUNK_SIZE) {
                flush();
                for (auto& p : chunkText(b, CHUNK_SIZE, CHUNK_OVERLAP)) out.push_back(std::move(p));
                continue;
            }
            if (!cur.empty() && cur.size() + b.size() > CHUNK_SIZE) flush();
            cur += b;
        }
        flush();
        return out;
    }

    static PreparedDoc prepare(const std::string& doc_id, const std::string& text,
                               const std::string& collection = std::string()) {
        PreparedDoc d;
        d.id = doc_id;
        d.collection = collection;
        if (text.empty()) return d;
        const auto pieces = chunkDocument(doc_id, text);
        d.chunks.reserve(pieces.size());
        for (size_t i = 0; i < pieces.size(); ++i) {
            Chunk c;
            c.doc_id   = doc_id;
            c.chunk_id = doc_id + "#" + std::to_string(i);
            c.collection = collection;
            c.text     = pieces[i];
            const auto tokens = tokenize(pieces[i]);
            c.length = static_cast<int>(tokens.size());
            for (const auto& t : tokens) c.term_freq[t]++;
            d.chunks.push_back(std::move(c));
        }
        return d;
    }

    // Adds a prepared document, replacing any older version with the same id.
    void commit(PreparedDoc&& d) {
        std::lock_guard<std::mutex> lock(m_mu);
        auto existing = m_doc_chunks.find(d.id);
        if (existing != m_doc_chunks.end()) {
            for (size_t idx : existing->second) m_chunks[idx].deleted = true;
            m_dead += existing->second.size();
            m_doc_chunks.erase(existing);
        }
        compactIfNeeded();
        if (d.chunks.empty()) return;

        auto& doc_chunks = m_doc_chunks[d.id];
        for (auto& c : d.chunks) {
            const size_t idx = m_chunks.size();
            m_chunks.push_back(std::move(c));
            doc_chunks.push_back(idx);
            for (const auto& kv : m_chunks[idx].term_freq)
                m_postings[kv.first].push_back(idx);
        }
    }

    void addDocument(const std::string& doc_id, const std::string& text,
                     const std::string& collection = std::string()) {
        commit(prepare(doc_id, text, collection));
    }

    bool removeDocument(const std::string& doc_id) {
        std::lock_guard<std::mutex> lock(m_mu);
        auto it = m_doc_chunks.find(doc_id);
        if (it == m_doc_chunks.end()) return false;
        for (size_t idx : it->second) m_chunks[idx].deleted = true;
        m_dead += it->second.size();
        m_doc_chunks.erase(it);
        compactIfNeeded();
        return true;
    }

    void clear() {
        std::lock_guard<std::mutex> lock(m_mu);
        m_chunks.clear();
        m_postings.clear();
        m_doc_chunks.clear();
        m_dead = 0;
    }

    // Searches the index. Quoted parts of the query ("like this") are phrases:
    // a chunk must contain their words next to each other, in order. Query words
    // that do not exist in the index are matched to close spellings (fuzzy) at a
    // lower weight. opts can restrict results to some documents.
    std::vector<SearchResult> search(const std::string& query, int top_k,
                                     const SearchOptions& opts = SearchOptions()) const {
        std::lock_guard<std::mutex> lock(m_mu);
        std::vector<SearchResult> results;

        std::string rest;
        std::vector<std::vector<std::string>> phrases;
        splitQuery(query, rest, phrases);

        auto q_tokens = tokenize(rest);
        for (const auto& ph : phrases) q_tokens.insert(q_tokens.end(), ph.begin(), ph.end());
        if (q_tokens.empty()) {  // query was only stopwords
            q_tokens = tokenize(rest, false);
            for (const auto& ph : phrases) q_tokens.insert(q_tokens.end(), ph.begin(), ph.end());
        }
        if (q_tokens.empty()) return results;

        std::unordered_map<std::string, int> q_tf;
        for (auto& t : q_tokens) q_tf[t]++;

        int N = 0; double total_len = 0;
        for (auto& c : m_chunks) if (!c.deleted) { N++; total_len += c.length; }
        if (N == 0) return results;
        const double avgdl = total_len / N;

        // Terms to score: (term, weight). Unknown terms are replaced by close spellings.
        std::vector<std::pair<std::string, double>> terms;
        for (const auto& kv : q_tf) {
            if (liveDf(kv.first) > 0) { terms.push_back({kv.first, double(kv.second)}); continue; }
            if (!opts.fuzzy) continue;
            for (const auto& near : fuzzyMatches(kv.first))
                terms.push_back({near.first, kv.second * near.second});
        }

        std::unordered_map<size_t, double> scores;
        for (const auto& tw : terms) {
            const std::string& t = tw.first;
            auto it = m_postings.find(t);
            if (it == m_postings.end()) continue;
            int df = 0;
            for (size_t idx : it->second) if (!m_chunks[idx].deleted) df++;
            if (df == 0) continue;
            const double idf = std::log((N - df + 0.5) / (df + 0.5) + 1.0);
            for (size_t idx : it->second) {
                const auto& c = m_chunks[idx];
                if (c.deleted) continue;
                if (!matchesFilter(c, opts)) continue;
                auto tf_it = c.term_freq.find(t);
                if (tf_it == c.term_freq.end()) continue;
                const double tf   = tf_it->second;
                const double norm = 1.0 - m_b + m_b * c.length / avgdl;
                const double score = idf * (tf * (m_k1 + 1.0)) / (tf + m_k1 * norm);
                scores[idx] += score * tw.second;
            }
        }

        // Phrases are hard requirements; chunks that contain all of them get a bonus.
        if (!phrases.empty()) {
            for (auto it = scores.begin(); it != scores.end();) {
                const auto chunk_tokens = tokenize(m_chunks[it->first].text);
                bool all = true;
                for (const auto& ph : phrases) {
                    if (!containsSequence(chunk_tokens, ph)) { all = false; break; }
                }
                if (all) { it->second *= 1.5; ++it; }
                else it = scores.erase(it);
            }
        }

        std::vector<std::pair<size_t, double>> sorted(scores.begin(), scores.end());
        std::sort(sorted.begin(), sorted.end(),
                  [](const auto& a, const auto& b) { return a.second > b.second; });
        const int k = std::min<int>(top_k, static_cast<int>(sorted.size()));
        for (int i = 0; i < k; ++i) {
            const auto& c = m_chunks[sorted[i].first];
            results.push_back({c.doc_id, c.chunk_id, c.text, sorted[i].second});
        }
        return results;
    }

    size_t docCount() const {
        std::lock_guard<std::mutex> lock(m_mu);
        return m_doc_chunks.size();
    }
    size_t chunkCount() const {
        std::lock_guard<std::mutex> lock(m_mu);
        size_t n = 0; for (auto& c : m_chunks) if (!c.deleted) n++;
        return n;
    }
    size_t vocabSize() const {
        std::lock_guard<std::mutex> lock(m_mu);
        return m_postings.size();
    }
    // Document ids, optionally only those of one collection.
    std::vector<std::string> listDocs(const std::string& collection = std::string()) const {
        std::lock_guard<std::mutex> lock(m_mu);
        std::vector<std::string> out;
        out.reserve(m_doc_chunks.size());
        for (const auto& kv : m_doc_chunks) {
            if (!collection.empty() && m_chunks[kv.second.front()].collection != collection) continue;
            out.push_back(kv.first);
        }
        std::sort(out.begin(), out.end());
        return out;
    }
    // Number of documents per collection ("" is the default collection).
    std::map<std::string, size_t> collectionCounts() const {
        std::lock_guard<std::mutex> lock(m_mu);
        std::map<std::string, size_t> out;
        for (const auto& kv : m_doc_chunks) out[m_chunks[kv.second.front()].collection]++;
        return out;
    }
    // The chunk n of a document plus `before` chunks ahead of it and `after` behind it.
    std::vector<SearchResult> chunkWindow(const std::string& doc_id, size_t n, size_t before, size_t after) const {
        std::lock_guard<std::mutex> lock(m_mu);
        std::vector<SearchResult> out;
        auto it = m_doc_chunks.find(doc_id);
        if (it == m_doc_chunks.end() || n >= it->second.size()) return out;
        const size_t lo = n > before ? n - before : 0;
        const size_t hi = std::min(it->second.size() - 1, n + after);
        for (size_t i = lo; i <= hi; ++i) {
            const Chunk& c = m_chunks[it->second[i]];
            out.push_back({c.doc_id, c.chunk_id, c.text, 0.0});
        }
        return out;
    }

private:
    // Separates "quoted phrases" from the rest of the query. Phrases are returned
    // as token lists (same normalization as the index). An unclosed quote is
    // treated as an ordinary word list.
    static void splitQuery(const std::string& q, std::string& rest,
                           std::vector<std::vector<std::string>>& phrases) {
        size_t i = 0;
        while (i < q.size()) {
            if (q[i] == '"') {
                const size_t close = q.find('"', i + 1);
                if (close == std::string::npos) { rest += q.substr(i + 1); break; }
                const auto toks = tokenize(q.substr(i + 1, close - i - 1));
                if (toks.size() >= 2) phrases.push_back(toks);
                else if (toks.size() == 1) rest += " " + q.substr(i + 1, close - i - 1);
                rest += ' ';
                i = close + 1;
            } else {
                rest += q[i++];
            }
        }
    }

    static bool containsSequence(const std::vector<std::string>& hay,
                                 const std::vector<std::string>& needle) {
        if (needle.empty() || hay.size() < needle.size()) return false;
        for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
            size_t j = 0;
            while (j < needle.size() && hay[i + j] == needle[j]) ++j;
            if (j == needle.size()) return true;
        }
        return false;
    }

    static bool matchesFilter(const Chunk& c, const SearchOptions& o) {
        if (!o.collection.empty() && c.collection != o.collection) return false;
        if (!o.id_contains.empty() &&
            to_lower(c.doc_id).find(to_lower(o.id_contains)) == std::string::npos) return false;
        if (!o.ext.empty()) {
            std::string e = to_lower(o.ext);
            if (e[0] != '.') e = "." + e;
            const std::string id = to_lower(c.doc_id);
            if (id.size() < e.size() || id.compare(id.size() - e.size(), e.size(), e) != 0) return false;
        }
        return true;
    }

    int liveDf(const std::string& term) const {
        auto it = m_postings.find(term);
        if (it == m_postings.end()) return 0;
        int df = 0;
        for (size_t idx : it->second) if (!m_chunks[idx].deleted) df++;
        return df;
    }

    // Levenshtein distance on code points, giving up above max_d.
    static int editDistance(const std::u32string& a, const std::u32string& b, int max_d) {
        const int n = static_cast<int>(a.size()), m = static_cast<int>(b.size());
        if (std::abs(n - m) > max_d) return max_d + 1;
        std::vector<int> prev(m + 1), cur(m + 1);
        for (int j = 0; j <= m; ++j) prev[j] = j;
        for (int i = 1; i <= n; ++i) {
            cur[0] = i;
            int row_min = cur[0];
            for (int j = 1; j <= m; ++j) {
                const int cost = a[i - 1] == b[j - 1] ? 0 : 1;
                cur[j] = std::min({prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + cost});
                row_min = std::min(row_min, cur[j]);
            }
            if (row_min > max_d) return max_d + 1;
            std::swap(prev, cur);
        }
        return prev[m];
    }

    // Close spellings of a term that is not in the index. Short words (< 4 letters)
    // are never fuzzed; 4-8 letters allow one edit, longer words two. Returns at
    // most 5 (term, weight) pairs, weight 0.6 for one edit and 0.35 for two,
    // preferring terms that appear in more chunks.
    std::vector<std::pair<std::string, double>> fuzzyMatches(const std::string& term) const {
        const std::u32string t = utf8_decode(term);
        if (t.size() < 4) return {};
        const int max_d = t.size() >= 9 ? 2 : 1;
        struct Cand { std::string term; int dist; size_t df; };
        std::vector<Cand> cands;
        for (const auto& kv : m_postings) {
            const std::string& v = kv.first;
            if (v.size() > term.size() + 2 * max_d || term.size() > v.size() + 2 * max_d) continue;
            const int d = editDistance(t, utf8_decode(v), max_d);
            if (d >= 1 && d <= max_d) cands.push_back({v, d, kv.second.size()});
        }
        std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) {
            return a.dist != b.dist ? a.dist < b.dist : a.df > b.df;
        });
        std::vector<std::pair<std::string, double>> out;
        for (size_t i = 0; i < cands.size() && i < 5; ++i)
            out.push_back({cands[i].term, cands[i].dist == 1 ? 0.6 : 0.35});
        return out;
    }

    // Splits text into lowercase, Arabic-normalized, lightly stemmed terms.
    // Works on code points, so Arabic punctuation (، ؛ ؟) separates words instead
    // of sticking to them. Arabic stopwords are dropped unless drop_stopwords is false.
    static std::vector<std::string> tokenize(const std::string& text, bool drop_stopwords = true) {
        std::vector<std::string> tokens;
        std::string cur;
        for (char32_t c : utf8_decode(text)) {
            if (c < 0x80) {
                const bool is_tok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                                    (c >= 'A' && c <= 'Z') || c == '_';
                if (is_tok) {
                    if (c >= 'A' && c <= 'Z') c = c - 'A' + 'a';
                    cur.push_back(static_cast<char>(c));
                } else flushToken(tokens, cur, drop_stopwords);
                continue;
            }
            if (is_non_ascii_separator(c)) { flushToken(tokens, cur, drop_stopwords); continue; }
            const char32_t n = normalize_char(c);
            if (n == 0) continue;  // diacritic or tatweel: dropped, word continues
            utf8_append(cur, n);
        }
        flushToken(tokens, cur, drop_stopwords);
        return tokens;
    }

    // Finishes one word: Arabic-only words are checked against the stopword list
    // and stemmed; everything else (Latin, digits, mixed) is kept as is.
    static void flushToken(std::vector<std::string>& tokens, std::string& cur, bool drop_stopwords) {
        if (cur.empty()) return;
        const std::u32string cps = utf8_decode(cur);
        const bool arabic = std::all_of(cps.begin(), cps.end(), is_arabic_cp);
        if (arabic) {
            if (drop_stopwords && ARABIC_STOPWORDS && arabic_stopwords().count(cur)) {
                cur.clear();
                return;
            }
            if (ARABIC_STEMMING) { tokens.push_back(stem_arabic(cps)); cur.clear(); return; }
        }
        tokens.push_back(std::move(cur));
        cur.clear();
    }

    // True when a chunk may be cut right after byte i (ASCII separator, or the
    // last byte of an Arabic comma / semicolon / question mark).
    static bool break_after(const std::string& t, size_t i) {
        const unsigned char c = static_cast<unsigned char>(t[i]);
        if (c == ' ' || c == '\n' || c == '\t' || c == '.' || c == ',' || c == ';' ||
            c == ':' || c == '!' || c == '?') return true;
        if (i > 0 && static_cast<unsigned char>(t[i - 1]) == 0xD8 &&
            (c == 0x8C || c == 0x9B || c == 0x9F)) return true;  // ، ؛ ؟
        return false;
    }

    static std::vector<std::string> chunkText(const std::string& text,
                                              size_t maxLen, size_t overlap) {
        std::vector<std::string> out;
        const size_t n = text.size();
        if (n == 0) return out;
        size_t start = 0;
        while (start < n) {
            size_t end = std::min(start + maxLen, n);
            if (end < n) {
                // Look backwards for a natural break in the second half of the chunk.
                for (size_t i = end; i > start + maxLen / 2; --i) {
                    if (break_after(text, i - 1)) { end = i; break; }
                }
            }
            while (end < n && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) ++end;
            out.push_back(text.substr(start, end - start));
            if (end >= n) break;
            start = end > overlap ? end - overlap : end;
            while (start < n && (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80) ++start;
        }
        return out;
    }

    // Deleted chunks stay in m_chunks / m_postings until enough pile up; then
    // everything is rebuilt from the live chunks so memory and search time stay flat.
    void compactIfNeeded() {
        if (m_dead < 32 || m_dead * 2 < m_chunks.size()) return;
        std::vector<Chunk> live;
        live.reserve(m_chunks.size() - m_dead);
        for (auto& c : m_chunks) if (!c.deleted) live.push_back(std::move(c));
        m_chunks = std::move(live);
        m_postings.clear();
        m_doc_chunks.clear();
        for (size_t idx = 0; idx < m_chunks.size(); ++idx) {
            m_doc_chunks[m_chunks[idx].doc_id].push_back(idx);
            for (const auto& kv : m_chunks[idx].term_freq) m_postings[kv.first].push_back(idx);
        }
        m_dead = 0;
    }

    double m_k1, m_b;
    size_t m_dead = 0;
    mutable std::mutex m_mu;
    std::vector<Chunk> m_chunks;
    std::unordered_map<std::string, std::vector<size_t>> m_postings;
    std::unordered_map<std::string, std::vector<size_t>> m_doc_chunks;
};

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

static fs::path index_path() { return sweeks_home() / "docs.jsonl"; }
static fs::path legacy_index_path() { return sweeks_home() / "index.json"; }

class DocStore {
public:
    ~DocStore() { if (m_fd >= 0) ::close(m_fd); }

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

    bool sync() {
        std::lock_guard<std::mutex> lock(m_mu);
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
        if (m_fd >= 0) { ::close(m_fd); m_fd = -1; }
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
        return m_fd >= 0;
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
        if (sync) ::fsync(m_fd);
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
        if (m_fd >= 0) { ::close(m_fd); m_fd = -1; }
        if (::rename(tmp.c_str(), p.c_str()) != 0) { ::unlink(tmp.c_str()); return false; }
        m_loc = std::move(new_loc);
        m_size = pos;
        m_dead = 0;
        return true;
    }

    mutable std::mutex m_mu;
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
    const size_t n = g_store.load([&index](const std::string& id, std::string text, std::string coll) {
        index.addDocument(id, text, coll);
    });
    if (n) std::cerr << "[Sweeks] Loaded " << n << " document(s) from " << index_path().string() << "\n";
}

// ============================================================================
// ============================================================================
// MCP request handling
// ============================================================================

static json tool_definition(const std::string& name, const std::string& description, json schema) {
    return {{"name", name}, {"description", description}, {"inputSchema", std::move(schema)}};
}

static bool is_write_tool(const std::string& name) {
    return name == "sweeks_index" || name == "sweeks_index_batch" || name == "sweeks_delete" || name == "sweeks_clear";
}

static json tools_list(bool can_write = true) {
    json tools = json::array();

    tools.push_back(tool_definition("sweeks_index",
        "Index a document. The text is split into ~800-byte chunks with 100-byte overlap and stored in BM25. "
        "Pass either 'path' (server reads the file) or 'id' + 'text'. Re-indexing the same id replaces the old chunks.",
        {{"type","object"},{"properties", {
            {"id",   {{"type","string"},{"description","Unique document id (required unless 'path' is given)"}}},
            {"text", {{"type","string"},{"description","Document text (required unless 'path' is given)"}}},
            {"path", {{"type","string"},{"description","Server-side file path to read (overrides text). .pdf, .docx and .html are converted to text."}}},
            {"collection", {{"type","string"},{"description","Optional collection (namespace) to file the document under, e.g. a project name"}}}
        }}}));

    tools.push_back(tool_definition("sweeks_index_batch",
        "Index many documents in one call (max 500). Each entry needs 'path', or 'id' + 'text'; an entry can set its own 'collection'.",
        {{"type","object"},{"properties", {
            {"documents", {{"type","array"},{"items", {{"type","object"},{"properties", {
                {"id",         {{"type","string"}}},
                {"text",       {{"type","string"}}},
                {"path",       {{"type","string"}}},
                {"collection", {{"type","string"}}}
            }}}}}},
            {"collection", {{"type","string"},{"description","Default collection for entries that do not set one"}}}
        }},{"required", json::array({"documents"})}}));

    tools.push_back(tool_definition("sweeks_search",
        "Search indexed chunks with BM25 (Arabic-aware, typo-tolerant, supports \"exact phrases\" and filters). Returns top-K chunks with scores and a 'context' string ready for RAG.",
        {{"type","object"},{"properties", {
            {"query",   {{"type","string"},{"description","Words to search for. Put \"quoted words\" to require an exact phrase."}}},
            {"top_k",   {{"type","integer"},{"default",5}}},
            {"path_contains", {{"type","string"},{"description","Only search documents whose id/path contains this text"}}},
            {"ext",     {{"type","string"},{"description","Only search documents with this extension, e.g. md or .cpp"}}},
            {"fuzzy",   {{"type","boolean"},{"default",true},{"description","Match close spellings of words that are not in the index"}}},
            {"collection", {{"type","string"},{"description","Only search this collection"}}}
        }},{"required", json::array({"query"})}}));

    tools.push_back(tool_definition("sweeks_get",
        "Read an indexed document, or one chunk with its neighbours. "
        "Give 'id' for a whole document (paged with offset/limit, in bytes), or 'chunk_id' (as returned by "
        "sweeks_search, like 'notes.md#3') to get that chunk plus 'before'/'after' surrounding chunks (default 1 each).",
        {{"type","object"},{"properties", {
            {"id",       {{"type","string"}}},
            {"chunk_id", {{"type","string"}}},
            {"before",   {{"type","integer"},{"default",1},{"description","Chunks before chunk_id (0-10)"}}},
            {"after",    {{"type","integer"},{"default",1},{"description","Chunks after chunk_id (0-10)"}}},
            {"offset",   {{"type","integer"},{"default",0},{"description","Byte offset into the document"}}},
            {"limit",    {{"type","integer"},{"default",20000},{"description","Max bytes to return (1-200000)"}}}
        }}}));

    tools.push_back(tool_definition("sweeks_delete",
        "Delete a document (all its chunks).",
        {{"type","object"},{"properties", {{"id", {{"type","string"}}}}},
         {"required", json::array({"id"})}}));

    tools.push_back(tool_definition("sweeks_stats",
        "Index statistics: documents, chunks, vocabulary size, and documents per collection.",
        {{"type","object"},{"properties", json::object()}}));

    tools.push_back(tool_definition("sweeks_list",
        "List indexed document ids, optionally only one collection.",
        {{"type","object"},{"properties", {
            {"collection", {{"type","string"}}}
        }}}));

    tools.push_back(tool_definition("sweeks_clear",
        "Remove all documents from the index (persisted), or only one collection when 'collection' is given.",
        {{"type","object"},{"properties", {
            {"collection", {{"type","string"},{"description","Only remove this collection"}}}
        }}}));

    if (!can_write) {
        json readable = json::array();
        for (const auto& t : tools) if (!is_write_tool(t["name"].get<std::string>())) readable.push_back(t);
        return readable;
    }
    return tools;
}

static std::string jstr(const json& j, const char* key, const std::string& def = std::string()) {
    return j.is_object() && j.contains(key) && j[key].is_string() ? j[key].get<std::string>() : def;
}

static std::string uri_encode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~' || c == '/') out += static_cast<char>(c);
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
    }
    return out;
}

static std::string uri_decode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() + 0 && std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            out += static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else out += s[i];
    }
    return out;
}

static const size_t RESOURCES_PAGE = 100;

static json process_mcp_request(const json& req, Bm25Index& index, bool can_write = true) {
    if (!req.is_object() || !req.contains("method") || !req["method"].is_string()) {
        return {{"jsonrpc","2.0"},{"id",req.value("id", json(nullptr))},
                {"error",{{"code",-32600},{"message","Invalid Request"}}}};
    }
    const bool has_id = req.contains("id");
    const json id = has_id ? req["id"] : json(nullptr);
    const std::string method = req["method"].get<std::string>();
    if (!has_id) return json();  // notification

    json response = {{"jsonrpc","2.0"},{"id",id}};

    if (method == "initialize") {
        static const char* const supported[] = {"2025-06-18","2025-03-26","2024-11-05"};
        std::string version = supported[0];
        if (req.contains("params") && req["params"].is_object() &&
            req["params"].contains("protocolVersion") && req["params"]["protocolVersion"].is_string()) {
            const std::string wanted = req["params"]["protocolVersion"].get<std::string>();
            for (const char* v : supported) if (wanted == v) { version = wanted; break; }
        }
        response["result"] = {
            {"protocolVersion", version},
            {"capabilities", {{"tools", json::object()}, {"resources", json::object()}, {"prompts", json::object()}}},
            {"serverInfo", {{"name","sweeks"},{"version",SWEEKS_VERSION}}}
        };
        return response;
    }
    if (method == "ping") { response["result"] = json::object(); return response; }
    if (method == "tools/list") { response["result"] = {{"tools", tools_list(can_write)}}; return response; }

    if (method == "resources/list") {
        size_t start = 0;
        if (req.contains("params") && req["params"].is_object()) {
            try { start = std::stoul(jstr(req["params"], "cursor", "0")); } catch (...) { start = 0; }
        }
        const auto docs = index.listDocs();
        json arr = json::array();
        const size_t end = std::min(docs.size(), start + RESOURCES_PAGE);
        for (size_t i = std::min(start, docs.size()); i < end; ++i)
            arr.push_back({{"uri", "sweeks://doc/" + uri_encode(docs[i])}, {"name", docs[i]}, {"mimeType", "text/plain"}});
        response["result"] = {{"resources", arr}};
        if (end < docs.size()) response["result"]["nextCursor"] = std::to_string(end);
        return response;
    }
    if (method == "resources/templates/list") {
        json t = {{"uriTemplate", "sweeks://doc/{id}"}, {"name", "Indexed document"},
                  {"description", "Full text of an indexed document, by its id"}, {"mimeType", "text/plain"}};
        response["result"] = {{"resourceTemplates", json::array({t})}};
        return response;
    }
    if (method == "resources/read") {
        const std::string uri = req.contains("params") ? jstr(req["params"], "uri") : std::string();
        static const std::string prefix = "sweeks://doc/";
        std::string text;
        if (uri.compare(0, prefix.size(), prefix) != 0 || !g_store.get(uri_decode(uri.substr(prefix.size())), text))
            return {{"jsonrpc","2.0"},{"id",id},{"error",{{"code",-32002},{"message","Resource not found"},{"data",{{"uri",uri}}}}}};
        json c = {{"uri", uri}, {"mimeType", "text/plain"}, {"text", utf8_clean(text)}};
        response["result"] = {{"contents", json::array({c})}};
        return response;
    }
    if (method == "prompts/list") {
        json args = json::array({
            {{"name","question"},{"description","What to find out"},{"required",true}},
            {{"name","collection"},{"description","Only look in this collection"},{"required",false}}});
        json pr = {{"name","answer_from_index"},
                   {"description","Answer a question using only the documents indexed in Sweeks, with citations"},
                   {"arguments", args}};
        response["result"] = {{"prompts", json::array({pr})}};
        return response;
    }
    if (method == "prompts/get") {
        const json params = req.contains("params") ? req["params"] : json::object();
        if (jstr(params, "name") != "answer_from_index")
            return {{"jsonrpc","2.0"},{"id",id},{"error",{{"code",-32602},{"message","Unknown prompt"}}}};
        const json a = params.contains("arguments") ? params["arguments"] : json::object();
        const std::string question = jstr(a, "question");
        const std::string coll = jstr(a, "collection");
        if (question.empty())
            return {{"jsonrpc","2.0"},{"id",id},{"error",{{"code",-32602},{"message","Missing argument: question"}}}};
        std::string t = "Answer the question using only what is indexed in Sweeks.\n"
                        "1. Call sweeks_search" + (coll.empty() ? std::string() : " with collection \"" + coll + "\"") +
                        " (put exact wording in double quotes to require it as a phrase).\n"
                        "2. Use sweeks_get with a chunk_id to read the context around promising results.\n"
                        "3. Answer, and cite the chunk ids you used. If the index has nothing relevant, say so.\n\n"
                        "Question: " + question;
        json msg = {{"role","user"},{"content",{{"type","text"},{"text",t}}}};
        response["result"] = {{"description","Answer from the Sweeks index"}, {"messages", json::array({msg})}};
        return response;
    }

    if (method == "tools/call") {
        try {
            if (!req.contains("params") || !req["params"].is_object() || !req["params"].contains("name"))
                return {{"jsonrpc","2.0"},{"id",id},{"error",{{"code",-32602},{"message","Invalid params"}}}};
            const auto& params = req["params"];
            const std::string tool_name = params["name"].get<std::string>();
            const json args = params.value("arguments", json::object());
            if (!can_write && is_write_tool(tool_name)) {
                return {{"jsonrpc","2.0"},{"id",id},
                        {"result", {{"content", text_content("Error: this connection uses the read-only token, so '" + tool_name + "' is not allowed.")},
                                    {"isError", true}}}};
            }

            std::string result_text; bool is_error = false;

            if (tool_name == "sweeks_index") {
                std::string id, text;
                if (args.contains("path") && args["path"].is_string()) {
                    const std::string p = args["path"].get<std::string>();
                    std::string why;
                    if (!tool_path_allowed(p, why) || !read_indexable(p, text, why)) {
                        is_error = true;
                        result_text = "Error: could not read any text from '" + p + "'" +
                                      (why.empty() ? "." : " (" + why + ").");
                    } else id = args.value("id", p);
                } else {
                    id   = args.value("id",   std::string());
                    text = args.value("text", std::string());
                }
                if (!is_error) {
                    if (id.empty() || text.empty()) {
                        is_error = true;
                        result_text = "Error: provide 'path', or both 'id' and 'text'.";
                    } else {
                        const std::string coll = jstr(args, "collection").substr(0, 100);
                        const bool saved = commit_doc(index, id, text, nullptr, true, coll);
                        result_text = "Indexed '" + id + "' (" + std::to_string(text.size()) + " bytes)" +
                                      (coll.empty() ? std::string() : " in collection '" + coll + "'") + ".";
                        if (!saved) result_text += " Warning: could not write to the index log, so this document will be lost on restart.";
                    }
                }
            }
            else if (tool_name == "sweeks_index_batch") {
                if (!args.contains("documents") || !args["documents"].is_array() || args["documents"].empty()) {
                    is_error = true; result_text = "Error: 'documents' must be a non-empty array.";
                } else if (args["documents"].size() > 500) {
                    is_error = true; result_text = "Error: at most 500 documents per call.";
                } else {
                    const std::string default_coll = jstr(args, "collection").substr(0, 100);
                    size_t ok = 0;
                    json errors = json::array();
                    const auto& docs = args["documents"];
                    for (size_t i = 0; i < docs.size(); ++i) {
                        const json& d = docs[i];
                        std::string did = jstr(d, "id"), dtext = jstr(d, "text");
                        const std::string dpath = jstr(d, "path");
                        const std::string coll = jstr(d, "collection", default_coll).substr(0, 100);
                        if (!dpath.empty()) {
                            std::string why;
                            if (!tool_path_allowed(dpath, why) || !read_indexable(dpath, dtext, why)) {
                                errors.push_back({{"index", i}, {"error", "could not read text from '" + dpath + "'" + (why.empty() ? "" : " (" + why + ")")}});
                                continue;
                            }
                            if (did.empty()) did = dpath;
                        }
                        if (did.empty() || dtext.empty()) {
                            errors.push_back({{"index", i}, {"error", "needs 'path', or both 'id' and 'text'"}});
                            continue;
                        }
                        auto prepared = Bm25Index::prepare(did, dtext, coll);
                        commit_doc(index, did, dtext, &prepared, /*sync=*/false, coll);
                        ++ok;
                    }
                    g_store.sync();
                    json out = {{"indexed", ok}, {"failed", errors.size()}};
                    if (!errors.empty()) out["errors"] = errors;
                    result_text = out.dump(2);
                    if (ok == 0) is_error = true;
                }
            }
            else if (tool_name == "sweeks_get") {
                const std::string cid = jstr(args, "chunk_id"), did = jstr(args, "id");
                if (!cid.empty()) {
                    const size_t hash = cid.rfind('#');
                    size_t n = 0;
                    bool ok = hash != std::string::npos && hash + 1 < cid.size();
                    if (ok) { try { n = std::stoul(cid.substr(hash + 1)); } catch (...) { ok = false; } }
                    if (!ok) { is_error = true; result_text = "Error: chunk_id must look like '<doc id>#<number>'."; }
                    else {
                        const size_t before = static_cast<size_t>(std::max(0, std::min(10, args.value("before", 1))));
                        const size_t after  = static_cast<size_t>(std::max(0, std::min(10, args.value("after", 1))));
                        const auto win = index.chunkWindow(cid.substr(0, hash), n, before, after);
                        if (win.empty()) { is_error = true; result_text = "Not found: " + cid; }
                        else {
                            json chunks = json::array();
                            std::string context;
                            for (const auto& w : win) {
                                chunks.push_back({{"chunk_id", w.chunk_id}, {"match", w.chunk_id == cid}, {"text", w.text}});
                                if (!context.empty()) context += "\n\n";
                                context += "(" + w.chunk_id + ")\n" + w.text;
                            }
                            result_text = json{{"doc_id", cid.substr(0, hash)}, {"chunk_id", cid},
                                               {"chunks", chunks}, {"context", context}}.dump(2);
                        }
                    }
                } else if (!did.empty()) {
                    std::string text, coll;
                    if (!g_store.get(did, text, &coll)) { is_error = true; result_text = "Not found: " + did; }
                    else {
                        size_t start = static_cast<size_t>(std::max(0, args.value("offset", 0)));
                        const size_t limit = static_cast<size_t>(std::max(1, std::min(200000, args.value("limit", 20000))));
                        start = std::min(start, text.size());
                        while (start < text.size() && (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80) ++start;
                        size_t end = std::min(text.size(), start + limit);
                        while (end < text.size() && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) ++end;
                        json out = {{"id", did}, {"collection", coll}, {"total_bytes", text.size()},
                                    {"offset", start}, {"returned_bytes", end - start},
                                    {"truncated", end < text.size()}, {"text", utf8_clean(text.substr(start, end - start))}};
                        if (end < text.size()) out["next_offset"] = end;
                        result_text = out.dump(2);
                    }
                } else { is_error = true; result_text = "Error: provide 'id' or 'chunk_id'."; }
            }
            else if (tool_name == "sweeks_search") {
                const std::string q = args.value("query", std::string());
                const int k = std::max(1, std::min<int>(args.value("top_k", 5), 100));
                if (q.empty()) { is_error = true; result_text = "Error: 'query' is required."; }
                else {
                    SearchOptions opts;
                    opts.id_contains = args.value("path_contains", std::string());
                    opts.ext         = args.value("ext", std::string());
                    opts.fuzzy       = args.value("fuzzy", true);
                    opts.collection  = jstr(args, "collection");
                    const auto results = index.search(q, k, opts);
                    std::string context;
                    json arr = json::array();
                    for (size_t i = 0; i < results.size(); ++i) {
                        const auto& r = results[i];
                        arr.push_back({{"doc_id",r.doc_id},{"chunk_id",r.chunk_id},
                                       {"score",r.score},{"text",r.text}});
                        if (!context.empty()) context += "\n\n";
                        context += "[" + std::to_string(i + 1) + "] (" + r.chunk_id + ")\n" + r.text;
                    }
                    json out = {{"query", q}, {"count", arr.size()},
                                {"context", context}, {"results", arr}};
                    result_text = out.dump(2);
                }
            }
            else if (tool_name == "sweeks_delete") {
                const std::string id = args.value("id", std::string());
                if (id.empty()) { is_error = true; result_text = "Error: 'id' is required."; }
                else if (commit_delete(index, id)) { result_text = "Deleted '" + id + "'."; }
                else { is_error = true; result_text = "Not found: " + id; }
            }
            else if (tool_name == "sweeks_stats") {
                json s = {{"documents", index.docCount()},
                          {"chunks",    index.chunkCount()},
                          {"vocab_size",index.vocabSize()},
                          {"index_file", index_path().string()},
                          {"index_file_bytes", g_store.fileSize()},
                          {"index_file_dead_bytes", g_store.deadBytes()}};
                json cols = json::object();
                for (const auto& kv : index.collectionCounts()) cols[kv.first.empty() ? "(default)" : kv.first] = kv.second;
                s["collections"] = cols;
                result_text = s.dump(2);
            }
            else if (tool_name == "sweeks_list") {
                json arr = json::array();
                for (const auto& d : index.listDocs(jstr(args, "collection"))) arr.push_back(d);
                result_text = arr.dump(2);
            }
            else if (tool_name == "sweeks_clear") {
                const std::string coll = jstr(args, "collection");
                if (coll.empty()) {
                    commit_clear(index);
                    result_text = "Index cleared.";
                } else {
                    size_t n = 0;
                    for (const auto& d : index.listDocs(coll)) if (commit_delete(index, d)) ++n;
                    result_text = "Removed " + std::to_string(n) + " document(s) from collection '" + coll + "'.";
                }
            }
            else {
                return {{"jsonrpc","2.0"},{"id",id},
                        {"error",{{"code",-32601},{"message","Tool not found: " + tool_name}}}};
            }

            response["result"] = {{"content", text_content(result_text)}};
            if (is_error) response["result"]["isError"] = true;
            return response;
        } catch (const std::exception& e) {
            return {{"jsonrpc","2.0"},{"id",id},
                    {"result", {{"content", text_content(std::string("Error: ") + e.what())},
                                {"isError", true}}}};
        }
    }
    return {{"jsonrpc","2.0"},{"id",id},
            {"error",{{"code",-32601},{"message","Method not found"}}}};
}

// ============================================================================
// Auth + client tracking
// ============================================================================

struct Settings {
    std::string token;
    std::string read_token;     // optional second token that can only search and read
    std::string tunnel_token;   // Cloudflare named-tunnel token
    std::string public_host;    // hostname of that named tunnel
    std::string ngrok_domain;   // ngrok static domain
};
struct ClientInfo { std::string name, ip, agent; long long first = 0, last = 0, calls = 0; };

static std::mutex clients_mutex;
static std::map<std::string, ClientInfo> clients;

static void note_client(const httplib::Request& req, const json& request) {
    try {
        std::string ip = req.get_header_value("X-Forwarded-For");
        if (ip.empty()) ip = req.remote_addr;
        const std::string agent = truncate_utf8(req.get_header_value("User-Agent"), 60);
        const std::string key = ip + "|" + agent;
        const long long now = unix_now();
        std::lock_guard<std::mutex> lock(clients_mutex);
        for (auto it = clients.begin(); it != clients.end();) {
            if (now - it->second.last > 3600) it = clients.erase(it); else ++it;
        }
        if (clients.size() >= 64 && !clients.count(key)) return;
        ClientInfo& c = clients[key];
        if (c.first == 0) { c.first = now; c.ip = ip; c.agent = agent; }
        c.last = now;
        if (!request.is_object() || !request.contains("method") || !request["method"].is_string()) return;
        const std::string method = request["method"].get<std::string>();
        if (method == "tools/call") ++c.calls;
        if (method == "initialize" && request.contains("params") && request["params"].is_object()) {
            const json& ci = request["params"].contains("clientInfo") ? request["params"]["clientInfo"] : json();
            if (ci.is_object() && ci.contains("name") && ci["name"].is_string())
                c.name = truncate_utf8(ci["name"].get<std::string>(), 40);
        }
    } catch (...) {}
}

enum class Role { None, Read, Write };

// Write token -> everything; read token (if configured) -> search and read only.
static Role authorize_mcp(const httplib::Request& req, const Settings& st) {
    std::string given;
    const std::string auth = req.get_header_value("Authorization");
    static const std::string prefix = "/mcp/";
    if (auth.rfind("Bearer ", 0) == 0) given = auth.substr(7);
    else if (req.path.rfind(prefix, 0) == 0) given = req.path.substr(prefix.size());
    if (given.empty()) return Role::None;
    // Both comparisons always run, so timing does not say which token was close.
    const bool is_write = !st.token.empty() && safe_equals(given, st.token);
    const bool is_read  = !st.read_token.empty() && safe_equals(given, st.read_token);
    if (is_write) return Role::Write;
    if (is_read) return Role::Read;
    return Role::None;
}

// 10 failed logins in 60 s from one address block that address for the rest of the window.
// Behind a tunnel every request comes from 127.0.0.1, so the address the tunnel reports
// is used then (only when the request really arrives from this device).
static std::mutex g_fail_mu;
static std::map<std::string, std::deque<long long>> g_fail_log;
static const size_t MAX_FAILURES = 10;
static const long long FAIL_WINDOW = 60;

static std::string attempt_key(const httplib::Request& req) {
    const std::string remote = req.remote_addr;
    if (remote == "127.0.0.1" || remote == "::1") {
        std::string fwd = req.get_header_value("X-Forwarded-For");
        if (fwd.empty()) fwd = req.get_header_value("CF-Connecting-IP");
        const size_t comma = fwd.find(',');
        if (comma != std::string::npos) fwd = fwd.substr(0, comma);
        fwd = trim(fwd);
        if (!fwd.empty() && fwd.size() <= 64) return fwd;
    }
    return remote;
}

static bool too_many_failures(const std::string& key) {
    std::lock_guard<std::mutex> lock(g_fail_mu);
    auto it = g_fail_log.find(key);
    if (it == g_fail_log.end()) return false;
    const long long now = unix_now();
    while (!it->second.empty() && now - it->second.front() > FAIL_WINDOW) it->second.pop_front();
    if (it->second.empty()) { g_fail_log.erase(it); return false; }
    return it->second.size() >= MAX_FAILURES;
}

static void note_failure(const std::string& key) {
    std::lock_guard<std::mutex> lock(g_fail_mu);
    if (g_fail_log.size() > 2000) g_fail_log.clear();  // bounded memory under a flood
    auto& q = g_fail_log[key];
    q.push_back(unix_now());
    while (q.size() > MAX_FAILURES) q.pop_front();
}

static std::string host_without_port(std::string h) {
    h = trim(h);
    if (!h.empty() && h[0] == '[') {
        const size_t e = h.find(']');
        return to_lower(e == std::string::npos ? h : h.substr(1, e - 1));
    }
    const size_t c = h.rfind(':');
    if (c != std::string::npos && h.find(':') == c) h = h.substr(0, c);
    return to_lower(h);
}

static bool is_ip_literal(const std::string& h) {
    if (h.empty()) return false;
    if (h.find(':') != std::string::npos) return true;
    return std::all_of(h.begin(), h.end(),
                       [](unsigned char c) { return std::isdigit(c) || c == '.'; });
}

static bool is_loopback(const std::string& host) {
    return host == "127.0.0.1" || host == "localhost" || host == "::1";
}

// ============================================================================
// Terminal panel
// ============================================================================

static std::mutex out_mutex;
static std::atomic<long long> started_at{0};

static void ui_row(const std::string& label, const std::string& value) {
    std::cout << "  " << std::left << std::setw(12) << label << value << "\n";
}

static const char* const UI_LINE = "──────────────────────────────────────────────────────";

static std::vector<std::string> split_words(const std::string& line) {
    std::vector<std::string> out; std::string cur;
    for (char ch : line) {
        if (std::isspace(static_cast<unsigned char>(ch))) { if (!cur.empty()) { out.push_back(cur); cur.clear(); } }
        else cur += ch;
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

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

static void panel_help() {
    std::cout <<
        "  status              summary\n"
        "  stats               index statistics\n"
        "  list                indexed document ids\n"
        "  search <query>      BM25 search\n"
        "  index <path> [--full]  index a file, or sync a folder (only changes; --full rereads all)\n"
        "  watch <folder> [collection]  keep a folder in sync (collection defaults to the folder name; also: unwatch, watching)\n"
        "  delete <id>         delete a document\n"
        "  clear               wipe the index\n"
        "  save                compact the index log (changes are already saved)\n"
        "  ai                  AIs that talked to us recently\n"
        "  link                MCP URL (and the public link when it is on)\n"
        "  token               show the access token\n"
        "  help                this text\n"
        "  quit                stop Sweeks\n";
}

static void panel_status(const Bm25Index& index, const std::string& host, int port) {
    size_t active_ai = 0;
    {
        std::lock_guard<std::mutex> lock(clients_mutex);
        const long long now = unix_now();
        for (const auto& kv : clients) if (now - kv.second.last < 300) ++active_ai;
    }
    ui_row("Version", SWEEKS_VERSION);
    ui_row("Uptime",  format_duration(unix_now() - started_at.load()));
    ui_row("Listen",  host + ":" + std::to_string(port));
    ui_row("AIs",     std::to_string(active_ai) + " active in last 5 min");
    ui_row("Docs",    std::to_string(index.docCount()));
    ui_row("Chunks",  std::to_string(index.chunkCount()));
    ui_row("Vocab",   std::to_string(index.vocabSize()));
    ui_row("Index",   index_path().string());
}

static void panel_ai() {
    std::lock_guard<std::mutex> lock(clients_mutex);
    if (clients.empty()) { std::cout << "  No AI has talked to Sweeks yet.\n"; return; }
    const long long now = unix_now();
    for (const auto& kv : clients) {
        const ClientInfo& c = kv.second;
        const bool active = now - c.last < 300;
        std::cout << "  " << (active ? "●" : "○") << " "
                  << (c.name.empty() ? "(unknown)" : c.name) << "  " << c.ip
                  << "  last " << format_duration(now - c.last)
                  << " ago  calls " << c.calls << "\n";
        if (!c.agent.empty()) std::cout << "      " << c.agent << "\n";
    }
    std::cout << "  ● = active in the last 5 minutes\n";
}

static void panel_search(const Bm25Index& index, const std::string& query) {
    const auto results = index.search(query, 5);
    if (results.empty()) { std::cout << "  no matches\n"; return; }
    for (size_t i = 0; i < results.size(); ++i) {
        const auto& r = results[i];
        std::cout << "  " << (i + 1) << ". [" << std::fixed << std::setprecision(2)
                  << r.score << "] " << r.chunk_id << "\n";
        std::string preview = r.text.substr(0, 200);
        std::replace(preview.begin(), preview.end(), '\n', ' ');
        std::cout << "     " << preview
                  << (r.text.size() > 200 ? "..." : "") << "\n";
    }
}

// ============================================================================
// Route setup + main
// ============================================================================

static void fix_terminal() {
    if (!isatty(STDIN_FILENO)) return;
    termios t{};
    if (tcgetattr(STDIN_FILENO, &t) != 0) return;
    t.c_iflag |= ICRNL;
    t.c_iflag &= ~(INLCR | IGNCR);
    t.c_oflag |= OPOST | ONLCR;
    t.c_lflag |= ICANON | ECHO | ISIG | IEXTEN;
    tcsetattr(STDIN_FILENO, TCSANOW, &t);
}

// ----------------------------------------------------------------------------
// Startup questions
// ----------------------------------------------------------------------------

static bool ask_yes_no(const std::string& question) {
    std::cout << question << " [y/N]: " << std::flush;
    std::string a;
    if (!std::getline(std::cin, a)) return false;
    a = to_lower(trim(a));
    return a == "y" || a == "yes" || a == "1" || a == "ا" || a == "اه" || a == "أه" || a == "آه" || a == "نعم";
}

static std::string env_string(const char* name) {
    const char* v = std::getenv(name);
    return (v && *v) ? std::string(v) : std::string();
}

static std::string normalize_host(std::string h) {
    h = trim(h);
    if (h.rfind("https://", 0) == 0) h = h.substr(8);
    else if (h.rfind("http://", 0) == 0) h = h.substr(7);
    const size_t slash = h.find('/');
    if (slash != std::string::npos) h = h.substr(0, slash);
    return to_lower(h);
}

static void load_settings_file(Settings& s) {
    const fs::path config_path = sweeks_home() / "config.json";
    struct stat config_st{};
    if (::lstat(config_path.c_str(), &config_st) != 0 || !S_ISREG(config_st.st_mode) ||
        config_st.st_uid != geteuid() || (config_st.st_mode & 0077) != 0) return;
    std::ifstream in(config_path);
    if (!in) return;
    try {
        const json j = json::parse(in);
        s.tunnel_token = j.value("tunnel_token", s.tunnel_token);
        s.public_host = j.value("public_host", s.public_host);
        s.ngrok_domain = j.value("ngrok_domain", s.ngrok_domain);
    } catch (...) {}
}

static void save_settings_file(const Settings& s) {
    const json j = {{"tunnel_token", s.tunnel_token}, {"public_host", s.public_host}, {"ngrok_domain", s.ngrok_domain}};
    if (!write_private_file(sweeks_home() / "config.json", j.dump(2) + "\n"))
        std::cerr << "[Sweeks] WARNING: could not save settings.\n";
}

// ----------------------------------------------------------------------------
// Public tunnel (same method as Dibs: cloudflared quick tunnel, or a named
// Cloudflare tunnel, or an ngrok static domain)
// ----------------------------------------------------------------------------

static std::mutex link_mutex;
static std::string public_link_value;  // last public link printed, for the panel's "link" command

static std::string current_public_link() {
    std::lock_guard<std::mutex> l(link_mutex);
    return public_link_value;
}

static void print_public_link(const std::string& url, bool fixed) {
    std::lock_guard<std::mutex> lock(out_mutex);
    { std::lock_guard<std::mutex> l(link_mutex); public_link_value = url; }
    std::cout << "\n  ● Public link " << (fixed ? "(fixed, never changes)" : "(changes every run)") << "\n"
              << "    " << url << "\n";
    if (!fixed) std::cout << "    Tip: for a fixed link use --ngrok-domain <domain> (see --help)\n";
    std::cout << "    Keep it private - anyone who has it can search your documents.\n\n" << std::flush;
}

static std::atomic<pid_t> tunnel_pid{-1};
static std::atomic<bool> tunnel_stopping{false};

static void stop_tunnel() {
    tunnel_stopping = true;
    const pid_t pid = tunnel_pid.load();
    if (pid > 0) {
        kill(-pid, SIGTERM);
        kill(pid, SIGTERM);
        waitpid(pid, nullptr, 0);
        tunnel_pid = -1;
    }
}

static void on_signal(int) {
    tunnel_stopping = true;
    const pid_t pid = tunnel_pid.load();
    if (pid > 0) { kill(-pid, SIGTERM); kill(pid, SIGTERM); }
    _exit(0);
}

struct TunnelSpec {
    std::vector<std::string> args;
    std::string env_token;  // exported as TUNNEL_TOKEN for the tunnel process only (named tunnel)
    bool quick = false;
    std::string mcp_token;
};

static pid_t spawn_tunnel(const TunnelSpec& spec, int& read_fd) {
    int fds[2];
    if (pipe(fds) != 0) return -1;
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    std::vector<char*> argv;
    for (const auto& a : spec.args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    const pid_t pid = fork();
    if (pid < 0) { close(fds[0]); close(fds[1]); return -1; }
    if (pid == 0) {
        setsid();
        const int null_fd = open("/dev/null", O_RDONLY);
        if (null_fd >= 0) { dup2(null_fd, STDIN_FILENO); if (null_fd != STDIN_FILENO) close(null_fd); }
        dup2(fds[1], STDOUT_FILENO);
        dup2(fds[1], STDERR_FILENO);
        close(fds[0]); close(fds[1]);
        if (!spec.env_token.empty()) setenv("TUNNEL_TOKEN", spec.env_token.c_str(), 1);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    close(fds[1]);
    read_fd = fds[0];
    return pid;
}

// Reads the tunnel's output; if the tunnel process dies, starts it again (waiting 3s, then longer, up to 60s).
static void tunnel_supervisor(TunnelSpec spec, pid_t pid, int fd) {
    int delay = 3;
    for (;;) {
        const auto began = std::chrono::steady_clock::now();
        if (pid > 0) {
            if (FILE* f = fdopen(fd, "r")) {
                const std::regex re(R"(https://[a-z0-9-]+\.trycloudflare\.com)");
                char line[1024];
                bool printed = false;
                while (fgets(line, sizeof(line), f)) {
                    std::cmatch m;
                    if (spec.quick && !printed && std::regex_search(line, m, re)) {
                        print_public_link(m.str() + "/mcp/" + spec.mcp_token, false);
                        printed = true;
                    }
                    if (!spec.quick) {
                        const std::string l(line);
                        if (l.find("ERR_NGROK") != std::string::npos || l.find("lvl=eror") != std::string::npos || l.find(" ERR ") != std::string::npos) {
                            std::lock_guard<std::mutex> lock(out_mutex);
                            std::cout << "  ! tunnel: " << trim(l.substr(0, 300)) << std::endl;
                        }
                    }
                }
                fclose(f);
            } else {
                close(fd);
            }
            int status = 0; pid_t r;
            do { r = waitpid(pid, &status, 0); } while (r < 0 && errno == EINTR);
        }
        if (tunnel_stopping) return;

        const long long ran = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - began).count();
        delay = (ran > 60) ? 3 : std::min(delay * 2, 60);
        {
            std::lock_guard<std::mutex> lock(out_mutex);
            std::cout << "[Sweeks] Tunnel stopped. Reconnecting in " << delay << "s..." << std::endl;
        }
        for (int i = 0; i < delay && !tunnel_stopping; ++i) std::this_thread::sleep_for(std::chrono::seconds(1));
        if (tunnel_stopping) return;

        int new_fd = -1;
        pid = spawn_tunnel(spec, new_fd);
        fd = new_fd;
        tunnel_pid = pid;
        if (tunnel_stopping && pid > 0) { kill(-pid, SIGTERM); kill(pid, SIGTERM); return; }
    }
}

// True when the tunnel program exists. On Termux, offers to install it right away.
static bool ensure_tunnel_binary(const std::string& binary) {
    const auto have = [&binary]() { return std::system(("command -v " + binary + " >/dev/null 2>&1").c_str()) == 0; };
    if (have()) return true;
    const bool termux = std::getenv("TERMUX_VERSION") != nullptr || fs::exists("/data/data/com.termux");
    if (termux && isatty(STDIN_FILENO) && std::system("command -v pkg >/dev/null 2>&1") == 0 &&
        ask_yes_no("[Sweeks] " + binary + " is not installed. Install it now (pkg install " + binary + ")?")) {
        if (std::system(("pkg install -y " + binary).c_str()) != 0) std::cout << "[Sweeks] Install failed.\n";
        return have();
    }
    std::cout << "[Sweeks] " << binary << " is not installed. Termux: pkg install " << binary << "\n";
    return false;
}

static bool start_tunnel(int port, const Settings& s) {
    enum Mode { QUICK, NAMED, NGROK } mode = QUICK;
    std::vector<std::string> args;
    std::string binary;

    if (!s.tunnel_token.empty()) {
        mode = NAMED;
        binary = "cloudflared";
        args = {"cloudflared", "tunnel", "--no-autoupdate", "run"};
    } else if (!s.ngrok_domain.empty()) {
        mode = NGROK;
        binary = "ngrok";
        args = {"ngrok", "http", "--url=https://" + s.ngrok_domain, "--log=stdout", "--log-format=logfmt", std::to_string(port)};
        if (std::system("command -v termux-chroot >/dev/null 2>&1") == 0) args.insert(args.begin(), "termux-chroot");
    } else {
        binary = "cloudflared";
        args = {"cloudflared", "tunnel", "--url", "http://127.0.0.1:" + std::to_string(port)};
    }

    if (!ensure_tunnel_binary(binary)) return false;

    TunnelSpec spec;
    spec.args = args;
    spec.quick = (mode == QUICK);
    spec.mcp_token = s.token;
    if (mode == NAMED) spec.env_token = s.tunnel_token;

    int fd = -1;
    const pid_t pid = spawn_tunnel(spec, fd);
    if (pid < 0) return false;
    tunnel_pid = pid;
    std::atexit(stop_tunnel);
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    std::signal(SIGHUP, on_signal);
    std::thread(tunnel_supervisor, spec, pid, fd).detach();

    if (mode == NAMED) {
        if (!s.public_host.empty()) print_public_link("https://" + s.public_host + "/mcp/" + s.token, true);
        else std::cout << "  ! Named tunnel started, but --public-host is not set.\n";
    } else if (mode == NGROK) {
        print_public_link("https://" + s.ngrok_domain + "/mcp/" + s.token, true);
    } else {
        std::cout << "  … opening quick tunnel, the link will appear in a few seconds" << std::endl;
    }
    return true;
}

static void print_help() {
    std::cout <<
        "Sweeks v" << SWEEKS_VERSION << " - MCP RAG server\n\n"
        "Usage: sweeks [options]\n"
        "  (no options)           Ask about network and public link, then start\n"
        "  --local                Only this device, no public link\n"
        "  --remote               Allow devices on your network\n"
        "  --tunnel               Also open a public HTTPS link\n"
        "  --no-tunnel            Do not open a public link\n"
        "  --host <addr>          Bind address (default 127.0.0.1)\n"
        "  --port <n>             Port (default 8080)\n"
        "  --token <secret>       Use your own access token (min 16 chars)\n"
        "  --reset-token          Generate a new saved token\n"
        "  --read-token <t|auto>  Second token that can only search and read ('auto' saves one)\n"
        "  --allow-path <folder>  Only let AI clients index files inside these folders (repeatable)\n"
        "  --tunnel-token <tok>   Cloudflare named-tunnel token\n"
        "  --public-host <host>   Hostname of that tunnel\n"
        "  --ngrok-domain <host>  ngrok static domain\n"
        "  --watch <folder>[=name]  Keep a folder indexed and in sync, filed under collection <name>\n"
        "                         (default: the folder's name). Repeatable, remembered.\n"
        "  --watch-interval <s>   Seconds between checks of watched folders (default 5)\n"
        "\n"
        "MCP endpoint: http://<host>:<port>/mcp/<token>\n"
        "Env: SWEEKS_HOST, SWEEKS_PORT, SWEEKS_TOKEN, SWEEKS_READ_TOKEN, SWEEKS_ALLOW_PATHS (a:b:c),\n"
        "     SWEEKS_HOME, SWEEKS_TUNNEL_TOKEN,\n"
        "     SWEEKS_PUBLIC_HOST, SWEEKS_NGROK_DOMAIN\n";
}

int main(int argc, char** argv) {
    const char* host_env = std::getenv("SWEEKS_HOST");
    const char* port_env = std::getenv("SWEEKS_PORT");
    std::string host = (host_env && *host_env) ? host_env : "127.0.0.1";
    int port = 8080;
    if (port_env && *port_env) { try { port = std::stoi(port_env); } catch (...) {} }

    Settings st;
    load_settings_file(st);
    if (!env_string("SWEEKS_TUNNEL_TOKEN").empty()) st.tunnel_token = env_string("SWEEKS_TUNNEL_TOKEN");
    if (!env_string("SWEEKS_PUBLIC_HOST").empty()) st.public_host = normalize_host(env_string("SWEEKS_PUBLIC_HOST"));
    if (!env_string("SWEEKS_NGROK_DOMAIN").empty()) st.ngrok_domain = normalize_host(env_string("SWEEKS_NGROK_DOMAIN"));
    st.public_host = normalize_host(st.public_host);
    st.ngrok_domain = normalize_host(st.ngrok_domain);

    std::string explicit_token = env_string("SWEEKS_TOKEN");
    std::string read_token_arg = env_string("SWEEKS_READ_TOKEN");
    std::vector<std::string> cli_allow;
    {
        const std::string env_allow = env_string("SWEEKS_ALLOW_PATHS");
        size_t start = 0;
        while (start <= env_allow.size() && !env_allow.empty()) {
            const size_t colon = env_allow.find(':', start);
            const std::string part = env_allow.substr(start, colon == std::string::npos ? std::string::npos : colon - start);
            if (!part.empty()) cli_allow.push_back(part);
            if (colon == std::string::npos) break;
            start = colon + 1;
        }
    }
    bool rotate_token = false;
    bool save_cfg = false;

    int want_network = (host_env && *host_env) ? (is_loopback(host) ? 0 : 1) : -1;
    int want_tunnel = -1;
    std::vector<std::string> cli_watch;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "-h" || a == "--help") { print_help(); return 0; }
        else if (a == "--local") { host = "127.0.0.1"; want_network = 0; want_tunnel = 0; }
        else if (a == "--remote") { want_network = 1; }
        else if (a == "--tunnel") { want_tunnel = 1; if (want_network < 0) want_network = 0; }
        else if (a == "--no-tunnel") { want_tunnel = 0; }
        else if (a == "--host" && i + 1 < argc) { host = argv[++i]; want_network = is_loopback(host) ? 0 : 1; }
        else if (a == "--port" && i + 1 < argc) {
            try { port = std::stoi(argv[++i]); } catch (...) { std::cerr << "Invalid port\n"; return 1; }
        }
        else if (a == "--token" && i + 1 < argc) explicit_token = argv[++i];
        else if (a == "--reset-token") rotate_token = true;
        else if (a == "--read-token" && i + 1 < argc) read_token_arg = argv[++i];
        else if (a == "--allow-path" && i + 1 < argc) cli_allow.push_back(argv[++i]);
        else if (a == "--watch" && i + 1 < argc) cli_watch.push_back(argv[++i]);
        else if (a == "--watch-interval" && i + 1 < argc) {
            try { g_watch_interval = std::max(1, std::stoi(argv[++i])); }
            catch (...) { std::cerr << "Invalid interval\n"; return 1; }
        }
        else if (a == "--tunnel-token" && i + 1 < argc) { st.tunnel_token = trim(argv[++i]); save_cfg = true; }
        else if (a == "--public-host" && i + 1 < argc) { st.public_host = normalize_host(argv[++i]); save_cfg = true; }
        else if (a == "--ngrok-domain" && i + 1 < argc) { st.ngrok_domain = normalize_host(argv[++i]); save_cfg = true; }
        else { std::cerr << "Unknown option: " << a << "\n"; print_help(); return 1; }
    }

    if (save_cfg) save_settings_file(st);

    fix_terminal();

    // Same two questions as Dibs, asked only when a terminal is attached and no flag already answered them.
    if (isatty(STDIN_FILENO) && (want_network < 0 || want_tunnel < 0)) {
        std::cout << "\n=== Sweeks setup ===\n";
        if (want_network < 0)
            want_network = ask_yes_no("Allow other devices on your network (same Wi-Fi) to use Sweeks?") ? 1 : 0;
        if (want_tunnel < 0)
            want_tunnel = ask_yes_no("Open Sweeks to the internet with a public HTTPS link?") ? 1 : 0;
        std::cout << std::endl;
    }
    if (want_network < 0) want_network = 0;
    if (want_tunnel < 0) want_tunnel = 0;
    if (want_network == 1 && is_loopback(host)) host = "0.0.0.0";

    if (!explicit_token.empty()) {
        if (explicit_token.size() < 16) {
            std::cerr << "[Sweeks] --token must be at least 16 chars.\n";
            return 1;
        }
        st.token = explicit_token;
    } else {
        st.token = load_or_create_token(rotate_token);
    }
    if (!read_token_arg.empty()) {
        if (read_token_arg == "auto") st.read_token = load_or_create_read_token();
        else if (read_token_arg.size() < 16) {
            std::cerr << "[Sweeks] --read-token must be at least 16 chars (or 'auto').\n";
            return 1;
        } else st.read_token = read_token_arg;
        if (st.read_token == st.token) {
            std::cerr << "[Sweeks] the read-only token must differ from the main token.\n";
            return 1;
        }
    }
    for (const auto& a : cli_allow) {
        std::error_code aec;
        const fs::path canon = fs::canonical(a, aec);
        if (aec || !fs::is_directory(canon, aec)) { std::cerr << "[Sweeks] --allow-path: not a folder: " << a << "\n"; continue; }
        g_allow_paths.push_back(canon.string());
    }

    Bm25Index index;
    load_index(index);
    load_sources();
    for (const auto& w : cli_watch) {
        std::error_code wec;
        std::string folder = w, coll;
        const size_t eq = w.rfind('=');
        if (eq != std::string::npos && w.find('/', eq) == std::string::npos && !fs::is_directory(w, wec)) {
            folder = w.substr(0, eq);
            coll = w.substr(eq + 1);
        }
        if (!fs::is_directory(folder, wec)) { std::cerr << "[Sweeks] --watch: not a folder: " << folder << "\n"; continue; }
        const std::string root = normalize_root(folder);
        if (coll.empty()) coll = default_collection_for(root);
        std::lock_guard<std::mutex> lock(g_src_mu);
        g_watch_roots[root] = coll;
    }
    save_sources();
    std::thread watcher(watch_loop, &index);

    httplib::Server svr;
    svr.set_payload_max_length(16 * 1024 * 1024);

    // ---- MCP endpoint (POST /mcp or /mcp/<token>) ----
    svr.Post(R"(/mcp(/.*)?)", [&st, &index](const httplib::Request& req, httplib::Response& res) {
        res.set_header("Cache-Control", "no-store");
        res.set_header("X-Content-Type-Options", "nosniff");
        const auto reject = [&res](int status, const char* message) {
            res.status = status;
            res.set_content(std::string("{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32001,\"message\":\"") + message + "\"}}",
                            "application/json; charset=utf-8");
        };
        if (req.has_header("Origin")) { reject(403, "Browser requests not allowed"); return; }
        const std::string attempt = attempt_key(req);
        if (too_many_failures(attempt)) {
            res.set_header("Retry-After", "60");
            reject(429, "Too many failed attempts. Try again in a minute.");
            return;
        }
        const Role role = authorize_mcp(req, st);
        if (role == Role::None) { note_failure(attempt); reject(401, "Unauthorized"); return; }
        if (req.get_header_value("Content-Type").rfind("application/json", 0) != 0) {
            reject(415, "Content-Type must be application/json"); return;
        }
        try {
            const json request = json::parse(req.body);
            note_client(req, request);
            const json response = process_mcp_request(request, index, role == Role::Write);
            if (response.is_null()) { res.status = 202; res.set_content("", "application/json"); return; }
            res.set_content(response.dump(), "application/json; charset=utf-8");
        } catch (const json::exception&) {
            res.status = 400;
            res.set_content("{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32700,\"message\":\"Parse error\"}}",
                            "application/json; charset=utf-8");
        } catch (const std::exception& e) {
            res.status = 500;
            res.set_content(json{{"error", e.what()}}.dump(), "application/json; charset=utf-8");
        }
    });

    svr.Get(R"(/mcp(/.*)?)", [](const httplib::Request&, httplib::Response& res) {
        res.status = 405;
        res.set_header("Allow", "POST");
        res.set_content("{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32000,\"message\":\"Method not allowed\"}}",
                        "application/json; charset=utf-8");
    });

    svr.Get(R"(.*)", [](const httplib::Request& req, httplib::Response& res) {
        res.status = 404;
        res.set_content("404 Not Found: " + req.path + "\n\nThis is Sweeks. Did you mean /mcp/<token>?",
                        "text/plain; charset=utf-8");
    });

    const std::string shown_host = (host == "0.0.0.0") ? "127.0.0.1" : host;
    std::cout << "\n  " << UI_LINE << "\n  Sweeks v" << SWEEKS_VERSION << "\n  " << UI_LINE << "\n";
    ui_row("Status", "● running");
    ui_row("Network", is_loopback(host) ? "OFF  (this device only)" : "ON   (devices on your network)");
    ui_row("Internet", want_tunnel == 1 ? "ON   (opening tunnel...)" : "OFF");
    ui_row("MCP URL", "http://" + shown_host + ":" + std::to_string(port) + "/mcp/" + st.token);
    ui_row("Token", st.token);
    if (!st.read_token.empty()) ui_row("Read token", st.read_token + "  (search and read only)");
    ui_row("Read access", g_allow_paths.empty() && g_watch_roots.empty()
                              ? std::string("any file except protected ones (see --allow-path)")
                              : std::string("only allowed and watched folders"));
    ui_row("Index", index_path().string());
    std::cout << "  " << UI_LINE << "\n"
              << "  The MCP URL (with token) is for the AI client only.\n\n" << std::flush;

    started_at = unix_now();

    std::thread server_thread([&svr, host, port]() {
        if (!svr.listen(host.c_str(), port)) {
            std::cerr << "[Sweeks] Failed to bind " << host << ":" << port << std::endl;
            _exit(1);
        }
    });

    if (want_tunnel == 1 && !start_tunnel(port, st))
        std::cout << "  ! Public link not available. Sweeks keeps running on this device.\n" << std::flush;

    const bool interactive = isatty(STDIN_FILENO) != 0;
    if (!interactive) { server_thread.join(); g_stop_watch = true; watcher.join(); return 0; }

    std::cout << "  Control panel ready. Type 'help' for commands.\n" << std::flush;
    std::string line;
    for (;;) {
        { std::lock_guard<std::mutex> lock(out_mutex); std::cout << "sweeks> " << std::flush; }
        if (!std::getline(std::cin, line)) { std::cout << "\n"; break; }
        const auto w = split_words(line);
        if (w.empty()) continue;
        const std::string cmd = to_lower(w[0]);

        if (cmd == "quit" || cmd == "exit" || cmd == "q") break;

        std::lock_guard<std::mutex> lock(out_mutex);
        if (cmd == "help" || cmd == "?") panel_help();
        else if (cmd == "status") {
            panel_status(index, shown_host, port);
            const std::string pub = current_public_link();
            ui_row("Internet", pub.empty() ? (want_tunnel == 1 ? "starting..." : "OFF") : "ON");
        }
        else if (cmd == "stats") {
            ui_row("Docs",   std::to_string(index.docCount()));
            ui_row("Chunks", std::to_string(index.chunkCount()));
            ui_row("Vocab",  std::to_string(index.vocabSize()));
        }
        else if (cmd == "list") {
            const auto docs = index.listDocs();
            if (docs.empty()) std::cout << "  (empty)\n";
            else for (const auto& d : docs) std::cout << "  " << d << "\n";
        }
        else if (cmd == "search") {
            std::string q;
            for (size_t i = 1; i < w.size(); ++i) { if (i > 1) q += ' '; q += w[i]; }
            if (q.empty()) std::cout << "  usage: search <query>\n";
            else panel_search(index, q);
        }
        else if (cmd == "index") {
            if (w.size() < 2) std::cout << "  usage: index <path> [--full]\n";
            else {
                const bool full = w.size() > 2 && w[2] == "--full";
                std::cout << "  indexing...\n" << std::flush;
                const SyncResult r = index_path(index, w[1], full);
                std::cout << "  done: " << r.added << " new, " << r.updated << " updated, "
                          << r.removed << " removed, " << r.unchanged << " unchanged ("
                          << index.docCount() << " docs, " << index.chunkCount() << " chunks)\n";
            }
        }
        else if (cmd == "watch") {
            std::error_code wec;
            if (w.size() < 2) std::cout << "  usage: watch <folder>\n";
            else if (!fs::is_directory(w[1], wec)) std::cout << "  not a folder: " << w[1] << "\n";
            else {
                const std::string root = normalize_root(w[1]);
                const std::string coll = w.size() > 2 ? w[2] : default_collection_for(root);
                { std::lock_guard<std::mutex> sl(g_src_mu); g_watch_roots[root] = coll; }
                save_sources();
                std::cout << "  watching " << root << " as collection '" << coll << "' (checked every "
                          << g_watch_interval.load() << " s; the first pass starts now)\n";
            }
        }
        else if (cmd == "unwatch") {
            if (w.size() < 2) std::cout << "  usage: unwatch <folder>\n";
            else {
                size_t n;
                { std::lock_guard<std::mutex> sl(g_src_mu); n = g_watch_roots.erase(normalize_root(w[1])); }
                save_sources();
                std::cout << (n ? "  no longer watching (indexed documents stay)\n" : "  that folder was not watched\n");
            }
        }
        else if (cmd == "watching") {
            std::lock_guard<std::mutex> sl(g_src_mu);
            if (g_watch_roots.empty()) std::cout << "  (no watched folders)\n";
            for (const auto& r : g_watch_roots) std::cout << "  " << r.first << "  [" << r.second << "]\n";
        }
        else if (cmd == "delete") {
            if (w.size() < 2) std::cout << "  usage: delete <id>\n";
            else if (commit_delete(index, w[1])) { std::cout << "  deleted\n"; }
            else std::cout << "  not found\n";
        }
        else if (cmd == "clear") {
            commit_clear(index);
            std::cout << "  cleared\n";
        }
        else if (cmd == "save") {
            // Every change is already on disk; "save" now tidies the log.
            if (g_store.compact()) std::cout << "  log compacted: " << index_path().string()
                                             << " (" << g_store.fileSize() << " bytes)\n";
            else std::cout << "  compact failed\n";
        }
        else if (cmd == "ai") panel_ai();
        else if (cmd == "link") {
            std::cout << "  http://" << shown_host << ":" << port << "/mcp/" << st.token << "\n";
            const std::string pub = current_public_link();
            if (!pub.empty()) std::cout << "  " << pub << "  (public)\n";
            else if (want_tunnel == 1) std::cout << "  public link is still starting\n";
        }
        else if (cmd == "token") {
            std::cout << "  " << st.token << "\n";
            if (!st.read_token.empty()) std::cout << "  " << st.read_token << "  (read-only)\n";
        }
        else std::cout << "  Unknown command '" << cmd << "'. Type 'help'.\n";
        std::cout << std::flush;
    }

    svr.stop();
    server_thread.join();
    g_stop_watch = true;
    watcher.join();
    return 0;
}
