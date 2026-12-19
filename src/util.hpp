// Small helpers: strings, files, tokens, time.
#pragma once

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
