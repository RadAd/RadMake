#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>

#include <cstdio>
#include <cstring>
#include <string>

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace {

HANDLE g_logFile = INVALID_HANDLE_VALUE;
SRWLOCK g_logLock = SRWLOCK_INIT;
SRWLOCK g_patchLock = SRWLOCK_INIT;
thread_local bool g_inHook = false;
char g_logPath[MAX_PATH] = {};
bool g_haveLogPath = false;

static void ensureLogOpen() {
    if (g_logFile != INVALID_HANDLE_VALUE || !g_haveLogPath) return;
    HANDLE h = CreateFileA(g_logPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    // benign race: only one handle wins
    HANDLE prev = (HANDLE)InterlockedCompareExchangePointer(&g_logFile, h, INVALID_HANDLE_VALUE);
    if (prev != INVALID_HANDLE_VALUE) CloseHandle(h);
}

void logLine(char kind, const char* path) {
    if (!path || !*path || !g_haveLogPath) return;
    if (g_inHook) return;
    g_inHook = true;
    ensureLogOpen();
    if (g_logFile == INVALID_HANDLE_VALUE) { g_inHook = false; return; }

    char buf[2048];
    int n = _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%c\t%s\r\n", kind, path);
    if (n > 0) {
        DWORD toWrite = static_cast<DWORD>(n);
        AcquireSRWLockExclusive(&g_logLock);
        SetFilePointer(g_logFile, 0, nullptr, FILE_END);
        DWORD written = 0;
        WriteFile(g_logFile, buf, toWrite, &written, nullptr);
        FlushFileBuffers(g_logFile);
        ReleaseSRWLockExclusive(&g_logLock);
    }
    g_inHook = false;
}

void logWide(char kind, const wchar_t* path) {
    if (!path || !*path) return;
    if (wcsncmp(path, L"\\\\.\\", 4) == 0) return; // device
    char mb[1024];
    int n = WideCharToMultiByte(CP_UTF8, 0, path, -1, mb, (int)sizeof(mb), nullptr, nullptr);
    if (n > 0) logLine(kind, mb);
}

void logAnsi(char kind, const char* path) {
    if (!path || !*path) return;
    if (_strnicmp(path, "\\\\.\\", 4) == 0) return;
    logLine(kind, path);
}

std::wstring selfPath() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetModuleFileNameW(reinterpret_cast<HMODULE>(&__ImageBase), buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return L"";
    return std::wstring(buf, n);
}

bool isWriteAccess(DWORD access, DWORD disposition) {
    if (access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA | DELETE)) return true;
    if (disposition == CREATE_ALWAYS || disposition == CREATE_NEW || disposition == TRUNCATE_EXISTING) return true;
    return false;
}

bool isReadAccess(DWORD access) {
    return (access & (GENERIC_READ | GENERIC_ALL | FILE_READ_DATA | FILE_EXECUTE)) != 0;
}

void logAccessW(const wchar_t* path, DWORD access, DWORD disposition) {
    if (!path) return;
    char kind = isWriteAccess(access, disposition) ? 'W' : (isReadAccess(access) ? 'R' : 'R');
    logWide(kind, path);
}

void logAccessA(const char* path, DWORD access, DWORD disposition) {
    if (!path) return;
    char kind = isWriteAccess(access, disposition) ? 'W' : (isReadAccess(access) ? 'R' : 'R');
    logAnsi(kind, path);
}

// ---- function pointers to real APIs ----
using CreateFileW_t    = HANDLE (WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using CreateFileA_t    = HANDLE (WINAPI*)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using CreateProcessW_t = BOOL   (WINAPI*)(LPCWSTR, LPWSTR, LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES, BOOL, DWORD, LPVOID, LPCWSTR, LPSTARTUPINFOW, LPPROCESS_INFORMATION);
using CreateProcessA_t = BOOL   (WINAPI*)(LPCSTR,  LPSTR,  LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES, BOOL, DWORD, LPVOID, LPCSTR,  LPSTARTUPINFOA,  LPPROCESS_INFORMATION);
using LoadLibraryW_t   = HMODULE(WINAPI*)(LPCWSTR);
using LoadLibraryA_t   = HMODULE(WINAPI*)(LPCSTR);
using LoadLibraryExW_t = HMODULE(WINAPI*)(LPCWSTR, HANDLE, DWORD);
using LoadLibraryExA_t = HMODULE(WINAPI*)(LPCSTR,  HANDLE, DWORD);

static CreateFileW_t    real_CreateFileW = nullptr;
static CreateFileA_t    real_CreateFileA = nullptr;
static CreateProcessW_t real_CreateProcessW = nullptr;
static CreateProcessA_t real_CreateProcessA = nullptr;
static LoadLibraryW_t   real_LoadLibraryW = nullptr;
static LoadLibraryA_t   real_LoadLibraryA = nullptr;
static LoadLibraryExW_t real_LoadLibraryExW = nullptr;
static LoadLibraryExA_t real_LoadLibraryExA = nullptr;

static bool injectIntoProcess(HANDLE process) {
    std::wstring dll = selfPath();
    if (dll.empty()) return false;
    size_t bytes = (dll.size() + 1) * sizeof(wchar_t);

    void* remote = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote) return false;
    if (!WriteProcessMemory(process, remote, dll.c_str(), bytes, nullptr)) {
        VirtualFreeEx(process, remote, 0, MEM_RELEASE);
        return false;
    }

    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    auto loadLib = reinterpret_cast<LPTHREAD_START_ROUTINE>(GetProcAddress(k32, "LoadLibraryW"));
    if (!loadLib) {
        VirtualFreeEx(process, remote, 0, MEM_RELEASE);
        return false;
    }

    HANDLE th = CreateRemoteThread(process, nullptr, 0, loadLib, remote, 0, nullptr);
    if (!th) {
        VirtualFreeEx(process, remote, 0, MEM_RELEASE);
        return false;
    }
    WaitForSingleObject(th, 5000);
    CloseHandle(th);
    // Intentionally leak remote memory (tiny, one per child process).
    return true;
}

// ---- hooks ----
HANDLE WINAPI hook_CreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa,
                               DWORD disp, DWORD flags, HANDLE templ) {
    HANDLE h = real_CreateFileW(name, access, share, sa, disp, flags, templ);
    if (h != INVALID_HANDLE_VALUE) logAccessW(name, access, disp);
    return h;
}

