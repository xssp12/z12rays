// z12rays-dxc: dxc's command line, run by the game's own DirectX shader compiler. BeamNG.drive ships it with SPIR-V output (its
// Vulkan renderer compiles with it): BinLinux/libdxcompiler.so on Linux, Bin64\dxcompiler.dll on Windows. So the installers
// download no compiler.
//
//   z12rays-dxc [dxc arguments...] SOURCE -Fo OUTPUT      compile, as dxc would (errors and warnings to stderr)
//   z12rays-dxc --version                                 the compiler's version
//
// The compiler: Z12RAYS_DXCOMPILER (the library's full path), else libdxcompiler.so / dxcompiler.dll beside this program. Every
// argument except -Fo OUTPUT goes to the compiler unchanged, the source file's name included (it names the file in messages,
// and relative #includes resolve from its folder); the source is the last argument that is an existing file and not an option.
//
// The compiler's interfaces are declared here (no SDK header): the order of their methods is dxcapi.h's, on both systems a
// plain table of virtual functions (on Linux DXC's IUnknown has no virtual destructor either), strings are the system's
// wchar_t (2 bytes on Windows, 4 on Linux, as DXC's LPCWSTR there).
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#else
#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

// ---------------------------------------------------------------- the compiler's interfaces (dxcapi.h, in its method order)
// (a named namespace: in an anonymous one the compiler, seeing no class implement them, turns every call into a pure-virtual
// trap; the implementations are the library's)
namespace z12raysdxc {
struct Guid { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; };
using HR = int32_t;   // (HRESULT)
constexpr Guid kClsidCompiler{ 0x73e22d93, 0xe6ce, 0x47f3, { 0xb5, 0xbf, 0xf0, 0x66, 0x4f, 0x39, 0xc1, 0xb0 } };
constexpr Guid kClsidUtils{ 0x6245d6af, 0x66e0, 0x48fd, { 0x80, 0xb4, 0x4d, 0x27, 0x17, 0x96, 0x74, 0x8c } };   // (= CLSID_DxcLibrary)
constexpr Guid kIidBlob{ 0x8ba5fb08, 0x5195, 0x40e2, { 0xac, 0x58, 0x0d, 0x98, 0x9c, 0x3a, 0x01, 0x02 } };
constexpr Guid kIidBlobUtf8{ 0x3da636c9, 0xba71, 0x4024, { 0xa3, 0x01, 0x30, 0xcb, 0xf1, 0x25, 0x30, 0x5b } };
constexpr Guid kIidUtils{ 0x4605c4cb, 0x2019, 0x492a, { 0xad, 0xa4, 0x65, 0xf2, 0x0b, 0xb7, 0xd6, 0x7f } };
constexpr Guid kIidResult{ 0x58346cda, 0xdde7, 0x4497, { 0x94, 0x61, 0x6f, 0x87, 0xaf, 0x5e, 0x06, 0x59 } };
constexpr Guid kIidCompiler3{ 0x228b4687, 0x5a6a, 0x4730, { 0x90, 0x0c, 0x97, 0x02, 0xb2, 0x20, 0x3f, 0x54 } };
constexpr Guid kIidVersionInfo{ 0xb04f5b50, 0x2059, 0x4f12, { 0xa8, 0xff, 0xa1, 0xe0, 0xcd, 0xe1, 0xcc, 0x7e } };
constexpr uint32_t kOutObject{1}, kOutErrors{2}, kCpAcp{0};

struct Unknown {
    virtual HR QueryInterface(const Guid& iid, void** out) = 0;
    virtual unsigned long AddRef() = 0;
    virtual unsigned long Release() = 0;
};
struct Blob : Unknown {
    virtual void* GetBufferPointer() = 0;
    virtual size_t GetBufferSize() = 0;
};
struct BlobEncoding : Blob {
    virtual HR GetEncoding(int32_t* known, uint32_t* codePage) = 0;
};
struct IncludeHandler : Unknown {
    virtual HR LoadSource(const wchar_t* file, Blob** out) = 0;
};
struct Buffer { const void* ptr; size_t size; uint32_t encoding; };   // (DxcBuffer)
struct OperationResult : Unknown {
    virtual HR GetStatus(HR* status) = 0;
    virtual HR GetResult(Blob** out) = 0;
    virtual HR GetErrorBuffer(BlobEncoding** out) = 0;
};
struct Result : OperationResult {
    virtual int32_t HasOutput(uint32_t kind) = 0;
    virtual HR GetOutput(uint32_t kind, const Guid& iid, void** out, void** name) = 0;
    virtual uint32_t GetNumOutputs() = 0;
    virtual uint32_t GetOutputByIndex(uint32_t i) = 0;
    virtual uint32_t PrimaryOutput() = 0;
};
struct Compiler3 : Unknown {
    virtual HR Compile(const Buffer* source, const wchar_t** args, uint32_t argCount, IncludeHandler* includes, const Guid& iid, void** out) = 0;
    virtual HR Disassemble(const Buffer* object, const Guid& iid, void** out) = 0;
};
struct Utils : Unknown {
    virtual HR CreateBlobFromBlob() = 0;     // (unused: only its place in the table matters)
    virtual HR CreateBlobFromPinned() = 0;
    virtual HR MoveToBlob() = 0;
    virtual HR CreateBlob() = 0;
    virtual HR LoadFile(const wchar_t* file, uint32_t* codePage, BlobEncoding** out) = 0;
    virtual HR CreateReadOnlyStreamFromBlob() = 0;
    virtual HR CreateDefaultIncludeHandler(IncludeHandler** out) = 0;
};
struct VersionInfo : Unknown {
    virtual HR GetVersion(uint32_t* major, uint32_t* minor) = 0;
    virtual HR GetFlags(uint32_t* flags) = 0;
};
#ifdef _WIN32
using CreateInstance = HR (__stdcall*)(const Guid& clsid, const Guid& iid, void** out);
#else
using CreateInstance = HR (*)(const Guid& clsid, const Guid& iid, void** out);
#endif
bool ok(HR hr) { return hr >= 0; }

}   // namespace z12raysdxc

