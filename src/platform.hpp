// Z12RAYS platform layer: the few things that differ between Linux and Windows (shared libraries, paths, the process name,
// file times, precise sleeps). Header-only, so the RT module uses the same code as the layer. Strings are UTF-8 on both
// platforms; on Windows they are converted to UTF-16 at the system calls.
#pragma once

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
// windows.h macros that collide with Z12RAYS's names (dispatch table members, local variables)
#undef CreateSemaphore
#undef CreateEvent
#undef near
#undef far
#undef MemoryBarrier
#undef GetObject
#undef ERROR
#else
#include <dlfcn.h>
#include <sys/resource.h>
#include <unistd.h>
#endif
#include "z12raysdefs.hpp"

namespace z12rays::plat {

// strtoul's job without the C library: glibc 2.38 and later redirect strtoul and sscanf to C23 versions, which a library
// built there would then require, and the game itself needs only glibc 2.35. Leading blanks and a '+' are skipped, base 16
// also takes a 0x prefix; 0 when there are no digits
inline uint64_t parseUnsigned(std::string_view s, int base = 10) {
    size_t i{0};
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) i++;
    if (i < s.size() && s[i] == '+') i++;
    if (base == 16 && s.size() - i >= 2 && s[i] == '0' && (s[i + 1] == 'x' || s[i + 1] == 'X')) i += 2;
    uint64_t v{0};
    std::from_chars(s.data() + i, s.data() + s.size(), v, base);
    return v;
}

#ifdef _WIN32
constexpr char kSep{'\\'};
constexpr const char* kLibPrefix{""};
constexpr const char* kLibSuffix{".dll"};

inline std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n{MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0)};
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}
inline std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n{WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr)};
    std::string s(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}
inline std::string env(const char* name) {
    const std::wstring wn{widen(name)};
    const DWORD n{GetEnvironmentVariableW(wn.c_str(), nullptr, 0)};
    if (n == 0) return {};
    std::wstring w(n, L'\0');
    const DWORD got{GetEnvironmentVariableW(wn.c_str(), w.data(), n)};
    w.resize(got);
    return narrow(w);
}
inline std::filesystem::path path(const std::string& s) { return std::filesystem::path(widen(s)); }
inline std::string str(const std::filesystem::path& p) { return narrow(p.wstring()); }
#else
constexpr char kSep{'/'};
constexpr const char* kLibPrefix{"lib"};
constexpr const char* kLibSuffix{".so"};

inline std::string env(const char* name) {
    const char* v{std::getenv(name)};
    return v ? std::string(v) : std::string();
}
inline std::filesystem::path path(const std::string& s) { return std::filesystem::path(s); }
inline std::string str(const std::filesystem::path& p) { return p.string(); }
#endif

// a shared library's file name: "z12rays-rt" -> libz12rays-rt.so / z12rays-rt.dll
inline std::string libName(const std::string& base) { return std::string(kLibPrefix) + base + kLibSuffix; }

// the directory part, with its trailing separator ("" when none)
inline std::string dirOf(const std::string& p) {
#ifdef _WIN32
    const auto s{p.find_last_of("/\\")};
#else
    const auto s{p.rfind('/')};
#endif
    return s == std::string::npos ? std::string() : p.substr(0, s + 1);
}
inline std::string baseOf(const std::string& p) {
#ifdef _WIN32
    const auto s{p.find_last_of("/\\")};
#else
    const auto s{p.rfind('/')};
#endif
    return s == std::string::npos ? p : p.substr(s + 1);
}

inline std::FILE* fopen(const std::string& p, const char* mode) {
#ifdef _WIN32
    return _wfopen(widen(p).c_str(), widen(mode).c_str());
#else
    return std::fopen(p.c_str(), mode);
#endif
}

