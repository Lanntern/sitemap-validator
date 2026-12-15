#pragma once
#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>
#include <filesystem>
#include <cstddef>
#include <string_view>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace win {
[[noreturn]] inline void fail(const char* operation) {
    throw std::runtime_error(std::string(operation) + " (Windows error " + std::to_string(GetLastError()) + ")");
}

class Handle {
    HANDLE value = nullptr;
public:
    Handle() = default;
    explicit Handle(HANDLE value) : value(value == INVALID_HANDLE_VALUE ? nullptr : value) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : value(std::exchange(other.value, nullptr)) {}
    Handle& operator=(Handle&& other) noexcept {
        if (this != &other) {
            reset();
            value = std::exchange(other.value, nullptr);
        }
        return *this;
    }
    ~Handle() { reset(); }
    void reset() noexcept { if (value) CloseHandle(std::exchange(value, nullptr)); }
    HANDLE get() const noexcept { return value; }
    explicit operator bool() const noexcept { return value != nullptr; }
};

inline std::wstring wide(std::string_view input) {
    if (input.empty()) return {};
    auto size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, input.data(), static_cast<int>(input.size()), nullptr, 0);
    if (!size) fail("Cannot decode UTF-8");
    std::wstring value(size, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, input.data(), static_cast<int>(input.size()), value.data(), size);
    return value;
}

inline std::string utf8(std::wstring_view input) {
    if (input.empty()) return {};
    auto size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, input.data(), static_cast<int>(input.size()), nullptr, 0, nullptr, nullptr);
    if (!size) fail("Cannot encode UTF-8");
    std::string value(size, '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, input.data(), static_cast<int>(input.size()), value.data(), size, nullptr, nullptr);
    return value;
}

inline std::wstring quote(std::wstring_view argument) {
    std::wstring quoted = L"\"";
    size_t slash = 0;
    for (auto ch : argument) {
        if (ch == L'\\') { ++slash; continue; }
        quoted.append(ch == L'"' ? 2 * slash + 1 : slash, L'\\');
        slash = 0;
        quoted += ch;
    }
    quoted.append(2 * slash, L'\\');
    return quoted + L'"';
}

inline std::pair<Handle, Handle> pipe(bool child_reads) {
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    HANDLE read, write;
    if (!CreatePipe(&read, &write, &security, 65536)) fail("Cannot create child pipe");
    std::pair<Handle, Handle> ends{Handle(read), Handle(write)};
    if (!SetHandleInformation(child_reads ? write : read, HANDLE_FLAG_INHERIT, 0)) fail("Cannot protect parent pipe");
    return ends;
}

inline Handle file(const std::filesystem::path& path, DWORD access, DWORD creation) {
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    Handle result(CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE, &security,
                              creation, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!result) fail("Cannot open child stream");
    return result;
}

