// Sweeks — MCP RAG server (BM25 + chunking + persistence)
// Single-file build: main.cpp + CMakeLists.txt

#include <iostream>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <map>
#include <set>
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
#include <nlohmann/json.hpp>
#include <httplib.h>

using json = nlohmann::json;
namespace fs = std::filesystem;

static constexpr const char* SWEEKS_VERSION = "0.1.1";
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
    if (!stripped && w.size() >= 5 && w[0] == U'و') w.erase(0, 1);

    // A word that still starts with ال (too short to strip it, like الله) is left alone.
    const bool short_with_article = !stripped && u32_has_prefix(w, U"ال");
    static const std::u32string suffixes[] = { U"ها", U"ان", U"ات", U"ون", U"ين", U"يه", U"ه", U"ي" };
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
};

struct SearchResult {
    std::string doc_id;
    std::string chunk_id;
    std::string text;
    double score = 0;
};

class Bm25Index {
public:
    Bm25Index(double k1 = 1.5, double b = 0.75) : m_k1(k1), m_b(b) {}

    void addDocument(const std::string& doc_id, const std::string& text) {
        std::lock_guard<std::mutex> lock(m_mu);
        auto existing = m_doc_chunks.find(doc_id);
        if (existing != m_doc_chunks.end()) {
            for (size_t idx : existing->second) m_chunks[idx].deleted = true;
            m_dead += existing->second.size();
            m_doc_chunks.erase(existing);
        }
        m_doc_texts.erase(doc_id);
        compactIfNeeded();
        if (text.empty()) return;

        const auto pieces = chunkText(text, CHUNK_SIZE, CHUNK_OVERLAP);
        auto& doc_chunks = m_doc_chunks[doc_id];
        for (size_t i = 0; i < pieces.size(); ++i) {
            Chunk c;
            c.doc_id   = doc_id;
            c.chunk_id = doc_id + "#" + std::to_string(i);
            c.text     = pieces[i];
            const auto tokens = tokenize(pieces[i]);
            c.length = static_cast<int>(tokens.size());
            for (const auto& t : tokens) c.term_freq[t]++;
            const size_t idx = m_chunks.size();
            m_chunks.push_back(std::move(c));
            doc_chunks.push_back(idx);
            for (const auto& kv : m_chunks[idx].term_freq)
                m_postings[kv.first].push_back(idx);
        }
        m_doc_texts[doc_id] = text;
    }

    bool removeDocument(const std::string& doc_id) {
        std::lock_guard<std::mutex> lock(m_mu);
        auto it = m_doc_chunks.find(doc_id);
        if (it == m_doc_chunks.end()) return false;
        for (size_t idx : it->second) m_chunks[idx].deleted = true;
        m_dead += it->second.size();
        m_doc_chunks.erase(it);
        m_doc_texts.erase(doc_id);
        compactIfNeeded();
        return true;
    }

    void clear() {
        std::lock_guard<std::mutex> lock(m_mu);
        m_chunks.clear();
        m_postings.clear();
        m_doc_chunks.clear();
        m_doc_texts.clear();
        m_dead = 0;
    }

