// Environment, saved settings and startup helpers.
#pragma once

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