namespace {
using namespace z12raysdxc;

template <class T> struct Ref {   // (a reference, released at scope end)
    T* p{nullptr};
    ~Ref() { if (p) p->Release(); }
    void** put() { return reinterpret_cast<void**>(&p); }
    T* operator->() const { return p; }
};

// ---------------------------------------------------------------- the system: arguments, files, the library
#ifdef _WIN32
using Path = std::wstring;
std::vector<std::wstring> arguments(int, char**) {
    int n{0};
    wchar_t** w{CommandLineToArgvW(GetCommandLineW(), &n)};
    std::vector<std::wstring> a;
    if (w) { a.assign(w + 1, w + n); LocalFree(w); }
    return a;
}
std::wstring wide(const std::wstring& s) { return s; }
std::wstring envPath() {
    std::vector<wchar_t> b(32768);
    const DWORD n{GetEnvironmentVariableW(L"Z12RAYS_DXCOMPILER", b.data(), static_cast<DWORD>(b.size()))};
    return n && n < b.size() ? std::wstring(b.data(), n) : std::wstring();
}
std::wstring besideMe() {
    std::vector<wchar_t> b(32768);
    std::wstring p(b.data(), GetModuleFileNameW(nullptr, b.data(), static_cast<DWORD>(b.size())));
    const size_t s{p.find_last_of(L"\\/")};
    return (s == std::wstring::npos ? std::wstring(L".") : p.substr(0, s)) + L"\\dxcompiler.dll";
}
bool isFile(const std::wstring& p) {
    const DWORD a{GetFileAttributesW(p.c_str())};
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
std::FILE* openOut(const std::wstring& p) { return _wfopen(p.c_str(), L"wb"); }
void* loadLibrary(const std::wstring& p, std::string& err) {
    // (the altered search path: dxil.dll and anything else the compiler loads come from its own folder)
    HMODULE m{LoadLibraryExW(p.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)};
    if (!m) err = "error " + std::to_string(GetLastError());
    return reinterpret_cast<void*>(m);
}
void* symbol(void* lib, const char* name) { return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(lib), name)); }
std::string show(const std::wstring& p) {
    std::string s(WideCharToMultiByte(CP_UTF8, 0, p.c_str(), -1, nullptr, 0, nullptr, nullptr), '\0');
    WideCharToMultiByte(CP_UTF8, 0, p.c_str(), -1, s.data(), int(s.size()), nullptr, nullptr);
    if (!s.empty()) s.pop_back();
    return s;
}
#else
using Path = std::string;   // (UTF-8: the system's file names)
std::vector<std::string> arguments(int argc, char** argv) { return std::vector<std::string>(argv + 1, argv + argc); }
std::wstring wide(const std::string& s) {   // UTF-8 -> wchar_t (UTF-32), whatever the locale
    std::wstring w;
    for (size_t i{0}; i < s.size();) {
        const unsigned char c{static_cast<unsigned char>(s[i])};
        const size_t n{c < 0x80 ? 1u : (c >> 5) == 6 ? 2u : (c >> 4) == 14 ? 3u : (c >> 3) == 30 ? 4u : 1u};
        uint32_t cp{n == 1 ? c : n == 2 ? c & 0x1Fu : n == 3 ? c & 0x0Fu : c & 0x07u};
        for (size_t k{1}; k < n && i + k < s.size(); k++) cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3Fu);
        w.push_back(static_cast<wchar_t>(cp));
        i += n;
    }
    return w;
}
std::string envPath() { const char* e{std::getenv("Z12RAYS_DXCOMPILER")}; return e ? std::string(e) : std::string(); }
std::string besideMe() {
    std::vector<char> b(4096);
    const ssize_t n{readlink("/proc/self/exe", b.data(), b.size() - 1)};
    std::string p(b.data(), n > 0 ? size_t(n) : 0);
    const size_t s{p.find_last_of('/')};
    return (s == std::string::npos ? std::string(".") : p.substr(0, s)) + "/libdxcompiler.so";
}
bool isFile(const std::string& p) { struct stat st{}; return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode); }
std::FILE* openOut(const std::string& p) { return std::fopen(p.c_str(), "wb"); }
void* loadLibrary(const std::string& p, std::string& err) {
    void* l{dlopen(p.c_str(), RTLD_NOW | RTLD_LOCAL)};
    if (!l) { const char* e{dlerror()}; err = e ? e : "?"; }
    return l;
}
void* symbol(void* lib, const char* name) { return dlsym(lib, name); }
std::string show(const std::string& p) { return p; }
#endif

