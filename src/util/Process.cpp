// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT

#include "util/Process.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <thread>
#include <vector>

#include "slang/util/ScopeGuard.h"

#ifdef _WIN32
#    ifndef NOMINMAX
#        define NOMINMAX
#    endif
#    include <io.h>
#    include <windows.h>
#elif !defined(__wasi__)
#    include <cerrno>
#    include <csignal>
#    include <spawn.h>
#    include <sys/stat.h>
#    include <sys/wait.h>
#    include <unistd.h>
extern char** environ;
#endif

std::optional<server::ProcessResult> server::runProcess(std::span<const std::string> arguments,
                                                        std::string_view input,
                                                        const ProcessOptions& options) {
#ifdef __wasi__
    return std::nullopt;
#else
    if (arguments.empty())
        return std::nullopt;
    for (const auto& argument : arguments) {
        if (argument.find('\0') != std::string::npos)
            return std::nullopt;
    }

    // File-backed streams avoid pipe deadlocks when both input and output are large.
    auto closeFile = [](FILE* file) { std::fclose(file); };
    std::unique_ptr<FILE, decltype(closeFile)> in(std::tmpfile(), closeFile);
    std::unique_ptr<FILE, decltype(closeFile)> out(std::tmpfile(), closeFile);
    std::unique_ptr<FILE, decltype(closeFile)> err(std::tmpfile(), closeFile);
    if (!in || !out || !err ||
        (!input.empty() && std::fwrite(input.data(), 1, input.size(), in.get()) != input.size()) ||
        std::fseek(in.get(), 0, SEEK_SET) != 0)
        return std::nullopt;

    const auto start = std::chrono::steady_clock::now();
    auto stopReason = [&](uint64_t outputSize) {
        if (options.timeout.count() > 0 &&
            std::chrono::steady_clock::now() - start >= options.timeout)
            return ProcessStop::Timeout;
        if (options.cancelled && options.cancelled())
            return ProcessStop::Cancelled;
        if (options.maxOutput > 0 && outputSize > options.maxOutput)
            return ProcessStop::OutputLimit;
        return ProcessStop::None;
    };
    auto stopped = ProcessStop::None;
    // Poll interval while waiting on the process, backing off to 10ms.
    auto delay = std::chrono::milliseconds(1);

    int exitCode;
#    ifdef _WIN32
    std::wstring command;
    for (const auto& argument : arguments) {
        if (!command.empty())
            command += L' ';
        command += L'"';
        size_t backslashes = 0;
        for (auto ch : std::filesystem::path(argument).wstring()) {
            if (ch == L'\\') {
                ++backslashes;
                continue;
            }
            command.append(ch == L'"' ? backslashes * 2 + 1 : backslashes, L'\\');
            command += ch;
            backslashes = 0;
        }
        command.append(backslashes * 2, L'\\');
        command += L'"';
    }
    auto stdinHandle = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(in.get())));
    auto stdoutHandle = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(out.get())));
    auto stderrHandle = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(err.get())));
    if (!SetHandleInformation(stdinHandle, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) ||
        !SetHandleInformation(stdoutHandle, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) ||
        !SetHandleInformation(stderrHandle, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT))
        return std::nullopt;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = stdinHandle;
    startup.hStdOutput = stdoutHandle;
    startup.hStdError = stderrHandle;
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                        nullptr, &startup, &process))
        return std::nullopt;
    slang::ScopeGuard closeProcess([&] {
        CloseHandle(process.hProcess);
        CloseHandle(process.hThread);
    });
    while (true) {
        auto wait = WaitForSingleObject(process.hProcess, static_cast<DWORD>(delay.count()));
        if (wait == WAIT_OBJECT_0)
            break;
        if (wait != WAIT_TIMEOUT)
            return std::nullopt;
        LARGE_INTEGER size{};
        GetFileSizeEx(stdoutHandle, &size);
        stopped = stopReason(static_cast<uint64_t>(size.QuadPart));
        if (stopped != ProcessStop::None) {
            TerminateProcess(process.hProcess, 1);
            if (WaitForSingleObject(process.hProcess, INFINITE) != WAIT_OBJECT_0)
                return std::nullopt;
            break;
        }
        delay = std::min(delay * 2, std::chrono::milliseconds(10));
    }
    DWORD status;
    if (!GetExitCodeProcess(process.hProcess, &status))
        return std::nullopt;
    exitCode = static_cast<int>(status);
#    else
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0)
        return std::nullopt;
    slang::ScopeGuard destroyActions([&] { posix_spawn_file_actions_destroy(&actions); });
    if (posix_spawn_file_actions_adddup2(&actions, fileno(in.get()), STDIN_FILENO) != 0 ||
        posix_spawn_file_actions_adddup2(&actions, fileno(out.get()), STDOUT_FILENO) != 0 ||
        posix_spawn_file_actions_adddup2(&actions, fileno(err.get()), STDERR_FILENO) != 0)
        return std::nullopt;
    // The child leads its own process group so that stopping it also stops its descendants.
    posix_spawnattr_t attributes;
    if (posix_spawnattr_init(&attributes) != 0)
        return std::nullopt;
    slang::ScopeGuard destroyAttributes([&] { posix_spawnattr_destroy(&attributes); });
    if (posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP) != 0 ||
        posix_spawnattr_setpgroup(&attributes, 0) != 0)
        return std::nullopt;
    std::vector<char*> argv;
    for (const auto& argument : arguments)
        argv.push_back(const_cast<char*>(argument.c_str()));
    argv.push_back(nullptr);
    pid_t child;
    if (posix_spawnp(&child, argv.front(), &actions, &attributes, argv.data(), environ) != 0)
        return std::nullopt;
    int status;
    // Reap the child, giving up after `limit` when one is given.
    auto reap = [&](std::optional<std::chrono::milliseconds> limit) {
        const auto deadline = std::chrono::steady_clock::now() +
                              limit.value_or(std::chrono::milliseconds::zero());
        while (true) {
            errno = 0;
            auto reaped = waitpid(child, &status, limit ? WNOHANG : 0);
            if (reaped == child || (reaped < 0 && errno != EINTR))
                return reaped == child;
            if (limit) {
                if (std::chrono::steady_clock::now() >= deadline)
                    return false;
                std::this_thread::sleep_for(delay);
            }
        }
    };
    while (!reap(std::chrono::milliseconds(0))) {
        if (errno == ECHILD)
            return std::nullopt;
        struct stat info{};
        fstat(fileno(out.get()), &info);
        stopped = stopReason(static_cast<uint64_t>(info.st_size));
        if (stopped != ProcessStop::None) {
            // Ask the group to exit, then force anything still running after 500ms.
            kill(-child, SIGTERM);
            if (!reap(std::chrono::milliseconds(500))) {
                kill(-child, SIGKILL);
                if (!reap(std::nullopt))
                    return std::nullopt;
            }
            break;
        }
        std::this_thread::sleep_for(delay);
        delay = std::min(delay * 2, std::chrono::milliseconds(10));
    }
    exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
#    endif

    ProcessResult result{.exitCode = exitCode, .stopped = stopped};
    for (auto [file, text] : {std::pair{out.get(), &result.output}, {err.get(), &result.error}}) {
        if (std::fseek(file, 0, SEEK_SET) != 0)
            return std::nullopt;
        char buffer[4096];
        while (auto count = std::fread(buffer, 1, sizeof(buffer), file))
            text->append(buffer, count);
        if (std::ferror(file))
            return std::nullopt;
    }
    return result;
#endif
}
