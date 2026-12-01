//------------------------------------------------------------------------------
// SlangServer.h
// Language Server setup and event dispatching
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#pragma once

#include "Config.h"
#include "ServerDiagClient.h"
#include "ServerDriver.h"
#include "SlangLspClient.h"
#include "ast/HierarchicalView.h"
#include "ast/SlangServerWcp.h"
#include "ast/WcpClient.h"
#include "document/SlangDoc.h"
#include "lsp/FileWatchers.h"
#ifdef SLANG_SERVER_DEBUG
#    include "debug/DocumentScan.h"
#endif
#include "lsp/LspServer.h"
#include "lsp/LspTypes.h"
#include <functional>
#include <memory>
#include <rfl.hpp>
#include <rfl/Generic.hpp>
#include <rfl/Variant.hpp>
#include <rfl/json.hpp>
#include <variant>
#include <vector>

#include "slang/driver/Driver.h"
#include "slang/text/SourceManager.h"
namespace server {
class SlangServer : public lsp::LspServer<SlangServer>, public SlangServerWcp {
    /// The primary business logic for the server, in a type safe manner.
    /// To add an LSP method:
    /// - See routes here:
    /// https://microsoft.github.io/language-server-protocol/specifications/lsp/3.17/specification
    /// - override method found in LspServer.h
    /// - register it in getInitialize()
    /// - Add options to the result of getInitialize() indicating it's available

protected:
    SlangLspClient& m_client;

    /// Manages open docuemnts and a single compilation
    /// Created each time config/flags are changed, including switching between explore/build mode
    std::unique_ptr<ServerDriver> m_driver;

    template<typename Params, typename Result>
    void registerDesignCommand(
        const std::string& name,
        const std::function<Result(ServerCompilation&, const Params&)>& func) {
        registerCommand<Params, std::optional<Result>>(
            name, [this, func](const Params& params) -> std::optional<Result> {
                if (!m_driver || !m_driver->comp) {
                    return std::nullopt;
                }
                return func(*m_driver->comp, params);
            });
    }

    /// The diag client
    std::shared_ptr<ServerDiagClient> m_diagClient;

    /// The build file, if set. Requires the top level to already be set
    std::optional<std::string> m_buildfile;

    /// The top file when the top level is set
    std::optional<std::string> m_topFile;

    // The workspace folder, if set
    std::optional<lsp::WorkspaceFolder> m_workspaceFolder = std::nullopt;

    /// The layered config from server.json files
    Config m_config;

    /// Retry a failed automatic reload on the next watched-file notification.
    bool m_configReloadPending = false;

    /// Workspace file patterns and their batch handlers, in dispatch order.
    lsp::FileWatchers m_fileWatchers;

    /// A formatter with its command and scope policy resolved at config load.
    struct DocumentFormatter {
        /// Settings for selecting and running the formatter.
        Config::Formatter config;
        /// Expanded command arguments, or the error to report when the entry is selected.
        rfl::Result<std::vector<std::string>> arguments;
        /// Whether the document must be in the nearest slang-format project scope.
        bool useSlangFormatScope;
    };

    /// Configured formatters in selection order.
    std::vector<DocumentFormatter> m_formatters;

    /// Whether document formatting is registered with the client; unset until the client is
    /// initialized or when it does not support dynamic registration.
    std::optional<bool> m_formattingRegistered;

    /// Register or unregister document formatting to match whether formatters are configured.
    void updateFormattingRegistration();

    /// Pair each watched-file pattern with its handler.
    void registerFileWatchers();

    /// Reload config and active build files, retaining the current state on failure.
    void reloadWatchedConfig();

    /// Indexes the workspace for top symbols and macros
    Indexer m_indexer;

    // The waveform viewer client
    std::optional<waves::WcpClient> m_wcpClient = std::nullopt;

public:
    SlangServer(SlangLspClient& client);

    ~SlangServer() = default;

    /// Load the configuration file from a cascading set of json config files:
    /// ~/.slang/server.json
    /// ./slang/server.json
    /// ./slang/local/server.json
    /// Automatic reloads require valid files and retain the current driver on failure.
    bool loadConfig(bool requireValidConfig = false);

    /// Load the configuration from a given config object, reindex if needed or forced
    /// Returns false when an automatic reload cannot construct a valid replacement.
    bool loadConfig(const Config& config, bool forceIndexing = false,
                    bool requireValidConfig = false);