inline bool exists(const std::string& p) {
    std::error_code ec;
    return std::filesystem::exists(path(p), ec);
}
inline bool makeDirs(const std::string& p) {
    std::error_code ec;
    std::filesystem::create_directories(path(p), ec);
    return std::filesystem::is_directory(path(p), ec);
}
// the automatic debug dumps in DIR beyond the newest KEEP: folders named like 20261129-143446 (local time, so they sort by
// age) holding only the dump's own files, whose reason.txt does not start with "requested" (a dump the player asked for is
// theirs). Returns how many were removed. Nothing else in DIR is touched
inline size_t pruneDumps(const std::string& dir, size_t keep) {
    std::error_code ec;
    std::vector<std::filesystem::path> autos;
    for (std::filesystem::directory_iterator it{path(dir), ec}, end; !ec && it != end; it.increment(ec)) {   // (no exceptions: the present thread)
        const std::filesystem::directory_entry& e{*it};
        const std::string n{e.path().filename().string()};
        bool stamp{n.size() == 15 && n[8] == '-'};
        for (size_t i = 0; stamp && i < n.size(); i++) if (i != 8 && (n[i] < '0' || n[i] > '9')) stamp = false;
        std::error_code ec2;
        if (!stamp || !e.is_directory(ec2) || e.is_symlink(ec2)) continue;
        bool ours{true};
        for (std::filesystem::directory_iterator f{e.path(), ec2}, fend; !ec2 && f != fend; f.increment(ec2)) {
            const std::string fn{f->path().filename().string()};
            if (fn != "telemetry.csv" && fn != "reason.txt") ours = false;
        }
        if (ec2) continue;
        char head[10]{};
        if (FILE* r{std::fopen((e.path() / "reason.txt").string().c_str(), "rb")}) { std::fread(head, 1, 9, r); std::fclose(r); }
        if (ours && std::string(head) != "requested") autos.push_back(e.path());
    }
    if (autos.size() <= keep) return 0;
    std::sort(autos.begin(), autos.end());
    size_t removed{0};
    for (size_t i = 0; i + keep < autos.size(); i++) {
        std::filesystem::remove(autos[i] / "telemetry.csv", ec);
        std::filesystem::remove(autos[i] / "reason.txt", ec);
        if (std::filesystem::remove(autos[i], ec)) removed++;
    }
    return removed;
}
inline bool copyFile(const std::string& from, const std::string& to) {
    std::error_code ec;
    std::filesystem::copy_file(path(from), path(to), std::filesystem::copy_options::overwrite_existing, ec);
    return !ec;
}
inline bool removeFile(const std::string& p) {
    std::error_code ec;
    return std::filesystem::remove(path(p), ec);
}
// replace `to` with `from` (a finished temporary file); Windows: the target is removed first (its rename does not replace)
inline bool renameFile(const std::string& from, const std::string& to) {
    std::error_code ec;
#ifdef _WIN32
    std::filesystem::remove(path(to), ec);
#endif
    std::filesystem::rename(path(from), path(to), ec);
    return !ec;
}
// the file's modification time in nanoseconds since 1970 (for change detection), -1 when it is missing
// (file_clock's own epoch is not 1970: libstdc++ counts from 2174, so its raw count is negative today)
inline int64_t mtime(const std::string& p) {
    std::error_code ec;
    const auto t{std::filesystem::last_write_time(path(p), ec)};
    if (ec) return -1;
    const auto sys{std::chrono::file_clock::to_sys(t)};
    return int64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(sys.time_since_epoch()).count());
}

inline int processId() {
#ifdef _WIN32
    return int(GetCurrentProcessId());
#else
    return int(getpid());
#endif
}

// the calling thread below the game's threads (background shader compiles must not take CPU time from its frames)
inline void lowerThreadPriority() {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#else
    setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), 10);   // (Linux: a thread's own nice value)
#endif
}

// the user's directories (with a trailing separator):
//   config  Linux $XDG_CONFIG_HOME/z12rays/ or ~/.config/z12rays/      Windows %LOCALAPPDATA%\z12rays\  (Z12RAYS_CONFIG_DIR overrides)
//   cache   Linux ~/.cache/                                    Windows %LOCALAPPDATA%\z12rays\cache\  (Z12RAYS's files go in z12rays-* below it)
inline std::string configDir() {
    if (std::string o{env("Z12RAYS_CONFIG_DIR")}; !o.empty()) return o.back() == kSep || o.back() == '/' ? o : o + kSep;
#ifdef _WIN32
    std::string base{env("LOCALAPPDATA")};
    if (base.empty()) base = env("USERPROFILE") + "\\AppData\\Local";
    return base + "\\z12rays\\";
#else
    const std::string xdg{env("XDG_CONFIG_HOME")};
    return xdg.empty() ? env("HOME") + "/.config/z12rays/" : xdg + "/z12rays/";
#endif
}
inline std::string cacheDir() {
#ifdef _WIN32
    std::string base{env("LOCALAPPDATA")};
    if (base.empty()) base = env("USERPROFILE") + "\\AppData\\Local";
    return base + "\\z12rays\\cache\\";
#else
    const std::string home{env("HOME")};
    return (home.empty() ? std::string("/tmp") : home) + "/.cache/";
#endif
}