HANDLE WINAPI hook_CreateFileA(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa,
                               DWORD disp, DWORD flags, HANDLE templ) {
    HANDLE h = real_CreateFileA(name, access, share, sa, disp, flags, templ);
    if (h != INVALID_HANDLE_VALUE) logAccessA(name, access, disp);
    return h;
}

BOOL WINAPI hook_CreateProcessW(LPCWSTR app, LPWSTR cmd, LPSECURITY_ATTRIBUTES pa, LPSECURITY_ATTRIBUTES ta,
                                BOOL inherit, DWORD flags, LPVOID env, LPCWSTR dir,
                                LPSTARTUPINFOW si, LPPROCESS_INFORMATION pi) {
    BOOL suspended = (flags & CREATE_SUSPENDED) != 0;
    BOOL ok = real_CreateProcessW(app, cmd, pa, ta, inherit, flags | CREATE_SUSPENDED, env, dir, si, pi);
    if (!ok) return FALSE;
    injectIntoProcess(pi->hProcess);
    if (!suspended) ResumeThread(pi->hThread);
    return TRUE;
}

BOOL WINAPI hook_CreateProcessA(LPCSTR app, LPSTR cmd, LPSECURITY_ATTRIBUTES pa, LPSECURITY_ATTRIBUTES ta,
                                BOOL inherit, DWORD flags, LPVOID env, LPCSTR dir,
                                LPSTARTUPINFOA si, LPPROCESS_INFORMATION pi) {
    BOOL suspended = (flags & CREATE_SUSPENDED) != 0;
    BOOL ok = real_CreateProcessA(app, cmd, pa, ta, inherit, flags | CREATE_SUSPENDED, env, dir, si, pi);
    if (!ok) return FALSE;
    injectIntoProcess(pi->hProcess);
    if (!suspended) ResumeThread(pi->hThread);
    return TRUE;
}

