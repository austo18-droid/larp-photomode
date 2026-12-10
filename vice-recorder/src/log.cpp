#include "log.h"

#include <Windows.h>

#include <cstdio>
#include <mutex>
#include <share.h>

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace vice::log
{
    std::wstring ModuleFolder()
    {
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(reinterpret_cast<HMODULE>(&__ImageBase), path, MAX_PATH);
        std::wstring dir(path);
        return dir.substr(0, dir.find_last_of(L"\\/") + 1);
    }

    void Line(const std::string& text)
    {
        static std::mutex lock;
        static FILE* file = nullptr;
        std::lock_guard<std::mutex> guard(lock);
        if (!file)
            file = _wfsopen((ModuleFolder() + L"ViceRecorder.log").c_str(), L"w", _SH_DENYNO); // readable while the game runs
        if (!file)
            return;
        std::fprintf(file, "[%llu] %s\n", static_cast<unsigned long long>(GetTickCount64()), text.c_str());
        std::fflush(file);
    }
}
