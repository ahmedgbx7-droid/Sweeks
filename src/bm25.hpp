// The BM25 index: chunking, tokenizing, search, fuzzy and phrase matching.
#pragma once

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
            for (size_t idx : existing->second) {
                m_chunks[idx].deleted = true;
                m_live_len -= m_chunks[idx].length;
            }
            m_dead += existing->second.size();
            m_doc_chunks.erase(existing);
        }
        compactIfNeeded();
        if (d.chunks.empty()) return;

        auto& doc_chunks = m_doc_chunks[d.id];
        for (auto& c : d.chunks) {
            const size_t idx = m_chunks.size();
            m_live_len += c.length;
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
        for (size_t idx : it->second) {
            m_chunks[idx].deleted = true;
            m_live_len -= m_chunks[idx].length;
        }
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
        m_live_len = 0;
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

        const int N = static_cast<int>(m_chunks.size() - m_dead);  // live chunks, kept up to date
        if (N <= 0) return results;
        const double avgdl = static_cast<double>(m_live_len) / N;

        // Terms to score: (term, weight). Unknown terms are replaced by close spellings.
        std::vector<std::pair<std::string, double>> terms;
        for (const auto& kv : q_tf) {
            if (liveDf(kv.first) > 0) { terms.push_back({kv.first, double(kv.second)}); continue; }
            if (!opts.fuzzy) continue;
            for (const auto& near : fuzzyMatches(kv.first))
                terms.push_back({near.first, kv.second * near.second});
        }

        std::unordered_map<size_t, double> scores;
        std::unordered_map<size_t, int> hits;  // how many of the query terms each chunk contains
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
                hits[idx]++;
            }
        }

        // Chunks that contain more of the different query words rank higher.
        if (terms.size() > 1) {
            const double denom = static_cast<double>(terms.size() - 1);
            for (auto& kv : scores)
                kv.second *= 1.0 + 0.3 * (hits[kv.first] - 1) / denom;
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
        const int k = std::min<int>(top_k, static_cast<int>(sorted.size()));
        if (k <= 0) return results;
        // Equal scores keep index order, so results are the same on every run.
        std::partial_sort(sorted.begin(), sorted.begin() + k, sorted.end(),
                          [](const auto& a, const auto& b) {
                              return a.second != b.second ? a.second > b.second : a.first < b.first;
                          });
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
        return m_chunks.size() - m_dead;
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
    size_t m_dead = 0;           // deleted chunks still in m_chunks
    long long m_live_len = 0;    // sum of length over live chunks (for avgdl)
    mutable std::mutex m_mu;
    std::vector<Chunk> m_chunks;
    std::unordered_map<std::string, std::vector<size_t>> m_postings;
    std::unordered_map<std::string, std::vector<size_t>> m_doc_chunks;
};
