#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <cstdio>
#include <cstring>
#include <share.h>
#include <string>

static DWORD findProcessByName(const wchar_t* targetName) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    DWORD pid = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, targetName) == 0) {
                pid = pe.th32ProcessID;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return pid;
}

static bool isModuleLoaded(DWORD pid, const wchar_t* dllBaseName) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE) return false;
    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    bool found = false;
    if (Module32FirstW(snap, &me)) {
        do {
            if (_wcsicmp(me.szModule, dllBaseName) == 0) {
                found = true;
                break;
            }
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    return found;
}

static bool injectDll(DWORD pid, const std::wstring& dllFullPath) {
    HANDLE hProc = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
                               PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ,
                               FALSE, pid);
    if (!hProc) {
        printf("[ERROR] OpenProcess(pid=%lu) failed: err=%lu (try running as Administrator if RA3 is elevated)\n",
               pid, GetLastError());
        return false;
    }

    size_t byteLen = (dllFullPath.size() + 1) * sizeof(wchar_t);
    void* remoteBuf = VirtualAllocEx(hProc, nullptr, byteLen, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remoteBuf) {
        printf("[ERROR] VirtualAllocEx failed: err=%lu\n", GetLastError());
        CloseHandle(hProc);
        return false;
    }

    if (!WriteProcessMemory(hProc, remoteBuf, dllFullPath.c_str(), byteLen, nullptr)) {
        printf("[ERROR] WriteProcessMemory failed: err=%lu\n", GetLastError());
        VirtualFreeEx(hProc, remoteBuf, 0, MEM_RELEASE);
        CloseHandle(hProc);
        return false;
    }

    HMODULE hKernel = GetModuleHandleW(L"kernel32.dll");
    auto pLoadLibraryW = reinterpret_cast<LPTHREAD_START_ROUTINE>(GetProcAddress(hKernel, "LoadLibraryW"));
    HANDLE hThread = CreateRemoteThread(hProc, nullptr, 0, pLoadLibraryW, remoteBuf, 0, nullptr);
    if (!hThread) {
        printf("[ERROR] CreateRemoteThread failed: err=%lu\n", GetLastError());
        VirtualFreeEx(hProc, remoteBuf, 0, MEM_RELEASE);
        CloseHandle(hProc);
        return false;
    }

    WaitForSingleObject(hThread, 5000);
    DWORD exitCode = 0;
    GetExitCodeThread(hThread, &exitCode);
    CloseHandle(hThread);
    VirtualFreeEx(hProc, remoteBuf, 0, MEM_RELEASE);
    CloseHandle(hProc);

    if (exitCode == 0) {
        printf("[ERROR] Remote LoadLibraryW returned NULL.\n");
        return false;
    }
    printf("[OK] Injected RA3RevoEngine.dll (HMODULE=0x%08lX) into pid=%lu\n", exitCode, pid);
    return true;
}

static void tailLogFile(const std::wstring& logPath, DWORD pid) {
    printf("[LIVE] Streaming %ls (Ctrl+C to detach monitor; game keeps running)...\n\n", logPath.c_str());
    long lastPos = 0;
    char buf[4096];

    while (true) {
        FILE* f = _wfsopen(logPath.c_str(), L"r", _SH_DENYNO);
        if (f) {
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            if (sz < lastPos) lastPos = 0; // truncated on new run
            if (sz > lastPos) {
                fseek(f, lastPos, SEEK_SET);
                size_t n = 0;
                while ((n = fread(buf, 1, sizeof(buf) - 1, f)) > 0) {
                    buf[n] = '\0';
                    fputs(buf, stdout);
                }
                fflush(stdout);
                lastPos = ftell(f);
            }
            fclose(f);
        }

        // Check if target process exited
        HANDLE hProc = OpenProcess(SYNCHRONIZE, FALSE, pid);
        if (!hProc) break;
        DWORD waitRes = WaitForSingleObject(hProc, 0);
        CloseHandle(hProc);
        if (waitRes == WAIT_OBJECT_0) {
            printf("\n[INFO] ra3_1.12.game exited.\n");
            break;
        }
        Sleep(400);
    }
}

int wmain(int argc, wchar_t** argv) {
    bool waitMode = false;
    bool noTail = false;
    for (int i = 1; i < argc; ++i) {
        if (_wcsicmp(argv[i], L"--wait") == 0) waitMode = true;
        if (_wcsicmp(argv[i], L"--no-tail") == 0) noTail = true;
    }

    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring dir(exePath);
    size_t slash = dir.find_last_of(L"\\/");
    dir = (slash == std::wstring::npos) ? L"." : dir.substr(0, slash);

    std::wstring dllPath = dir + L"\\RA3RevoEngine.dll";
    std::wstring logPath = dir + L"\\ra3revo_profile.log";

    if (GetFileAttributesW(dllPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        printf("[ERROR] Missing %ls\n", dllPath.c_str());
        return 1;
    }

    printf("=== RA3RevoEngine Local Injector & Live Profiler ===\n");
    DWORD pid = findProcessByName(L"ra3_1.12.game");
    if (pid == 0 && waitMode) {
        printf("[WAIT] Waiting for ra3_1.12.game to launch (start RA3 / Corona locally)...\n");
        while (pid == 0) {
            Sleep(500);
            pid = findProcessByName(L"ra3_1.12.game");
        }
        // Let Corona's loader finish initializing before attaching
        Sleep(1500);
    }
    if (pid == 0) {
        printf("[INFO] ra3_1.12.game is not running. Launch RA3/Corona first, or run with --wait\n");
        return 1;
    }

    if (isModuleLoaded(pid, L"RA3RevoEngine.dll")) {
        printf("[INFO] RA3RevoEngine.dll is already loaded in pid=%lu.\n", pid);
    } else {
        if (!injectDll(pid, dllPath)) return 1;
    }

    if (!noTail) {
        Sleep(300);
        tailLogFile(logPath, pid);
    }
    return 0;
}
