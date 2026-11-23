// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT

#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace server {

/// Why a child process was stopped before it exited on its own.
enum class ProcessStop { None, Timeout, Cancelled, OutputLimit };

/// Exit status and captured output of a child process.
struct ProcessResult {
    /// Process exit code, or 128 plus the terminating signal on POSIX.
    int exitCode;
    /// Standard output, including any embedded null bytes.
    std::string output;
    /// Standard error.
    std::string error;
    /// Set when the process was stopped by a limit in ProcessOptions.
    ProcessStop stopped = ProcessStop::None;
};

/// Limits under which a child process is stopped early.
struct ProcessOptions {
    /// Longest the process may run; zero disables the limit.
    std::chrono::milliseconds timeout{0};
    /// Polled while the process runs; returning true stops it.
    std::function<bool()> cancelled;
    /// Most bytes of stdout the process may write; zero disables the limit.
    uint64_t maxOutput = 0;
};

/// Run an argument vector without a shell, supplying stdin and capturing stdout and stderr.
/// Return no result if process creation or stream handling fails.
std::optional<ProcessResult> runProcess(std::span<const std::string> arguments,
                                        std::string_view input = {},
                                        const ProcessOptions& options = {});

} // namespace server