static void patchLoadedModules();

HMODULE WINAPI hook_LoadLibraryW(LPCWSTR name) {
    HMODULE h = real_LoadLibraryW(name);
    if (h) patchLoadedModules();
    return h;
}
HMODULE WINAPI hook_LoadLibraryA(LPCSTR name) {
    HMODULE h = real_LoadLibraryA(name);
    if (h) patchLoadedModules();
    return h;
}
HMODULE WINAPI hook_LoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags) {
    HMODULE h = real_LoadLibraryExW(name, file, flags);
    if (h && !(flags & LOAD_LIBRARY_AS_DATAFILE) && !(flags & LOAD_LIBRARY_AS_IMAGE_RESOURCE)) patchLoadedModules();
    return h;
}
HMODULE WINAPI hook_LoadLibraryExA(LPCSTR name, HANDLE file, DWORD flags) {
    HMODULE h = real_LoadLibraryExA(name, file, flags);
    if (h && !(flags & LOAD_LIBRARY_AS_DATAFILE) && !(flags & LOAD_LIBRARY_AS_IMAGE_RESOURCE)) patchLoadedModules();
    return h;
}

struct Hook {
    const char* name;
    void* replacement;
    void* original; // resolved real function (from exports) for identity checks
};

static Hook g_hooks[] = {
    {"CreateFileW",    (void*)hook_CreateFileW,    nullptr},
    {"CreateFileA",    (void*)hook_CreateFileA,    nullptr},
    {"CreateProcessW", (void*)hook_CreateProcessW, nullptr},
    {"CreateProcessA", (void*)hook_CreateProcessA, nullptr},
    {"LoadLibraryW",   (void*)hook_LoadLibraryW,   nullptr},
    {"LoadLibraryA",   (void*)hook_LoadLibraryA,   nullptr},
    {"LoadLibraryExW", (void*)hook_LoadLibraryExW, nullptr},
    {"LoadLibraryExA", (void*)hook_LoadLibraryExA, nullptr},
};
static const size_t g_hookCount = sizeof(g_hooks) / sizeof(g_hooks[0]);

static void patchIatForModule(HMODULE mod) {
    if (!mod) return;
    auto base = reinterpret_cast<unsigned char*>(mod);
    auto dos = reinterpret_cast<PIMAGE_DOS_HEADER>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    auto nt = reinterpret_cast<PIMAGE_NT_HEADERS>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;

    auto& impDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (impDir.VirtualAddress == 0 || impDir.Size == 0) return;

    auto imp = reinterpret_cast<PIMAGE_IMPORT_DESCRIPTOR>(base + impDir.VirtualAddress);
    for (; imp->Name; ++imp) {
        auto thunk = reinterpret_cast<PIMAGE_THUNK_DATA>(base + imp->FirstThunk);
        auto origThunk = reinterpret_cast<PIMAGE_THUNK_DATA>(
            base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        for (; origThunk->u1.AddressOfData; ++origThunk, ++thunk) {
            if (IMAGE_SNAP_BY_ORDINAL(origThunk->u1.Ordinal)) continue;
            auto importByName = reinterpret_cast<PIMAGE_IMPORT_BY_NAME>(base + origThunk->u1.AddressOfData);
            const char* fnName = reinterpret_cast<const char*>(importByName->Name);

            for (size_t i = 0; i < g_hookCount; ++i) {
                if (strcmp(fnName, g_hooks[i].name) != 0) continue;

                void** slot = reinterpret_cast<void**>(&thunk->u1.Function);
                void* cur = *slot;
                if (cur == g_hooks[i].replacement) continue;
                // Patch if the slot points at the real function OR if it points to
                // a known export thunk (some imports resolve via kernel32.dll).
                if (g_hooks[i].original && cur != g_hooks[i].original) {
                    // still patch by name match - covers forwarded/imported variants
                }

                DWORD oldProt = 0;
                if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt)) {
                    if (!g_hooks[i].original) g_hooks[i].original = cur;
                    *slot = g_hooks[i].replacement;
                    DWORD tmp = 0;
                    VirtualProtect(slot, sizeof(void*), oldProt, &tmp);
                }
            }
        }
    }
}

