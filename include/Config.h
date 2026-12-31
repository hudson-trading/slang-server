//------------------------------------------------------------------------------
// Config.h
// Provide singleton configuration class debug printing macro.
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#pragma once
#include "rfl/Deprecated.hpp"
#include "rfl/Description.hpp"
#include "rfl/config.hpp"
#include <cstdint>
#include <map>
#include <optional>
#include <rfl/Result.hpp>
#include <rfl/Skip.hpp>
/// Server configuration, loaded from up to three JSON files:
///
/// 1. `.slang/server.json`       — workspace config (tracked in version control)
/// 2. `~/.slang/server.json`     — user config (personal defaults across projects)
/// 3. `.slang/local/server.json` — local config (untracked, personal overrides)
///
/// Merging rules:
/// - Array fields (e.g. index, incdirs) are appended across all files.
/// - Scalar fields are overwritten by later files (local > user > workspace).
/// - Environment variables are merged by name, with later files overriding earlier values.
/// - `flags` has special precedence: workspace overrides user (only one is used as the base),
///   and local flags are always appended on top. This means local flags add to whichever
///   of workspace/user flags won, rather than replacing them.
///
/// The "Add define" code action writes `-D` flags to `.slang/local/server.json`.
/// The "Auto-configure" command discovers index and include directories for `.slang/server.json`.
struct Config {
    /// Literal environment overrides for server paths, flags, and file lists.
    rfl::Description<"Environment variables used by the server for paths, flags, and file lists. "
                     "Values are literal strings; local overrides user overrides workspace. "
                     "Unspecified variables are inherited. Changes reload automatically.",
                     std::map<std::string, std::string>>
        env;

    // all fields must be optional
    rfl::Description<"Flags to pass to slang. Environment variables are expanded; unset or empty "
                     "variables are errors.",
                     std::string>
        flags;

    /// Ordered include directories, with environment variables expanded before path resolution.
    rfl::Description<"Include directories, relative to the workspace root. Searched after "
                     "directories supplied through flags and build files. Supports $VAR, "
                     "${VAR}, and $(VAR) environment variables.",
                     std::vector<std::string>>
        incdirs;

    /// Maximum document size eligible for editor analysis; zero disables the limit.
    rfl::Description<"Maximum document size in bytes for editor analysis and debug scans. "
                     "Larger documents remain editable but their analysis is skipped. "
                     "Set to 0 to disable the limit. Dependencies and explicit builds may "
                     "still read larger files.",
                     uint64_t>
        maxFileSize = 1024 * 1024;

    // Legacy indexing globs, kept for backwards compatibility
    rfl::Deprecated<"Use 'index' instead.",
                    "Globs of what to index. By default will "
                    "index all sv and svh files in the workspace.",
                    std::vector<std::string>>
        indexGlobs;

    struct IndexConfig {
        /// Source roots, with environment variables expanded before path resolution.
        rfl::Description<"Directories to index. Supports $VAR, ${VAR}, and $(VAR) environment "
                         "variables.",
                         std::vector<std::string>>
            dirs;
        /// Directory names or paths to skip, with the same variable expansion as source roots.
        rfl::Description<
            "Exact directory names to exclude at all path levels, or specific workspace-relative "
            "paths starting with './' (absolute paths are also supported). Wildcards are not "
            "supported. Supports $VAR, ${VAR}, and $(VAR) environment variables.",
            std::optional<std::vector<std::string>>>
            excludeDirs;
    };

    rfl::Description<"Index configurations; by default indexes all .sv, .svh, .v, and .vh files in "
                     "the workspace. External-only roots supplement this default. A workspace "
                     "directory or an empty dirs entry replaces the default scan.",
                     std::vector<IndexConfig>>
        index = {};

    // This can't be defaulted because of how we paint configs over each other and append
    // lists together.
    std::vector<std::string> getIndexGlobs() const {
        if (indexGlobs.value().size() == 0) {
            return std::vector<std::string>{"./.../*.sv*"};
        }
        else {
            auto list = indexGlobs.value();
            // dedup
            std::sort(list.begin(), list.end());
            list.erase(std::unique(list.begin(), list.end()), list.end());
            return list;
        }
    }

    rfl::Deprecated<"Use 'index' instead.", "Directories to exclude", std::vector<std::string>>
        excludeDirs;
    rfl::Description<"Thread count to use for indexing", int> indexingThreads = 0;
    /// File list selected by configuration, with environment variables expanded on load.
    rfl::Description<"Build file to use. Supports $VAR, ${VAR}, and $(VAR) environment variables.",
                     std::optional<std::string>>
        build;
    rfl::Description<"Build file glob pattern, e.g. `builds/{}.f`. Used for selecting build "
                     "files. If omitted and no other build source is configured, defaults to "
                     "matching all `.f` files in the workspace.",
                     std::optional<std::string>>
        buildPattern;
    rfl::Description<"Whether build files use paths relative to that file", bool>
        buildRelativePaths = false;
    rfl::Description<"Waveform file glob to open given a build. Name and top variables can be "
                     "passed with {name}, {top})",
                     std::optional<std::string>>
        wavesPattern;
    rfl::Description<"Waveform viewer command ({} will be replaced with the WCP port), used for "
                     "direct wcp connection with neovim and surfer.",
                     std::optional<std::string>>
        wcpCommand;

