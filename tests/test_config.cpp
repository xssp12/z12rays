// Config: the file's keys, the app matching by executable-name suffix, the defaults, and the environment overrides.
#include "config.hpp"
#include "platform.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

static int g_failed = 0;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); g_failed++; } } while (0)

static void write(const std::string& path, const char* text) {
    std::FILE* f{std::fopen(path.c_str(), "w")};
    if (!f) { std::perror(path.c_str()); std::exit(2); }
    std::fputs(text, f);
    std::fclose(f);
}

int main() {
    char tmpl[] = "/tmp/z12rays-test-config-XXXXXX";
    const char* dir{mkdtemp(tmpl)};
    if (!dir) { std::perror("mkdtemp"); return 2; }
    setenv("Z12RAYS_CONFIG_DIR", dir, 1);
    unsetenv("Z12RAYS_ENABLE");
    unsetenv("Z12RAYS_DISABLE");
    const std::string path{z12rays::configPath()};
    CHECK(path.rfind(dir, 0) == 0);
    const std::string exe{z12rays::plat::baseOf(z12rays::plat::exePath())};   // (this test's own executable name)

    {   // no file: off, with the defaults
        const z12rays::Config c{z12rays::loadConfig()};
        CHECK(!c.enabled && c.rtPrepare && c.rtForward && c.rtModule && c.capture == 0);
        CHECK(c.exe == exe);
    }
    write(path, ("# comment\n  app = " + exe.substr(2) + "  \nrt_forward=0\nrt_module = off\ncapture=12\nunknown_key=5\nnot a line\n").c_str());
    {   // a suffix of the executable name enables; keys parsed with spaces around them; unknown lines ignored
        const z12rays::Config c{z12rays::loadConfig()};
        CHECK(c.enabled && c.rtPrepare && !c.rtForward && !c.rtModule && c.capture == 12);
    }
    write(path, "app=SomeOtherGame.x64\nrt_prepare=false\n");
    {
        const z12rays::Config c{z12rays::loadConfig()};
        CHECK(!c.enabled && !c.rtPrepare);
        setenv("Z12RAYS_ENABLE", "1", 1);
        CHECK(z12rays::loadConfig().enabled);
        setenv("Z12RAYS_DISABLE", "1", 1);
        CHECK(!z12rays::loadConfig().enabled);   // (disable wins)
    }
    std::remove(path.c_str());
    rmdir(dir);
    {   // the number parser that replaces strtoul (plat::parseUnsigned): blanks, '+', base 16 with and without 0x, junk after
        using z12rays::plat::parseUnsigned;
        CHECK(parseUnsigned("42") == 42);
        CHECK(parseUnsigned("  7\n") == 7);
        CHECK(parseUnsigned("+3") == 3);
        CHECK(parseUnsigned("12abc") == 12);
        CHECK(parseUnsigned("") == 0 && parseUnsigned("x") == 0 && parseUnsigned("-1") == 0);
        CHECK(parseUnsigned("0x1F", 16) == 31 && parseUnsigned("1f", 16) == 31);
        CHECK(parseUnsigned("ffffffffffffffff", 16) == 0xffffffffffffffffull);
    }
    {   // the debug dump pruning (plat::pruneDumps): only automatic dump folders, the newest kept, requested and foreign ones untouched
        const std::string d{std::string(dir) + "/dumps"};
        z12rays::plat::makeDirs(d);
        for (int i = 0; i < 25; i++) {
            char n[512]; std::snprintf(n, sizeof n, "%s/20261129-1000%02d", d.c_str(), i);
            z12rays::plat::makeDirs(n);
            write(std::string(n) + "/telemetry.csv", "ms\n");
            write(std::string(n) + "/reason.txt", i == 0 ? "requested\nnote\n" : "sun flicker\n\n");
        }
        z12rays::plat::makeDirs(d + "/20261129-090000"); write(d + "/20261129-090000/reason.txt", "sun flicker\n"); write(d + "/20261129-090000/mine.txt", "x");   // (a foreign file inside)
        z12rays::plat::makeDirs(d + "/cap-run");   // (not a dump folder)
        CHECK(z12rays::plat::pruneDumps(d, 20) == 4);   // 24 automatic ones (the 25th is requested): the oldest 4 go
        CHECK(z12rays::plat::exists(d + "/20261129-100000"));    // requested: kept
        CHECK(!z12rays::plat::exists(d + "/20261129-100001") && !z12rays::plat::exists(d + "/20261129-100004"));
        CHECK(z12rays::plat::exists(d + "/20261129-100005") && z12rays::plat::exists(d + "/20261129-100024"));
        CHECK(z12rays::plat::exists(d + "/20261129-090000/mine.txt") && z12rays::plat::exists(d + "/cap-run"));
        CHECK(z12rays::plat::pruneDumps(d, 20) == 0);
    }
    { std::error_code ec; std::filesystem::remove_all(dir, ec); }   // (the test's own temporary folder)
    if (g_failed) { std::fprintf(stderr, "test_config: %d check(s) failed\n", g_failed); return 1; }
    std::puts("test_config: ok");
    return 0;
}
