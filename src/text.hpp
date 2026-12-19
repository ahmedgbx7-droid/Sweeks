// UTF-8 decoding and Arabic normalization / stemming.
#pragma once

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