    const Config& getConfig() const { return m_config; }

#ifdef SLANG_SERVER_DEBUG
    /// Scan an open document and publish language-feature coverage findings as diagnostics.
    DebugScanResult debugScanDocument(const lsp::TextDocumentIdentifier& document,
                                      const lsp::RequestContext& ctx = {});
#endif

    /// @brief Configure the driver with flags from the config file
    void configureDriver(slang::driver::Driver& driver);

    std::shared_ptr<SlangDoc> getDoc(const URI& path);

    SourceManager& sourceManager();

    ////////////////////////////////////////////////
    /// HDL Features
    ////////////////////////////////////////////////
    void setExplore();

    std::monostate setBuildFile(const std::string& path);

    std::monostate setTopLevel(const std::string&);

    // Returns the instances indexed by module. If just a single instance, is will have it, else
    // it will require another query
    std::vector<hier::InstanceSet> getScopesByModule(const std::monostate&);

    // Returns the instances of a module plus its declaration location
    std::vector<hier::QualifiedInstance> getInstancesOfModule(const std::string moduleName);

    bool setActiveInstance(const std::string& hierPath);
    bool activateInstance(const SlangLspClient::ActivateInstanceParams& params,
                          const lsp::RequestContext& ctx = {});
    std::optional<hier::QualifiedInstance> getActiveInstance(const std::string& moduleName);

    // Returns the modules defined in a file.
    std::vector<std::string> getModulesInFile(const std::string path);

    // Returns the files that contain a specific module, used for terminal links
    std::vector<std::string> getFilesContainingModule(const std::string moduleName);

    // Return the item at this path
    std::vector<hier::HierItem_t> getScope(const std::string& hierPath);

    // Return root-to-focus scope steps with child lists for each hierarchy segment.
    std::vector<hier::ScopeStep> getScopes(const std::string& hierPath,
                                           const lsp::RequestContext& ctx = {});

    // Resolve the document location for a hierarchical path. Used by tests; the LSP command
    // is `slang.showHierLocation`, which sends the location to the client via window/showDocument
    // so the language client handles file://-vs-vscode-remote:// URI translation for us.
    std::optional<lsp::Location> getHierLocation(const std::string& hierPath);

    struct ShowHierLocationArgs {
        std::string hierPath;
        bool takeFocus = false;
    };
    std::monostate showHierLocation(const ShowHierLocationArgs& args);

    /// Open a source location in the editor, focusing and selecting its range.
    std::monostate showLocation(const lsp::Location& location);

    std::monostate openModuleDefinition(const std::string& moduleName);

    struct ExpandMacroArgs {
        std::string src;
        std::string dst;
    };
    // Expand macros in a file
    bool expandMacros(ExpandMacroArgs args);

    // Add a -D define to .slang/local/server.json and reload config
    std::monostate addDefine(const std::string& macroName);

    /// Discover workspace settings, update .slang/server.json, and reload the server.
    bool autoConfigure(const std::monostate&);

    ////////////////////////////////////////////////
    /// Server Lifecycle
    ////////////////////////////////////////////////

    lsp::InitializeResult getInitialize(const lsp::InitializeParams& params) override;

    void onInitialized(const lsp::InitializedParams&) override;

    std::monostate onShutdown(const std::nullopt_t&);

    ////////////////////////////////////////////////
    /// Workspace features
    ////////////////////////////////////////////////

    rfl::Variant<std::vector<lsp::SymbolInformation>, std::vector<lsp::WorkspaceSymbol>,
                 std::monostate>
    getWorkspaceSymbol(const lsp::WorkspaceSymbolParams&) override;

    ////////////////////////////////////////////////
    /// Open Document Lifecycle
    ////////////////////////////////////////////////
    void onDocDidOpen(const lsp::DidOpenTextDocumentParams&) override;

    void onDocDidClose(const lsp::DidCloseTextDocumentParams&) override;

    void onDocDidChange(const lsp::DidChangeTextDocumentParams&,
                        lsp::RequestContext ctx = {}) override;

    void onDocDidSave(const lsp::DidSaveTextDocumentParams&) override;

    ////////////////////////////////////////////////
    /// Workspace features
    ////////////////////////////////////////////////