    struct HoverConfig {
        enum class DocCommentFormat { plaintext, markdown, raw };
        rfl::Description<"How to render leading doc comments in hovers: 'markdown' renders as "
                         "markdown, 'plaintext' escapes markdown characters, 'raw' shows the "
                         "comment text verbatim including comment markers.",
                         DocCommentFormat>
            docCommentFormat = DocCommentFormat::markdown;
    };

    rfl::Description<"Hover behavior settings", HoverConfig> hovers = HoverConfig{};

    struct InlayHints {
        rfl::Description<"Hints for port types", bool> portTypes = false;
        rfl::Description<"Hints for inferred assignment pattern types", bool>
            assignmentPatternTypes = true;
        rfl::Description<"Hints for active instance parameter and localparam values", bool>
            activeParameterValues = true;
        rfl::Description<"Hints for names of ordered ports and params", bool> orderedInstanceNames =
            true;
        rfl::Description<"Hints for port names in wildcard (.*) ports", bool> wildcardNames = true;
        rfl::Description<"Function argument hints: 0=off, N=only calls with >=N args", int>
            funcArgNames = 2;
        rfl::Description<"Macro argument hints: 0=off, N=only calls with >=N args", int>
            macroArgNames = 2;
    };

    rfl::Description<"Inline hints for things like ordered arguments, wildcard ports, and others",
                     InlayHints>
        inlayHints = InlayHints{};

    struct Build {
        rfl::Description<"Optional name used for generated build files and UI labels",
                         std::optional<std::string>>
            name;
        rfl::Description<"Glob pattern to find files, like .f files or makefiles", std::string>
            glob;
        rfl::Description<
            "Optional command that produces .f content on stdout when passed the selected file",
            std::string>
            command;
    };

    rfl::Description<"Builds for direct .f selection or command-based .f generation",
                     std::vector<Build>>
        builds;

    struct Formatter {
        rfl::Description<"Formatter command, run without a shell. The document is written to "
                         "stdin and the formatted text is read from stdout. `{file}` is replaced "
                         "with the document path. Supports $VAR, ${VAR}, and $(VAR) environment "
                         "variables.",
                         std::string>
            command;
        rfl::Description<"Directories to format, relative to the workspace root. Formats the "
                         "whole workspace if omitted.",
                         std::optional<std::vector<std::string>>>
            dirs;
        rfl::Description<"Directories to leave unformatted, relative to the workspace root. "
                         "Takes precedence over dirs.",
                         std::optional<std::vector<std::string>>>
            excludeDirs;
        rfl::Description<"Check projectPaths and excludeDirectoryNames in the nearest "
                         ".slang/format.json before running this formatter. Defaults to true "
                         "for slang-format commands using automatic config discovery.",
                         std::optional<bool>>
            useSlangFormatScope;
        rfl::Description<"Milliseconds to wait for the formatter before stopping it. Set to 0 "
                         "to disable the limit.",
                         uint64_t>
            timeout = 2000;
    };

    rfl::Description<"External formatters used for document formatting. A document uses the "
                     "first entry whose directories contain it.",
                     std::vector<Formatter>>
        formatters = {};

    struct FlagSource {
        std::string filePath;
        std::string flags;
    };

    /// Load config from up to three sources:
    /// @param workspaceConf  .slang/server.json (tracked, shared)
    /// @param userConf       ~/.slang/server.json (user-wide)
    /// @param localConf      .slang/local/server.json (untracked, personal)
    /// Arrays are appended, env is merged by name, and scalars are overwritten by later files.
    /// For flags: workspace overrides user (last non-local wins), local always appends.
    static rfl::Result<Config> fromFiles(const std::optional<std::string>& workspaceConf,
                                         const std::optional<std::string>& userConf,
                                         const std::optional<std::string>& localConf);

    /// Expand environment variables once, returning an error for unset or empty references.
    /// The original configuration remains unchanged for serialization and auto-configuration.
    static rfl::Result<std::string> expandPathVariables(
        std::string_view path, const std::map<std::string, std::string>& environmentOverrides = {});

    /// Per-file flags with correct precedence. Skipped during serialization.
    rfl::Skip<std::vector<FlagSource>> flagsByFile;
};

template<>
struct rfl::config::enum_descriptions<Config::HoverConfig::DocCommentFormat> {
    static constexpr bool has_descriptions = true;
    static constexpr std::string_view get(Config::HoverConfig::DocCommentFormat value) {
        switch (value) {
            case Config::HoverConfig::DocCommentFormat::plaintext:
                return "Strip comment markers and escape markdown characters so the text renders "
                       "as-is.";
            case Config::HoverConfig::DocCommentFormat::markdown:
                return "Strip comment markers and render the contents as markdown.";
            case Config::HoverConfig::DocCommentFormat::raw:
                return "Show the comment text verbatim, including comment markers, in a code "
                       "block.";
        }
        return "";
    }
};
