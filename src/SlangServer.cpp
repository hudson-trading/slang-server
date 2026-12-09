//------------------------------------------------------------------------------
// SlangServer.cpp
// Main implementation of the Slang LSP server.
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------

// main.cpp
#include "SlangServer.h"

#include "Config.h"
#include "ast/WcpClient.h"
#include "completions/CompletionContext.h"
#include "completions/CompletionDispatch.h"
#include "lsp/LspTypeExtensions.h"
#include "lsp/LspTypes.h"
#include "lsp/URI.h"
#include "util/Converters.h"
#include "util/Logging.h"
#include "util/Process.h"
#include <algorithm>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <fmt/base.h>
#include <fmt/ranges.h>
#include <fstream>
#include <memory>
#include <optional>
#include <ranges>
#include <rfl/DefaultIfMissing.hpp>
#include <rfl/Variant.hpp>
#include <rfl/from_generic.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxVisitor.h"
#include "slang/text/SourceLocation.h"
#include "slang/text/SourceManager.h"
#include "slang/util/OS.h"
#include "slang/util/ScopeGuard.h"
#include "slang/util/String.h"
#include "slang/util/TimeTrace.h"
#include "slang/util/VersionInfo.h"

namespace fs = std::filesystem;

namespace server {

SlangServer::SlangServer(SlangLspClient& client) : m_client(client), m_config(Config()) {

    /// Keep this short to get server started quickly
    registerInitialize();
    registerShutdown();
}

// InitializeResult initialize(InitializeParams)
lsp::InitializeResult SlangServer::getInitialize(const lsp::InitializeParams& params) {
    // Diagnostics from loading the config are published once the client sends `initialized`.
    m_client.deferDiagnostics = true;

    // TODO: may want to use raw strings here bc all these types make compile time longer

    // File Lifecycle
    registerDocDidOpen();
    registerDocDidChange();
    registerDocDidSave();
    registerDocDidClose();

    // Doc Features
    registerDocDefinition();
    registerDocHover();
    registerDocDocumentSymbol();
    registerDocDocumentLink();
    registerDocCompletion();
    registerCompletionItemResolve();
    registerDocDocumentHighlight();

    registerDocCodeLens();
    registerDocInlayHint();
    registerDocReferences();
    registerDocRename();
    registerDocFormatting();
    registerDocCodeAction();

    // Cone tracing (drivers/loads)
    registerDocPrepareCallHierarchy();
    registerCallHierarchyIncomingCalls();
    registerCallHierarchyOutgoingCalls();

    // Workspace Features
    registerWorkspaceExecuteCommand();
    registerWorkspaceSymbol();
    registerWorkspaceDidChangeWatchedFiles();
    registerFileWatchers();

    // LSP Lifecycle
    registerInitialized();
    registerCancelRequest();

    INFO("Server started with pid: {}", OS::getpid());

    // Top level setting- these are internal commands, the main command should be in the client
    registerCommand<std::string, std::monostate, &SlangServer::setTopLevel>("slang.setTopLevel");
    registerCommand<std::string, std::monostate, &SlangServer::setBuildFile>("slang.setBuildFile");

    // WCP Commands
    registerCommand<lsp::TextDocumentPositionParams, std::vector<std::string>,
                    &SlangServer::getInstances>("slang.getInstances");

    registerCommand<std::string, std::vector<std::string>, &SlangServer::getModulesInFile>(
        "slang.getModulesInFile");
    registerCommand<waves::ItemToWaveform, std::monostate, &SlangServer::addToWaveform>(
        "slang.addToWaveform");
    registerCommand<std::string, std::monostate, &SlangServer::openWaveform>("slang.openWaveform");

    registerDesignCommand<std::string, std::vector<server::ConeEntry>>(
        "slang.getDriversWithLocation", [](ServerCompilation& comp, const std::string& hierPath) {
            return comp.getDriverCone(hierPath).getLocations();
        });
    registerDesignCommand<std::string, std::vector<server::ConeEntry>>(
        "slang.getLoadsWithLocation", [](ServerCompilation& comp, const std::string& hierPath) {
            return comp.getLoadCone(hierPath).getLocations();
        });

    // Hierarchy View (sidebar)
    registerCommand<std::string, std::vector<hier::HierItem_t>, &SlangServer::getScope>(
        "slang.getScope");
    registerCommand<std::string, std::vector<hier::ScopeStep>, &SlangServer::getScopes>(
        "slang.getScopes");
    registerDesignCommand<std::string, hier::HierarchySearchResult>(
        "slang.searchHierarchy", [](ServerCompilation& comp, const std::string& query) {
            return comp.searchHierarchy(query);
        });
    registerCommand<ShowHierLocationArgs, std::monostate, &SlangServer::showHierLocation>(
        "slang.showHierLocation");
    registerCommand<std::string, std::monostate, &SlangServer::openModuleDefinition>(
        "slang.openModuleDefinition");

    // Terminal Links
    registerCommand<std::string, std::vector<std::string>, &SlangServer::getFilesContainingModule>(
        "slang.getFilesContainingModule");

    // Hierarchy and active instance selection
    registerCommand<std::monostate, std::vector<hier::InstanceSet>,
                    &SlangServer::getScopesByModule>("slang.getScopesByModule");
    registerCommand<std::string, std::vector<hier::QualifiedInstance>,
                    &SlangServer::getInstancesOfModule>("slang.getInstancesOfModule");
    registerCommand<std::string, bool, &SlangServer::setActiveInstance>("slang.setActiveInstance");
    registerCommand<SlangLspClient::ActivateInstanceParams, bool, &SlangServer::activateInstance>(
        "slang.activateInstance");
    registerCommand<std::string, std::optional<hier::QualifiedInstance>,
                    &SlangServer::getActiveInstance>("slang.getActiveInstance");
    // File features
    registerCommand<ExpandMacroArgs, bool, &SlangServer::expandMacros>("slang.expandMacros");
    registerCommand<lsp::Location, std::monostate, &SlangServer::showLocation>(
        "slang.showLocation");

    registerCommand<ServerDriver::IncludeContextSelection, bool>(
        "slang.setIncludeContext", [this](const ServerDriver::IncludeContextSelection& selection) {
            return m_driver->setIncludeContext(selection);
        });

    // Config modification
    registerCommand<std::string, std::monostate, &SlangServer::addDefine>("slang.addDefine");
    registerCommand<std::nullopt_t, bool>("slang.autoConfigure",
                                          [this](std::monostate) { return autoConfigure({}); });

#ifdef SLANG_SERVER_DEBUG
    registerCommand<lsp::TextDocumentIdentifier, DebugScanResult, &SlangServer::debugScanDocument>(
        "slang.debug.scanDocument");
#endif

    if (params.workspaceFolders.has_value() && !params.workspaceFolders->empty()) {
        auto folders = params.workspaceFolders.value();
        if (folders.size() > 1) {

            m_client.showWarning(
                "Slang only supports a single workspace folder at the moment; using the first one");
        }
        m_workspaceFolder = params.workspaceFolders->at(0);
    }
    else if (params.rootUri.has_value()) {
        m_workspaceFolder = lsp::WorkspaceFolder{
            .uri = params.rootUri.value(),
            .name = "root",
        };
    }
    else if (params.rootPath.has_value()) {
        m_workspaceFolder = lsp::WorkspaceFolder{
            .uri = URI::fromFile(params.rootPath.value()),
            .name = "root",
        };
    }

    if (m_workspaceFolder) {
        INFO("Using workspace folder: {}", m_workspaceFolder->uri.getPath());
    }
    else {
        WARN("No workspace folder or root provided");
    }

    m_client.capabilities = SlangLspClient::Capabilities(params.capabilities);

    loadConfig();
    m_driver->completions.resolveEdits = m_client.capabilities.completionEditResolveSupported;

    if (params.capabilities.experimental) {
        auto exp = rfl::from_generic<lsp::ExperimentalClientCapabilities>(
            *params.capabilities.experimental);

        if (exp) {
            if (exp->slangClient) {
                const auto& client = *exp->slangClient;
                const auto clientName = client.name.value_or("slang client");
                INFO("Using {} v{}", clientName, client.version.value_or("unknown"));
                auto parseVersion = [](std::string_view version) {
                    std::optional<std::pair<int, int>> result;
                    if (version.starts_with('v'))
                        version.remove_prefix(1);

                    int major = 0;
                    auto [majorEnd, majorError] =
                        std::from_chars(version.data(), version.data() + version.size(), major);
                    if (majorError != std::errc() || majorEnd == version.data() + version.size() ||
                        *majorEnd != '.') {
                        return result;
                    }

                    int minor = 0;
                    auto [minorEnd, minorError] =
                        std::from_chars(majorEnd + 1, version.data() + version.size(), minor);
                    if (minorError != std::errc() ||
                        (minorEnd != version.data() + version.size() && *minorEnd != '.')) {
                        return result;
                    }
                    return std::optional(std::pair(major, minor));
                };

                const auto parsed = client.version ? parseVersion(*client.version) : std::nullopt;
                const auto required = std::pair(VersionInfo::getMajor(), VersionInfo::getMinor());
                if (!parsed) {
                    m_client.showWarning(
                        fmt::format("Could not determine the {} version. Please update {}.",
                                    clientName, clientName));
                }
                else if (*parsed < required) {
                    m_client.showWarning(fmt::format(
                        "{} v{} is older than the server requirement {}.{}.x. Please update {}.",
                        clientName, *client.version, required.first, required.second, clientName));
                }
            }
        }
    }

    auto result = lsp::InitializeResult{
        .capabilities =
            lsp::ServerCapabilities{
                .positionEncoding = m_client.capabilities.utf8Positions
                                        ? std::optional<lsp::PositionEncodingKind>("utf-8")
                                        : std::nullopt,
                .textDocumentSync =
                    lsp::TextDocumentSyncOptions{
                        .openClose = true,
                        .change = lsp::TextDocumentSyncKind::Incremental,
                        .save =
                            lsp::SaveOptions{
                                .includeText = true,
                            },
                    },
                .completionProvider =
                    lsp::CompletionOptions{.triggerCharacters =
                                               completions::completionTriggerCharacters(),
                                           .resolveProvider = true,
                                           .completionItem =
                                               lsp::ServerCompletionItemOptions{
                                                   .labelDetailsSupport = true,
                                               }},
                .hoverProvider = true,
                .definitionProvider = true,
                .referencesProvider = true,
                .documentHighlightProvider = true,
                .documentSymbolProvider = true,
                .codeActionProvider = true,
                .codeLensProvider =
                    lsp::CodeLensOptions{
                        .resolveProvider = false,
                    },
                .documentLinkProvider =
                    lsp::DocumentLinkOptions{
                        .resolveProvider = false,
                        .workDoneProgress = false,
                    },
                .workspaceSymbolProvider = true,
                .documentFormattingProvider =
                    !m_client.capabilities.formattingDynamicRegistration && !m_formatters.empty(),
                .renameProvider = true,
                .executeCommandProvider =
                    lsp::ExecuteCommandOptions{
                        .commands = getCommandList(),
                    },
                .callHierarchyProvider = true,
                .inlayHintProvider =
                    lsp::InlayHintOptions{
                        .resolveProvider = false,
                    },

            },
        .serverInfo =
            lsp::ServerInfo{.name = "slang-server",
                            .version = fmt::format("{}.{}.{}+{}\n", VersionInfo::getMajor(),
                                                   VersionInfo::getMinor(), VersionInfo::getPatch(),
                                                   VersionInfo::getHash())},
    };

    INFO("Initialize result: {} ", rfl::json::write(result));

    return result;
}

void SlangServer::onInitialized(const lsp::InitializedParams&) {
    INFO("Server initialized at {}", m_workspaceFolder ? m_workspaceFolder->uri.getPath() : "none");
    m_client.setConfig(m_config);

    m_client.deferDiagnostics = false;
    if (m_driver)
        m_driver->diagClient->pushDiags();

    if (m_workspaceFolder) {
        auto options = m_fileWatchers.registrationOptions(m_workspaceFolder->uri);

        m_client.getClientRegisterCapability(
            lsp::RegistrationParams{.registrations{lsp::Registration{
                .id = "slang-server-file-watcher",
                .method = "workspace/didChangeWatchedFiles",
                .registerOptions = rfl::to_generic<rfl::UnderlyingEnums>(options),
            }}});
    }

    if (m_client.capabilities.formattingDynamicRegistration) {
        m_formattingRegistered = false;
        updateFormattingRegistration();
    }
}

void SlangServer::updateFormattingRegistration() {
    const bool wanted = !m_formatters.empty();
    if (!m_formattingRegistered || *m_formattingRegistered == wanted)
        return;
    const std::string id = "slang-server-formatting";
    const std::string method = "textDocument/formatting";
    if (wanted) {
        m_client.getClientRegisterCapability(
            lsp::RegistrationParams{.registrations{lsp::Registration{.id = id, .method = method}}});
    }
    else {
        m_client.getClientUnregisterCapability(lsp::UnregistrationParams{
            .unregisterations{lsp::Unregistration{.id = id, .method = method}}});
    }
    m_formattingRegistered = wanted;
}

void SlangServer::setExplore() {
    // Clear any existing diagnostics and set mode to explore
    m_buildfile = std::nullopt;
    m_topFile = std::nullopt;

    // Move data into the Server Driver
    const auto workspacePath = m_workspaceFolder ? std::optional<std::string_view>(
                                                       m_workspaceFolder->uri.getPath())
                                                 : std::nullopt;
    m_driver = ServerDriver::createForExplore(m_indexer, m_client, m_config, workspacePath,
                                              m_driver.get());
    m_driver->diagClient->pushDiags();
}

std::monostate SlangServer::setTopLevel(const std::string& path) {
    if (path.empty()) {
        setExplore();
        return std::monostate{};
    }

    const auto workspacePath = m_workspaceFolder ? std::optional<std::string_view>(
                                                       m_workspaceFolder->uri.getPath())
                                                 : std::nullopt;

    // Resolve relative paths against the workspace folder. The driver keys its documents by
    // absolute-path URI, so an unresolved relative path matches nothing and the top level
    // silently fails to load.
    auto topPath = fs::path(path);
    if (topPath.is_relative()) {
        if (!workspacePath) {
            m_client.showError(fmt::format(
                "Cannot set top level to relative path {}: no workspace folder to resolve it "
                "against. Use an absolute path.",
                path));
            return std::monostate{};
        }
        topPath = (fs::path(*workspacePath) / topPath).lexically_normal();
    }

    INFO("Setting top level to {}", topPath.string());
    m_buildfile = std::nullopt;
    m_topFile = topPath.string();

    m_driver = ServerDriver::createFromTop(m_indexer, m_client, m_config, URI::fromFile(topPath),
                                           workspacePath, m_driver.get());

    return std::monostate{};
}

std::monostate SlangServer::setBuildFile(const std::string& path) {
    if (path.empty()) {
        setExplore();
        return std::monostate{};
    }
    m_topFile = std::nullopt;
    m_buildfile = path;

    const auto workspacePath = m_workspaceFolder ? std::optional<std::string_view>(
                                                       m_workspaceFolder->uri.getPath())
                                                 : std::nullopt;
    m_driver = ServerDriver::createFromFileLists(m_indexer, m_client, m_config,
                                                 std::vector<std::string>{path}, workspacePath,
                                                 m_driver.get());
    return std::monostate{};
}

std::vector<hier::InstanceSet> SlangServer::getScopesByModule(const std::monostate&) {
    if (!m_driver->comp) {
        ERROR("No compilation available, cannot get scopes by module");
        return {};
    }
    return m_driver->comp->getScopesByModule();
}

std::vector<hier::QualifiedInstance> SlangServer::getInstancesOfModule(
    const std::string moduleName) {
    if (!m_driver->comp) {
        ERROR("No compilation available, cannot get instances of module {}", moduleName);
        return {};
    }
    std::vector<hier::QualifiedInstance> result;
    m_driver->comp->getInstanceIndex().visit(moduleName, [&](const auto& site,
                                                             std::string_view path) {
        result.push_back(hier::toQualifiedInstance(site, m_driver->sm, std::string(path)));
    });
    if (result.empty())
        m_client.showError(fmt::format("Module {} not found", moduleName));
    return result;
}

bool SlangServer::expandMacros(ExpandMacroArgs args) {
    auto doc = m_driver->getDocument(URI::fromFile(args.src));

    if (!doc) {
        return false;
    }

    auto analysis = doc->getAnalysis();
    const auto& expansions = analysis->syntaxes.macroExpansions;
    std::vector<const syntax::SyntaxNode*> usages;
    for (const auto& [usage, _] : expansions)
        usages.push_back(usage);
    std::ranges::sort(usages, [](const auto* left, const auto* right) {
        auto a = left->sourceRange();
        auto b = right->sourceRange();
        return a.start() != b.start() ? a.start() < b.start() : a.end() > b.end();
    });

    auto text = doc->getText();
    text.remove_suffix(1);
    std::string expanded;
    size_t offset = 0;
    for (const auto* usage : usages) {
        auto range = usage->sourceRange();
        // An outer expansion already contains the expansions of its macro arguments.
        if (range.start().offset() < offset)
            continue;
        expanded.append(text.substr(offset, range.start().offset() - offset));
        expanded.append(expansions.at(usage).getText());
        offset = range.end().offset();
    }
    expanded.append(text.substr(offset));
    // Preserve source line endings without Windows text-mode translation.
    std::ofstream file(args.dst, std::ios::binary);
    file.exceptions(std::ios::failbit | std::ios::badbit);
    file.write(expanded.data(), static_cast<std::streamsize>(expanded.size()));
    file.flush();
    return true;
}

std::vector<std::string> SlangServer::getFilesContainingModule(const std::string moduleName) {
    // lookup in index
    auto paths = m_indexer.getFilesForSymbol(moduleName);
    auto transformed = paths | std::ranges::views::transform(
                                   [](const auto& path) { return path.string(); });
    return std::vector<std::string>(transformed.begin(), transformed.end());
}

std::vector<hier::HierItem_t> SlangServer::getScope(const std::string& hierPath) {
    if (!m_driver->comp) {
        ERROR("No compilation available, cannot get scope for {}", hierPath);
        return {};
    }
    return m_driver->comp->getScope(hierPath);
}

// Returns scopes up to the last resolvable segment of the provided hierarchical path.
std::vector<hier::ScopeStep> SlangServer::getScopes(const std::string& hierPath,
                                                    const lsp::RequestContext& ctx) {
    if (!m_driver->comp) {
        ctx.error("No compilation available, cannot get scopes for {}", hierPath);
        return {};
    }
    auto scopes = m_driver->comp->getScopes(hierPath, ctx);
    ctx.info("Resolved {} hierarchy scopes for {}", scopes.size(), hierPath);
    return scopes;
}

bool SlangServer::setActiveInstance(const std::string& hierPath) {
    if (!m_driver || !m_driver->setActiveInstance(hierPath)) {
        m_client.showError(fmt::format("Failed to set active instance {}", hierPath));
        return false;
    }
    return true;
}

bool SlangServer::activateInstance(const SlangLspClient::ActivateInstanceParams& params,
                                   const lsp::RequestContext& ctx) {
    ctx.throwIfCancelled("before activating instance");
    if (!setActiveInstance(params.hierPath))
        return false;

    m_client.onActiveInstanceChanged(params);
    if (params.interactionSource == SlangLspClient::InteractionSource::codeLensGotoInstantiation) {
        showHierLocation({.hierPath = params.hierPath, .takeFocus = true});
    }
    ctx.info("Activated instance {}", params.hierPath);
    return true;
}

std::optional<hier::QualifiedInstance> SlangServer::getActiveInstance(
    const std::string& moduleName) {
    if (!m_driver->comp) {
        ERROR("No compilation available, cannot get active instance for {}", moduleName);
        return std::nullopt;
    }
    return m_driver->comp->getActiveInstance(moduleName);
}

std::optional<lsp::Location> SlangServer::getHierLocation(const std::string& hierPath) {
    if (!m_driver->comp) {
        ERROR("No compilation available, cannot resolve location for {}", hierPath);
        return std::nullopt;
    }
    auto location = m_driver->comp->getHierLocation(hierPath);
    if (location) {
        return location;
    }

    // Packages aren't always part of the active build; fall back to any open doc.
    auto separator = hierPath.rfind("::");
    if (separator == std::string::npos) {
        WARN("getHierLocation: failed to resolve {}", hierPath);
        return std::nullopt;
    }
    auto packageName = std::string_view(hierPath).substr(0, separator);
    auto memberName = std::string_view(hierPath).substr(separator + 2);
    // Analyzing a document can load its dependencies, which adds to docs
    std::vector<std::shared_ptr<SlangDoc>> currentDocs;
    currentDocs.reserve(m_driver->docs.size());
    for (const auto& entry : m_driver->docs)
        currentDocs.push_back(entry.second);
    for (const auto& doc : currentDocs) {
        auto analysis = doc->getAnalysis();
        auto* pkg = analysis->getCompilation()->getPackage(packageName);
        auto* member = pkg ? pkg->lookupName(memberName) : nullptr;
        if (!member) {
            continue;
        }
        if (member->location.valid()) {
            auto memberLoc = toLocation(member->location, m_driver->sm);
            if (!memberLoc.uri.getPath().empty()) {
                return memberLoc;
            }
        }
        if (auto* syntax = member->getSyntax()) {
            auto memberLoc = toLocation(syntax->sourceRange(), m_driver->sm);
            if (!memberLoc.uri.getPath().empty()) {
                return memberLoc;
            }
        }
    }
    WARN("getHierLocation: failed to resolve {}", hierPath);
    return std::nullopt;
}

std::monostate SlangServer::showHierLocation(const ShowHierLocationArgs& args) {
    auto location = getHierLocation(args.hierPath);
    if (!location) {
        return {};
    }
    m_client.onShowDocument(lsp::ShowDocumentParams{
        .uri = location->uri,
        .takeFocus = args.takeFocus,
        .selection = location->range,
    });
    return {};
}

std::monostate SlangServer::showLocation(const lsp::Location& location) {
    m_client.onShowDocument(lsp::ShowDocumentParams{
        .uri = location.uri,
        .takeFocus = true,
        .selection = location.range,
    });
    return {};
}

std::monostate SlangServer::openModuleDefinition(const std::string& moduleName) {
    if (!m_driver->comp) {
        ERROR("No compilation available, cannot open module definition for {}", moduleName);
        return {};
    }
    const auto& modules = m_driver->comp->getInstanceIndex().modules();
    auto it = modules.find(moduleName);
    if (it == modules.end()) {
        WARN("openModuleDefinition: module {} has no instances", moduleName);
        return {};
    }
    auto declLoc = toLocation(it->second.definition->location, m_driver->sm);
    if (declLoc.uri.getPath().empty()) {
        WARN("openModuleDefinition: module {} declaration has no source location", moduleName);
        return {};
    }
    if (m_driver->isDocumentOpen(declLoc.uri)) {
        return {};
    }
    m_client.onShowDocument(lsp::ShowDocumentParams{
        .uri = declLoc.uri,
        .takeFocus = false,
        .selection = declLoc.range,
    });
    return {};
}

// TODO -- Underlying InstanceVisitor implementation is slow for larger designs -- fix
// Currently InstanceVisitor walks the entire design searching for symbols which match
// the provided location.  Instead we should use the ShallowAnalysis to find all the
// containing module instances.  This assumes that hierarchical references don't leave
// a given module.  We should make sure slang can warn for this so that people can lint
// their designs accordingly, fail gracefully when this happens and if really needed
// provided a slower / more thorough fallback when this rule is violated (last part is debatable).
// We won't be able to fully depend on the ShallowAnalysis to give us all instances because
// it won't actually know things such as how generate loops were evaluated.  Either we can
// crawl the AST limited just to the modules in question or we can attempt to use the
// provided hierarchical path to deduce where such points may be and then use the remainder
// of the provided path.
std::vector<std::string> SlangServer::getInstances(const lsp::TextDocumentPositionParams& params) {
    if (!m_driver->comp) {
        ERROR("No compilation available, cannot get instances");
        return {};
    }
    return m_driver->comp->getInstances(params);
}

std::vector<std::string> SlangServer::getModulesInFile(const std::string path) {
    // just use the shallow compilation
    return m_driver->getModulesInFile(path);
}

std::monostate SlangServer::addToWaveform(const waves::ItemToWaveform& params) {
    if (!m_wcpClient.has_value() || !m_wcpClient->running()) {
        ERROR("No WCP session available, cannot add items");
        return std::monostate{};
    }

    m_wcpClient->addItem(params);

    return std::monostate{};
}

std::monostate SlangServer::openWaveform(const std::string& path) {
    std::string wcpCommand("surfer --wcp-initiate {}");
    if (m_config.wcpCommand.value()) {
        wcpCommand = *m_config.wcpCommand.value();
    }
    if (m_wcpClient.has_value() && m_wcpClient->running()) {
        m_client.showInfo(fmt::format("Opening waveform from {} (reusing WCP)", path));
    }
    else {
        m_client.showInfo(fmt::format("Opening waveform from {} (creating WCP)", path));
        m_wcpClient.emplace(this, wcpCommand);
        if (!m_wcpClient->running()) {
            m_client.showError(
                fmt::format("Could not connect to the waveform viewer started with '{}'",
                            m_config.wcpCommand.value().value_or("surfer --wcp-initiate {}")));
            return std::monostate{};
        }
    }
    m_wcpClient->loadWaveform(path);

    return std::monostate{};
}

void SlangServer::onGotoDeclaration(const std::string& path) {
    if (m_driver->comp) {
        auto showDocParams = m_driver->comp->getHierDocParams(path);
        if (showDocParams) {
            m_client.onShowDocument(*showDocParams);
        }
    }
}

void SlangServer::onWaveformLoaded(const std::string& path) {
    if (m_config.buildPattern.value().has_value()) {
        fs::path waveform{path};
        std::string waveStem{waveform.stem().string()};
        std::string buildFile{
            fmt::vformat(*m_config.buildPattern.value(), fmt::make_format_args(waveStem))};
        if (fs::exists(buildFile)) {
            setBuildFile(buildFile);
        }
    }
}

std::optional<std::vector<lsp::CallHierarchyItem>> SlangServer::getDocPrepareCallHierarchy(
    const lsp::CallHierarchyPrepareParams& params) {
    if (!m_driver->comp) {
        ERROR("No compilation available, cannot trace cones");
        return std::nullopt;
    }

    return m_driver->comp->getDocPrepareCallHierarchy(params);
}

// TODO: Use custom client code to render drivers/loads
std::optional<std::vector<lsp::CallHierarchyIncomingCall>> SlangServer::
    getCallHierarchyIncomingCalls(const lsp::CallHierarchyIncomingCallsParams& params) {
    if (!m_driver->comp) {
        ERROR("No compilation available, cannot trace cones");
        return std::nullopt;
    }
    // Drivers are presented as "incoming calls" in the call hierarchy view.
    std::vector<lsp::CallHierarchyIncomingCall> result;
    for (const auto& entry : m_driver->comp->getDriverCone(params.item.name).getLocations()) {
        result.push_back({
            .from =
                {
                    .name = entry.path,
                    .uri = entry.location.uri,
                    .range = entry.location.range,
                    .selectionRange = entry.location.range,
                },
            // This is intended to show the 'edge', which would be where this driver
            // connects to the current item. This could be multiple locations in a
            // process. For the default neovim UI, these need a location.
            .fromRanges = {entry.location.range},
        });
    }
    return result;
}

std::optional<std::vector<lsp::CallHierarchyOutgoingCall>> SlangServer::
    getCallHierarchyOutgoingCalls(const lsp::CallHierarchyOutgoingCallsParams&) {
    m_client.showWarning("Load tracing through the call hierarchy is not currently supported");

    // This was removed since showing loads through this route can't work accross files - it doesn't
    // fit this lsp method.

    // In the future we can add:
    // - Actual call hierarchies, although these won't be very deep/useful in hdl, but perhaps dv
    // - Module Hierarchies
    return std::nullopt;
}

std::vector<std::string> SlangServer::getDrivers(const std::string& path) {
    if (!m_driver->comp) {
        ERROR("No compilation available, cannot trace cones");
        return {};
    }
    return m_driver->comp->getDriverCone(path).getPaths();
}

std::vector<std::string> SlangServer::getLoads(const std::string& path) {
    if (!m_driver->comp) {
        ERROR("No compilation available, cannot trace cones");
        return {};
    }
    return m_driver->comp->getLoadCone(path).getPaths();
}

static rfl::Result<std::vector<std::string>> parseFormatterCommand(
    const std::string& rawCommand, const std::map<std::string, std::string>& env) {
    auto command = Config::expandPathVariables(rawCommand, env);
    if (!command) {
        return rfl::error(
            fmt::format("Invalid formatter command '{}': {}", rawCommand, command.error().what()));
    }
    // Split on whitespace, keeping quoted sections together.
    std::vector<std::string> arguments;
    bool inArgument = false;
    char quote = 0;
    for (char ch : *command) {
        if (quote ? ch == quote : (ch == '"' || ch == '\'')) {
            quote = quote ? 0 : ch;
            if (!inArgument)
                arguments.emplace_back();
            inArgument = true;
        }
        else if (!quote && std::isspace(static_cast<unsigned char>(ch))) {
            inArgument = false;
        }
        else {
            if (!inArgument)
                arguments.emplace_back();
            inArgument = true;
            arguments.back() += ch;
        }
    }
    if (arguments.empty())
        return rfl::error("Formatter command is empty");
    return arguments;
}

bool SlangServer::loadConfig(const Config& config, bool forceIndexing, bool requireValidConfig) {
    bool validPaths = true;
    auto validatePaths = [&](const std::vector<std::string>& paths, std::string_view field) {
        for (const auto& path : paths) {
            if (auto expanded = Config::expandPathVariables(path, config.env.value()); !expanded) {
                validPaths = false;
                auto message =
                    fmt::format("Invalid {} path '{}': {}. See [Environment setup]("
                                "https://hudson-trading.github.io/slang-server/start/config/"
                                "#environment-variables) for configuration instructions.",
                                field, path, expanded.error().what());
                if (requireValidConfig) {
                    WARN("{}", message);
                }
                else {
                    m_client.showError(message);
                }
            }
        }
    };
    if (config.build.value())
        validatePaths({*config.build.value()}, "build");
    validatePaths(config.incdirs.value(), "incdirs");
    for (size_t i = 0; i < config.index.value().size(); ++i) {
        const auto& entry = config.index.value()[i];
        validatePaths(entry.dirs.value(), fmt::format("index[{}].dirs", i));
        if (entry.excludeDirs.value())
            validatePaths(*entry.excludeDirs.value(), fmt::format("index[{}].excludeDirs", i));
    }
    if (!validPaths && requireValidConfig)
        return false;

    const auto workspacePath = m_workspaceFolder ? std::optional<std::string_view>(
                                                       m_workspaceFolder->uri.getPath())
                                                 : std::nullopt;
    std::optional<std::string> buildfile;
    if (requireValidConfig && m_buildfile) {
        buildfile = m_buildfile;
        if (m_config.build.value()) {
            if (auto previous = Config::expandPathVariables(*m_config.build.value(),
                                                            m_config.env.value())) {
                auto path = fs::path(*previous);
                if (path.is_relative() && workspacePath)
                    path = fs::path(*workspacePath) / path;
                // Re-resolve configured builds while retaining builds selected by the client.
                if (path.lexically_normal() == fs::path(*buildfile).lexically_normal())
                    buildfile.reset();
            }
        }
    }
    if (!buildfile && config.build.value()) {
        if (auto expanded = Config::expandPathVariables(*config.build.value(),
                                                        config.env.value())) {
            auto path = fs::path(*expanded);
            if (!path.empty() && path.is_relative() && m_workspaceFolder)
                path = fs::path(m_workspaceFolder->uri.getPath()) / path;
            buildfile = path.string();
            if (!requireValidConfig)
                m_client.showInfo("Using build file: " + *buildfile);
        }
    }
    std::unique_ptr<ServerDriver> newDriver;
    if (buildfile) {
        newDriver = ServerDriver::createFromFileLists(m_indexer, m_client, config, {*buildfile},
                                                      workspacePath, m_driver.get(),
                                                      requireValidConfig);
    }
    else {
        newDriver = ServerDriver::createForExplore(m_indexer, m_client, config, workspacePath,
                                                   m_driver.get(), requireValidConfig);
    }
    if (!newDriver)
        return false;

    auto old_config = m_config;
    m_config = config;
    m_formatters.clear();
    for (const auto& entry : config.formatters.value()) {
        auto arguments = parseFormatterCommand(entry.command.value(), config.env.value());
        auto useScope = entry.useSlangFormatScope.value();
        if (!useScope && arguments) {
            auto executable = fs::path(arguments->front()).filename().string();
#ifdef _WIN32
            slang::strToLower(executable);
#endif
            useScope = (executable == "slang-format" || executable == "slang-format.exe") &&
                       std::ranges::none_of(*arguments, [](const std::string& arg) {
                           return arg == "--config" || arg.starts_with("--config=") ||
                                  arg == "--config-json" || arg.starts_with("--config-json=");
                       });
        }
        m_formatters.push_back({entry, std::move(arguments), useScope.value_or(false)});
    }
    m_driver = std::move(newDriver);
    m_buildfile = std::move(buildfile);
    m_topFile.reset();
    m_configReloadPending = false;
    m_driver->diagClient->pushDiags();

    if (!m_config.indexGlobs.get().empty() || !m_config.excludeDirs.get().empty()) {
        // Deprecated config globs
        WARN("Using legacy indexGlobs or excludeDirs from config, please migrate to 'index' "
             "field");
        auto indexGlobs = m_config.getIndexGlobs();
        if (forceIndexing || (old_config.getIndexGlobs() != indexGlobs ||
                              (old_config.excludeDirs.value() != m_config.excludeDirs.value()))) {
            INFO("Updating index globs");
            if (!m_workspaceFolder) {
                // Filter to abs path globs if there's no workspace folder
                std::vector<std::string> filtered;
                std::copy_if(indexGlobs.begin(), indexGlobs.end(), std::back_inserter(filtered),
                             [](const auto& glob) {
                                 return std::filesystem::path(glob).is_absolute();
                             });
                indexGlobs = std::move(filtered);
            }
            INFO("Indexing with globs: {}", fmt::join(indexGlobs, ", "));
            m_indexer.setNumThreads(m_config.indexingThreads.value());
            m_indexer.startIndexing(indexGlobs, m_config.excludeDirs.value(), false,
                                    m_config.env.value());
        }
    }
    else if (forceIndexing) {
        auto maybePath = m_workspaceFolder.has_value()
                             ? std::optional<std::string_view>(m_workspaceFolder->uri.getPath())
                             : std::nullopt;

        m_indexer.setNumThreads(m_config.indexingThreads.value());
        m_indexer.startIndexing(m_config.index.value(), maybePath, false, m_config.env.value());
    }

    // Send config to editor client if it needs to parse general configs
    m_client.setConfig(m_config);
    updateFormattingRegistration();
    return true;
}

bool SlangServer::loadConfig(bool requireValidConfig) {
    std::optional<std::string> workspaceConf, userConf, localConf;

    if (m_workspaceFolder) {
        auto fsPath = fs::path(m_workspaceFolder->uri.getPath());
        workspaceConf = (fsPath / ".slang" / "server.json").string();
        localConf = (fsPath / ".slang" / "local" / "server.json").string();
    }
    else {
        WARN("No workspace folder provided, skipping workspace config");
    }

    auto home = std::getenv("HOME");
    if (home && !std::getenv("SLANG_SERVER_TESTS"))
        userConf = (fs::path(home) / ".slang" / "server.json").string();

    auto config = Config::fromFiles(workspaceConf, userConf, localConf);
    if (!config) {
        if (requireValidConfig) {
            WARN("Config reload failed: {}", config.error().what());
            return false;
        }
        m_client.showError(config.error().what());
        return m_driver ? false : loadConfig(Config{}, true);
    }
    return loadConfig(*config, true, requireValidConfig);
}

std::monostate SlangServer::addDefine(const std::string& macroName) {
    if (!m_workspaceFolder) {
        m_client.showError("Cannot add define: no workspace folder");
        return {};
    }

    auto localConfigPath = fs::path(m_workspaceFolder->uri.getPath()) / ".slang" / "local" /
                           "server.json";

    // Read existing config or start fresh
    rfl::Generic::Object obj;
    if (fs::exists(localConfigPath)) {
        auto file = std::ifstream(localConfigPath);
        auto jsonstr = std::string(std::istreambuf_iterator<char>(file),
                                   std::istreambuf_iterator<char>());
        auto generic = rfl::json::read<rfl::Generic>(
            jsonstr, YYJSON_READ_ALLOW_COMMENTS | YYJSON_READ_ALLOW_TRAILING_COMMAS);
        if (generic) {
            auto maybeObj = generic->to_object();
            if (maybeObj)
                obj = *maybeObj;
        }
    }

    // Append -DMACRO to flags
    std::string newFlag = "-D" + macroName;
    std::string flags;
    if (auto existing = obj["flags"].to_string()) {
        flags = *existing;
        if (!flags.empty())
            flags += " ";
    }
    flags += newFlag;
    obj["flags"] = rfl::Generic(flags);

    // Ensure directory exists and write
    fs::create_directories(localConfigPath.parent_path());
    {
        auto out = std::ofstream(localConfigPath);
        out << rfl::json::write(rfl::Generic(obj), YYJSON_WRITE_PRETTY_TWO_SPACES);
    }

    INFO("Added {} to {}", newFlag, localConfigPath.string());

    // Reload config, preserving build file state
    auto savedBuildfile = m_buildfile;
    loadConfig();
    if (savedBuildfile)
        setBuildFile(*savedBuildfile);

    return {};
}

bool SlangServer::autoConfigure(const std::monostate&) {
    if (!m_workspaceFolder) {
        m_client.showError("Cannot auto-configure: no workspace folder");
        return false;
    }

    const auto root = fs::path(m_workspaceFolder->uri.getPath());
    const auto configPath = root / ".slang/server.json";
    try {
        rfl::Generic::Object obj;
        std::vector<std::string> incdirs;
        if (fs::exists(configPath)) {
            auto file = std::ifstream(configPath);
            if (!file)
                throw std::runtime_error("cannot read " + configPath.string());
            auto text = std::string(std::istreambuf_iterator<char>(file), {});
            auto json = rfl::json::read<rfl::Generic>(text, YYJSON_READ_ALLOW_COMMENTS |
                                                                YYJSON_READ_ALLOW_TRAILING_COMMAS);
            if (!json || !json->to_object())
                throw std::runtime_error("invalid JSON object in " + configPath.string());
            obj = *json->to_object();
            if (obj.count("incdirs")) {
                auto parsed = rfl::from_generic<std::vector<std::string>>(obj["incdirs"]);
                if (!parsed)
                    throw std::runtime_error("incdirs must be a list of strings in " +
                                             configPath.string());
                incdirs = *parsed;
            }
        }

        std::vector<Config::IndexConfig> workspaceIndex;
        if (obj.count("index")) {
            auto parsed =
                rfl::from_generic<std::vector<Config::IndexConfig>, rfl::DefaultIfMissing>(
                    obj["index"]);
            if (!parsed)
                throw std::runtime_error("invalid index configuration in " + configPath.string());
            workspaceIndex = *parsed;
        }
        const bool legacyIndex = !m_config.indexGlobs.value().empty() ||
                                 !m_config.excludeDirs.value().empty();
        bool exclusionsChanged = false;
        if (!legacyIndex) {
            for (auto& entry : workspaceIndex) {
                if (auto& exclusions = entry.excludeDirs.value(); exclusions) {
                    exclusionsChanged |= std::erase_if(*exclusions, [](const auto& path) {
                                             return (path.starts_with("./") ||
                                                     fs::path(path).is_absolute()) &&
                                                    path.find_first_of("*?") != std::string::npos;
                                         }) != 0;
                }
            }
        }
        m_indexer.setNumThreads(m_config.indexingThreads.value());
        if (legacyIndex)
            m_indexer.startIndexing(m_config.getIndexGlobs(), m_config.excludeDirs.value(), true,
                                    m_config.env.value());
        else
            m_indexer.startIndexing(m_config.index.value(), root.string(), true,
                                    m_config.env.value());

        auto ignored = m_indexer.getGitIgnoreMatches(root, workspaceIndex, m_config.env.value());
        auto within = [](const fs::path& path, const fs::path& directory) {
            auto relative = path.lexically_normal().lexically_relative(
                directory.lexically_normal());
            return !relative.empty() && !relative.is_absolute() && *relative.begin() != "..";
        };
        const auto workspaceEntries = workspaceIndex.size();
        if (!legacyIndex &&
            Indexer::usesDefaultWorkspaceIndex(m_config.index.value(), root, m_config.env.value()))
            workspaceIndex.push_back({.dirs = std::vector<std::string>{"."}});
        auto indexesDirectory = [&](const Config::IndexConfig& entry, const fs::path& directory) {
            return std::ranges::any_of(entry.dirs.value(), [&](const auto& indexRoot) {
                auto expanded = Config::expandPathVariables(indexRoot, m_config.env.value());
                if (!expanded)
                    return false;
                auto path = root / *expanded;
                return within(directory, path) || within(path, directory);
            });
        };
        struct InferredExclusion {
            fs::path directory;
            std::string path;
            std::string rule;
            bool useName;
        };
        std::vector<InferredExclusion> inferredExclusions;
        std::vector<fs::path> excludedDirectories;
        bool refreshExclusions = false;
        for (const auto& match : ignored) {
            if (!match.files.empty())
                INFO("Auto-configure: {} indexed files match Git ignore rule {} (example: {})",
                     match.files.size(), match.rule, match.files.front().generic_string());
            if (legacyIndex)
                continue;
            for (const auto& directory : match.directories) {
                const auto absolute = (root / directory).lexically_normal();
                const auto name = directory.filename().string();
                const bool useName = std::ranges::find(match.names, name) != match.names.end();
                const auto path = useName ? name : "./" + directory.generic_string();
                bool inherited = false;
                for (size_t i = workspaceEntries; i < m_config.index.value().size(); ++i)
                    inherited |= indexesDirectory(m_config.index.value()[i], absolute);
                if (inherited)
                    continue;
                bool coveredExclusion = false;
                for (const auto& entry : workspaceIndex) {
                    if (!indexesDirectory(entry, absolute))
                        continue;
                    const auto& exclusions = entry.excludeDirs.value();
                    refreshExclusions |= !exclusions ||
                                         std::ranges::find(*exclusions, path) == exclusions->end();
                    coveredExclusion = true;
                }
                if (coveredExclusion) {
                    excludedDirectories.push_back(absolute);
                    inferredExclusions.push_back({absolute, path, match.rule, useName});
                }
            }
        }
        // Ignored generated sources must not widen the suggested roots. Persist exclusions only
        // after those roots are known, so unrelated folders from the initial crawl are omitted.
        if (refreshExclusions)
            m_indexer.excludeDirectories(excludedDirectories);
        size_t ignoredFiles = 0;
        std::vector<std::string> ignoredExamples;
        for (const auto& match : ignored) {
            for (const auto& file : match.files) {
                if (std::ranges::any_of(excludedDirectories, [&](const auto& directory) {
                        return within(root / file, directory);
                    }))
                    continue;
                ++ignoredFiles;
                if (ignoredExamples.size() < 5)
                    ignoredExamples.push_back(file.generic_string());
            }
        }
        if (ignoredFiles) {
            m_client.showWarning(fmt::format(
                "Auto-configure found {} indexed {} matched by Git ignore rules that could not "
                "be excluded as whole directories, including {}. See the server log for matching "
                "rules.",
                ignoredFiles, ignoredFiles == 1 ? "file" : "files",
                fmt::join(ignoredExamples, ", ")));
        }
        auto isWorkspaceRoot = [&](const std::string& directory) {
            auto expanded = Config::expandPathVariables(directory, m_config.env.value());
            return expanded &&
                   (root / *expanded).lexically_normal().lexically_relative(root) == ".";
        };
        bool inferIndex = !legacyIndex &&
                          std::ranges::any_of(workspaceIndex, [&](const auto& entry) {
                              return std::ranges::any_of(entry.dirs.value(), isWorkspaceRoot);
                          });
        for (const auto* field : {"indexGlobs", "excludeDirs"}) {
            if (obj.count(field)) {
                auto entries = obj[field].to_array();
                inferIndex &= entries && entries->empty();
            }
        }
        std::vector<std::string> indexDirectories;
        if (inferIndex) {
            for (const auto& directory : m_indexer.getSuggestedIndexDirectories(root))
                indexDirectories.push_back(directory.generic_string());
        }
        if (!indexDirectories.empty()) {
            for (auto& entry : workspaceIndex) {
                std::vector<std::string> directories;
                for (const auto& directory : entry.dirs.value()) {
                    if (isWorkspaceRoot(directory)) {
                        auto prefix = directory.find('$') == std::string::npos
                                          ? fs::path()
                                          : fs::path(directory);
                        for (const auto& suggested : indexDirectories)
                            directories.push_back((prefix / suggested).generic_string());
                    }
                    else
                        directories.push_back(directory);
                }
                entry.dirs.value() = std::move(directories);
            }
        }
        for (const auto& inferred : inferredExclusions) {
            bool changed = false;
            for (auto& entry : workspaceIndex) {
                if (!indexesDirectory(entry, inferred.directory))
                    continue;
                auto& exclusions = entry.excludeDirs.value();
                if (!exclusions)
                    exclusions.emplace();
                if (inferred.useName) {
                    changed |= std::erase_if(*exclusions, [&](const auto& existing) {
                                   return existing != inferred.path &&
                                          (existing.starts_with("./") ||
                                           fs::path(existing).is_absolute()) &&
                                          existing.find_first_of("*?") == std::string::npos &&
                                          within(root / existing, inferred.directory);
                               }) != 0;
                }
                if (std::ranges::find(*exclusions, inferred.path) == exclusions->end()) {
                    exclusions->push_back(inferred.path);
                    changed = true;
                }
            }
            exclusionsChanged |= changed;
            if (changed)
                INFO("Auto-configure: excluding {} from index ({})", inferred.path, inferred.rule);
        }

        std::unordered_set<fs::path> configured;
        for (const auto& path : m_config.incdirs.value()) {
            if (auto expanded = Config::expandPathVariables(path, m_config.env.value()))
                configured.insert(fs::weakly_canonical(root / *expanded));
        }
        for (const auto& path : incdirs) {
            if (auto expanded = Config::expandPathVariables(path, m_config.env.value()))
                configured.insert(fs::weakly_canonical(root / *expanded));
        }

        const std::vector<fs::path> configuredDirectories(configured.begin(), configured.end());
        const auto conflicts = m_indexer.getConflictingIncludeDirectories(configuredDirectories);
        std::vector<std::string> skipped;
        size_t added = 0;
        for (const auto& path : m_indexer.getIncludeDirectories()) {
            if (configured.contains(path))
                continue;
            if (std::ranges::find(conflicts, path) != conflicts.end()) {
                skipped.push_back(path.lexically_relative(root).generic_string());
                continue;
            }
            auto relative = path.lexically_relative(root);
            incdirs.push_back((relative.empty() ? path : relative).generic_string());
            configured.insert(path);
            added++;
        }
        if (!skipped.empty()) {
            m_client.showWarning(fmt::format(
                "Auto-configure skipped include directories with conflicting headers: {}. "
                "Set their order in incdirs manually if needed.",
                fmt::join(skipped, ", ")));
        }
        if (added == 0 && indexDirectories.empty() && !exclusionsChanged) {
            m_client.showInfo("Auto-configure: no configuration changes found");
            return true;
        }

        if (added)
            obj["incdirs"] = rfl::to_generic(incdirs);
        if (!indexDirectories.empty() || exclusionsChanged) {
            auto entries = obj.count("index") ? *obj["index"].to_array() : rfl::Generic::Array{};
            for (size_t i = 0; i < workspaceIndex.size(); ++i) {
                auto entry = i < workspaceEntries ? *entries[i].to_object()
                                                  : *rfl::to_generic(workspaceIndex[i]).to_object();
                if (!indexDirectories.empty())
                    entry["dirs"] = rfl::to_generic(workspaceIndex[i].dirs.value());
                if (exclusionsChanged && workspaceIndex[i].excludeDirs.value())
                    entry["excludeDirs"] = rfl::to_generic(*workspaceIndex[i].excludeDirs.value());
                if (i < workspaceEntries)
                    entries[i] = entry;
                else
                    entries.push_back(entry);
            }
            obj["index"] = entries;
        }
        fs::create_directories(configPath.parent_path());
        const auto outputPath = fs::exists(configPath) ? fs::canonical(configPath) : configPath;
        const auto temporaryPath = outputPath.string() +
                                   fmt::format(".auto-configure-{}.tmp", slang::OS::getpid());
        slang::ScopeGuard cleanup([&] {
            std::error_code ec;
            fs::remove(temporaryPath, ec);
        });
        {
            auto file = std::ofstream(temporaryPath);
            file << rfl::json::write(rfl::Generic(obj), YYJSON_WRITE_PRETTY_TWO_SPACES) << '\n';
            file.close();
            if (!file)
                throw std::runtime_error("cannot write " + configPath.string());
        }
        fs::rename(temporaryPath, outputPath);

        auto savedBuild = m_buildfile;
        auto savedTop = m_topFile;
        loadConfig();
        if (savedBuild)
            setBuildFile(*savedBuild);
        if (savedTop)
            setTopLevel(*savedTop);
        std::vector<std::string> changes;
        if (added)
            changes.push_back(fmt::format("added {} include directories", added));
        if (exclusionsChanged)
            changes.push_back("updated index exclusions");
        if (!indexDirectories.empty())
            changes.push_back(
                fmt::format("set index directories to {}", fmt::join(indexDirectories, ", ")));
        m_client.showInfo(fmt::format("Auto-configure {} in {}", fmt::join(changes, " and "),
                                      configPath.string()));
        return true;
    }
    catch (const std::exception& error) {
        m_client.showError(fmt::format("Cannot auto-configure: {}", error.what()));
        return false;
    }
}

rfl::Variant<lsp::Definition, std::vector<lsp::DefinitionLink>, std::monostate> SlangServer::
    getDocDefinition(const lsp::DefinitionParams& params) {
    if (auto instance = m_driver->getDesignInstancePathAt(params.textDocument.uri,
                                                          params.position)) {
        activateInstance({
            .hierPath = std::move(*instance),
            .interactionSource = SlangLspClient::InteractionSource::editor,
        });
    }

    auto info = m_driver->getDefinitionInfoAt(params.textDocument.uri, params.position);
    if (m_client.capabilities.definitionLinksSupported)
        return info ? info->getDefinitionLspLinks() : std::vector<lsp::DefinitionLink>{};

    return lsp::Definition(info ? info->getDefinitionLspLocs() : std::vector<lsp::Location>{});
}

std::optional<lsp::Hover> SlangServer::getDocHover(const lsp::HoverParams& params) {
    return m_driver->getDocHover(params.textDocument.uri, params.position);
}

std::optional<std::vector<rfl::Variant<lsp::Command, lsp::CodeAction>>> SlangServer::
    getDocCodeAction(const lsp::CodeActionParams& params) {
    auto results = m_driver->codeActions.getCodeActions(params);
    if (results.empty())
        return std::nullopt;
    return results;
}

std::optional<std::vector<lsp::DocumentLink>> SlangServer::getDocDocumentLink(
    const lsp::DocumentLinkParams& params) {
    auto doc = m_driver->getDocument(params.textDocument.uri);
    if (!doc) {
        return std::nullopt;
    }
    return doc->getDocLinks();
}

rfl::Variant<std::vector<lsp::SymbolInformation>, std::vector<lsp::DocumentSymbol>, std ::monostate>
SlangServer::getDocDocumentSymbol(const lsp::DocumentSymbolParams& params) {
    auto doc = m_driver->getDocument(params.textDocument.uri);
    if (doc) {
        return doc->getSymbols();
    }
    ERROR("Document {} not found", params.textDocument.uri.getPath());
    return std::vector<lsp::SymbolInformation>{};
}

static bool pathIsWithin(const fs::path& path, fs::path directory) {
    directory = directory.lexically_normal();
    if (!directory.has_filename())
        directory = directory.parent_path();
    auto relative = path.lexically_relative(directory);
    return !relative.empty() && *relative.begin() != "..";
}

static bool inSlangFormatScope(const fs::path& path) {
    struct Scope {
        std::vector<std::string> projectPaths;
        std::vector<std::string> excludeDirectoryNames;
    };

    for (auto dir = fs::weakly_canonical(path.parent_path());; dir = dir.parent_path()) {
        auto configPath = dir / ".slang" / "format.json";
        if (fs::exists(configPath)) {
            auto scope = rfl::json::load<Scope, rfl::DefaultIfMissing>(configPath.string());
            if (!scope) {
                throw lsp::RequestFailed(fmt::format("Failed to read '{}': {}", configPath.string(),
                                                     scope.error().what()));
            }
            auto relative = fs::weakly_canonical(path).lexically_relative(dir);
            if (relative.empty() || *relative.begin() == "..")
                return true;
            for (const auto& part : relative.parent_path()) {
                if (std::ranges::find(scope->excludeDirectoryNames, part.string()) !=
                    scope->excludeDirectoryNames.end())
                    return false;
            }
            return scope->projectPaths.empty() ||
                   std::ranges::any_of(scope->projectPaths, [&](const std::string& entry) {
                       return pathIsWithin(relative, entry);
                   });
        }
        if (dir == dir.parent_path())
            return true;
    }
}

std::optional<std::vector<lsp::TextEdit>> SlangServer::getDocFormatting(
    const lsp::DocumentFormattingParams& params, lsp::RequestContext ctx) {
    auto doc = m_driver->getDocument(params.textDocument.uri);
    if (!doc)
        return std::nullopt;

    const auto path = fs::path(params.textDocument.uri.getPath()).lexically_normal();
    const auto root = m_workspaceFolder ? fs::path(m_workspaceFolder->uri.getPath())
                                        : fs::current_path();
    auto contains = [&](const std::optional<std::vector<std::string>>& dirs) {
        return dirs && std::ranges::any_of(*dirs, [&](const std::string& dir) {
                   return pathIsWithin(path, root / dir);
               });
    };
    auto formatter = std::ranges::find_if(m_formatters, [&](const DocumentFormatter& entry) {
        return (!entry.config.dirs.value() || contains(entry.config.dirs.value())) &&
               !contains(entry.config.excludeDirs.value());
    });
    if (formatter == m_formatters.end())
        return std::nullopt;
    if (formatter->useSlangFormatScope && !inSlangFormatScope(path))
        return std::vector<lsp::TextEdit>{};

    if (!formatter->arguments)
        throw lsp::RequestFailed(formatter->arguments.error().what());
    auto arguments = *formatter->arguments;
    for (auto& argument : arguments) {
        const std::string_view placeholder = "{file}";
        for (auto at = argument.find(placeholder); at != std::string::npos;
             at = argument.find(placeholder, at + path.string().size()))
            argument.replace(at, placeholder.size(), path.string());
    }

    auto text = doc->getText();
    if (!text.empty() && text.back() == '\0')
        text.remove_suffix(1);
    ctx.info("Running formatter: {}", fmt::join(arguments, " "));
    const auto timeout = std::chrono::milliseconds(formatter->config.timeout.value());
    auto result = runProcess(
        arguments, text,
        {.timeout = timeout,
         .cancelled = [&] { return ctx.isCancelled(); },
         // Formatted text is about the size of the input; far more means a runaway formatter.
         .maxOutput = 2 * text.size() + (1 << 20)});
    if (!result)
        throw lsp::RequestFailed(fmt::format("Failed to run formatter '{}'", arguments[0]));
    ctx.throwIfCancelled("formatter");

    // Show the first lines of what the formatter reported.
    auto firstLines = [](std::string_view message) {
        size_t end = 0;
        for (int line = 0; line < 5 && end != std::string_view::npos; ++line)
            end = message.find('\n', end + 1);
        return message.substr(0, end);
    };
    if (result->stopped == ProcessStop::Timeout) {
        throw lsp::RequestFailed(fmt::format("Formatting timed out after {}ms", timeout.count()));
    }
    if (result->stopped == ProcessStop::OutputLimit)
        throw lsp::RequestFailed("Formatter produced too much output");
    if (result->exitCode != 0) {
        throw lsp::RequestFailed(
            result->error.empty()
                ? fmt::format("Formatter exited with code {}", result->exitCode)
                : fmt::format("Formatting failed:\n{}", firstLines(result->error)));
    }
    if (result->output.empty())
        throw lsp::RequestFailed("Formatter produced no output");
    if (!result->error.empty())
        ctx.warn("Formatter reported:\n{}", firstLines(result->error));

    if (result->output == text)
        return std::vector<lsp::TextEdit>{};
    return std::vector<lsp::TextEdit>{lsp::TextEdit{
        .range = {.start = {0, 0},
                  .end = toPosition(slang::SourceLocation(doc->getBuffer(), text.size()),
                                    doc->getSourceManager())},
        .newText = std::move(result->output),
    }};
}

std::optional<std::vector<lsp::DocumentHighlight>> SlangServer::getDocDocumentHighlight(
    const lsp::DocumentHighlightParams& params) {
    return m_driver->getDocDocumentHighlight(params.textDocument.uri, params.position);
}

std::monostate SlangServer::onShutdown(const std::nullopt_t&) {
    INFO("Server shutting down");
    return std::monostate{};
}

void SlangServer::onDocDidOpen(const lsp::DidOpenTextDocumentParams& params) {
    m_driver->openDocument(params.textDocument.uri, params.textDocument.text);
}

void SlangServer::onDocDidChange(const lsp::DidChangeTextDocumentParams& params,
                                 lsp::RequestContext ctx) {
    m_driver->onDocDidChange(params, ctx);
}

void SlangServer::onDocDidSave(const lsp::DidSaveTextDocumentParams& params) {
    // Only process documents that have been explicitly opened by the client
    if (!m_driver->isDocumentOpen(params.textDocument.uri)) {
        return;
    }

    auto doc = m_driver->getDocument(params.textDocument.uri);
    if (!doc) {
        throw std::runtime_error(
            fmt::format("Document {} not found", params.textDocument.uri.getPath()));
    }

    // Validate that our view of the document is accurate
    if (params.text.has_value()) {
        std::string_view text = params.text.value();

        if (!doc->textMatches(text)) {
            // Recover by overwriting the buffer with the saved text
            INFO("Document text does not match on save, overwriting");
            m_driver->openDocument(params.textDocument.uri, text);
            doc = m_driver->getDocument(params.textDocument.uri);
        }
    }

    m_driver->onDocDidSave(*doc);
}

void SlangServer::onDocDidClose(const lsp::DidCloseTextDocumentParams& params) {
    // TODO: Add method in ServerDriver to check that the rc of the document is 1 before
    // removing (non-compilation mode)
    m_driver->closeDocument(params.textDocument.uri);
}

void SlangServer::registerFileWatchers() {
    m_fileWatchers = {};
    m_fileWatchers.addExtensions({".json"},
                                 [this](const lsp::DidChangeWatchedFilesParams&) {
                                     reloadWatchedConfig();
                                     return true;
                                 },
                                 {".slang/server.json", ".slang/local/server.json"});
    m_fileWatchers.addExtensions({".f"}, [this](const lsp::DidChangeWatchedFilesParams& params) {
        for (const auto& change : params.changes) {
            // Match Slang's canonical metadata keys without requiring the file to still exist.
            std::error_code ec;
            auto commandFile = fs::weakly_canonical(change.uri.getPath(), ec);
            if (ec)
                commandFile = change.uri.getPath();
            if (m_driver->driver.getCommandFileMetadata().contains(commandFile)) {
                reloadWatchedConfig();
                return true;
            }
        }
        return false;
    });
    m_fileWatchers.addExtensions({".sv", ".svh", ".v", ".vh"},
                                 [this](const lsp::DidChangeWatchedFilesParams& params) {
                                     m_indexer.onWorkspaceDidChangeWatchedFiles(params);
                                     m_driver->onWorkspaceDidChangeWatchedFiles(params);
                                     return false;
                                 });
}

void SlangServer::reloadWatchedConfig() {
    INFO("Config or build file changed, reloading");
    auto savedTop = m_topFile;
    if (loadConfig(/* requireValidConfig */ true)) {
        if (savedTop)
            setTopLevel(*savedTop);
        return;
    }
    m_configReloadPending = true;
    WARN("Keeping the current configuration; retrying on the next file change");
}

void SlangServer::onWorkspaceDidChangeWatchedFiles(const lsp::DidChangeWatchedFilesParams& params) {
    if (m_configReloadPending) {
        reloadWatchedConfig();
        // A successful reload re-indexes the workspace, which covers these changes
        if (!m_configReloadPending)
            return;
        // The reload is still failing, so keep the index and driver following source changes
        lsp::DidChangeWatchedFilesParams sources;
        std::ranges::copy_if(params.changes, std::back_inserter(sources.changes),
                             [](const lsp::FileEvent& change) {
                                 auto extension = fs::path(change.uri.getPath()).extension();
                                 return extension == ".sv" || extension == ".svh" ||
                                        extension == ".v" || extension == ".vh";
                             });
        if (!sources.changes.empty()) {
            m_indexer.onWorkspaceDidChangeWatchedFiles(sources);
            m_driver->onWorkspaceDidChangeWatchedFiles(sources);
        }
        return;
    }
    m_fileWatchers.dispatch(params);
}

static bool fuzzyMatch(std::string_view query, std::string_view candidate) {
    auto qi = query.begin();
    for (auto ci = candidate.begin(); qi != query.end() && ci != candidate.end(); ++ci) {
        if (static_cast<char>(std::tolower(static_cast<unsigned char>(*qi))) ==
            static_cast<char>(std::tolower(static_cast<unsigned char>(*ci)))) {
            ++qi;
        }
    }
    return qi == query.end();
}

rfl::Variant<std::vector<lsp::SymbolInformation>, std::vector<lsp::WorkspaceSymbol>, std::monostate>
SlangServer::getWorkspaceSymbol(const lsp::WorkspaceSymbolParams& params) {
    slang::TimeTraceScope _timeScope("getWorkspaceSymbol", "");

    std::vector<lsp::WorkspaceSymbol> result;

    m_indexer.forEachSymbol([&](const std::string& name, const Indexer::GlobalSymbolLoc& entry) {
        if (!params.query.empty() && !fuzzyMatch(params.query, name))
            return;
        result.emplace_back(
            lsp::WorkspaceSymbol{.location = lsp::LocationUriOnly{URI::fromFile(*entry.uri)},
                                 .name = name,
                                 .kind = toSymbolKind(entry.kind)});
    });

    return result;
}

rfl::Variant<std::vector<lsp::CompletionItem>, lsp::CompletionList, std::monostate> SlangServer::
    getDocCompletion(const lsp::CompletionParams& params) {
    std::vector<lsp::CompletionItem> results;

    auto doc = m_driver->getDocument(params.textDocument.uri);
    if (!doc) {
        m_client.showError(fmt::format("Document {} not found", params.textDocument.uri.getPath()));
        return std::monostate{};
    }
    auto maybeLoc = doc->getLocation(params.position);
    if (!maybeLoc) {
        WARN("No location found for position {},{}", params.position.line,
             params.position.character);
        return std::monostate{};
    }
    auto loc = maybeLoc.value();

    // Clients without contextSupport omit the context; treat those as manually invoked
    auto ctx =
        CompletionContext::fromLocation(*doc, loc,
                                        params.context.value_or(lsp::CompletionContext{
                                            .triggerKind = lsp::CompletionTriggerKind::Invoked}));

    INFO("Completion: kind={} trigger='{}' query={}", toString(ctx.lspContext.triggerKind),
         ctx.lspContext.triggerCharacter.value_or(""), toString(ctx.query->kind()));

    m_driver->completions.getCompletions(results, doc, ctx);

    // TODO: rank results using order- the lsp is pretty stupid with this.
    // We need to hack around with client side middileware like in clangd-
    // https://github.com/clangd/vscode-clangd/blob/master/src/clangd-context.ts

    if (ctx.query->isIncomplete()) {
        // Macro results are server-filtered and bounded. Mark the list incomplete so clients ask
        // again as the user types instead of treating omitted candidates as unavailable.
        return lsp::CompletionList{.isIncomplete = true, .items = std::move(results)};
    }

    return results;
}

lsp::CompletionItem SlangServer::getCompletionItemResolve(const lsp::CompletionItem& item,
                                                          lsp::RequestContext ctx) {
    if (item.documentation.has_value()) {
        // Already resolved
        return item;
    }

    lsp::CompletionItem ret = item;
    m_driver->completions.getCompletionItemResolve(ret, ctx);
    return ret;
}

std::optional<std::vector<lsp::InlayHint>> SlangServer::getDocInlayHint(
    const lsp::InlayHintParams& params) {
    auto doc = m_driver->getDocument(params.textDocument.uri);
    if (!doc) {
        return {};
    }
    auto hints = doc->getAnalysis()->getInlayHints(params.range, m_config.inlayHints.get());
    INFO("Providing {} inlay hints for {}", hints.size(), doc->getWsRelativePath());
    return hints;
}

std::optional<std::vector<lsp::CodeLens>> SlangServer::getDocCodeLens(
    const lsp::CodeLensParams& params) {
    auto doc = m_driver->getDocument(params.textDocument.uri);
    if (!doc) {
        return std::nullopt;
    }
    if (auto message = doc->getAnalysisLimitMessage())
        throw lsp::RequestFailed(*message);

    std::vector<lsp::CodeLens> lenses;
    auto tree = doc->getSyntaxTree();
    auto path = m_driver->sm.getFullPath(doc->getBuffer());
    auto contexts = m_driver->getIncludeContexts(path);
    if (!contexts.empty()) {
        const auto& active = contexts.front();
        const auto& location = active.location;
        lenses.push_back(lsp::CodeLens{
            .range = {{0, 0}, {0, 0}},
            .command =
                lsp::Command{
                    .title = fmt::format("Included by {}:{}",
                                         fs::path(location.uri.getPath()).filename().string(),
                                         location.range.start.line + 1),
                    .command = "slang.showLocation",
                    .arguments = std::vector<lsp::LSPAny>{rfl::to_generic(location)},
                },
        });
        if (contexts.size() > 1) {
            std::vector<SlangLspClient::QuickPickItem> items;
            for (const auto& context : contexts) {
                auto source = context.source->getWsRelativePath();
                auto include = context.location.uri.getPath();
                include.remove_prefix(m_driver->getWsRelativePathOffset(include));
                auto description = std::string(source);
                if (&context == &active)
                    description += " (current)";
                items.push_back({
                    .label = fmt::format("{}:{}", include, context.location.range.start.line + 1),
                    .description = std::move(description),
                    .value = rfl::to_generic(ServerDriver::IncludeContextSelection{
                        .uri = params.textDocument.uri,
                        .source = context.source->getURI(),
                        .occurrence = context.occurrence,
                    }),
                });
            }
            lenses.push_back(lsp::CodeLens{
                .range = {{0, 0}, {0, 0}},
                .command =
                    lsp::Command{
                        .title = fmt::format("And {} other{}", contexts.size() - 1,
                                             contexts.size() == 2 ? "" : "s"),
                        .tooltip = "Select include context",
                        .command = "slang.quickPick",
                        .arguments = std::vector<lsp::LSPAny>{rfl::to_generic(
                            SlangLspClient::QuickPickParams{
                                .placeholder = "Select include context",
                                .items = std::move(items),
                                .onSelectCommand = "slang.setIncludeContext",
                            })},
                    },
            });
        }
    }
    if (!m_driver->comp)
        return lenses.empty() ? std::nullopt : std::optional(std::move(lenses));

    auto& meta = tree->getMetadata();
    for (const auto& [decl, _] : meta.nodeMeta) {
        if (!decl || !decl->header) {
            continue;
        }

        const auto& nameToken = decl->header->name;
        if (nameToken.location().buffer() != doc->getBuffer())
            continue;
        auto moduleName = std::string(nameToken.valueText());
        if (moduleName.empty()) {
            continue;
        }

        auto* activeInstance = m_driver->comp->getActiveInstanceSymbol(moduleName);
        if (!activeInstance) {
            continue;
        }

        std::vector<std::string> instancePaths;
        m_driver->comp->getInstanceIndex().visit(moduleName,
                                                 [&](const auto&, std::string_view path) {
                                                     instancePaths.emplace_back(path);
                                                 });

        auto range = toRange(nameToken.location(), m_driver->sm, nameToken.rawText().size());
        auto title = fmt::format("{} ({})", activeInstance->getHierarchicalPath(),
                                 instancePaths.size());
        auto selectCommand = instancePaths.size() == 1
                                 ? lsp::Command{
                                       .title = title,
                                       .tooltip = "Show active instance in hierarchy",
                                       .command = "slang.showInHierarchy",
                                       .arguments = std::vector<lsp::LSPAny>{
                                           rfl::to_generic<rfl::UnderlyingEnums>(
                                               SlangLspClient::ActivateInstanceParams{
                                                   .hierPath = activeInstance->getHierarchicalPath(),
                                                   .interactionSource = SlangLspClient::
                                                       InteractionSource::codeLensSelect,
                                               })},
                                   }
                                 : m_client.makeQuickPickCommand(
                                       title, fmt::format("Select active instance for {}", moduleName),
                                       fmt::format("Select active instance for {}", moduleName),
                                       activeInstance->getHierarchicalPath(), instancePaths,
                                       "slang.activateInstance",
                                       SlangLspClient::InteractionSource::codeLensSelect);
        lenses.push_back(lsp::CodeLens{
            .range = range,
            .command = std::move(selectCommand),
        });
        if (!activeInstance->isTopLevel()) {
            lenses.push_back(lsp::CodeLens{
                .range = range,
                .command = m_client.makeActivateInstanceCommand(
                    "Go to Instantiation", "", activeInstance->getHierarchicalPath(),
                    SlangLspClient::InteractionSource::codeLensGotoInstantiation),
            });
        }

        auto generateVisitor = syntax::makeSyntaxVisitor(
            [&](auto& visitor, const syntax::LoopGenerateSyntax& loop) {
                if (auto activeLoop = m_driver->comp->getActiveGenerateLoop(moduleName, loop)) {
                    auto range = toRange(loop.keyword.location(), m_driver->sm,
                                         loop.keyword.rawText().size());
                    lenses.push_back(lsp::CodeLens{
                        .range = range,
                        .command = m_client.makeQuickPickCommand(
                            activeLoop->activePath, "Select active generate iteration",
                            "Select active generate iteration", activeLoop->activePath,
                            activeLoop->iterationPaths, "slang.activateInstance",
                            SlangLspClient::InteractionSource::codeLensSelect),
                    });
                }
                visitor.visitDefault(loop);
            },
            [&](auto& visitor, const syntax::ModuleDeclarationSyntax& module) {
                if (&module == decl)
                    visitor.visitDefault(module);
            });
        generateVisitor.visit(*decl);
    }

    return lenses;
}

std::optional<std::vector<lsp::Location>> SlangServer::getDocReferences(
    const lsp::ReferenceParams& params, lsp::RequestContext ctx) {
    auto references = m_driver->getDocReferences(params.textDocument.uri, params.position,
                                                 params.context.includeDeclaration, ctx);
    auto doc = m_driver->getDocument(params.textDocument.uri);
    ctx.info("Found {} references for {}", references ? references->size() : 0,
             doc ? doc->getWsRelativePath() : params.textDocument.uri.getPath());
    return references;
}

std::optional<lsp::WorkspaceEdit> SlangServer::getDocRename(const lsp::RenameParams& params) {
    return m_driver->getDocRename(params.textDocument.uri, params.position, params.newName);
}

SourceManager& SlangServer::sourceManager() {
    return m_driver->sm;
}
} // namespace server
