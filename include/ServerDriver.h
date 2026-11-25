//------------------------------------------------------------------------------
// ServerDriver.h
// Server driver class for processing syntax trees with indexing support
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#pragma once

#include "Config.h"
#include "ServerDiagClient.h"
#include "SlangLspClient.h"
#include "ast/ServerCompilation.h"
#include "codeactions/CodeActionDispatch.h"
#include "completions/CompletionDispatch.h"
#include "document/DefinitionInfo.h"
#include "lsp/RequestContext.h"
#include "lsp/URI.h"
#include <filesystem>
#include <memory>
#include <unordered_map>
#include <vector>

#include "slang/driver/Driver.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/text/SourceManager.h"
#include "slang/util/Bag.h"
#include "slang/util/FlatMap.h"
namespace server {
using namespace slang;

/// @brief Manages the document handles, which include open and referenced symbols/documents.
/// Syntax trees and options are used to build one, after flags are processed via a slang driver.
/// Compilations can be created either from a document (using the index to populate) or the existing
/// options passed in a filelist
class ServerDriver {
public:
    /// Create an explore driver; failed loads return null when requireValidConfig is set.
    static std::unique_ptr<ServerDriver> createForExplore(
        Indexer& indexer, SlangLspClient& client, const Config& config,
        std::optional<std::string_view> workspaceFolder = std::nullopt,
        const ServerDriver* oldDriver = nullptr, bool requireValidConfig = false);

    /// Create a build driver; failed loads return null when requireValidConfig is set.
    static std::unique_ptr<ServerDriver> createFromFileLists(
        Indexer& indexer, SlangLspClient& client, const Config& config,
        std::vector<std::string> buildfiles,
        std::optional<std::string_view> workspaceFolder = std::nullopt,
        const ServerDriver* oldDriver = nullptr, bool requireValidConfig = false);
    /// Mapping of URI to SlangDoc, which may hold a shallow analysis of the document
    std::unordered_map<URI, std::shared_ptr<SlangDoc>> docs;

    /// Maximum bytes in a document eligible for analysis; zero disables the limit.
    uint64_t getMaxFileSize() const { return m_config.maxFileSize.value(); }

    // Owned by the Slang Driver
    SourceManager& sm;
    DiagnosticEngine& diagEngine;
    SlangLspClient& client;

    driver::Driver driver;

    /// Options parsed from the flags on creation
    Bag options;

    // References m_client, receives diags from the engine
    std::shared_ptr<ServerDiagClient> diagClient;
    // The current compilation, if one has been created
    std::unique_ptr<ServerCompilation> comp;

    CompletionDispatch completions;
    CodeActionDispatch codeActions;

    /// @brief Destructor
    ~ServerDriver() {
        // Clear diags from this driver
        diagClient->clearAndPush();
    };

    /// @brief Gets a document by URI, creating it if it doesn't exist
    void openDocument(const URI& uri, const std::string_view text);

    /// @brief Close a document and remove it from the open docs set
    void closeDocument(const URI& uri);

    /// @brief Reload a document from disk, used when external tools modify open files
    void reloadDocument(const URI& uri);

    void onDocDidChange(const lsp::DidChangeTextDocumentParams& params,
                        const lsp::RequestContext& ctx = {});

    /// @brief Update the index and refresh relevant diagnostics after a document is saved
    void onDocDidSave(SlangDoc& doc);

    /// @brief Checks if a document is open
    bool isDocumentOpen(const URI& uri);

    /// @brief Handle workspace file change notifications from the file watcher
    /// Reloads disk-backed dependencies before analysis, preserving editor-owned buffers.
    void onWorkspaceDidChangeWatchedFiles(const lsp::DidChangeWatchedFilesParams& params);

    std::shared_ptr<SlangDoc> getDocument(const URI& uri);

    /// Record the active instance for the module reached by `instPath`, then invalidate
    /// every open document's cached analysis so subsequent hovers/gotos see the new
    /// selection. Refreshes client-side code lenses and inlay hints.
    bool setActiveInstance(std::string_view hierPath);