class Process {
    Handle job, process;
public:
    Process() = default;
    Process(Process&&) = default;
    Process& operator=(Process&&) = default;
    static Process launch(const std::vector<std::wstring>& args, const Handle& input, const Handle& output,
                          const Handle& error, std::initializer_list<HANDLE> extra = {},
                          const std::vector<std::pair<std::wstring,std::wstring>>& secrets = {}) {
        std::vector<HANDLE> inherited{input.get()};
        if (output.get() != input.get()) inherited.push_back(output.get());
        if (error.get() != input.get() && error.get() != output.get()) inherited.push_back(error.get());
        inherited.insert(inherited.end(), extra.begin(), extra.end());
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        std::vector<std::max_align_t> memory((bytes + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
        auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(memory.data());
        if (!InitializeProcThreadAttributeList(attributes, 1, 0, &bytes)) fail("Cannot initialize child attributes");
        struct Cleanup {
            LPPROC_THREAD_ATTRIBUTE_LIST attributes;
            ~Cleanup() { DeleteProcThreadAttributeList(attributes); }
        } cleanup{attributes};
        if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited.data(),
                                       sizeof(HANDLE) * inherited.size(), nullptr, nullptr)) fail("Cannot assign child handles");

        Process result;
        result.job = Handle(CreateJobObjectW(nullptr, nullptr));
        if (!result.job) fail("Cannot create child job");
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(result.job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
            fail("Cannot set child job lifetime");

        std::wstring command;
        for (const auto& arg : args) {
            if (!command.empty()) command += L' ';
            command += quote(arg);
        }
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdInput = input.get();
        startup.StartupInfo.hStdOutput = output.get();
        startup.StartupInfo.hStdError = error.get();
        startup.lpAttributeList = attributes;
        struct Environment {
            wchar_t* block = GetEnvironmentStringsW();
            ~Environment() { if (block) FreeEnvironmentStringsW(block); }
        } parent;
        if (!parent.block) fail("Cannot read the child environment");
        std::vector<wchar_t> environment;
        for (auto entry = parent.block; *entry;) {
            const std::wstring_view value(entry);
            const auto confidential = [&](const wchar_t* prefix) {
                const std::wstring_view key(prefix);
                return value.size() >= key.size() &&
                       CompareStringOrdinal(value.data(), static_cast<int>(key.size()), prefix,
                                            static_cast<int>(key.size()), TRUE) == CSTR_EQUAL;
            };
            if (!confidential(L"SITE_AUDIT_GSC_TOKEN=") && !confidential(L"SITE_AUDIT_CRUX_KEY=") &&
                !confidential(L"SITE_AUDIT_PAGESPEED_KEY="))
                environment.insert(environment.end(), entry, entry + value.size() + 1);
            entry += value.size() + 1;
        }
        if (!secrets.empty()) {
            std::vector<std::wstring> entries;
            for (size_t i=0;i<environment.size();) {
                entries.emplace_back(environment.data()+i);
                i+=entries.back().size()+1;
            }
            for (const auto& [key,value]:secrets) entries.push_back(key+L"="+value);
            std::ranges::sort(entries,[](const auto& a,const auto& b){return _wcsicmp(a.c_str(),b.c_str())<0;});
            environment.clear();
            for (auto& entry:entries) {
                environment.insert(environment.end(),entry.begin(),entry.end());
                environment.push_back(L'\0');
                SecureZeroMemory(entry.data(),entry.size()*sizeof(wchar_t));
            }
        }
        struct WipeEnvironment {
            std::vector<wchar_t>& block;
            ~WipeEnvironment() { SecureZeroMemory(block.data(),block.size()*sizeof(wchar_t)); }
        } wipe{environment};
        if (environment.empty()) environment.push_back(L'\0');
        environment.push_back(L'\0');
        PROCESS_INFORMATION info{};
        if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                            CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT,
                            environment.data(), nullptr, &startup.StartupInfo, &info)) fail("Cannot start child process");
        result.process = Handle(info.hProcess);
        Handle thread(info.hThread);
        if (!AssignProcessToJobObject(result.job.get(), result.process.get()) ||
            ResumeThread(thread.get()) == static_cast<DWORD>(-1)) {
            const auto code = GetLastError();
            TerminateProcess(result.process.get(), 2);
            SetLastError(code);
            fail("Cannot run child in its job");
        }
        return result;
    }

    bool finished() const { return WaitForSingleObject(process.get(), 0) == WAIT_OBJECT_0; }
    DWORD wait() const {
        if (WaitForSingleObject(process.get(), INFINITE) != WAIT_OBJECT_0) fail("Cannot wait for child");
        DWORD code;
        if (!GetExitCodeProcess(process.get(), &code)) fail("Cannot read child exit status");
        return code;
    }
    void cancel() const {
        if (!TerminateJobObject(job.get(), 2)) fail("Cannot cancel child job");
    }
};

inline std::filesystem::path temporary_directory(const std::filesystem::path& parent) {
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
        LARGE_INTEGER counter;
        QueryPerformanceCounter(&counter);
        auto candidate = parent / (L"scan-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                                   std::to_wstring(counter.QuadPart) + L"-" + std::to_wstring(attempt));
        if (std::filesystem::create_directory(candidate)) return candidate;
    }
    throw std::runtime_error("Cannot create a unique local directory");
}
}
#endif