void writeBlob(Blob* b, std::FILE* f) {
    if (b && b->GetBufferSize()) std::fwrite(b->GetBufferPointer(), 1, b->GetBufferSize(), f);
}

}   // namespace

int main(int argc, char** argv) {
    std::vector<Path> args{arguments(argc, argv)};
    Path dll{envPath()};
    if (dll.empty()) dll = besideMe();
    std::string err;
    void* const lib{loadLibrary(dll, err)};
    if (!lib) { std::fprintf(stderr, "z12rays-dxc: cannot load %s (%s)\n", show(dll).c_str(), err.c_str()); return 2; }
    const auto create{reinterpret_cast<CreateInstance>(symbol(lib, "DxcCreateInstance"))};
    Ref<Compiler3> compiler;
    Ref<Utils> utils;
    if (!create || !ok(create(kClsidCompiler, kIidCompiler3, compiler.put())) || !ok(create(kClsidUtils, kIidUtils, utils.put()))) {
        std::fprintf(stderr, "z12rays-dxc: %s is not a usable DirectX shader compiler\n", show(dll).c_str());
        return 2;
    }

    if (args.size() == 1 && (wide(args[0]) == L"--version" || wide(args[0]) == L"-version")) {
        Ref<VersionInfo> vi;
        uint32_t major{0}, minor{0};
        if (ok(compiler->QueryInterface(kIidVersionInfo, vi.put()))) vi->GetVersion(&major, &minor);
        std::printf("dxcompiler %u.%u (%s)\n", major, minor, show(dll).c_str());
        return 0;
    }

    Path out;
    for (size_t i{0}; i < args.size(); i++) {
        if (wide(args[i]) == L"-Fo" && i + 1 < args.size()) { out = args[i + 1]; args.erase(args.begin() + i, args.begin() + i + 2); break; }
    }
    Path source;
    for (size_t i{args.size()}; i-- > 0;) {
        if (!args[i].empty() && args[i][0] != '-' && isFile(args[i])) { source = args[i]; break; }
    }
    if (source.empty() || out.empty()) {
        std::fprintf(stderr, "z12rays-dxc: usage: z12rays-dxc [dxc arguments] SOURCE -Fo OUTPUT (or --version)\n");
        return 2;
    }

    Ref<BlobEncoding> text;
    if (!ok(utils->LoadFile(wide(source).c_str(), nullptr, &text.p))) {
        std::fprintf(stderr, "z12rays-dxc: cannot read %s\n", show(source).c_str());
        return 1;
    }
    int32_t known{0};
    uint32_t codePage{kCpAcp};
    if (!ok(text->GetEncoding(&known, &codePage)) || !known) codePage = kCpAcp;
    const Buffer buf{ text->GetBufferPointer(), text->GetBufferSize(), codePage };
    Ref<IncludeHandler> includes;
    if (!ok(utils->CreateDefaultIncludeHandler(&includes.p))) { std::fprintf(stderr, "z12rays-dxc: no include handler\n"); return 2; }

    std::vector<std::wstring> wargs;
    for (const Path& a : args) wargs.push_back(wide(a));
    std::vector<const wchar_t*> argp;
    for (const std::wstring& a : wargs) argp.push_back(a.c_str());
    Ref<Result> result;
    if (!ok(compiler->Compile(&buf, argp.data(), static_cast<uint32_t>(argp.size()), includes.p, kIidResult, result.put()))) {
        std::fprintf(stderr, "z12rays-dxc: the compiler did not run\n");
        return 1;
    }
    Ref<Blob> messages;
    if (ok(result->GetOutput(kOutErrors, kIidBlobUtf8, messages.put(), nullptr))) writeBlob(messages.p, stderr);
    HR status{-1};
    result->GetStatus(&status);
    if (!ok(status)) return 1;
    Ref<Blob> object;
    if (!ok(result->GetOutput(kOutObject, kIidBlob, object.put(), nullptr)) || !object.p || !object->GetBufferSize()) {
        std::fprintf(stderr, "z12rays-dxc: no output\n");
        return 1;
    }
    std::FILE* f{openOut(out)};
    if (!f) { std::fprintf(stderr, "z12rays-dxc: cannot write %s\n", show(out).c_str()); return 1; }
    writeBlob(object.p, f);
    return std::fclose(f) == 0 ? 0 : 1;
}