    /// Load nearest indexed dependencies, recursing through packages and interfaces.
    /// When fullHierarchy is set, also recurse through instantiated modules.
    std::vector<std::shared_ptr<syntax::SyntaxTree>> getDependentTrees(
        std::shared_ptr<syntax::SyntaxTree> tree, bool fullHierarchy = false);

    /// Infer include paths for this syntax tree only, then refresh its include relationships.
    std::shared_ptr<syntax::SyntaxTree> parseShallowTree(SourceBuffer buffer, Bag& documentOptions);

    /// Identifies a file's selected enclosing source and occurrence within that source.
    struct IncludeContextSelection {
        /// File whose analysis should use this context.
        URI uri;
        /// Root source containing the include, possibly through other headers.
        URI source;
        /// Zero-based occurrence of this file in the root source's include list.
        size_t occurrence = 0;
    };

    /// A parsed include occurrence and the source that owns its compilation.
    struct IncludeContext {
        /// Root document providing the compilation and preprocessor context.
        std::shared_ptr<SlangDoc> source;
        /// Buffer for this particular include occurrence.
        BufferID buffer;
        /// Immediate include directive, used for navigation.
        lsp::Location location;
        /// Stable ordinal among this file's occurrences in the root source.
        size_t occurrence;
    };

    /// Find active include occurrences, with the selected context first.
    /// selectedOnly stops after finding a usable context for document analysis.
    std::vector<IncludeContext> getIncludeContexts(const std::filesystem::path& path,
                                                   bool selectedOnly = false);

    /// Select a validated include occurrence and refresh open documents and annotations.
    bool setIncludeContext(const IncludeContextSelection& selection);

    std::vector<std::string> getModulesInFile(const std::string& path);

    /// @brief Gets definition information for a symbol at an LSP position, used for
    /// hovers and definitions
    /// @param uri The URI of the document
    /// @param position The LSP position to query
    /// @return Optional definition information
    std::optional<DefinitionInfo> getDefinitionInfoAt(const URI& uri,
                                                      const lsp::Position& position);

    /// Return the concrete full-design instance referenced by an instantiation token.
    std::optional<std::string> getDesignInstancePathAt(const URI& uri,
                                                       const lsp::Position& position);

    /// @brief Gets hover information for a symbol at an LSP position
    /// @param uri The URI of the document
    /// @param position The LSP position to query
    /// @param allowDebug Include synthetic token information in developer builds.
    /// @return Optional hover information, or nullopt if none available
    std::optional<lsp::Hover> getDocHover(const URI& uri, const lsp::Position& position,
                                          bool allowDebug = true);

    /// @brief Gets highlight positions for a symbol and all its references in a document
    /// @param uri The URI of the document
    /// @param position The LSP position to query
    /// @return Optional highlight information, or nullopt if no symbol found
    std::optional<std::vector<lsp::DocumentHighlight>> getDocDocumentHighlight(
        const URI& uri, const lsp::Position& position);

    /// @brief Gets all references to a symbol in a document
    /// @param uri The URI of the document
    /// @param position The LSP position to query
    /// @param includeDeclaration Whether to include the declaration in results
    /// @return Optional vector of locations, or nullopt if no symbol found
    std::optional<std::vector<lsp::Location>> getDocReferences(const URI& uri,
                                                               const lsp::Position& position,
                                                               bool includeDeclaration,
                                                               const lsp::RequestContext& ctx = {});

    /// @brief Renames a symbol in a document
    /// @param uri The URI of the document
    /// @param position The LSP position to query
    /// @param newName The new name for the symbol
    /// @return Optional workspace edit with all rename changes, or nullopt if no symbol found
    std::optional<lsp::WorkspaceEdit> getDocRename(const URI& uri, const lsp::Position& position,
                                                   std::string_view newName);

