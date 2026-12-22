#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <filesystem>
#include <string>
#include <windows.h>

inline std::filesystem::path ModuleDirectory(HMODULE module) {
    wchar_t path[32768]{};
    auto n = GetModuleFileNameW(module, path, ARRAYSIZE(path));
    if (!n || n == ARRAYSIZE(path))
        return {};
    return std::filesystem::path(path).parent_path();
}
// ConanSandbox\Saved\Config\WindowsServer, worked out from the DLL's folder (ConanSandbox\Binaries\Win64). Hosts
// usually let server owners edit files there even when the Binaries folder is locked.
inline std::filesystem::path ServerConfigDirectory(const std::filesystem::path &directory) {
    return directory.parent_path().parent_path() / L"Saved" / L"Config" / L"WindowsServer";
}
inline bool Disabled(const std::filesystem::path &directory) {
    wchar_t value[8]{};
    auto present = [](const std::filesystem::path &folder) {
        return GetFileAttributesW((folder / L"ConanPublicServerImprovements.disabled").c_str()) !=
               INVALID_FILE_ATTRIBUTES;
    };
    return (GetEnvironmentVariableW(L"CONAN_IMPROVEMENTS_DISABLED", value, ARRAYSIZE(value)) && value[0] == L'1') ||
           present(directory) || present(ServerConfigDirectory(directory));
}
inline void Log(const std::filesystem::path &directory, const char *file, const std::string &message) {
    auto handle = CreateFileW((directory / file).c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return;
    SYSTEMTIME time{};
    GetSystemTime(&time);
    char prefix[100]{};
    sprintf_s(prefix, "%04u-%02u-%02uT%02u:%02u:%02uZ pid=%lu ", time.wYear, time.wMonth, time.wDay, time.wHour,
              time.wMinute, time.wSecond, GetCurrentProcessId());
    auto line = std::string(prefix) + message + "\r\n";
    DWORD written{};
    WriteFile(handle, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
    CloseHandle(handle);
}
