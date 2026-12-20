// Sweeks - MCP RAG server (BM25 + chunking + persistence).
// One translation unit: the headers below are included in dependency order.

#include "common.hpp"
#include "util.hpp"
#include "text.hpp"
#include "bm25.hpp"
#include "store.hpp"
#include "mcp.hpp"
#include "auth.hpp"
#include "terminal.hpp"
#include "sync.hpp"
#include "config.hpp"
#include "tunnel.hpp"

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

// SIGINT/SIGTERM/SIGHUP: fsync the log, then die the normal way. (Starting the
// public link installs its own handler, which does the same and stops the tunnel.)
static void on_stop_signal(int sig) {
    store_fsync_from_signal();
    std::signal(sig, SIG_DFL);
    ::raise(sig);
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
    std::signal(SIGINT, on_stop_signal);
    std::signal(SIGTERM, on_stop_signal);
    std::signal(SIGHUP, on_stop_signal);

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
            // Every change is already written; "save" forces it to disk and tidies the log.
            g_store.sync();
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
