// Sweeks - text extraction and indexing helpers (header-only, no dependencies).
//
//   * inflate / zlib / zip readers  (tiny port of the public-domain "puff" idea)
//   * html, docx and basic pdf  ->  plain text
//   * .sweeksignore rules (gitignore-like)
//   * structure-aware splitting of source code and markdown into blocks
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace sweeks_extract {

// ----------------------------------------------------------------------------
// small string helpers
// ----------------------------------------------------------------------------

inline std::string lower_ascii(std::string s) {
    for (auto& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

inline void append_utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) out += static_cast<char>(cp);
    else if (cp < 0x800) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp <= 0x10FFFF) {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

inline std::string decode_entities(const std::string& s) {
    if (s.find('&') == std::string::npos) return s;
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') { out += s[i]; continue; }
        const size_t semi = s.find(';', i + 1);
        if (semi == std::string::npos || semi - i > 10) { out += s[i]; continue; }
        const std::string name = s.substr(i + 1, semi - i - 1);
        bool ok = true;
        if (name == "amp") out += '&';
        else if (name == "lt") out += '<';
        else if (name == "gt") out += '>';
        else if (name == "quot") out += '"';
        else if (name == "apos") out += '\'';
        else if (name == "nbsp") out += ' ';
        else if (!name.empty() && name[0] == '#') {
            try {
                const bool hex = name.size() > 1 && (name[1] == 'x' || name[1] == 'X');
                const unsigned long cp = std::stoul(name.substr(hex ? 2 : 1), nullptr, hex ? 16 : 10);
                append_utf8(out, static_cast<uint32_t>(cp));
            } catch (...) { ok = false; }
        } else ok = false;
        if (ok) i = semi; else out += s[i];
    }
    return out;
}

// ----------------------------------------------------------------------------
// inflate (RFC 1951)
// ----------------------------------------------------------------------------

namespace inflate_detail {

struct State {
    const uint8_t* in;
    size_t inlen;
    size_t pos = 0;
    uint32_t bitbuf = 0;
    int bitcnt = 0;
    std::string* out;
    size_t max_out;
};

struct Huff {
    short count[16];
    short symbol[320];
};

inline int bits(State& s, int need) {
    uint32_t val = s.bitbuf;
    while (s.bitcnt < need) {
        if (s.pos >= s.inlen) throw std::runtime_error("inflate: out of input");
        val |= static_cast<uint32_t>(s.in[s.pos++]) << s.bitcnt;
        s.bitcnt += 8;
    }
    s.bitbuf = val >> need;
    s.bitcnt -= need;
    return static_cast<int>(val & ((1u << need) - 1));
}

inline int construct(Huff& h, const short* length, int n) {
    for (int l = 0; l <= 15; ++l) h.count[l] = 0;
    for (int i = 0; i < n; ++i) h.count[length[i]]++;
    if (h.count[0] == n) return 0;
    int left = 1;
    for (int l = 1; l <= 15; ++l) {
        left <<= 1;
        left -= h.count[l];
        if (left < 0) return left;
    }
    short offs[16];
    offs[1] = 0;
    for (int l = 1; l < 15; ++l) offs[l + 1] = static_cast<short>(offs[l] + h.count[l]);
    for (int i = 0; i < n; ++i)
        if (length[i] != 0) h.symbol[offs[length[i]]++] = static_cast<short>(i);
    return left;
}

inline int decode(State& s, const Huff& h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= 15; ++len) {
        code |= bits(s, 1);
        const int count = h.count[len];
        if (code - count < first) return h.symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    throw std::runtime_error("inflate: bad code");
}

inline void codes(State& s, const Huff& lencode, const Huff& distcode) {
    static const short lens[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
    static const short lext[29] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
    static const short dists[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
    static const short dext[30] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
    for (;;) {
        int sym = decode(s, lencode);
        if (sym < 256) {
            if (s.out->size() >= s.max_out) throw std::runtime_error("inflate: output too large");
            s.out->push_back(static_cast<char>(sym));
        } else if (sym == 256) {
            return;
        } else {
            sym -= 257;
            if (sym >= 29) throw std::runtime_error("inflate: bad length");
            const int len = lens[sym] + bits(s, lext[sym]);
            const int ds = decode(s, distcode);
            if (ds >= 30) throw std::runtime_error("inflate: bad distance");
            const size_t dist = static_cast<size_t>(dists[ds] + bits(s, dext[ds]));
            if (dist > s.out->size()) throw std::runtime_error("inflate: distance too far");
            if (s.out->size() + len > s.max_out) throw std::runtime_error("inflate: output too large");
            size_t from = s.out->size() - dist;
            for (int i = 0; i < len; ++i) s.out->push_back((*s.out)[from + i]);
        }
    }
}

}  // namespace inflate_detail

// Raw deflate stream -> bytes. Throws std::runtime_error on bad data.
inline std::string inflate_raw(const uint8_t* data, size_t len, size_t max_out = 64u * 1024 * 1024) {
    using namespace inflate_detail;
    std::string out;
    State s;
    s.in = data; s.inlen = len; s.out = &out; s.max_out = max_out;
    int last;
    do {
        last = bits(s, 1);
        const int type = bits(s, 2);
        if (type == 0) {
            s.bitbuf = 0; s.bitcnt = 0;
            if (s.pos + 4 > s.inlen) throw std::runtime_error("inflate: truncated");
            const unsigned n = s.in[s.pos] | (s.in[s.pos + 1] << 8);
            const unsigned nn = s.in[s.pos + 2] | (s.in[s.pos + 3] << 8);
            s.pos += 4;
            if ((n ^ 0xFFFFu) != nn) throw std::runtime_error("inflate: bad stored block");
            if (s.pos + n > s.inlen) throw std::runtime_error("inflate: truncated");
            if (out.size() + n > max_out) throw std::runtime_error("inflate: output too large");
            out.append(reinterpret_cast<const char*>(s.in + s.pos), n);
            s.pos += n;
        } else if (type == 1) {
            static Huff lencode, distcode;
            static bool built = false;
            if (!built) {
                short lengths[288];
                int i = 0;
                for (; i < 144; ++i) lengths[i] = 8;
                for (; i < 256; ++i) lengths[i] = 9;
                for (; i < 280; ++i) lengths[i] = 7;
                for (; i < 288; ++i) lengths[i] = 8;
                construct(lencode, lengths, 288);
                for (i = 0; i < 30; ++i) lengths[i] = 5;
                construct(distcode, lengths, 30);
                built = true;
            }
            codes(s, lencode, distcode);
        } else if (type == 2) {
            static const short order[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
            const int nlen = bits(s, 5) + 257;
            const int ndist = bits(s, 5) + 1;
            const int ncode = bits(s, 4) + 4;
            if (nlen > 286 || ndist > 30) throw std::runtime_error("inflate: bad counts");
            short lengths[320];
            int idx = 0;
            for (; idx < ncode; ++idx) lengths[order[idx]] = static_cast<short>(bits(s, 3));
            for (; idx < 19; ++idx) lengths[order[idx]] = 0;
            Huff lencode, distcode;
            if (construct(lencode, lengths, 19) != 0) throw std::runtime_error("inflate: bad code lengths");
            idx = 0;
            while (idx < nlen + ndist) {
                int sym = decode(s, lencode);
                if (sym < 16) lengths[idx++] = static_cast<short>(sym);
                else {
                    int len = 0, rep;
                    if (sym == 16) {
                        if (idx == 0) throw std::runtime_error("inflate: bad repeat");
                        len = lengths[idx - 1];
                        rep = 3 + bits(s, 2);
                    } else if (sym == 17) rep = 3 + bits(s, 3);
                    else rep = 11 + bits(s, 7);
                    if (idx + rep > nlen + ndist) throw std::runtime_error("inflate: bad repeat");
                    while (rep--) lengths[idx++] = static_cast<short>(len);
                }
            }
            if (lengths[256] == 0) throw std::runtime_error("inflate: no end of block");
            const int e1 = construct(lencode, lengths, nlen);
            if (e1 < 0 || (e1 > 0 && nlen - lencode.count[0] != 1)) throw std::runtime_error("inflate: bad literal codes");
            const int e2 = construct(distcode, lengths + nlen, ndist);
            if (e2 < 0 || (e2 > 0 && ndist - distcode.count[0] != 1)) throw std::runtime_error("inflate: bad distance codes");
            codes(s, lencode, distcode);
        } else {
            throw std::runtime_error("inflate: bad block type");
        }
    } while (!last);
    return out;
}

// zlib wrapper (2 byte header, trailing checksum ignored).
inline std::string inflate_zlib(const uint8_t* data, size_t len, size_t max_out = 64u * 1024 * 1024) {
    if (len < 3) throw std::runtime_error("zlib: too short");
    return inflate_raw(data + 2, len - 2, max_out);
}

// ----------------------------------------------------------------------------
// zip (only what docx needs: find one entry by name)
// ----------------------------------------------------------------------------

inline uint32_t rd32(const std::string& b, size_t o) {
    return static_cast<uint8_t>(b[o]) | (static_cast<uint8_t>(b[o + 1]) << 8) |
           (static_cast<uint8_t>(b[o + 2]) << 16) | (static_cast<uint32_t>(static_cast<uint8_t>(b[o + 3])) << 24);
}
inline uint32_t rd16(const std::string& b, size_t o) {
    return static_cast<uint8_t>(b[o]) | (static_cast<uint8_t>(b[o + 1]) << 8);
}

// Reads the entry called `name` from a zip held in memory. Returns false if absent or unreadable.
inline bool zip_read_entry(const std::string& zip, const std::string& name, std::string& out) {
    try {
        if (zip.size() < 22) return false;
        size_t eocd = std::string::npos;
        const size_t lowest = zip.size() > 22 + 65535 ? zip.size() - 22 - 65535 : 0;
        for (size_t i = zip.size() - 22 + 1; i-- > lowest;) {
            if (rd32(zip, i) == 0x06054b50u) { eocd = i; break; }
        }
        if (eocd == std::string::npos) return false;
        const size_t count = rd16(zip, eocd + 10);
        size_t p = rd32(zip, eocd + 16);
        for (size_t n = 0; n < count; ++n) {
            if (p + 46 > zip.size() || rd32(zip, p) != 0x02014b50u) return false;
            const uint32_t method = rd16(zip, p + 10);
            const uint32_t csize = rd32(zip, p + 20);
            const uint32_t nlen = rd16(zip, p + 28), xlen = rd16(zip, p + 30), clen = rd16(zip, p + 32);
            const uint32_t lho = rd32(zip, p + 42);
            if (p + 46 + nlen > zip.size()) return false;
            const std::string ename = zip.substr(p + 46, nlen);
            p += 46 + nlen + xlen + clen;
            if (ename != name) continue;
            if (lho + 30 > zip.size() || rd32(zip, lho) != 0x04034b50u) return false;
            const size_t data = lho + 30 + rd16(zip, lho + 26) + rd16(zip, lho + 28);
            if (data + csize > zip.size()) return false;
            const uint8_t* src = reinterpret_cast<const uint8_t*>(zip.data()) + data;
            if (method == 0) out.assign(reinterpret_cast<const char*>(src), csize);
            else if (method == 8) out = inflate_raw(src, csize);
            else return false;
            return true;
        }
    } catch (...) {}
    return false;
}

// ----------------------------------------------------------------------------
// html / xml -> text
// ----------------------------------------------------------------------------

inline bool is_block_tag(const std::string& t) {
    static const char* const names[] = {"p","div","br","li","ul","ol","tr","table","h1","h2","h3","h4","h5","h6",
                                        "section","article","header","footer","pre","blockquote","hr","title"};
    for (const char* n : names) if (t == n) return true;
    return false;
}

inline std::string html_to_text(const std::string& html) {
    std::string out;
    out.reserve(html.size() / 2);
    size_t i = 0;
    const std::string lc = lower_ascii(html);
    while (i < html.size()) {
        if (html[i] != '<') { out += html[i++]; continue; }
        if (html.compare(i, 4, "<!--") == 0) {
            const size_t e = html.find("-->", i + 4);
            i = e == std::string::npos ? html.size() : e + 3;
            continue;
        }
        const size_t gt = html.find('>', i + 1);
        if (gt == std::string::npos) break;
        size_t b = i + 1;
        if (b < gt && html[b] == '/') ++b;
        size_t e = b;
        while (e < gt && (std::isalnum(static_cast<unsigned char>(html[e])) || html[e] == '!')) ++e;
        const std::string tag = lc.substr(b, e - b);
        if ((tag == "script" || tag == "style") && html[i + 1] != '/') {
            const size_t close = lc.find("</" + tag, gt);
            const size_t cgt = close == std::string::npos ? std::string::npos : lc.find('>', close);
            i = cgt == std::string::npos ? html.size() : cgt + 1;
            continue;
        }
        if (is_block_tag(tag)) out += '\n'; else out += ' ';
        i = gt + 1;
    }
    return decode_entities(out);
}

// WordprocessingML (word/document.xml) -> text with one line per paragraph.
inline std::string docx_xml_to_text(const std::string& xml) {
    std::string out;
    size_t i = 0;
    while (i < xml.size()) {
        if (xml[i] != '<') { out += xml[i++]; continue; }
        const size_t gt = xml.find('>', i + 1);
        if (gt == std::string::npos) break;
        const std::string tag = xml.substr(i + 1, gt - i - 1);
        if (tag.compare(0, 6, "/w:p>") == 0 || tag == "/w:p") out += '\n';
        else if (tag.compare(0, 6, "w:tab/") == 0 || tag.compare(0, 5, "w:tab") == 0) out += '\t';
        else if (tag.compare(0, 4, "w:br") == 0 || tag.compare(0, 4, "w:cr") == 0) out += '\n';
        i = gt + 1;
    }
    return decode_entities(out);
}

// ----------------------------------------------------------------------------
// pdf (text-based PDFs with standard encodings; no OCR, no ToUnicode maps)
// ----------------------------------------------------------------------------

inline void pdf_text_from_content(const std::string& c, std::string& out) {
    size_t i = 0;
    auto flush_space = [&]() { if (!out.empty() && out.back() != '\n' && out.back() != ' ') out += ' '; };
    while (i < c.size()) {
        const char ch = c[i];
        if (ch == '(') {  // literal string
            std::string s;
            int depth = 1;
            ++i;
            while (i < c.size() && depth > 0) {
                char x = c[i++];
                if (x == '\\' && i < c.size()) {
                    char n = c[i++];
                    switch (n) {
                        case 'n': s += '\n'; break; case 'r': s += '\r'; break; case 't': s += '\t'; break;
                        case 'b': case 'f': break;
                        case '(': case ')': case '\\': s += n; break;
                        default:
                            if (n >= '0' && n <= '7') {
                                int v = n - '0';
                                for (int k = 0; k < 2 && i < c.size() && c[i] >= '0' && c[i] <= '7'; ++k) v = v * 8 + (c[i++] - '0');
                                s += static_cast<char>(v & 0xFF);
                            } else s += n;
                    }
                } else if (x == '(') { ++depth; s += x; }
                else if (x == ')') { if (--depth > 0) s += x; }
                else s += x;
            }
            if (s.size() >= 2 && static_cast<uint8_t>(s[0]) == 0xFE && static_cast<uint8_t>(s[1]) == 0xFF) {
                for (size_t k = 2; k + 1 < s.size(); k += 2)
                    append_utf8(out, (static_cast<uint8_t>(s[k]) << 8) | static_cast<uint8_t>(s[k + 1]));
            } else {
                for (unsigned char b : s) {  // Latin-1 -> UTF-8
                    if (b < 0x80) out += static_cast<char>(b); else append_utf8(out, b);
                }
            }
        } else if (ch == '[' || ch == ']') {
            ++i;
        } else if (std::isdigit(static_cast<unsigned char>(ch)) || ch == '-' || ch == '.') {
            // a number inside a TJ array: a big negative kerning is a word gap
            size_t j = i;
            while (j < c.size() && (std::isdigit(static_cast<unsigned char>(c[j])) || c[j] == '-' || c[j] == '.')) ++j;
            try { if (std::stod(c.substr(i, j - i)) < -200 && !out.empty() && out.back() != ' ') out += ' '; } catch (...) {}
            i = j;
        } else if (std::isalpha(static_cast<unsigned char>(ch)) || ch == '\'' || ch == '"' || ch == '*') {
            size_t j = i;
            while (j < c.size() && (std::isalpha(static_cast<unsigned char>(c[j])) || c[j] == '*' || c[j] == '\'' || c[j] == '"')) ++j;
            const std::string op = c.substr(i, j - i);
            if (op == "Td" || op == "TD" || op == "T*" || op == "'" || op == "\"" || op == "ET") { if (!out.empty() && out.back() != '\n') out += '\n'; }
            else if (op == "Tm") flush_space();
            i = j;
        } else {
            ++i;
        }
    }
}

// Returns false when nothing readable was found (scanned or custom-encoded PDFs).
inline bool pdf_to_text(const std::string& pdf, std::string& text) {
    std::string out;
    size_t pos = 0;
    int streams = 0;
    while ((pos = pdf.find("stream", pos)) != std::string::npos) {
        if (pos >= 3 && pdf.compare(pos - 3, 3, "end") == 0) { pos += 6; continue; }
        size_t data = pos + 6;
        if (data < pdf.size() && pdf[data] == '\r') ++data;
        if (data < pdf.size() && pdf[data] == '\n') ++data;
        const size_t end = pdf.find("endstream", data);
        if (end == std::string::npos) break;
        const size_t dict_start = pdf.rfind("obj", pos);
        const std::string dict = dict_start == std::string::npos ? "" : pdf.substr(dict_start, pos - dict_start);
        pos = end + 9;
        if (dict.find("/Image") != std::string::npos || dict.find("/FontFile") != std::string::npos ||
            dict.find("/XRef") != std::string::npos || dict.find("/ObjStm") != std::string::npos) continue;
        std::string content;
        if (dict.find("/FlateDecode") != std::string::npos) {
            try {
                content = inflate_zlib(reinterpret_cast<const uint8_t*>(pdf.data()) + data, end - data, 32u * 1024 * 1024);
            } catch (...) { continue; }
        } else if (dict.find("/Filter") == std::string::npos) {
            content = pdf.substr(data, end - data);
        } else continue;
        if (content.find("BT") == std::string::npos) continue;
        ++streams;
        pdf_text_from_content(content, out);
        out += "\n";
        if (out.size() > 32u * 1024 * 1024) break;
    }
    if (!streams) return false;
    size_t good = 0, letters = 0;
    for (unsigned char c : out) {
        if (c >= 0x80 || std::isalnum(c)) ++letters;
        if (c >= 0x80 || std::isprint(c) || c == '\n' || c == '\t') ++good;
    }
    if (out.size() < 20 || letters < out.size() / 4 || good < out.size() * 9 / 10) return false;
    text = std::move(out);
    return true;
}

// ----------------------------------------------------------------------------
// file -> text, chosen by extension
// ----------------------------------------------------------------------------

inline bool has_binary_bytes(const std::string& s) {
    const size_t n = std::min<size_t>(s.size(), 8000);
    for (size_t i = 0; i < n; ++i) if (s[i] == '\0') return true;
    return false;
}

inline bool is_rich_ext(const std::string& ext) {
    return ext == ".pdf" || ext == ".docx" || ext == ".html" || ext == ".htm" || ext == ".xhtml";
}

// raw = the bytes of the file. Fills `text` and returns true if the file should be indexed.
// `why` gets a short reason when the file is skipped for a format problem.
inline bool extract_text(const std::string& ext_in, const std::string& raw, std::string& text, std::string& why) {
    const std::string ext = lower_ascii(ext_in);
    if (ext == ".pdf") {
        if (!pdf_to_text(raw, text)) { why = "pdf has no extractable text"; return false; }
        return true;
    }
    if (ext == ".docx") {
        std::string xml;
        if (!zip_read_entry(raw, "word/document.xml", xml)) { why = "docx could not be read"; return false; }
        text = docx_xml_to_text(xml);
        return !text.empty();
    }
    if (ext == ".html" || ext == ".htm" || ext == ".xhtml") {
        if (has_binary_bytes(raw)) return false;
        text = html_to_text(raw);
        return !text.empty();
    }
    if (raw.empty() || has_binary_bytes(raw)) return false;
    text = raw;
    return true;
}

// ----------------------------------------------------------------------------
// .sweeksignore  (gitignore-like)
//
//   name          any file or folder called "name", at any depth
//   dir/          only folders
//   /path/x       anchored to the indexed folder
//   a/b           path relative to the indexed folder (contains a slash)
//   *.log         * = anything except "/",  ** = anything,  ? = one character
//   !pattern      bring back something an earlier rule excluded
//   # comment
// The last rule that matches wins. Built-in rules come first, so a user rule
// like "!build" can bring a default-skipped folder back.
// ----------------------------------------------------------------------------

inline bool glob_match(const char* p, const char* s) {
    for (; *p; ++p, ++s) {
        if (*p == '*') {
            const bool deep = p[1] == '*';
            while (*p == '*') ++p;
            if (!*p) return deep || !std::strchr(s, '/');
            for (; ; ++s) {
                if (glob_match(p, s)) return true;
                if (!*s || (!deep && *s == '/')) return false;
            }
        }
        if (!*s) return false;
        if (*p == '?') { if (*s == '/') return false; continue; }
        if (*p != *s) return false;
    }
    return !*s;
}

class IgnoreRules {
public:
    struct Rule { std::string pattern; bool dir_only = false, anchored = false, has_slash = false, negate = false; };

    void add_line(std::string line) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
        size_t st = 0;
        while (st < line.size() && (line[st] == ' ' || line[st] == '\t')) ++st;
        line = line.substr(st);
        if (line.empty() || line[0] == '#') return;
        Rule r;
        if (line[0] == '!') { r.negate = true; line.erase(0, 1); }
        if (!line.empty() && line.back() == '/') { r.dir_only = true; line.pop_back(); }
        if (!line.empty() && line[0] == '/') { r.anchored = true; line.erase(0, 1); }
        if (line.empty()) return;
        r.has_slash = line.find('/') != std::string::npos;
        r.pattern = line;
        m_rules.push_back(std::move(r));
    }

    void add_defaults() {
        for (const char* d : {".git/", "node_modules/", "build/", "dist/", "__pycache__/", ".venv/", "venv/",
                              ".idea/", ".vscode/", "target/", "bin/", "obj/",
                              ".obsidian/", ".trash/"}) add_line(d);
        for (const char* e : {"*.o", "*.so", "*.a", "*.dll", "*.exe", "*.png", "*.jpg", "*.jpeg", "*.gif", "*.webp",
                              "*.zip", "*.tar", "*.gz", "*.bz2", "*.xz", "*.7z", "*.mp3", "*.mp4", "*.mov",
                              "*.bin", "*.dylib", "*.class", "*.jar", "*.whl", "*.iso"}) add_line(e);
    }

    bool add_file(const std::string& path) {
        std::ifstream in(path);
        if (!in) return false;
        std::string line;
        while (std::getline(in, line)) add_line(line);
        return true;
    }

    // rel = path relative to the indexed folder, with "/" separators.
    bool ignored(const std::string& rel, bool is_dir) const {
        bool result = false;
        const size_t slash = rel.rfind('/');
        const std::string base = slash == std::string::npos ? rel : rel.substr(slash + 1);
        for (const auto& r : m_rules) {
            if (r.dir_only && !is_dir) continue;
            bool hit;
            if (r.has_slash || r.anchored) hit = glob_match(r.pattern.c_str(), rel.c_str());
            else hit = glob_match(r.pattern.c_str(), base.c_str());
            if (hit) result = !r.negate;
        }
        return result;
    }

private:
    std::vector<Rule> m_rules;
};

// ----------------------------------------------------------------------------
// structure-aware blocks for source code and markdown
// ----------------------------------------------------------------------------

inline bool is_code_ext(const std::string& e) {
    static const char* const exts[] = {".c",".cc",".cpp",".cxx",".h",".hpp",".hh",".java",".kt",".kts",".js",".jsx",".ts",
                                       ".tsx",".go",".rs",".py",".sh",".bash",".cs",".swift",".php",".rb",".lua",".dart",".scala"};
    for (const char* x : exts) if (e == x) return true;
    return false;
}

inline std::string file_ext_of(const std::string& id) {
    const size_t slash = id.find_last_of('/');
    const size_t dot = id.find_last_of('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return "";
    return lower_ascii(id.substr(dot));
}

inline bool starts_with(const std::string& s, size_t pos, const char* p) { return s.compare(pos, std::strlen(p), p) == 0; }

// Splits text at natural boundaries: markdown headings, or top-level definitions in code.
// Returns an empty list when the file type has no structure rule (use plain chunking then).
inline std::vector<std::string> structural_blocks(const std::string& id, const std::string& text) {
    const std::string ext = file_ext_of(id);
    const bool md = ext == ".md" || ext == ".markdown";
    const bool code = is_code_ext(ext);
    if (!md && !code) return {};
    const bool python = ext == ".py";

    std::vector<std::string> blocks;
    size_t block_start = 0, line_start = 0;
    bool prev_blank = true, prev_comment = false, prev_close = false, in_fence = false;
    bool first_line = true;
    while (line_start < text.size()) {
        size_t line_end = text.find('\n', line_start);
        if (line_end == std::string::npos) line_end = text.size();
        const std::string line = text.substr(line_start, line_end - line_start);
        const bool blank = line.find_first_not_of(" \t\r") == std::string::npos;
        bool boundary = false;
        if (md) {
            if (starts_with(line, 0, "```") || starts_with(line, 0, "~~~")) in_fence = !in_fence;
            boundary = !in_fence && !line.empty() && line[0] == '#';
        } else if (!blank && line[0] != ' ' && line[0] != '\t') {
            const char c0 = line[0];
            const bool closer = c0 == '}' || c0 == ')' || c0 == ']';
            const bool comment = starts_with(line, 0, "//") || c0 == '#' || c0 == '*' || starts_with(line, 0, "/*") || starts_with(line, 0, "\"\"\"");
            if (python) boundary = starts_with(line, 0, "def ") || starts_with(line, 0, "class ") ||
                                   starts_with(line, 0, "async def ") || c0 == '@';
            else boundary = !closer && (prev_blank || prev_close);
            if (comment && !python && prev_comment) boundary = false;
            if (prev_comment && !blank) boundary = false;
            prev_comment = comment;
            prev_close = closer;
        } else {
            prev_comment = false;
            prev_close = false;
        }
        if (boundary && !first_line && line_start > block_start) {
            blocks.push_back(text.substr(block_start, line_start - block_start));
            block_start = line_start;
        }
        prev_blank = blank;
        first_line = first_line && blank;
        line_start = line_end + 1;
    }
    if (block_start < text.size()) blocks.push_back(text.substr(block_start));
    return blocks;
}

}  // namespace sweeks_extract
