// The terminal control panel and terminal helpers.
#pragma once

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
