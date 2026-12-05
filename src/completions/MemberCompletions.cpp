//------------------------------------------------------------------------------
// MemberCompletions.cpp
// Lexical, member-access, and scoped-access completions.
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "completions/MemberCompletions.h"

#include "BuiltinMethodDocs.h"
#include "Indexer.h"
#include "ServerDriver.h"
#include "completions/InstanceCompletions.h"
#include "completions/KeywordCompletions.h"
#include "completions/SystemTaskCompletions.h"
#include "document/ShallowAnalysis.h"
#include "lsp/LspTypes.h"
#include "lsp/SnippetString.h"
#include "lsp/URI.h"
#include "util/Converters.h"
#include "util/Formatting.h"
#include "util/Logging.h"
#include "util/SlangExtensions.h"
#include <fmt/format.h>
#include <rfl/UnderlyingEnums.hpp>
#include <rfl/from_generic.hpp>
#include <rfl/to_generic.hpp>
#include <unordered_set>

#include "slang/ast/ASTVisitor.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/Lookup.h"
#include "slang/ast/SemanticFacts.h"
#include "slang/ast/symbols/ClassSymbols.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/MemberSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/ast/symbols/ValueSymbol.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/ast/types/TypePrinter.h"
#include "slang/parsing/TokenKind.h"
#include "slang/syntax/SyntaxKind.h"
#include "slang/syntax/SyntaxNode.h"
#include "slang/syntax/SyntaxPrinter.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/syntax/SyntaxVisitor.h"

namespace server::completions {
using namespace slang;

namespace {

bool hasSourceLocation(const ast::Symbol& symbol) {
    return symbol.location && symbol.location != SourceLocation::NoLocation;
}

std::string getCompletionTypeString(const ast::Symbol& symbol, const ast::Type& type) {
    if (type.isError()) {
        if (auto* value = symbol.as_if<ast::ValueSymbol>()) {
            if (auto result = getDeclaredTypeString(*value))
                return std::move(*result);
        }
    }
    return type.toString();
}

const ast::Type* getResolvedTypeParameter(const ast::Symbol& symbol) {
    auto* typeSymbol = &symbol;
    if (auto* modportPort = symbol.as_if<ast::ModportPortSymbol>();
        modportPort && modportPort->internalSymbol) {
        typeSymbol = modportPort->internalSymbol;
    }

    auto* value = typeSymbol->as_if<ast::ValueSymbol>();
    if (!value)
        return nullptr;
    return getTypeParameterTargetType(value->getType());
}

std::string getTypeDetail(const ast::Type& type) {
    ast::TypePrinter printer;
    printer.options.elideScopeNames = true;
    printer.options.skipTypeDefs = true;
    printer.append(type);
    return printer.toString();
}

class CompletionSymbolFinder
    : public ast::ASTVisitor<CompletionSymbolFinder, ast::VisitFlags::Symbols> {
public:
    CompletionSymbolFinder(SourceLocation location, ast::SymbolKind kind, std::string_view name,
                           std::string_view symbolPath, const lsp::RequestContext& ctx) :
        location(location), kind(kind), name(name), symbolPath(symbolPath), ctx(ctx) {}

    template<typename T>
        requires std::is_base_of_v<ast::Symbol, T>
    void handle(const T& symbol) {
        ctx.throwIfCancelled("while locating completion symbol");
        if (!inspect(symbol))
            return;
        if constexpr (std::is_base_of_v<ast::ValueSymbol, T>) {
            auto type = &unwrapErrorType(symbol.getType());
            while (type->isArray())
                type = &unwrapErrorType(*type->getArrayElementType());
            if (type->isStruct() || type->isUnion())
                type->visit(*this);
        }
        visitDefault(symbol);
    }

    void handle(const ast::TransparentMemberSymbol& symbol) {
        if (inspect(symbol))
            symbol.wrapped.visit(*this);
    }

    void handle(const ast::TypeAliasType& symbol) {
        if (inspect(symbol))
            symbol.getDeclaredType()->getType().visit(*this);
    }

    void handle(const ast::TypeParameterSymbol& symbol) {
        if (inspect(symbol))
            symbol.getTypeAlias().visit(*this);
    }

    const ast::Symbol* result = nullptr;

private:
    bool inspect(const ast::Symbol& symbol) {
        if (result || !visited.insert(&symbol).second)
            return false;
        if (symbol.location == location && symbol.kind == kind && symbol.name == name &&
            symbol.getHierarchicalPath() == symbolPath) {
            result = &symbol;
            return false;
        }
        return true;
    }

    SourceLocation location;
    ast::SymbolKind kind;
    std::string_view name;
    std::string_view symbolPath;
    const lsp::RequestContext& ctx;
    std::unordered_set<const ast::Symbol*> visited;
};

class LexicalCompletionQuery final : public MemberCompletionQuery {
public:
    LexicalCompletionQuery(lsp::Range replacementRange, bool followedByCall,
                           bool followedByInstantiation) :
        MemberCompletionQuery(std::move(replacementRange), followedByCall,
                              followedByInstantiation) {}

    CompletionQueryKind kind() const final { return CompletionQueryKind::Lexical; }

