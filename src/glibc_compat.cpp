// The game needs glibc 2.35; the C++ runtime linked into Z12RAYS's libraries (CMakeLists.txt: -static-libstdc++), when it was
// built against a newer glibc, calls two functions that glibc added later: arc4random (2.36, std::random_device) and
// __isoc23_strtoul (2.38, glibc's C23 strtoul, which it substitutes for strtoul in code built for C23 or with _GNU_SOURCE).
// These hidden definitions satisfy those calls inside the library, so the prebuilt libraries load on any system the game
// runs on (tools/make-dist.sh checks the symbol versions they still need).
#include <cstdint>   // (first: it brings glibc's features.h, which defines __GLIBC__)
#if defined(__linux__) && defined(__GLIBC__)
#include <sys/random.h>

extern "C" {
// the plain strtoul symbol (strtoul@GLIBC_2.2.5): the asm label skips the header's C23 redirect. (C23's version also takes
// a 0b prefix; nothing in the runtime parses binary)
unsigned long z12raysPlainStrtoul(const char* s, char** end, int base) __asm__("strtoul");

__attribute__((visibility("hidden"))) unsigned long __isoc23_strtoul(const char* s, char** end, int base) {
    return z12raysPlainStrtoul(s, end, base);
}

__attribute__((visibility("hidden"))) uint32_t arc4random(void) {
    uint32_t v{0};
    while (getrandom(&v, sizeof v, 0) != ssize_t(sizeof v)) {}   // (getrandom: glibc 2.25; blocks only before the kernel's pool is seeded)
    return v;
}
}
#endif