    static std::unique_ptr<ServerDriver> createFromTop(
        Indexer& indexer, SlangLspClient& client, const Config& config, const URI& topUri,
        std::optional<std::string_view> workspaceFolder, const ServerDriver* oldDriver);

    /// @brief Constructs a new ServerDriver instance by creating and configuring a driver
    /// internally
    /// @param indexer Reference to an indexer for symbol/macro indexing
    /// @param client Reference to the slang client for error reporting
    /// @param config Reference to the configuration object
    /// @param buildfiles List of build files to process
    /// @param requireValidConfig Log load errors without sending them to the editor.
    ServerDriver(Indexer& indexer, SlangLspClient& client, const Config& config,
                 std::vector<std::string> buildfiles,
                 std::optional<std::string_view> workspaceFolder, bool requireValidConfig = false);

    size_t getWsRelativePathOffset(std::string_view path) const {
        return path.starts_with(m_workspacePathPrefix) ? m_workspacePathPrefix.size() : 0;
    }

    /// Map from macro name to the config/build file that defined it
    flat_hash_map<std::string, std::filesystem::path> m_defineSources;

#ifdef SLANG_SERVER_DEBUG
    /// Include synthetic token hovers for unresolved definitions; disabled by the test harness.
    static bool s_debugHoversEnabled;
#endif

private:
    /// Reference to the indexer for module/macro indexing
    Indexer& m_indexer;

    /// Configuration owned by this driver, including while a replacement is being validated.
    Config m_config;

    /// Whether config flags, command files, and source files loaded successfully.
    bool m_configLoaded = false;

    std::string m_workspacePathPrefix;

    /// Parse config flags and build files, load sources, create documents
    bool parseAndLoadSources(const std::vector<std::string>& buildfiles, bool requireValidConfig);

    /// Drop analysis state derived from the active design and refresh client-side annotations.
    void invalidateAnalysesAndRefreshClient();

    std::optional<DefinitionInfo> getMacroDefinitionInfo(const ShallowAnalysis& analysis,
                                                         const parsing::Token& token,
                                                         const syntax::SyntaxNode& referenceSyntax);

    /// Set of URIs for documents that are explicitly opened by the client
    flat_hash_set<URI> m_openDocs;

    /// Open documents already notified while their size remains above the limit.
    flat_hash_set<URI> m_analysisLimitNotified;

    /// Source and header URIs present in the build's syntax trees.
    flat_hash_set<URI> m_buildSourceUris;

    /// Explicit include selections by canonical header path, preserved across driver reloads.
    std::unordered_map<std::filesystem::path, IncludeContextSelection> m_includeSelections;

    void copyOpenDocumentsFrom(const ServerDriver* oldDriver);

    /// Spelling shared by the edits in a rename request.
    struct RenameSpelling {
        /// Replacement identifier, with any generated enum suffix removed.
        std::string_view replacement;
        /// Shared enum base when a reference in this rename belongs to a ranged declaration.
        std::string enumBase;
    };

    /// Collect the reference component, including all siblings of a ranged enum for rename.
    std::optional<std::vector<lsp::Location>> findReferences(const URI& uri,
                                                             const lsp::Position& position,
                                                             bool includeDeclaration,
                                                             const lsp::RequestContext& ctx,
                                                             RenameSpelling* rename);

    /// @brief Run shallow analysis and publish diagnostics and inactive regions for one document
    void analyzeDocument(SlangDoc& doc, const lsp::RequestContext& ctx = {});

    /// @brief Publish diagnostics for the active full compilation, optionally prioritizing a URI
    void publishCompilationDiagnostics(const URI* priorityUri = nullptr);

    /// Helper to add member references to the references vector
    void addMemberReferences(std::vector<lsp::Location>& references,
                             const ast::Symbol& parentSymbol, const ast::Symbol& targetSymbol,
                             std::string_view targetName, bool isTypeMember,
                             const lsp::RequestContext& ctx);

    void publishInactiveRegions(SlangDoc& doc, const lsp::RequestContext& ctx = {});
};
} // namespace server