    void onWorkspaceDidChangeWatchedFiles(const lsp::DidChangeWatchedFilesParams&) override;

    ////////////////////////////////////////////////
    /// Document features (core lsp feautres)
    ////////////////////////////////////////////////

    /// Symbol tree
    rfl::Variant<std::vector<lsp::SymbolInformation>, std::vector<lsp::DocumentSymbol>,
                 std::monostate>
    getDocDocumentSymbol(const lsp::DocumentSymbolParams&) override;

    /// Document links (include files)
    std::optional<std::vector<lsp::DocumentLink>> getDocDocumentLink(
        const lsp::DocumentLinkParams&) override;

    /// Hover
    std::optional<lsp::Hover> getDocHover(const lsp::HoverParams&) override;

    /// Code Actions (quick fixes, refactoring)
    std::optional<std::vector<rfl::Variant<lsp::Command, lsp::CodeAction>>> getDocCodeAction(
        const lsp::CodeActionParams&) override;

    /// Goto Definition
    rfl::Variant<lsp::Definition, std::vector<lsp::DefinitionLink>, std::monostate>
    getDocDefinition(const lsp::DefinitionParams&) override;

    /// Completion (get list of ids and kinds)
    rfl::Variant<std::vector<lsp::CompletionItem>, lsp::CompletionList, std::monostate>
    getDocCompletion(const lsp::CompletionParams&) override;

    // Used to show the selected instance and associated buttons when a design is set
    std::optional<std::vector<lsp::CodeLens>> getDocCodeLens(const lsp::CodeLensParams&) override;

    std::optional<std::vector<lsp::InlayHint>> getDocInlayHint(
        const lsp::InlayHintParams&) override;

    /// Format a document with the first configured external formatter that covers it.
    std::optional<std::vector<lsp::TextEdit>> getDocFormatting(
        const lsp::DocumentFormattingParams&, lsp::RequestContext ctx = {}) override;

    std::optional<std::vector<lsp::Location>> getDocReferences(
        const lsp::ReferenceParams&, lsp::RequestContext ctx = {}) override;

    std::optional<lsp::WorkspaceEdit> getDocRename(const lsp::RenameParams&) override;

    /// Completions resolve (get docs and snippet string)
    lsp::CompletionItem getCompletionItemResolve(const lsp::CompletionItem&,
                                                 lsp::RequestContext ctx = {}) override;

    /// Get a list of highlights for all references to a symbol in the current document
    std::optional<std::vector<lsp::DocumentHighlight>> getDocDocumentHighlight(
        const lsp::DocumentHighlightParams&) override;

    ////////////////////////////////////////////////
    /// Cone tracing
    ////////////////////////////////////////////////

    std::optional<std::vector<lsp::CallHierarchyItem>> getDocPrepareCallHierarchy(
        const lsp::CallHierarchyPrepareParams&) override;

    std::optional<std::vector<lsp::CallHierarchyIncomingCall>> getCallHierarchyIncomingCalls(
        const lsp::CallHierarchyIncomingCallsParams&) override;

    std::optional<std::vector<lsp::CallHierarchyOutgoingCall>> getCallHierarchyOutgoingCalls(
        const lsp::CallHierarchyOutgoingCallsParams&) override;

    ////////////////////////////////////////////////
    /// Wcp commands and related LSP methods
    ////////////////////////////////////////////////

    /// Get a list of RTL paths of instances given a text document position
    std::vector<std::string> getInstances(const lsp::TextDocumentPositionParams&);

    /// Add the given variable or scope to the waveform via WCP
    std::monostate addToWaveform(const waves::ItemToWaveform&);

    /// Open a given waveform file and establish a WCP connection
    std::monostate openWaveform(const std::string&);

    /// Given an RTL path, send the client to the declaration
    void onGotoDeclaration(const std::string&) final;

    /// Do housekeeping (e.g. compile) once a waveform is loaded (file name is given as a parameter)
    void onWaveformLoaded(const std::string&) final;

    /// Get a list of RTL paths of the drivers of a given RTL path
    std::vector<std::string> getDrivers(const std::string&) final;

    /// Get a list of RTL paths of the loads of a given RTL path
    std::vector<std::string> getLoads(const std::string&) final;

    /// Get the mutex that serializes access to shared server state.
    std::mutex& getServerStateMutex() final { return serverStateMutex; };
};
} // namespace server