static void patchLoadedModules() {
    AcquireSRWLockExclusive(&g_patchLock);

    // Avoid Toolhelp32Snapshot here: init() may run under loader lock (injected DLL).
    // Patch common modules; LoadLibrary hooks will patch newly loaded modules.
    patchIatForModule(GetModuleHandleW(nullptr));
    patchIatForModule(GetModuleHandleW(L"kernel32.dll"));
    patchIatForModule(GetModuleHandleW(L"kernelbase.dll"));
    patchIatForModule(GetModuleHandleW(L"ntdll.dll"));
    patchIatForModule(GetModuleHandleW(L"ucrtbase.dll"));
    patchIatForModule(GetModuleHandleW(L"msvcrt.dll"));

    ReleaseSRWLockExclusive(&g_patchLock);
}

static void init() {
    DWORD n = GetEnvironmentVariableA("RADMAKE_TRACE_LOG", g_logPath, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) { g_logPath[0] = '\0'; g_haveLogPath = false; return; } // not a traced process
    g_haveLogPath = true;

    // Resolve real functions from exports (prefer kernelbase where modern APIs live).
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    HMODULE kb  = GetModuleHandleW(L"kernelbase.dll");
    auto resolve = [&](const char* name) -> void* {
        void* p = kb ? (void*)GetProcAddress(kb, name) : nullptr;
        if (!p && k32) p = (void*)GetProcAddress(k32, name);
        return p;
    };

    real_CreateFileW    = (CreateFileW_t)resolve("CreateFileW");
    real_CreateFileA    = (CreateFileA_t)resolve("CreateFileA");
    real_CreateProcessW = (CreateProcessW_t)resolve("CreateProcessW");
    real_CreateProcessA = (CreateProcessA_t)resolve("CreateProcessA");
    real_LoadLibraryW   = (LoadLibraryW_t)resolve("LoadLibraryW");
    real_LoadLibraryA   = (LoadLibraryA_t)resolve("LoadLibraryA");
    real_LoadLibraryExW = (LoadLibraryExW_t)resolve("LoadLibraryExW");
    real_LoadLibraryExA = (LoadLibraryExA_t)resolve("LoadLibraryExA");

    // Fill hook table originals for identity checks.
    for (size_t i = 0; i < g_hookCount; ++i) {
        if (!g_hooks[i].original) g_hooks[i].original = resolve(g_hooks[i].name);
    }

    // Open lazily from hooks (avoids CreateFile during loader-lock-sensitive init).
    patchLoadedModules();
}

static void cleanup() {
    if (g_logFile != INVALID_HANDLE_VALUE) {
        CloseHandle(g_logFile);
        g_logFile = INVALID_HANDLE_VALUE;
    }
    g_haveLogPath = false;
    g_logPath[0] = '\0';
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID) {
    switch (reason) {
    case DLL_PROCESS_ATTACH:
        DisableThreadLibraryCalls(hinst);
        init();
        break;
    case DLL_PROCESS_DETACH:
        cleanup();
        break;
    default:
        break;
    }
    return TRUE;
}