    void getCompletions(std::vector<lsp::CompletionItem>& results, CompletionDispatch& dispatch,
                        const std::shared_ptr<SlangDoc>& doc,
                        const CompletionContext& context) const final {
        if (context.lspContext.triggerKind == lsp::CompletionTriggerKind::TriggerCharacter)
            return;

        INFO("General completions with context: {}", toString(context.kind));
        if (context.syntax) {
            for (auto* iterator : context.analysis->getArrayMethodIterators(*context.syntax))
                results.push_back(getCompletion(*iterator, context.scope, doc->getURI().str(),
                                                followedByCall, resolvesCompletionEdits(dispatch)));
        }
        InstanceCompletionQuery::addCompletions(results, getIndexer(dispatch), context);
        for (auto* package : context.analysis->getCompilation()->getPackages())
            results.push_back(getCompletion(*package, context.scope, doc->getURI().str(),
                                            followedByCall, resolvesCompletionEdits(dispatch)));
        if (context.scope) {
            addCompletions(results, context.scope, context.kind, context.scope, doc->getURI().str(),
                           followedByCall, resolvesCompletionEdits(dispatch),
                           ScopeTraversal::Lexical, doc->isSystemVerilog());
        }
    }
};

class MemberAccessCompletionQuery final : public MemberCompletionQuery {
public:
    MemberAccessCompletionQuery(lsp::Range replacementRange, const parsing::Token* receiverToken,
                                bool followedByCall) :
        MemberCompletionQuery(std::move(replacementRange), followedByCall),
        receiverToken(receiverToken) {}

    CompletionQueryKind kind() const final { return CompletionQueryKind::MemberAccess; }

    void getCompletions(std::vector<lsp::CompletionItem>& results, CompletionDispatch& dispatch,
                        const std::shared_ptr<SlangDoc>& doc,
                        const CompletionContext& context) const final {
        if (!receiverToken) {
            WARN("No expression token found before '.'");
            return;
        }

        auto* type = context.analysis->getExpressionTypeAtToken(receiverToken);
        auto* symbol = context.analysis->getSymbolAtToken(receiverToken);
        if (!symbol)
            symbol = type;
        if (!symbol) {
            WARN("No symbol found for token {}, checking index.", receiverToken->valueText());
            auto symbolLoc = getIndexer(dispatch).getNearestSymbolLoc(receiverToken->valueText(),
                                                                      doc->getURI().getPath());
            if (!symbolLoc) {
                WARN("No symbol found in index for {}", receiverToken->valueText());
                return;
            }
            auto targetDoc = getDriver(dispatch).getDocument(URI::fromFile(*symbolLoc->uri));
            if (!targetDoc)
                return;
            symbol = targetDoc->getAnalysis()->getDefinition(receiverToken->valueText());
            if (!symbol) {
                WARN("No symbol found in compilation for {}", receiverToken->valueText());
                return;
            }
        }

        if (ast::DefinitionSymbol::isKind(symbol->kind)) {
            auto& definition = symbol->as<ast::DefinitionSymbol>();
            if (definition.definitionKind == ast::DefinitionKind::Interface) {
                for (auto& modport : definition.modports) {
                    results.push_back(lsp::CompletionItem{.label = std::string(modport),
                                                          .kind = lsp::CompletionItemKind::Field,
                                                          .documentation = svCodeBlock(
                                                              fmt::format("modport {}", modport))});
                }
                return;
            }
        }

        auto* targetScope = context.analysis->getScopeFromSym(symbol);
        if (!type)
            type = getSymbolType(*symbol);
        for (auto name : parsing::KnownSystemName_traits::values) {
            auto* method = context.analysis->getSystemMethod(type, symbol, parsing::toString(name));
            if (method && (!targetScope || !targetScope->find(method->name))) {
                auto item = getSystemSubroutineCompletion(name, *method);
                item.kind = lsp::CompletionItemKind::Method;
                results.push_back(std::move(item));
            }
        }
        if (!targetScope) {
            if (results.empty())
                WARN("No scope found for sym {}: {}", symbol->getHierarchicalPath(),
                     toString(symbol->kind));
            return;
        }

        INFO("Getting hierarchical completions for symbol {} in scope {}", symbol->name,
             symbol->getHierarchicalPath());
        auto* instance = targetScope->getContainingInstance();
        std::string_view previousLabel;
        for (auto& member : targetScope->members()) {
            if (member.name.empty() || member.name == previousLabel)
                continue;
            previousLabel = member.name;
            auto item = getHierarchicalCompletion(*symbol, member, doc->getURI().str(),
                                                  followedByCall,
                                                  resolvesCompletionEdits(dispatch));
            // These instance scopes cannot be recovered by a later hierarchical lookup.
            if ((type && type->kind == ast::SymbolKind::VirtualInterfaceType) ||
                (instance && instance->flags.has(ast::InstanceFlags::Uninstantiated))) {
                resolve(member, item, true);
                item.data.reset();
            }
            results.push_back(std::move(item));
        }

        auto* targetType = targetScope->asSymbol().as_if<ast::Type>();
        if (!targetType || !targetType->isStruct())
            return;

        std::vector<const ast::Type*> activeTypes{&targetType->getCanonicalType()};
        auto addNestedFields = [&](auto&& self, const ast::FieldSymbol& parent,
                                   std::string_view prefix) -> void {
            auto& fieldType = unwrapErrorType(parent.getType()).getCanonicalType();
            if (!fieldType.isStruct() ||
                std::ranges::find(activeTypes, &fieldType) != activeTypes.end()) {
                return;
            }

            activeTypes.push_back(&fieldType);
            for (auto& nestedMember : fieldType.as<ast::Scope>().members()) {
                auto* nestedField = nestedMember.as_if<ast::FieldSymbol>();
                if (!nestedField || nestedField->name.empty())
                    continue;

                auto label = fmt::format("{}.{}", prefix, nestedField->name);
                results.push_back(getHierarchicalCompletion(parent, *nestedField,
                                                            doc->getURI().str(), followedByCall,
                                                            resolvesCompletionEdits(dispatch),
                                                            label));
                self(self, *nestedField, label);
            }
            activeTypes.pop_back();
        };

        for (auto& member : targetScope->members()) {
            if (auto* field = member.as_if<ast::FieldSymbol>(); field && !field->name.empty())
                addNestedFields(addNestedFields, *field, field->name);
        }
    }

private:
    const parsing::Token* receiverToken;
};

class ScopedAccessCompletionQuery final : public MemberCompletionQuery {
public:
    ScopedAccessCompletionQuery(lsp::Range replacementRange, const parsing::Token* receiverToken,
                                bool followedByCall) :
        MemberCompletionQuery(std::move(replacementRange), followedByCall),
        receiverToken(receiverToken) {}