// BeamNG.drive's user folder when the configuration names none (game_user_dir, which the installer writes): the game's
// default: Linux ~/.local/share/BeamNG/BeamNG.drive/current/, Windows %LOCALAPPDATA%\BeamNG\BeamNG.drive\current
inline std::string defaultGameUserDir() {
#ifdef _WIN32
    std::string base{env("LOCALAPPDATA")};
    if (base.empty()) base = env("USERPROFILE") + "\\AppData\\Local";
    return base + "\\BeamNG\\BeamNG.drive\\current\\";
#else
    const std::string home{env("HOME")};
    return home.empty() ? std::string() : home + "/.local/share/BeamNG/BeamNG.drive/current/";
#endif
}

// the full path of the library (or executable) holding `addr`
inline std::string modulePath(const void* addr) {
#ifdef _WIN32
    HMODULE m{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            static_cast<LPCWSTR>(addr), &m)) return {};
    std::wstring w(32768, L'\0');
    const DWORD n{GetModuleFileNameW(m, w.data(), DWORD(w.size()))};
    w.resize(n);
    return narrow(w);
#else
    Dl_info di{};
    if (!dladdr(addr, &di) || !di.dli_fname) return {};
    return di.dli_fname;
#endif
}

// this process's executable and its command line
inline std::string exePath() {
#ifdef _WIN32
    std::wstring w(32768, L'\0');
    const DWORD n{GetModuleFileNameW(nullptr, w.data(), DWORD(w.size()))};
    w.resize(n);
    return narrow(w);
#else
    char buf[4096];
    const ssize_t n{readlink("/proc/self/exe", buf, sizeof(buf) - 1)};
    if (n <= 0) return {};
    buf[n] = '\0';
    return buf;
#endif
}
inline std::vector<std::string> commandLine() {
    std::vector<std::string> args;
#ifdef _WIN32
    int n{0};
    if (LPWSTR* a{CommandLineToArgvW(GetCommandLineW(), &n)}) {
        for (int i = 0; i < n; i++) args.push_back(narrow(a[i]));
        LocalFree(a);
    }
#else
    if (std::FILE* f{std::fopen("/proc/self/cmdline", "rb")}) {
        std::string cur;
        for (int c; (c = std::fgetc(f)) != EOF;) {
            if (c == 0) { args.push_back(cur); cur.clear(); }
            else cur += char(c);
        }
        if (!cur.empty()) args.push_back(cur);
        std::fclose(f);
    }
#endif
    return args;
}

// shared libraries
inline void* libOpen(const std::string& p, bool global = false) {
#ifdef _WIN32
    (void)global;
    // (the library's own folder is searched for its dependencies)
    return reinterpret_cast<void*>(LoadLibraryExW(widen(p).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH));
#else
    return dlopen(p.c_str(), RTLD_NOW | (global ? RTLD_GLOBAL : RTLD_LOCAL));
#endif
}
inline void* libSym(void* lib, const char* name) {
#ifdef _WIN32
    return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(lib), name));
#else
    return dlsym(lib, name);
#endif
}
inline void libClose(void* lib) {
#ifdef _WIN32
    FreeLibrary(static_cast<HMODULE>(lib));
#else
    dlclose(lib);
#endif
}
inline std::string libError() {
#ifdef _WIN32
    const DWORD e{GetLastError()};
    wchar_t* msg{};
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, e, 0,
        reinterpret_cast<LPWSTR>(&msg), 0, nullptr);
    std::string s{msg ? narrow(msg) : std::string()};
    if (msg) LocalFree(msg);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    return "error " + std::to_string(e) + (s.empty() ? "" : ": " + s);
#else
    const char* e{dlerror()};
    return e ? e : "unknown error";
#endif
}


}   // namespace z12rays::plat