    std::vector<SearchResult> search(const std::string& query, int top_k) const {
        std::lock_guard<std::mutex> lock(m_mu);
        std::vector<SearchResult> results;
        auto q_tokens = tokenize(query);
        if (q_tokens.empty()) q_tokens = tokenize(query, false);  // query was only stopwords
        if (q_tokens.empty()) return results;

        std::unordered_map<std::string, int> q_tf;
        for (auto& t : q_tokens) q_tf[t]++;

        int N = 0; double total_len = 0;
        for (auto& c : m_chunks) if (!c.deleted) { N++; total_len += c.length; }
        if (N == 0) return results;
        const double avgdl = total_len / N;

        std::unordered_map<size_t, double> scores;
        for (const auto& kv : q_tf) {
            const std::string& t = kv.first;
            auto it = m_postings.find(t);
            if (it == m_postings.end()) continue;
            int df = 0;
            for (size_t idx : it->second) if (!m_chunks[idx].deleted) df++;
            if (df == 0) continue;
            const double idf = std::log((N - df + 0.5) / (df + 0.5) + 1.0);
            for (size_t idx : it->second) {
                const auto& c = m_chunks[idx];
                if (c.deleted) continue;
                auto tf_it = c.term_freq.find(t);
                if (tf_it == c.term_freq.end()) continue;
                const double tf   = tf_it->second;
                const double norm = 1.0 - m_b + m_b * c.length / avgdl;
                const double score = idf * (tf * (m_k1 + 1.0)) / (tf + m_k1 * norm);
                scores[idx] += score * kv.second;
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
    std::vector<std::string> listDocs() const {
        std::lock_guard<std::mutex> lock(m_mu);
        std::vector<std::string> out;
        out.reserve(m_doc_chunks.size());
        for (const auto& kv : m_doc_chunks) out.push_back(kv.first);
        std::sort(out.begin(), out.end());
        return out;
    }
    std::map<std::string, std::string> snapshot() const {
        std::lock_guard<std::mutex> lock(m_mu);
        return m_doc_texts;
    }

private:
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
    std::map<std::string, std::string> m_doc_texts;
};

// ============================================================================
// Persistence (~/.sweeks/index.json)
// ============================================================================

static fs::path index_path() { return sweeks_home() / "index.json"; }

static bool save_index(const Bm25Index& index) {
    json j;
    j["version"] = 1;
    j["documents"] = json::array();
    for (const auto& [id, text] : index.snapshot())
        j["documents"].push_back({{"id", id}, {"text", text}});
    return write_private_file(index_path(), j.dump() + "\n");
}

static void load_index(Bm25Index& index) {
    std::ifstream in(index_path());
    if (!in) return;
    try {
        json j = json::parse(in);
        if (!j.contains("documents") || !j["documents"].is_array()) return;
        size_t n = 0;
        for (const auto& d : j["documents"]) {
            if (!d.contains("id") || !d["id"].is_string()) continue;
            if (!d.contains("text") || !d["text"].is_string()) continue;
            index.addDocument(d["id"].get<std::string>(), d["text"].get<std::string>());
            ++n;
        }
        std::cerr << "[Sweeks] Loaded " << n << " document(s) from " << index_path().string() << "\n";
    } catch (const std::exception& e) {
        std::cerr << "[Sweeks] Could not load index: " << e.what() << "\n";
    }
}

// ============================================================================
// MCP request handling
// ============================================================================

static json tool_definition(const std::string& name, const std::string& description, json schema) {
    return {{"name", name}, {"description", description}, {"inputSchema", std::move(schema)}};
}

static json tools_list() {
    json tools = json::array();

    tools.push_back(tool_definition("sweeks_index",
        "Index a document. The text is split into ~800-byte chunks with 100-byte overlap and stored in BM25. "
        "Pass either 'path' (server reads the file) or 'id' + 'text'. Re-indexing the same id replaces the old chunks.",
        {{"type","object"},{"properties", {
            {"id",   {{"type","string"},{"description","Unique document id (required unless 'path' is given)"}}},
            {"text", {{"type","string"},{"description","Document text (required unless 'path' is given)"}}},
            {"path", {{"type","string"},{"description","Server-side file path to read (overrides text)"}}}
        }}}));

    tools.push_back(tool_definition("sweeks_search",
        "Search indexed chunks with BM25. Returns top-K chunks with scores and a 'context' string ready for RAG.",
        {{"type","object"},{"properties", {
            {"query",   {{"type","string"}}},
            {"top_k",   {{"type","integer"},{"default",5}}}
        }},{"required", json::array({"query"})}}));

    tools.push_back(tool_definition("sweeks_delete",
        "Delete a document (all its chunks).",
        {{"type","object"},{"properties", {{"id", {{"type","string"}}}}},
         {"required", json::array({"id"})}}));

    tools.push_back(tool_definition("sweeks_stats",
        "Index statistics: documents, chunks, vocabulary size.",
        {{"type","object"},{"properties", json::object()}}));

    tools.push_back(tool_definition("sweeks_list",
        "List indexed document ids.",
        {{"type","object"},{"properties", json::object()}}));

    tools.push_back(tool_definition("sweeks_clear",
        "Remove all documents from the index (persisted).",
        {{"type","object"},{"properties", json::object()}}));

    return tools;
}

static json process_mcp_request(const json& req, Bm25Index& index) {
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
            {"capabilities", {{"tools", json::object()}}},
            {"serverInfo", {{"name","sweeks"},{"version",SWEEKS_VERSION}}}
        };
        return response;
    }
    if (method == "ping") { response["result"] = json::object(); return response; }
    if (method == "tools/list") { response["result"] = {{"tools", tools_list()}}; return response; }

    if (method == "tools/call") {
        try {
            if (!req.contains("params") || !req["params"].is_object() || !req["params"].contains("name"))
                return {{"jsonrpc","2.0"},{"id",id},{"error",{{"code",-32602},{"message","Invalid params"}}}};
            const auto& params = req["params"];
            const std::string tool_name = params["name"].get<std::string>();
            const json args = params.value("arguments", json::object());

            std::string result_text; bool is_error = false;

            if (tool_name == "sweeks_index") {
                std::string id, text;
                if (args.contains("path") && args["path"].is_string()) {
                    const std::string p = args["path"].get<std::string>();
                    text = read_file_or_error(p);
                    if (text.rfind("Error:", 0) == 0) { is_error = true; result_text = text; }
                    else id = args.value("id", p);
                } else {
                    id   = args.value("id",   std::string());
                    text = args.value("text", std::string());
                }
                if (!is_error) {
                    if (id.empty() || text.empty()) {
                        is_error = true;
                        result_text = "Error: provide 'path', or both 'id' and 'text'.";
                    } else {
                        index.addDocument(id, text);
                        save_index(index);
                        result_text = "Indexed '" + id + "' (" + std::to_string(text.size()) + " bytes).";
                    }
                }
            }
            else if (tool_name == "sweeks_search") {
                const std::string q = args.value("query", std::string());
                const int k = std::max(1, std::min<int>(args.value("top_k", 5), 100));
                if (q.empty()) { is_error = true; result_text = "Error: 'query' is required."; }
                else {
                    const auto results = index.search(q, k);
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
                else if (index.removeDocument(id)) { save_index(index); result_text = "Deleted '" + id + "'."; }
                else { is_error = true; result_text = "Not found: " + id; }
            }
            else if (tool_name == "sweeks_stats") {
                json s = {{"documents", index.docCount()},
                          {"chunks",    index.chunkCount()},
                          {"vocab_size",index.vocabSize()},
                          {"index_file", index_path().string()}};
                result_text = s.dump(2);
            }
            else if (tool_name == "sweeks_list") {
                json arr = json::array();
                for (const auto& d : index.listDocs()) arr.push_back(d);
                result_text = arr.dump(2);
            }
            else if (tool_name == "sweeks_clear") {
                index.clear();
                save_index(index);
                result_text = "Index cleared.";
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

struct Settings { std::string token; };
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

static bool is_authorized_mcp(const httplib::Request& req, const std::string& token) {
    if (token.empty()) return false;
    const std::string auth = req.get_header_value("Authorization");
    if (auth.rfind("Bearer ", 0) == 0 && safe_equals(auth.substr(7), token)) return true;
    static const std::string prefix = "/mcp/";
    if (req.path.rfind(prefix, 0) == 0 && safe_equals(req.path.substr(prefix.size()), token)) return true;
    return false;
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

static const std::set<std::string> SKIP_DIRS = {
    ".git", "node_modules", "build", "dist", "__pycache__", ".venv", "venv",
    ".idea", ".vscode", "target", "bin", "obj"};
static const std::set<std::string> SKIP_EXTS = {
    ".o", ".so", ".a", ".dll", ".exe", ".png", ".jpg", ".jpeg", ".gif", ".webp",
    ".zip", ".tar", ".gz", ".bz2", ".xz", ".7z", ".pdf", ".mp3", ".mp4", ".mov",
    ".bin", ".dylib", ".class", ".jar", ".whl", ".iso"};

static bool looks_binary(const std::string& text) {
    const size_t n = std::min<size_t>(text.size(), 8000);
    for (size_t i = 0; i < n; ++i) if (text[i] == '\0') return true;
    return false;
}

static void index_path(Bm25Index& index, const fs::path& p) {
    std::error_code ec;
    if (fs::is_regular_file(p, ec)) {
        if (SKIP_EXTS.count(to_lower(p.extension().string()))) return;
        if (fs::file_size(p, ec) > MAX_FILE_READ || ec) return;
        std::ifstream in(p, std::ios::binary);
        if (!in) return;
        std::string text((std::istreambuf_iterator<char>(in)),
                          std::istreambuf_iterator<char>());
        if (text.empty() || looks_binary(text)) return;
        index.addDocument(p.string(), text);
        std::cout << "  indexed: " << p.string() << " (" << text.size() << " bytes)\n";
    } else if (fs::is_directory(p, ec)) {
        for (auto it = fs::recursive_directory_iterator(
                 p, fs::directory_options::skip_permission_denied, ec);
             it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (ec) { ec.clear(); continue; }
            if (it->is_directory(ec)) {
                if (SKIP_DIRS.count(it->path().filename().string())) it.disable_recursion_pending();
                continue;
            }
            if (!it->is_regular_file(ec)) continue;
            if (SKIP_EXTS.count(to_lower(it->path().extension().string()))) continue;
            if (fs::file_size(it->path(), ec) > MAX_FILE_READ || ec) { ec.clear(); continue; }
            std::ifstream in(it->path(), std::ios::binary);
            if (!in) continue;
            std::string text((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
            if (text.empty() || looks_binary(text)) continue;
            index.addDocument(it->path().string(), text);
            std::cout << "  indexed: " << it->path().string()
                      << " (" << text.size() << " bytes)\n";
        }
    } else {
        std::cout << "  not a file or directory: " << p.string() << "\n";
    }
}

static void panel_help() {
    std::cout <<
        "  status              summary\n"
        "  stats               index statistics\n"
        "  list                indexed document ids\n"
        "  search <query>      BM25 search\n"
        "  index <path>        index a file or folder (recursive)\n"
        "  delete <id>         delete a document\n"
        "  clear               wipe the index\n"
        "  save                force save to disk\n"
        "  ai                  AIs that talked to us recently\n"
        "  link                MCP URL\n"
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

static void print_help() {
    std::cout <<
        "Sweeks v" << SWEEKS_VERSION << " - MCP RAG server\n\n"
        "Usage: sweeks [options]\n"
        "  (no options)           Start on 127.0.0.1:8080\n"
        "  --local                Only this device (default)\n"
        "  --remote               Bind 0.0.0.0 (network access)\n"
        "  --host <addr>          Bind address (default 127.0.0.1)\n"
        "  --port <n>             Port (default 8080)\n"
        "  --token <secret>       Use your own access token (min 16 chars)\n"
        "  --reset-token          Generate a new saved token\n"
        "\n"
        "MCP endpoint: http://<host>:<port>/mcp/<token>\n"
        "Env: SWEEKS_HOST, SWEEKS_PORT, SWEEKS_TOKEN, SWEEKS_HOME\n";
}

int main(int argc, char** argv) {
    const char* host_env = std::getenv("SWEEKS_HOST");
    const char* port_env = std::getenv("SWEEKS_PORT");
    std::string host = (host_env && *host_env) ? host_env : "127.0.0.1";
    int port = 8080;
    if (port_env && *port_env) { try { port = std::stoi(port_env); } catch (...) {} }

    std::string explicit_token = (std::getenv("SWEEKS_TOKEN") ? std::getenv("SWEEKS_TOKEN") : "");
    bool rotate_token = false;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "-h" || a == "--help") { print_help(); return 0; }
        else if (a == "--local") { host = "127.0.0.1"; }
        else if (a == "--remote") { if (is_loopback(host)) host = "0.0.0.0"; }
        else if (a == "--host" && i + 1 < argc) { host = argv[++i]; }
        else if (a == "--port" && i + 1 < argc) {
            try { port = std::stoi(argv[++i]); } catch (...) { std::cerr << "Invalid port\n"; return 1; }
        }
        else if (a == "--token" && i + 1 < argc) explicit_token = argv[++i];
        else if (a == "--reset-token") rotate_token = true;
        else { std::cerr << "Unknown option: " << a << "\n"; print_help(); return 1; }
    }

    Settings st;
    if (!explicit_token.empty()) {
        if (explicit_token.size() < 16) {
            std::cerr << "[Sweeks] --token must be at least 16 chars.\n";
            return 1;
        }
        st.token = explicit_token;
    } else {
        st.token = load_or_create_token(rotate_token);
    }

    fix_terminal();

    Bm25Index index;
    load_index(index);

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
        if (!is_authorized_mcp(req, st.token)) { reject(401, "Unauthorized"); return; }
        if (req.get_header_value("Content-Type").rfind("application/json", 0) != 0) {
            reject(415, "Content-Type must be application/json"); return;
        }
        try {
            const json request = json::parse(req.body);
            note_client(req, request);
            const json response = process_mcp_request(request, index);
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
    ui_row("MCP URL", "http://" + shown_host + ":" + std::to_string(port) + "/mcp/" + st.token);
    ui_row("Token", st.token);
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

    const bool interactive = isatty(STDIN_FILENO) != 0;
    if (!interactive) { server_thread.join(); return 0; }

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
        else if (cmd == "status") panel_status(index, shown_host, port);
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
            if (w.size() < 2) std::cout << "  usage: index <path>\n";
            else {
                std::cout << "  indexing...\n" << std::flush;
                index_path(index, w[1]);
                save_index(index);
                std::cout << "  saved (" << index.docCount() << " docs, "
                          << index.chunkCount() << " chunks)\n";
            }
        }
        else if (cmd == "delete") {
            if (w.size() < 2) std::cout << "  usage: delete <id>\n";
            else if (index.removeDocument(w[1])) { save_index(index); std::cout << "  deleted\n"; }
            else std::cout << "  not found\n";
        }
        else if (cmd == "clear") {
            index.clear();
            save_index(index);
            std::cout << "  cleared\n";
        }
        else if (cmd == "save") {
            if (save_index(index)) std::cout << "  saved to " << index_path().string() << "\n";
            else std::cout << "  save failed\n";
        }
        else if (cmd == "ai") panel_ai();
        else if (cmd == "link") {
            std::cout << "  http://" << shown_host << ":" << port << "/mcp/" << st.token << "\n";
        }
        else if (cmd == "token") std::cout << "  " << st.token << "\n";
        else std::cout << "  Unknown command '" << cmd << "'. Type 'help'.\n";
        std::cout << std::flush;
    }

    svr.stop();
    server_thread.join();
    return 0;
}