    CompletionQueryKind kind() const final { return CompletionQueryKind::ScopedAccess; }

    void getCompletions(std::vector<lsp::CompletionItem>& results, CompletionDispatch& dispatch,
                        const std::shared_ptr<SlangDoc>& doc,
                        const CompletionContext& context) const final {
        auto& analysis = context.analysis;
        if (!analysis || !analysis->getCompilation()) {
            ERROR("No analysis or compilation available for document {}", doc->getPath());
            return;
        }
        if (!receiverToken) {
            WARN("No receiver token found before '::'");
            return;
        }

        auto* receiver = analysis->getSymbolAtToken(receiverToken);
        if (!receiver)
            receiver = analysis->getCompilation()->getPackage(receiverToken->valueText());
        auto* targetScope = analysis->getScopeFromSym(receiver);
        if (!targetScope) {
            WARN("No scoped completion target found for {}", receiverToken->valueText());
            return;
        }

        INFO("Looking for scoped members in {}", targetScope->asSymbol().getHierarchicalPath());
        // Classes can introduce both types and static member accesses after '::'.
        addCompletions(results, targetScope, CompletionContextKind::Unknown, context.scope,
                       doc->getURI().str(), followedByCall, resolvesCompletionEdits(dispatch),
                       ScopeTraversal::Scoped);
    }

private:
    const parsing::Token* receiverToken;
};

class NamedConnectionCompletionQuery final : public MemberCompletionQuery {
public:
    NamedConnectionCompletionQuery(lsp::Range replacementRange,
                                   const syntax::SyntaxNode& connection) :
        MemberCompletionQuery(std::move(replacementRange)), connection(connection) {
        parsing::Token openParen;
        if (auto* port = connection.as_if<syntax::NamedPortConnectionSyntax>())
            openParen = port->openParen;
        else if (auto* parameter = connection.as_if<syntax::NamedParamAssignmentSyntax>())
            openParen = parameter->openParen;
        else
            openParen = connection.as<syntax::NamedArgumentSyntax>().openParen;
        followedByCall = openParen && !openParen.isMissing();
    }

    CompletionQueryKind kind() const final { return CompletionQueryKind::NamedConnection; }

