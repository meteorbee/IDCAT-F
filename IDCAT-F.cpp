// IDCAT-F: empties %TEMP%, Windows\Temp and Windows\Prefetch.
// MSVC:  cl /O2 /EHsc /std:c++17 IDCAT-F.cpp
// MinGW: g++ -O2 -std=c++17 -municode -static -s IDCAT-F.cpp -o IDCAT-F.exe -lshell32 -ladvapi32
#ifndef UNICODE
#define UNICODE
#define _UNICODE
#endif
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#ifdef _MSC_VER
#pragma comment(lib, "shell32.lib")
#endif

struct Dir {
    std::wstring path;
    Dir* parent;
    HANDLE lock = INVALID_HANDLE_VALUE; // stops the folder being swapped while we work
    std::atomic<int> pending{ 1 };        // itself + unfinished subfolders
};

std::vector<Dir*> work;
std::mutex m;
std::condition_variable cv;
int active = 0; // queued or in-progress folders
std::atomic<unsigned long long> files{ 0 }, bytes{ 0 }, skipped{ 0 };

void push(Dir* d) {
    { std::lock_guard<std::mutex> g(m); work.push_back(d); ++active; }
    cv.notify_one();
}

// Drop one reference; remove folders once everything inside is done.
void finish(Dir* d) {
    while (d && --d->pending == 0) {
        Dir* parent = d->parent;
        if (d->lock != INVALID_HANDLE_VALUE) CloseHandle(d->lock);
        if (parent) RemoveDirectoryW(d->path.c_str()); // never remove the roots
        delete d;
        d = parent;
    }
}

void removeFile(const std::wstring& p, const WIN32_FIND_DATAW& f) {
    bool ok = DeleteFileW(p.c_str());
    if (!ok && (f.dwFileAttributes & FILE_ATTRIBUTE_READONLY)) {
        SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
        ok = DeleteFileW(p.c_str());
    }
    if (ok) {
        ++files;
        bytes += (static_cast<unsigned long long>(f.nFileSizeHigh) << 32) | f.nFileSizeLow;
    }
    else ++skipped; // usually in use: leave it
}

void clean(Dir* d) {
    d->lock = CreateFileW(d->path.c_str(), FILE_LIST_DIRECTORY,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    BY_HANDLE_FILE_INFORMATION info;
    // Never follow junctions or symlinks: they can point at real data.
    if (d->lock == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(d->lock, &info) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        ++skipped;
        return;
    }
    WIN32_FIND_DATAW f;
    HANDLE h = FindFirstFileExW((d->path + L"\\*").c_str(), FindExInfoBasic, &f,
        FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!wcscmp(f.cFileName, L".") || !wcscmp(f.cFileName, L"..")) continue;
        std::wstring p = d->path + L"\\" + f.cFileName;
        bool isDir = f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
        bool isLink = f.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT;
        if (isDir && isLink) {
            if (!RemoveDirectoryW(p.c_str())) ++skipped; // removes the link only
        }
        else if (isDir) {
            ++d->pending;
            push(new Dir{ p, d });
        }
        else removeFile(p, f);
    } while (FindNextFileW(h, &f));
    FindClose(h);
}

void worker() {
    for (;;) {
        Dir* d;
        {
            std::unique_lock<std::mutex> g(m);
            cv.wait(g, [] { return !work.empty() || active == 0; });
            if (work.empty()) return;
            d = work.back(); // depth-first keeps few handles open
            work.pop_back();
        }
        clean(d);
        finish(d);
        std::lock_guard<std::mutex> g(m);
        if (--active == 0) cv.notify_all();
    }
}

// Refuse anything that isn't clearly a temp/prefetch folder (e.g. TEMP=C:\).
bool safeRoot(std::wstring p) {
    for (auto& c : p) c = towlower(c);
    p += L"\\";
    return p.find(L"\\temp\\") != std::wstring::npos ||
        p.find(L"\\tmp\\") != std::wstring::npos ||
        p.find(L"\\prefetch\\") != std::wstring::npos;
}

void addRoot(std::wstring p, std::vector<std::wstring>& roots) {
    wchar_t full[32768];
    DWORD n = GetLongPathNameW(p.c_str(), full, 32768);
    if (n && n < 32768) p = full;
    while (!p.empty() && p.back() == L'\\') p.pop_back();
    if (!safeRoot(p)) { wprintf(L"Skipping unsafe path: %ls\n", p.c_str()); return; }
    for (auto& r : roots) if (!_wcsicmp(r.c_str(), p.c_str())) return;
    roots.push_back(p);
}

int wmain(int argc, wchar_t** argv) {
    SetConsoleTitleW(L"IDCAT-F");
    bool quiet = argc > 1 && !wcscmp(argv[1], L"/quiet");

    if (!IsUserAnAdmin()) {
        wchar_t exe[32768];
        GetModuleFileNameW(nullptr, exe, 32768);
        auto r = ShellExecuteW(nullptr, L"runas", exe, quiet ? L"/quiet" : nullptr,
            nullptr, SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(r) > 32) return 0;
        wprintf(L"No admin rights: system folders may be skipped.\n");
    }

    std::vector<std::wstring> roots;
    wchar_t buf[MAX_PATH + 1];
    if (GetTempPathW(MAX_PATH + 1, buf)) addRoot(buf, roots);
    if (GetSystemWindowsDirectoryW(buf, MAX_PATH)) {
        std::wstring win = buf;
        addRoot(win + L"\\Temp", roots);
        addRoot(win + L"\\Prefetch", roots);
    }

    auto start = std::chrono::steady_clock::now();
    for (auto& r : roots) push(new Dir{ L"\\\\?\\" + r, nullptr }); // long path support

    unsigned n = std::max(4u, std::min(16u, std::thread::hardware_concurrency()));
    std::vector<std::thread> pool;
    for (unsigned i = 0; i < n; ++i) pool.emplace_back(worker);
    for (auto& t : pool) t.join();

    wprintf(L"Deleted %llu files (%.1f MB) in %.3f ms. Skipped %llu items.\n",
        files.load(), bytes.load() / 1048576.0,
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(), skipped.load());
    if (!quiet) { wprintf(L"Press Enter to close..."); getwchar(); }
    return 0;
}