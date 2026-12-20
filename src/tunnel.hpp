// Public links: Cloudflare quick/named tunnel and ngrok.
#pragma once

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
    store_fsync_from_signal();  // get the last changes onto disk before leaving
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
