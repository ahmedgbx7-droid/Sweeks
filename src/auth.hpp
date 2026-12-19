// Settings, tokens and roles, client tracking, failed-login limit.
#pragma once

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

static bool is_loopback(const std::string& host) {
    return host == "127.0.0.1" || host == "localhost" || host == "::1";
}