    void getCompletions(std::vector<lsp::CompletionItem>& results, CompletionDispatch&,
                        const std::shared_ptr<SlangDoc>& doc,
                        const CompletionContext& context) const final {
        const bool parameters = connection.kind == syntax::SyntaxKind::NamedParamAssignment;
        auto* list = connection.parent.get();
        auto* owner = list ? list->parent.get() : nullptr;
        if (!owner)
            return;

        auto& analysis = *context.analysis;
        const ast::Scope* scope = nullptr;
        const syntax::HierarchicalInstanceSyntax* instance = nullptr;
        auto* arguments = list->as_if<syntax::ArgumentListSyntax>();
        std::span<const ast::FormalArgumentSymbol* const> formals;
        bool fallbackScope = false;
        if (arguments) {
            formals = analysis.getCallArguments(*arguments);
            scope = formals.empty() ? nullptr : formals.front()->getParentScope();
        }
        else if (auto* className = owner->as_if<syntax::ClassNameSyntax>()) {
            scope = analysis.getScopeFromSym(analysis.getSymbolAtToken(&className->identifier));
            fallbackScope = !scope;
            if (!scope) {
                // Required parameters can prevent specialization while the list is being typed.
                auto* containingScope = analysis.getScopeAt(className->identifier.location());
                if (!containingScope)
                    return;
                const ast::Symbol* generic = nullptr;
                auto* qualified = className->parent->as_if<syntax::ScopedNameSyntax>();
                if (qualified && qualified->right == className) {
                    ast::LookupResult prefix;
                    ast::Lookup::name(*qualified->left,
                                      ast::ASTContext(*containingScope, ast::LookupLocation::max),
                                      ast::LookupFlags::AllowUnit, prefix);
                    auto* parentScope = analysis.getScopeFromSym(prefix.found);
                    if (!parentScope && qualified->left->kind == syntax::SyntaxKind::IdentifierName)
                        parentScope = analysis.getCompilation()->getPackage(
                            qualified->left->getFirstToken().valueText());
                    if (parentScope)
                        generic = parentScope->find(className->identifier.valueText());
                }
                else {
                    generic = ast::Lookup::unqualified(*containingScope,
                                                       className->identifier.valueText());
                }
                if (generic && generic->kind == ast::SymbolKind::GenericClassDef)
                    scope = analysis.getScopeFromSym(generic);
            }
        }
        else if (auto* virtualType = owner->as_if<syntax::VirtualInterfaceTypeSyntax>()) {
            scope = analysis.getScopeFromSym(analysis.getSymbolAtToken(&virtualType->name));
            fallbackScope = true;
        }
        else if (auto* hierarchy = owner->as_if<syntax::HierarchyInstantiationSyntax>()) {
            instance = parameters
                           ? (hierarchy->instances.empty() ? nullptr : hierarchy->instances[0])
                           : list->as_if<syntax::HierarchicalInstanceSyntax>();
            auto* symbol = instance && instance->decl
                               ? analysis.getSymbolAtToken(&instance->decl->name)
                               : nullptr;
            scope = analysis.getScopeFromSym(symbol);
            fallbackScope = !scope;
            if (!scope)
                scope = analysis.getScopeFromSym(analysis.getSymbolAtToken(&hierarchy->type));
        }
        auto* body = scope ? scope->asSymbol().as_if<ast::InstanceBodySymbol>() : nullptr;
        auto* classType = scope ? scope->asSymbol().as_if<ast::ClassType>() : nullptr;
        if (!body && !classType && formals.empty())
            return;

        std::unordered_set<std::string_view> connected;
        if (arguments) {
            for (size_t i = 0; i < arguments->parameters.size(); ++i) {
                if (auto* named = arguments->parameters[i]->as_if<syntax::NamedArgumentSyntax>()) {
                    if (named != &connection)
                        connected.insert(named->name.valueText());
                }
                else if (i < formals.size())
                    connected.insert(formals[i]->name);
            }
        }
        else if (parameters) {
            for (auto* item : list->as<syntax::ParameterValueAssignmentSyntax>().parameters) {
                if (auto* named = item->as_if<syntax::NamedParamAssignmentSyntax>();
                    named && named != &connection)
                    connected.insert(named->name.valueText());
            }
        }
        else {
            for (auto* item : instance->connections) {
                if (auto* named = item->as_if<syntax::NamedPortConnectionSyntax>();
                    named && named != &connection)
                    connected.insert(named->name.valueText());
            }
        }

        // A missing comma can leave the next connection in skipped tokens instead of the list.
        auto lastToken = connection.getLastToken();
        auto end = lastToken.range().end();
        auto& tokens = analysis.syntaxes.collected;
        auto next = std::ranges::lower_bound(tokens, end, {},
                                             [](auto* token) { return token->location(); });
        while (next != tokens.end() && (*next)->isMissing())
            ++next;
        const bool needsComma = next != tokens.end() && (*next)->kind == parsing::TokenKind::Dot &&
                                (!followedByCall || !lastToken.isMissing());

        auto add = [&](const ast::Symbol& candidate) {
            if (candidate.name.empty() || connected.contains(candidate.name))
                return;
            auto item = getHierarchicalCompletion(scope->asSymbol(), candidate, doc->getURI().str(),
                                                  true);
            if (fallbackScope) {
                resolve(candidate, item);
                item.data.reset();
            }
            if (!followedByCall) {
                SnippetString snippet;
                snippet.appendText(candidate.name).appendText("(").appendTabstop().appendText(")");
                if (needsComma)
                    snippet.appendText(",");
                item.insertText = snippet.getValue();
                item.insertTextFormat = lsp::InsertTextFormat::Snippet;
            }
            else if (needsComma) {
                auto position = toPosition(end, doc->getSourceManager());
                item.additionalTextEdits = std::vector<lsp::TextEdit>{
                    {.range = {.start = position, .end = position}, .newText = ","}};
            }
            setCompletionEdit(item);
            results.push_back(std::move(item));
        };
        if (arguments) {
            for (auto* formal : formals)
                add(*formal);
        }
        else if (classType) {
            for (auto* parameter : classType->genericParameters)
                add(*parameter);
        }
        else if (parameters) {
            for (auto* parameter : body->getParameters()) {
                if (!parameter->isLocalParam())
                    add(parameter->symbol);
            }
        }
        else {
            for (auto* port : body->getPortList())
                add(*port);
        }
    }

private:
    const syntax::SyntaxNode& connection;
};

} // namespace

std::unique_ptr<CompletionQuery> MemberCompletionQuery::createNamedConnection(
    lsp::Range replacementRange, const syntax::SyntaxNode& connection) {
    return std::make_unique<NamedConnectionCompletionQuery>(std::move(replacementRange),
                                                            connection);
}

std::unique_ptr<CompletionQuery> MemberCompletionQuery::createLexical(
    lsp::Range replacementRange, bool followedByCall, bool followedByInstantiation) {
    return std::make_unique<LexicalCompletionQuery>(replacementRange, followedByCall,
                                                    followedByInstantiation);
}

std::unique_ptr<CompletionQuery> MemberCompletionQuery::createMemberAccess(
    lsp::Range replacementRange, const parsing::Token* receiverToken, bool followedByCall) {
    return std::make_unique<MemberAccessCompletionQuery>(replacementRange, receiverToken,
                                                         followedByCall);
}

std::unique_ptr<CompletionQuery> MemberCompletionQuery::createScopedAccess(
    lsp::Range replacementRange, const parsing::Token* receiverToken, bool followedByCall) {
    return std::make_unique<ScopedAccessCompletionQuery>(replacementRange, receiverToken,
                                                         followedByCall);
}

lsp::CompletionItemKind MemberCompletionQuery::getCompletionKind(const slang::ast::Symbol& symbol) {
    switch (symbol.kind) {
        case slang::ast::SymbolKind::Package:
            return lsp::CompletionItemKind::Module;
        case slang::ast::SymbolKind::Variable:
        case slang::ast::SymbolKind::Net:
            return lsp::CompletionItemKind::Variable;
        case slang::ast::SymbolKind::Parameter:
            return lsp::CompletionItemKind::TypeParameter;
        case slang::ast::SymbolKind::TypeAlias: {
            auto& typeAlias = symbol.as<slang::ast::TypeAliasType>();
            if (typeAlias.isEnum()) {
                return lsp::CompletionItemKind::Enum;
            }
            else {
                return lsp::CompletionItemKind::Struct;
            }
        }
        case slang::ast::SymbolKind::TypeParameter:
            return lsp::CompletionItemKind::Struct;
        case slang::ast::SymbolKind::ClassType:
        case slang::ast::SymbolKind::GenericClassDef:
            return lsp::CompletionItemKind::Class;
        case slang::ast::SymbolKind::Subroutine:
            return lsp::CompletionItemKind::Function;
        case slang::ast::SymbolKind::Port:
        case slang::ast::SymbolKind::InterfacePort:
            return lsp::CompletionItemKind::Interface;
        case slang::ast::SymbolKind::Instance:
        case slang::ast::SymbolKind::InstanceArray:
            return lsp::CompletionItemKind::Class;
        case slang::ast::SymbolKind::EnumValue:
            return lsp::CompletionItemKind::EnumMember;
        case slang::ast::SymbolKind::GenerateBlock:
        case slang::ast::SymbolKind::GenerateBlockArray:
            // Ideally would be "Module" which looks like '{}', but we have to diff between
            // actual module completions
            return lsp::CompletionItemKind::Snippet;
        default:
            return lsp::CompletionItemKind::Property;
    }
};

std::string getInstanceArrayCompletionDetail(const ast::InstanceArraySymbol& array) {
    const ast::Symbol* element = &array;
    std::string dimensions;

    while (auto nestedArray = element->as_if<ast::InstanceArraySymbol>()) {
        if (nestedArray->elements.empty())
            return std::string(toString(array.kind));

        dimensions += fmt::format("[{}]", nestedArray->elements.size());
        element = nestedArray->elements.front();
    }

    if (auto instance = element->as_if<ast::InstanceSymbol>())
        return std::string(instance->getDefinition().name) + dimensions;

    return std::string(toString(element->kind)) + dimensions;
}

std::string getMemberCompletionDetail(const slang::ast::Symbol& symbol) {
    // Detail str is shown in the dropdown next to the names; show brief type information, fall back
    // to kind. The kind is already revealed in the icon (completionKind above), so we don't need to
    // repeat this.
    std::string detailStr;

    if (slang::ast::SubroutineSymbol::isKind(symbol.kind)) {
        auto& subroutine = symbol.as<slang::ast::SubroutineSymbol>();
        detailStr = subroutineString(subroutine.subroutineKind);
    }
    else if (symbol.kind == slang::ast::SymbolKind::Package) {
        detailStr = "Package";
    }
    else if (symbol.kind == slang::ast::SymbolKind::TypeAlias) {
        auto& typeAlias = symbol.as<slang::ast::TypeAliasType>();
        auto& unwrapped = unwrapErrorType(typeAlias);
        if (unwrapped.kind != ast::SymbolKind::ErrorType) {
            detailStr = toString(unwrapped.kind);
        }
        else {
            detailStr = "TypeAlias";
        }
    }
    else if (slang::ast::TypeParameterSymbol::isKind(symbol.kind)) {
        detailStr = "type";
    }
    else if (slang::ast::InterfacePortSymbol::isKind(symbol.kind)) {
        auto& port = symbol.as<slang::ast::InterfacePortSymbol>();
        detailStr = port.interfaceDef ? std::string{port.interfaceDef->name} : "interface";
        if (!port.modport.empty()) {
            detailStr += ".";
            detailStr += port.modport;
        }
        if (auto portSyntax = port.getSyntax()) {
            if (auto declarator = portSyntax->as_if<syntax::DeclaratorSyntax>()) {
                for (auto dimension : declarator->dimensions) {
                    detailStr +=
                        syntax::SyntaxPrinter().setIncludeComments(false).print(*dimension).str();
                }
            }
        }
    }
    else if (slang::ast::PortSymbol::isKind(symbol.kind)) {
        auto& port = symbol.as<slang::ast::PortSymbol>();
        auto& typeSymbol = port.internalSymbol ? *port.internalSymbol : symbol;
        detailStr = portString(port.direction) + " " +
                    getCompletionTypeString(typeSymbol, port.getType());
    }
    else if (slang::ast::InstanceSymbol::isKind(symbol.kind)) {
        auto& defName = symbol.as<slang::ast::InstanceSymbol>().getDefinition().name;
        detailStr = std::string{defName};
    }
    else if (slang::ast::InstanceArraySymbol::isKind(symbol.kind)) {
        detailStr = getInstanceArrayCompletionDetail(symbol.as<ast::InstanceArraySymbol>());
    }
    else {
        if (auto* resolvedType = getResolvedTypeParameter(symbol))
            detailStr = getTypeDetail(*resolvedType);

        bool supportsDeclaredTypeDetail = slang::ast::ValueSymbol::isKind(symbol.kind) ||
                                          slang::ast::ParameterSymbol::isKind(symbol.kind);
        auto declType = symbol.getDeclaredType();
        // For value symbols, unwrap their type to see in the dropdown, and go one layer up for
        // the syntax to include the type
        if (detailStr.empty() && supportsDeclaredTypeDetail && declType &&
            declType->getTypeSyntax()) {
            auto typeSyntax = declType->getTypeSyntax();
            if (typeSyntax) {
                detailStr = slang::syntax::SyntaxPrinter()
                                .setIncludeComments(false)
                                .print(*typeSyntax)
                                .str();
            }
        }
        else if (detailStr.empty() && supportsDeclaredTypeDetail) {
            detailStr = toString(symbol.kind);
        }
    }

    ltrim(detailStr);
    squashSpaces(detailStr);
    return detailStr;
}

lsp::CompletionItem MemberCompletionQuery::getHierarchicalCompletion(
    const slang::ast::Symbol& parentSymbol, const slang::ast::Symbol& symbol,
    std::string_view documentUri, bool labelOnly, bool deferCallableEdit,
    std::string_view completionLabel) {

    if (ast::FieldSymbol::isKind(symbol.kind)) {
        auto& field = symbol.as<ast::FieldSymbol>();
        auto* resolvedType = getResolvedTypeParameter(symbol);
        auto detailStr = resolvedType ? getTypeDetail(*resolvedType)
                                      : getCompletionTypeString(field, field.getType());
        auto valSym = parentSymbol.as_if<ast::ValueSymbol>();
        auto descStr = valSym ? valSym->getType().getLexicalPath() : parentSymbol.getLexicalPath();
        auto label = completionLabel.empty() ? std::string{symbol.name}
                                             : std::string{completionLabel};
        auto item = lsp::CompletionItem{
            .label = label,
            .labelDetails =
                lsp::CompletionItemLabelDetails{
                    .detail = " " + detailStr,
                    .description = descStr,
                },
            .kind = getCompletionKind(symbol),
            .documentation = std::nullopt,
            .filterText = label,
            .data = rfl::to_generic<rfl::UnderlyingEnums>(CompletionData{
                .documentUri = std::string(documentUri),
                .symbolPath = symbol.getHierarchicalPath(),
                .symbolName = std::string{symbol.name},
                .bufferId = symbol.location.buffer().getId(),
                .offset = symbol.location.offset(),
                .symbolKind = symbol.kind,
                .labelOnly = labelOnly,
            }),
        };
        if (!hasSourceLocation(symbol)) {
            resolve(symbol, item);
            item.data.reset();
        }
        return item;
    }
    else {
        // hierarchical completions;
        return getCompletion(symbol, symbol.getParentScope(), documentUri, labelOnly,
                             deferCallableEdit);
    }
}

static void setSubroutineCompletionEdit(const slang::ast::SubroutineSymbol& subroutine,
                                        lsp::CompletionItem& item) {
    SnippetString toInsert(subroutine.name);
    toInsert.appendText("(");
    auto args = subroutine.getArguments();
    for (auto& arg : args) {
        auto argType = getCompletionTypeString(*arg, arg->getType());

        // TODO: We should use textDocument/signatureHelp to show types and default values
        if (arg->getDefaultValue() && arg->getDefaultValue()->syntax) {
            toInsert.appendPlaceholder(fmt::format("{} /* : {} = {} */", arg->name, argType,
                                                   arg->getDefaultValue()->syntax->toString()));
        }
        else {
            toInsert.appendPlaceholder(fmt::format("{} /* {} */", arg->name, argType));
        }

        if (arg != args.back())
            toInsert.appendText(", ");
    }
    toInsert.appendText(")");
    item.insertText = toInsert.getValue();
    item.insertTextFormat = lsp::InsertTextFormat::Snippet;
}

lsp::CompletionItem MemberCompletionQuery::getCompletion(const slang::ast::Symbol& symbol,
                                                         const slang::ast::Scope* currentScope,
                                                         std::string_view documentUri,
                                                         bool labelOnly, bool deferCallableEdit) {

    auto detailStr = getMemberCompletionDetail(symbol);

    // Check if symbol is from a different scope and add lexical path
    std::optional<std::string> descriptionStr;
    auto parentScope = symbol.getParentScope();
    if (parentScope && (!currentScope || parentScope != currentScope)) {
        auto hierPath = parentScope->asSymbol().getLexicalPath();
        if (!hierPath.empty()) {
            descriptionStr = hierPath;
        }
    }

    auto item = lsp::CompletionItem{
        .label = std::string{symbol.name},
        .labelDetails = lsp::CompletionItemLabelDetails{.detail = " " + detailStr,
                                                        .description = descriptionStr},
        .kind = getCompletionKind(symbol),
        .documentation = std::nullopt,
        .filterText = std::string{symbol.name},
        .data = rfl::to_generic<rfl::UnderlyingEnums>(CompletionData{
            .documentUri = std::string(documentUri),
            .symbolPath = symbol.getHierarchicalPath(),
            .symbolName = std::string{symbol.name},
            .bufferId = symbol.location.buffer().getId(),
            .offset = symbol.location.offset(),
            .symbolKind = symbol.kind,
            .labelOnly = labelOnly,
        }),
    };

    if (slang::ast::SubroutineSymbol::isKind(symbol.kind) &&
        (!deferCallableEdit || !hasSourceLocation(symbol)))
        setSubroutineCompletionEdit(symbol.as<slang::ast::SubroutineSymbol>(), item);

    if (!hasSourceLocation(symbol)) {
        resolve(symbol, item, true);
        item.data.reset();
    }
    return item;
}

void MemberCompletionQuery::resolve(const slang::ast::Symbol& symbol, lsp::CompletionItem& item,
                                    bool resolveCallableEdit) {
    const syntax::SyntaxNode* symSyntax = nullptr;
    std::string docStr;

    if (slang::ast::SubroutineSymbol::isKind(symbol.kind)) {
        auto& subroutine = symbol.as<slang::ast::SubroutineSymbol>();
        if (resolveCallableEdit)
            setSubroutineCompletionEdit(subroutine, item);
        if (symbol.getSyntax()) {
            symSyntax = symbol.getSyntax();
        }
        else {
            docStr = svCodeBlockString(formatBuiltinMethodSignature(subroutine));
            if (auto* methodDoc = getBuiltinMethodDoc(subroutine))
                docStr += fmt::format("\n\n{}\n\nIEEE 1800-2023 §{}", methodDoc->description,
                                      methodDoc->ieeeSection);
        }
    }
    else if (symbol.kind == slang::ast::SymbolKind::TypeAlias) {
        symSyntax = symbol.getSyntax();
    }
    else if (slang::ast::ValueSymbol::isKind(symbol.kind) ||
             slang::ast::PortSymbol::isKind(symbol.kind) ||
             slang::ast::TypeParameterSymbol::isKind(symbol.kind) ||
             slang::ast::InterfacePortSymbol::isKind(symbol.kind)) {

        // TODO: find a more consistent way to pick out the full decl
        auto* declaration = symbol.getSyntax();
        if (auto* parameter = symbol.as_if<ast::TypeParameterSymbol>())
            declaration = parameter->getTypeAlias().getSyntax();
        if (declaration)
            symSyntax = declaration->parent ? declaration->parent.get() : declaration;
    }
    else if (slang::ast::InstanceSymbol::isKind(symbol.kind)) {
        symSyntax = symbol.getSyntax();
    }
    else if (symbol.getSyntax()) {
        symSyntax = symbol.getSyntax();
    }
    else if (symbol.kind == slang::ast::SymbolKind::Package) {
        docStr = svCodeBlockString(fmt::format("package {};", symbol.name));
    }
    if (symSyntax) {
        item.documentation = svCodeBlock(*symSyntax);
    }
    else if (!docStr.empty()) {
        item.documentation = markdown(docStr);
    }
    else {
        item.documentation = docStr;
    }
}

/// Get completions for members in a scope, including the enclosing compilation unit
void MemberCompletionQuery::addCompletions(std::vector<lsp::CompletionItem>& results,
                                           const slang::ast::Scope* scope,
                                           CompletionContextKind contextKind,
                                           const slang::ast::Scope* originalScope,
                                           std::string_view documentUri, bool labelOnly,
                                           bool deferCallableEdit, ScopeTraversal traversal,
                                           bool systemVerilog) {

    if (traversal == ScopeTraversal::Lexical &&
        contextKind == CompletionContextKind::ModuleMember) {
        addKeywordCompletions(results, systemVerilog);
    }

    if (!scope) {
        ERROR("No scope for member completion");
        return;
    }

    // Only show types (not signals/variables) when at the top level of a module body
    // or in a port list — these are declaration positions.
    bool typesOnly = (contextKind == CompletionContextKind::ModuleMember ||
                      contextKind == CompletionContextKind::PortList);

    // Walk up through the compilation unit, but don't include the root's design hierarchy.
    const slang::ast::Scope* currentScope = scope;
    while (currentScope) {
        auto addMember = [&](const ast::Symbol& member) {
            const ast::Symbol* symbol = &member;
            if (auto* import = member.as_if<ast::ExplicitImportSymbol>())
                symbol = import->importedSymbol();
            else if (auto* transparent = member.as_if<ast::TransparentMemberSymbol>())
                symbol = &transparent->wrapped;
            if (!symbol || symbol->name.empty() || symbol->kind == ast::SymbolKind::Package) {
                return;
            }
            if (typesOnly && !symbol->isType() &&
                symbol->kind != ast::SymbolKind::GenericClassDef &&
                symbol->kind != ast::SymbolKind::TypeParameter) {
                return;
            }

            // ports are in there twice as value symbols and port symbols, so skip the value
            if ((symbol->kind == ast::SymbolKind::Variable ||
                 symbol->kind == ast::SymbolKind::Net) &&
                results.size() > 0 && results.back().label == symbol->name) {
                return;
            }

            results.push_back(
                getCompletion(*symbol, originalScope, documentUri, labelOnly, deferCallableEdit));
        };
        if (auto* package = currentScope->asSymbol().as_if<ast::PackageSymbol>();
            package && traversal != ScopeTraversal::Lexical) {
            SmallVector<const ast::PackageSymbol*> pending;
            pending.push_back(package);
            std::unordered_set<const ast::PackageSymbol*> visited;
            std::unordered_set<std::string_view> names;
            auto addExported = [&](std::string_view name) {
                if (!name.empty() && names.insert(name).second) {
                    if (auto* symbol = package->findForImport(name))
                        addMember(*symbol);
                }
            };
            while (!pending.empty()) {
                auto* candidate = pending.back();
                pending.pop_back();
                if (!candidate || !visited.insert(candidate).second)
                    continue;
                for (auto& member : candidate->members())
                    addExported(member.name);
                if (candidate->hasExportAll) {
                    if (auto* imports = candidate->getWildcardImportData()) {
                        for (auto* import : imports->wildcardImports)
                            pending.push_back(import->getPackage());
                    }
                }
                auto* syntax = candidate->getSyntax();
                auto* declaration = syntax ? syntax->as_if<syntax::ModuleDeclarationSyntax>()
                                           : nullptr;
                if (!declaration)
                    continue;
                // Export syntax supplies candidate names; slang decides their visibility.
                for (auto* member : declaration->members) {
                    if (auto* exports = member->as_if<syntax::PackageExportDeclarationSyntax>()) {
                        for (auto* item : exports->items) {
                            if (item->item.kind == parsing::TokenKind::Star)
                                pending.push_back(candidate->getCompilation().getPackage(
                                    item->package.valueText()));
                            else
                                addExported(item->item.valueText());
                        }
                    }
                }
            }
        }
        else {
            for (auto& member : currentScope->members())
                addMember(member);
        }

        // Add wildcard imports
        if (traversal != ScopeTraversal::Imported &&
            (traversal == ScopeTraversal::Lexical ||
             currentScope->asSymbol().kind != ast::SymbolKind::Package)) {
            if (auto importData = currentScope->getWildcardImportData()) {
                for (auto import : importData->wildcardImports) {
                    auto package = import->getPackage();
                    if (package != nullptr) {
                        INFO("Adding wildcard imports from package {}", package->name);
                        addCompletions(results, package, contextKind, originalScope, documentUri,
                                       labelOnly, deferCallableEdit, ScopeTraversal::Imported,
                                       systemVerilog);
                    }
                }
            }
        }

        auto& parentSymbol = currentScope->asSymbol();
        if (parentSymbol.kind == slang::ast::SymbolKind::CompilationUnit ||
            (parentSymbol.kind == slang::ast::SymbolKind::Package &&
             traversal != ScopeTraversal::Lexical)) {
            break;
        }

        // Move up to parent scope
        currentScope = parentSymbol.getParentScope();
    }
}

void MemberCompletionQuery::resolve(CompletionDispatch& dispatch, lsp::CompletionItem& item,
                                    const lsp::RequestContext& ctx) {
    if (!item.data)
        return;

    auto data = rfl::from_generic<CompletionData, rfl::UnderlyingEnums>(*item.data);
    item.data.reset();
    if (!data) {
        WARN("Invalid member completion data for {}: {}", item.label, data.error().what());
        return;
    }

    auto doc = getDriver(dispatch).getDocument(URI(data->documentUri));
    if (!doc)
        return;

    auto analysis = doc->getAnalysis(ctx);
    if (!analysis || !analysis->getCompilation())
        return;

    auto& root = analysis->getCompilation()->getRoot();
    const ast::Symbol* symbol = nullptr;
    if (data->bufferId && data->bufferId == doc->getBuffer().getId()) {
        auto location = SourceLocation(doc->getBuffer(), data->offset);
        // Fallback scopes for uninstantiated classes are retained by the document's index.
        for (auto* candidate : analysis->getSymbolsAtToken(analysis->getWordTokenAt(location))) {
            if (candidate->location == location && candidate->kind == data->symbolKind &&
                candidate->name == data->symbolName &&
                candidate->getHierarchicalPath() == data->symbolPath) {
                symbol = candidate;
                break;
            }
        }
        if (!symbol) {
            CompletionSymbolFinder finder(location, data->symbolKind, data->symbolName,
                                          data->symbolPath, ctx);
            root.visit(finder);
            symbol = finder.result;
        }
    }
    if (!symbol) {
        ctx.throwIfCancelled("before completion symbol lookup");
        try {
            symbol = root.lookupName(data->symbolPath, ast::LookupLocation::max,
                                     ast::LookupFlags::AllowUnnamedGenerate);
        }
        catch (const std::exception& e) {
            WARN("Invalid symbol path for completion {}: {}", item.label, e.what());
        }
    }
    if (!symbol) {
        WARN("No symbol found for completion {} at {}", item.label, data->symbolPath);
        return;
    }

    ctx.throwIfCancelled("before formatting completion item");
    resolve(*symbol, item, resolvesCompletionEdits(dispatch));
    if (!data->labelOnly)
        updateCompletionEditText(item);
}

} // namespace server::completions
