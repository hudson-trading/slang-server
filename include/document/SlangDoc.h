//------------------------------------------------------------------------------
// SlangDoc.h
// Document container for managing SystemVerilog syntax trees and analysis
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------

#pragma once

#include "document/ShallowAnalysis.h"
#include "lsp/LspTypes.h"
#include "lsp/RequestContext.h"
#include "lsp/URI.h"
#include <memory>
#include <optional>
#include <string>
#include <sys/types.h>
#include <vector>

#include "slang/ast/Compilation.h"
#include "slang/ast/Symbol.h"
#include "slang/diagnostics/DiagnosticEngine.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/text/SourceLocation.h"
#include "slang/text/SourceManager.h"
#include "slang/util/Bag.h"

namespace server {
/// Container around an open document, syntax tree, and shallow analysis. Isn't aware of any broader
/// compilation context at the moment. Creates a syntax tree at the minimum, and an analysis if
/// required.

using namespace slang;

class DocumentHandle;
class ServerDriver;

class SlangDoc {
private:
    /// Reference to the server driver, for grabbing other dependent documents
    ServerDriver& m_driver;

    /// Reference to the source manager
    slang::SourceManager& m_sourceManager;

    /// Options bag for compilation and analysis
    slang::Bag m_options;

    /// The URI of the document
    URI m_uri;

    /// The editor's language identifier (e.g. "verilog" or "systemverilog").
    std::string m_languageId;

    size_t m_wsRelativePathOffset;

    /// The buffer of the actual source text (no expansions)
    slang::SourceBuffer m_buffer;

    /// The syntax tree for this document
    std::shared_ptr<slang::syntax::SyntaxTree> m_tree;

    /// Document analysis for syntax and symbol analysis.
    /// Shared so that callers can hold the analysis alive even if getAnalysis() recreates it.
    std::shared_ptr<ShallowAnalysis> m_analysis;

    /// Compilation shared with the includer, used to detect context replacement.
    std::shared_ptr<ShallowCompilation> m_includeCompilation;

    /// Standalone buffer whose source-data version was checked for macro-only contents.
    slang::BufferID m_macroOnlyBuffer;

    /// Whether the checked buffer defines macros without declarations or includes.
    bool m_macroOnly = false;

    // For testing
    friend class DocumentHandle;

    std::shared_ptr<ShallowAnalysis> refreshAnalysis(const lsp::RequestContext& ctx);

public:
    SlangDoc(ServerDriver& driver, URI uri, slang::SourceBuffer buffer);

    /// Macro-definition-only files use standalone analysis without include-context selection.
    bool isMacroOnly();

    /// Explain why the current document exceeds the configured analysis limit, if any.
    std::optional<std::string> getAnalysisLimitMessage();

    // Open a Document from a syntax tree (parsed from slang Driver)
    static std::shared_ptr<SlangDoc> fromTree(ServerDriver& driver,
                                              std::shared_ptr<slang::syntax::SyntaxTree> tree);

    // Open a Document from text (LSP open)
    static std::shared_ptr<SlangDoc> fromText(ServerDriver& driver, const URI& uri,
                                              std::string_view text);

    // Open a Document from file
    static std::shared_ptr<SlangDoc> open(ServerDriver& driver, const URI& uri);

    SourceManager& getSourceManager() const { return m_sourceManager; }
    const slang::BufferID getBuffer() const { return m_buffer.id; }
    const std::string_view getText() const;
    const URI& getURI() { return m_uri; }
    std::string_view getLanguageId() const { return m_languageId; }
    void setLanguageId(std::string_view languageId) {
        if (!languageId.empty())
            m_languageId = languageId;
    }

    /// Use the editor mode when known, falling back to the source extension otherwise.
    bool isSystemVerilog() const;

    std::string_view getPath() const { return m_uri.getPath(); }
    std::string_view getWsRelativePath() const {
        return m_uri.getPath().substr(m_wsRelativePathOffset);
    }

    /// @brief Get the syntax tree, creating it if necessary
    std::shared_ptr<slang::syntax::SyntaxTree> getSyntaxTree();

    /// @brief Check if analysis exists without creating it
    bool hasAnalysis() const { return m_analysis != nullptr && m_analysis->hasValidBuffers(); }

    /// @brief Get the analysis, creating it if necessary.
    /// Returns a shared_ptr so callers can hold the analysis alive independently of this document.
    std::shared_ptr<ShallowAnalysis> getAnalysis(const lsp::RequestContext& ctx = {});

    /// @brief Drop the cached analysis so the next getAnalysis() rebuilds it.
    /// Used when an external change (e.g. active-instance selection) means cached
    /// goto/hover results must be recomputed.
    void invalidateAnalysis() { m_analysis.reset(); }

    ////////////////////////////////////////////////
    /// Indexed Syntax Tree Methods
    ////////////////////////////////////////////////

    /// Methods dependent on the indexed syntax tree
    const slang::parsing::Token* getTokenAt(slang::SourceLocation loc) {
        return getAnalysis()->getTokenAt(loc);
    }

    const slang::parsing::Token* getWordTokenAt(slang::SourceLocation loc) {
        return getAnalysis()->getWordTokenAt(loc);
    }

    ////////////////////////////////////////////////
    /// Shallow Compilation Methods
    ////////////////////////////////////////////////

    const std::unique_ptr<slang::ast::Compilation>& getCompilation() {
        return getAnalysis()->getCompilation();
    }

    /// Return the scope at this location, if any. Does not return the root scope.
    const slang::ast::Scope* getScopeAt(slang::SourceLocation loc) {
        return getAnalysis()->getScopeAt(loc);
    }
    ////////////////////////////////////////////////
    /// File Lifecycle
    ////////////////////////////////////////////////
    void onChange(const std::vector<lsp::TextDocumentContentChangeEvent>& contentChanges);

    /// @brief Re-read the buffer from disk (used for external file changes)
    /// @return true if successful, false if the read failed
    bool reloadBuffer();

    bool textMatches(std::string_view text);
    ////////////////////////////////////////////////
    /// Lsp Functions
    ////////////////////////////////////////////////

    void issueParseDiagnostics(DiagnosticEngine& diagEngine);

    /// @brief Issue all diagnostics from this document to the given diagnostic engine
    /// Issue diagnostics to the diagnostic engine
    /// @param diagEngine The diagnostic engine to issue to
    /// @param ctx The request context used for timing logs
    void issueDiagnosticsTo(slang::DiagnosticEngine& diagEngine,
                            const lsp::RequestContext& ctx = {});

    /// @brief For the document symbols request
    // TODO: should this use the shallow compilation instead of syntax tree?
    std::vector<lsp::DocumentSymbol> getSymbols() { return getAnalysis()->getDocSymbols(); }

    std::optional<slang::SourceLocation> getLocation(const lsp::Position& position);

    std::vector<lsp::DocumentLink> getDocLinks() { return getAnalysis()->getDocLinks(); }

    std::vector<lsp::Range> getInactiveRegions(const lsp::RequestContext& ctx = {});
};

} // namespace server
template<>
struct fmt::formatter<server::SlangDoc> {
    constexpr auto parse(format_parse_context& ctx) { return ctx.begin(); }

    template<typename FormatContext>
    constexpr auto format(const server::SlangDoc& doc, FormatContext& ctx) const {
        return fmt::format_to(ctx.out(), "{}", doc.getWsRelativePath());
    }
};
