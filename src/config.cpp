#include "config.hpp"
#include "platform.hpp"

#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace z12rays {

namespace {

std::string trim(const std::string& s) {
    const auto a{s.find_first_not_of(" \t\r")};
    if (a == std::string::npos) return {};
    const auto b{s.find_last_not_of(" \t\r")};
    return s.substr(a, b - a + 1);
}

bool endsWith(const std::string& s, const std::string& suffix) {
    if (suffix.empty() || s.size() < suffix.size()) return false;
#ifdef _WIN32   // (Windows' file names ignore case)
    return std::equal(suffix.begin(), suffix.end(), s.end() - suffix.size(), [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); });
#else
    return s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
#endif
}

bool flag(const std::string& v) { return v == "1" || v == "true" || v == "on"; }

std::string exeName() {
    std::string name{plat::baseOf(plat::exePath())};
#ifdef _WIN32   // the program's name without ".exe": app= names it as on Linux (BeamNG.drive.x64), on both systems
    if (endsWith(name, ".exe")) name.resize(name.size() - 4);
#endif
    // Chromium/CEF helper processes of a game (its UI's GPU process, renderers: "--type=" on the command line) carry the
    // game's executable name but never render the game: the layer stays out of them
    for (const std::string& arg : plat::commandLine())
        if (arg.rfind("--type=", 0) == 0) return name + " (" + arg + ")";
    return name;
}

// Z12RAYS_LOG=<file>. Linux: the game's stderr is the main log, the file only when named. Windows (a game there has no console):
// %LOCALAPPDATA%\z12rays\z12rays.log by default, started afresh once it passes 8 MB
std::FILE* logFile() {
    static std::FILE* f{[]() -> std::FILE* {
        std::string p{plat::env("Z12RAYS_LOG")};
#ifdef _WIN32
        if (p.empty()) { plat::makeDirs(plat::configDir()); p = plat::configDir() + "z12rays.log"; }
#endif
        if (p.empty()) return nullptr;
        std::error_code ec;
        const auto size{std::filesystem::file_size(plat::path(p), ec)};
        return plat::fopen(p, !ec && size > (8u << 20) ? "w" : "a");
    }()};
    return f;
}

}   // namespace

void log(const char* fmt, ...) {
    char msg[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    std::fprintf(stderr, "Z12RAYS: %s\n", msg);
    if (std::FILE* f{logFile()}) {
        static std::mutex mu;
        std::lock_guard lk{mu};
        char when[32]{};
        const std::time_t t{std::time(nullptr)};
        if (const std::tm* tm{std::localtime(&t)}) std::strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", tm);
        std::fprintf(f, "[%s] [%d] Z12RAYS: %s\n", when, plat::processId(), msg);
        std::fflush(f);   // (each line at once: line buffering is not available everywhere)
    }
}

std::string configPath() { return plat::configDir() + "z12rays.conf"; }

Config loadConfig() {
    Config c;
    c.exe = exeName();
    std::vector<std::string> apps;
    std::ifstream f(plat::path(configPath()));
    std::string line;
    while (std::getline(f, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        const auto eq{line.find('=')};
        if (eq == std::string::npos) continue;
        const std::string key{trim(line.substr(0, eq))}, val{trim(line.substr(eq + 1))};
        if (key == "app") apps.push_back(val);
        else if (key == "rt_prepare") c.rtPrepare = flag(val);
        else if (key == "rt_forward") c.rtForward = flag(val);
        else if (key == "rt_module") c.rtModule = flag(val);
        else if (key == "capture") c.capture = static_cast<uint32_t>(plat::parseUnsigned(val));
    }
    c.enabled = std::any_of(apps.begin(), apps.end(), [&](const std::string& a) { return endsWith(c.exe, a); });
    if (const char* v{std::getenv("Z12RAYS_ENABLE")}; v && *v == '1') c.enabled = true;
    if (const char* v{std::getenv("Z12RAYS_DISABLE")}; v && *v == '1') c.enabled = false;
    return c;
}

}   // namespace z12rays
