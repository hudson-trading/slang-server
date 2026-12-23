//------------------------------------------------------------------------------
// ShallowAnalysis.cpp
// Implementation of document analysis class
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------

#include "document/ShallowAnalysis.h"

#include "document/InlayHintCollector.h"
#include "lsp/LspTypes.h"
#include "util/Converters.h"
#include "util/Logging.h"
#include "util/SlangExtensions.h"
#include <algorithm>
#include <fmt/format.h>
#include <memory>
#include <string_view>

#include "slang/ast/ASTContext.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/Expression.h"
#include "slang/ast/expressions/CallExpression.h"
#include "slang/ast/symbols/BlockSymbols.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/CoverSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/MemberSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/ast/symbols/ValueSymbol.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/ast/types/Type.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/parsing/Token.h"
#include "slang/parsing/TokenKind.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxFacts.h"
#include "slang/syntax/SyntaxKind.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/text/SourceLocation.h"
#include "slang/text/SourceManager.h"
#include "slang/util/Util.h"
namespace server {
using namespace slang;

// Helper to check if two symbols represent the same semantic entity.
// After normalization in getSymbolAtToken, most symbols should have pointer equality.
// This fallback handles edge cases where different instance bodies create different
// symbol objects for the same source-level declaration (e.g., parameters).
static bool symbolsMatch(const ast::Symbol* a, const ast::Symbol* b) {
    if (!a || !b) {
        return false;
    }
    if (a == b) {
        return true;
    }
    // Match by location as a fallback
    if (a->location == b->location) {
        return true;
    }
    return false;
}
ShallowAnalysis::ShallowAnalysis(BufferID buffer, std::shared_ptr<ShallowCompilation> compilation) :
    syntaxes(*compilation->getSyntaxTree(), buffer),
    m_sourceManager(compilation->getSourceManager()), m_buffer(buffer),
    m_shallowCompilation(std::move(compilation)), m_symbolTreeVisitor(m_sourceManager),
    m_symbolIndexer(buffer) {
    if (syntaxes.collected.empty())
        ERROR("No syntaxes found in document {}", m_sourceManager.getFullPath(m_buffer).string());

    const auto& tree = m_shallowCompilation->getSyntaxTree();
    for (auto& macro : tree->getDefinedMacros()) {
        macros[macro->name.valueText()] = macro;
        macroNames.insert(macro->name.valueText());
    }
    for (auto& ref : tree->getPreprocessorMetadata().macroRefs) {
        macroUsageDefinitions[ref.syntax] = ref.definition;
        macroNames.insert(ref.definition->name.valueText());
    }

    for (auto loc = m_sourceManager.getIncludedFrom(buffer); loc;
         loc = m_sourceManager.getIncludedFrom(loc.buffer())) {
        m_symbolIndexer.enclosingBuffers.push_back(loc.buffer());
    }
    getCompilation()->getRoot().visit(m_symbolIndexer);
    SmallVector<const ast::DefinitionSymbol*> unindexedDefinitions;
    for (auto* symbol : getCompilation()->getDefinitions()) {
        auto* definition = symbol->as_if<ast::DefinitionSymbol>();
        if (!definition ||
            m_sourceManager.getFullyExpandedLoc(definition->location).buffer() != m_buffer ||
            m_symbolIndexer.getSymbol(definition->getSyntax()))
            continue;
        unindexedDefinitions.push_back(definition);
    }
    // Module declarations can be reached through instances in sibling includes and arrays.
    if (!unindexedDefinitions.empty()) {
        auto visitor = ast::makeVisitor([&](auto& visitor, const auto& symbol) {
            using T = std::decay_t<decltype(symbol)>;
            if constexpr (std::is_same_v<T, ast::InstanceSymbol>) {
                const auto& body = symbol.getCanonicalBody() ? *symbol.getCanonicalBody()
                                                             : symbol.body;
                if (std::ranges::find(unindexedDefinitions, &symbol.getDefinition()) !=
                    unindexedDefinitions.end())
                    body.visit(m_symbolIndexer);
                body.visit(visitor);
            }
            else if constexpr (std::is_base_of_v<ast::Scope, T>) {
                visitor.visitDefault(symbol);
            }
        });
        getCompilation()->getRoot().visit(visitor);
    }
    // A declaration beyond the shallow hierarchy still needs a scope for local navigation.
    for (auto* definition : unindexedDefinitions) {
        if (m_symbolIndexer.getSymbol(definition->getSyntax()))
            continue;
        auto& instance = m_shallowCompilation->getDefinitionInstance(*definition);
        instance.visit(m_symbolIndexer);
    }
}

std::optional<std::string> ShallowAnalysis::getDesignInstancePathAtToken(
    const parsing::Token* token) const {
    if (!m_shallowCompilation->hasActiveDesign() || !token)
        return {};

    auto* syntax = syntaxes.getTokenParent(token);
    if (!syntax)
        return {};

    const syntax::HierarchicalInstanceSyntax* instanceSyntax = nullptr;
    if (auto* port = syntax->as_if<syntax::NamedPortConnectionSyntax>()) {
        if (&port->name != token)
            return {};

        for (auto parent = syntax->parent; parent; parent = parent->parent) {
            if (auto* instance = parent->as_if<syntax::HierarchicalInstanceSyntax>()) {
                instanceSyntax = instance;
                break;
            }
        }
    }
    else {
        const syntax::HierarchyInstantiationSyntax* instantiation = nullptr;
        if (auto* hierarchy = syntax->as_if<syntax::HierarchyInstantiationSyntax>()) {
            if (&hierarchy->type == token)
                instantiation = hierarchy;
        }
        else if (auto* parameter = syntax->as_if<syntax::NamedParamAssignmentSyntax>()) {
            if (&parameter->name != token)
                return {};

            for (auto parent = syntax->parent; parent; parent = parent->parent) {
                if (auto* hierarchy = parent->as_if<syntax::HierarchyInstantiationSyntax>()) {
                    instantiation = hierarchy;
                    break;
                }
            }
        }

        // A shared type or parameter token cannot distinguish comma-separated instances.
        if (!instantiation || instantiation->instances.size() != 1)
            return {};
        instanceSyntax = instantiation->instances[0];
    }

    auto* shallowInstance = instanceSyntax ? m_symbolIndexer.getSymbol(instanceSyntax) : nullptr;
    auto* designInstance = shallowInstance ? getDesignSymbol(*shallowInstance) : nullptr;
    while (auto* array = designInstance ? designInstance->as_if<ast::InstanceArraySymbol>()
                                        : nullptr) {
        if (array->elements.empty())
            return {};
        designInstance = array->elements.front();
    }

    auto* instance = designInstance ? designInstance->as_if<ast::InstanceSymbol>() : nullptr;
    return instance ? std::optional(instance->getHierarchicalPath()) : std::nullopt;
}

std::vector<lsp::DocumentSymbol> ShallowAnalysis::getDocSymbols() {
    return m_symbolTreeVisitor.getSymbols(m_shallowCompilation->getSyntaxTree(), true, m_buffer);
}

const parsing::Token* ShallowAnalysis::getTokenAt(SourceLocation loc) const {
    return syntaxes.getTokenAt(loc);
}

const syntax::NameSyntax* ShallowAnalysis::findNameSyntax(const syntax::SyntaxNode& node) const {
    if (node.parent == nullptr) {
        return nullptr;
    }
    // Untaken ifdefs go token -> tokenlist -> ifdef directive.
    // This should apply for other directives as well
    if (syntax::DirectiveSyntax::isKind(node.kind)) {
        return nullptr;
    }
    auto scopedParent = node.parent->as_if<syntax::ScopedNameSyntax>();
    if (scopedParent && scopedParent->right == &node) {
        return findNameSyntax(*node.parent);
    }
    else if (syntax::NameSyntax::isKind(node.kind)) {
        return &node.as<syntax::NameSyntax>();
    }

    return findNameSyntax(*node.parent);
}

bool ShallowAnalysis::isOverSelector(const parsing::Token* node,
                                     const ast::LookupResult& result) const {
    if (result.selectors.empty()) {
        return false;
    }

    for (const auto& sel : result.selectors) {
        if (auto member = std::get_if<ast::LookupResult::MemberSelector>(&sel)) {
            if (node->valueText().data() == member->name.data()) {
                return true;
            }
        }
        if (auto index = std::get_if<const syntax::ElementSelectSyntax*>(&sel)) {
            if ((*index)->sourceRange().contains(node->location())) {
                return true;
            }
        }
    }
    return false;
}

const ast::Symbol* ShallowAnalysis::handleScopedNameLookup(const syntax::NameSyntax* nameSyntax,
                                                           const ast::ASTContext& context,
                                                           bitmask<ast::LookupFlags> flags) const {
    auto scopedParent = nameSyntax->parent->as_if<syntax::ScopedNameSyntax>();
    if (!scopedParent || nameSyntax->kind != syntax::SyntaxKind::IdentifierName) {
        return nullptr;
    }
    ast::LookupResult result;
    ast::Lookup::name(*scopedParent, context, flags, result);
    if (!result.found) {
        return nullptr;
    }

    if (!result.path.empty()) {
        return result.path.front().symbol.get();
    }
    return nullptr;
}

const ast::Symbol* ShallowAnalysis::handleInterfacePortHeader(const parsing::Token* node,
                                                              const syntax::SyntaxNode* syntax,
                                                              const ast::Scope* scope) const {

    auto& header = syntax->parent->as<syntax::InterfacePortHeaderSyntax>();
    auto iface = getCompilation()->tryGetDefinition(header.nameOrKeyword.valueText(), *scope);

    if (node == &header.nameOrKeyword) {
        return iface.definition;
    }

    if (!iface.definition || !header.modport) {
        return nullptr;
    }

    auto& idef = iface.definition->as<ast::DefinitionSymbol>();
    auto& inst = m_shallowCompilation->getDefinitionInstance(idef);
    return inst.body.lookupName(header.modport->member.valueText());
}

const ast::Scope* ShallowAnalysis::getScopeFromSym(const ast::Symbol* symbol) const {
    while (auto* array = symbol ? symbol->as_if<ast::InstanceArraySymbol>() : nullptr) {
        if (!array->elements.empty())
            symbol = array->elements.front();
        else {
            auto members = array->members();
            symbol = members.begin() == members.end() ? nullptr : &*members.begin();
        }
    }
    if (!symbol) {
        return nullptr;
    }

    if (auto* definition = symbol->as_if<ast::DefinitionSymbol>())
        return &m_shallowCompilation->getDefinitionInstance(*definition).body;

    if (auto* generic = symbol->as_if<ast::GenericClassDefSymbol>()) {
        auto [it, inserted] = m_definitionScopes.try_emplace(generic, nullptr);
        if (inserted) {
            auto* type = generic->getDefaultSpecialization(*generic->getParentScope());
            if (!type)
                type = &generic->getInvalidSpecialization();
            it->second = type->as_if<ast::ClassType>();
        }
        return it->second;
    }

    if (auto* covergroup = symbol->as_if<ast::CovergroupType>())
        return &covergroup->getBody();
    if (symbol->isScope()) {
        return &symbol->as<ast::Scope>();
    }

    if (auto* type = getSymbolType(*symbol)) {
        if (auto* covergroup = type->as_if<ast::CovergroupType>())
            return &covergroup->getBody();
        if (auto* virtualInterface = type->as_if<ast::VirtualInterfaceType>()) {
            if (virtualInterface->modport)
                return virtualInterface->modport;
            return &virtualInterface->iface.body;
        }
        if (type->isScope())
            return &type->as<ast::Scope>();
    }
    if (ast::InstanceSymbol::isKind(symbol->kind)) {
        return &symbol->as<ast::InstanceSymbol>().body.as<ast::Scope>();
    }
    else if (ast::InterfacePortSymbol::isKind(symbol->kind)) {
        auto& port = symbol->as<ast::InterfacePortSymbol>();
        auto [connSym, modport] = port.getConnection();
        auto scope = getScopeFromSym(connSym);

        if (!scope && port.interfaceDef) {
            scope = getScopeFromSym(port.interfaceDef);
            if (!port.modport.empty()) {
                auto fallbackModport = scope->find(port.modport);
                if (fallbackModport && fallbackModport->kind == ast::SymbolKind::Modport)
                    return &fallbackModport->as<ast::Scope>();
            }
            return scope;
        }

        if (!modport) {
            return scope;
        }

        if (scope) {
            auto realModport = scope->find(modport->name);
            if (realModport && realModport->kind == ast::SymbolKind::Modport) {
                return &realModport->as<ast::Scope>();
            }
        }
        return modport;
    }

    return nullptr;
}

const ast::Type* ShallowAnalysis::getExpressionTypeAtToken(const parsing::Token* token) const {
    if (!token)
        return nullptr;
    const syntax::ExpressionSyntax* expression = nullptr;
    for (auto* node = syntaxes.getTokenParent(token); node; node = node->parent) {
        if (node->getLastToken().range().end() != token->range().end())
            break;
        if (auto* candidate = node->as_if<syntax::ExpressionSyntax>())
            expression = candidate;
    }

    if (!expression || syntax::NameSyntax::isKind(expression->kind)) {
        if (auto* symbol = getSymbolAtToken(token)) {
            if (auto* type = getSymbolType(*symbol))
                return type;
            if (symbol->kind == ast::SymbolKind::ConstraintBlock)
                return nullptr;
        }
    }
    // A bare super handle is only meaningful as a class lookup receiver.
    if (!expression || expression->kind == syntax::SyntaxKind::SuperHandle)
        return nullptr;

    auto [it, inserted] = m_expressionTypes.try_emplace(expression, nullptr);
    if (inserted) {
        if (auto* scope = m_symbolIndexer.getScopeForSyntax(*expression)) {
            ast::ASTContext context(*scope, ast::LookupLocation::max);
            auto& bound = ast::Expression::bind(*expression, context);
            auto& type = unwrapErrorType(*bound.type);
            if (!type.isError())
                it->second = &type;
        }
    }
    return it->second;
}

SmallVector<const ast::ValueSymbol*, 2> ShallowAnalysis::getArrayMethodIterators(
    const syntax::SyntaxNode& syntax) const {
    SmallVector<const syntax::ArrayOrRandomizeMethodExpressionSyntax*, 2> clauses;
    auto location = syntax.getFirstToken().location();
    for (auto* node = &syntax; node; node = node->parent) {
        auto* clause = node->as_if<syntax::ArrayOrRandomizeMethodExpressionSyntax>();
        if (!clause || !clause->args)
            continue;
        auto* invocation = clause->method->as_if<syntax::InvocationExpressionSyntax>();
        if (clause->args->sourceRange().contains(location) ||
            (invocation && invocation->arguments &&
             invocation->arguments->sourceRange().contains(location)))
            clauses.push_back(clause);
    }
    SmallVector<const ast::ValueSymbol*, 2> result;
    if (clauses.empty())
        return result;

    auto* outer = clauses.back();
    if (m_arrayMethodIterators.try_emplace(outer, nullptr).second) {
        if (auto* scope = m_symbolIndexer.getScopeForSyntax(*outer)) {
            ast::ASTContext context(*scope, ast::LookupLocation::max);
            auto& bound = ast::Expression::bind(*outer, context);
            auto visitor = ast::makeVisitor([&](auto& visitor, const ast::CallExpression& call) {
                if (call.isSystemCall() && call.syntax) {
                    if (auto* clause =
                            call.syntax->as_if<syntax::ArrayOrRandomizeMethodExpressionSyntax>()) {
                        auto [expression, iterator] = std::get<ast::CallExpression::SystemCallInfo>(
                                                          call.subroutine)
                                                          .getIteratorInfo();
                        m_arrayMethodIterators[clause] = iterator;
                    }
                }
                visitor.visitDefault(call);
            });
            bound.visit(visitor);
        }
    }
    for (auto* clause : clauses) {
        if (auto it = m_arrayMethodIterators.find(clause);
            it != m_arrayMethodIterators.end() && it->second)
            result.push_back(it->second);
    }
    return result;
}

const ast::SystemSubroutine* ShallowAnalysis::getSystemMethod(const ast::Type* type,
                                                              const ast::Symbol* receiver,
                                                              std::string_view name) const {
    if (receiver) {
        auto* property = receiver->as_if<ast::ClassPropertySymbol>();
        if ((property && property->randMode != ast::RandMode::None) ||
            receiver->kind == ast::SymbolKind::ConstraintBlock) {
            if (auto* method = getCompilation()->getSystemMethod(receiver->kind, name))
                return method;
        }
    }
    if (!type)
        return nullptr;
    auto kind = type->kind;
    if (auto* error = type->as_if<ast::ErrorType>();
        error && error->arrayDimension && !error->arrayDimension->isPacked) {
        kind = ast::SymbolKind::FixedSizeUnpackedArrayType;
    }
    return getCompilation()->getSystemMethod(kind, name);
}

const ast::Symbol* ShallowAnalysis::getAssignmentPatternTargetSymbol(
    const syntax::AssignmentPatternExpressionSyntax& pattern) const {
    auto getSymbolFromSyntax = [&](const syntax::SyntaxNode& target) {
        auto* token = syntaxes.getTokenAt(target.getLastToken().location());
        return getSymbolAtToken(token);
    };

    if (pattern.type)
        return getSymbolFromSyntax(*pattern.type);

    auto* parent = pattern.parent.get();
    if (!parent)
        return nullptr;

    if (auto* assignment = parent->as_if<syntax::BinaryExpressionSyntax>();
        assignment && assignment->right.get() == &pattern &&
        syntax::SyntaxFacts::isAssignmentOperator(assignment->kind)) {
        return getSymbolFromSyntax(*assignment->left);
    }

    if (auto* value = parent->as_if<syntax::EqualsValueClauseSyntax>();
        value && value->expr.get() == &pattern && value->parent) {
        if (auto* declarator = value->parent->as_if<syntax::DeclaratorSyntax>())
            return getSymbolAtToken(&declarator->name);
    }

    if (auto* statement = parent->as_if<syntax::ReturnStatementSyntax>();
        statement && statement->returnValue == &pattern) {
        for (auto* scope : m_symbolIndexer.getScopesForSyntax(*statement)) {
            for (; scope; scope = scope->asSymbol().getParentScope()) {
                if (auto* subroutine = scope->asSymbol().as_if<ast::SubroutineSymbol>())
                    return &subroutine->getReturnType();
            }
        }
        return nullptr;
    }

    auto* item = parent->as_if<syntax::AssignmentPatternItemSyntax>();
    auto* container = item ? item->parent.get() : parent;
    if (container && syntax::AssignmentPatternSyntax::isKind(container->kind) &&
        container->parent) {
        auto* outerPattern = container->parent->as_if<syntax::AssignmentPatternExpressionSyntax>();
        if (!outerPattern)
            return nullptr;

        auto* outerTarget = getAssignmentPatternTargetSymbol(*outerPattern);
        if (!outerTarget)
            return nullptr;

        if (auto* outerType = getSymbolType(*outerTarget)) {
            if (auto* elementType = outerType->getArrayElementType())
                return elementType;
        }

        auto* key = item ? item->key->as_if<syntax::IdentifierNameSyntax>() : nullptr;
        if (!key)
            return nullptr;
        auto* outerScope = getScopeFromSym(outerTarget);
        return outerScope ? outerScope->find(key->identifier.valueText()) : nullptr;
    }

    const syntax::SyntaxNode* node = parent;
    if (auto* sequence = node->as_if<syntax::SimpleSequenceExprSyntax>();
        sequence && sequence->expr.get() == &pattern) {
        node = sequence->parent.get();
    }
    if (auto* property = node ? node->as_if<syntax::SimplePropertyExprSyntax>() : nullptr;
        property && property->expr.get() == parent) {
        node = property->parent.get();
    }

    if (auto* named = node ? node->as_if<syntax::NamedPortConnectionSyntax>() : nullptr)
        return getSymbolAtToken(&named->name);
    if (auto* ordered = node ? node->as_if<syntax::OrderedPortConnectionSyntax>() : nullptr) {
        auto* instanceSyntax = ordered->parent
                                   ? ordered->parent->as_if<syntax::HierarchicalInstanceSyntax>()
                                   : nullptr;
        auto* symbol = instanceSyntax ? m_symbolIndexer.getSymbol(instanceSyntax) : nullptr;
        while (auto* array = symbol ? symbol->as_if<ast::InstanceArraySymbol>() : nullptr)
            symbol = array->elements.empty() ? nullptr : array->elements.front();
        auto* instance = symbol ? symbol->as_if<ast::InstanceSymbol>() : nullptr;
        if (!instance)
            return nullptr;
        auto ports = instance->body.getPortList();
        for (size_t index = 0; index < instanceSyntax->connections.size(); ++index) {
            if (instanceSyntax->connections[index] == ordered) {
                if (index >= ports.size())
                    return nullptr;
                auto* port = ports[index]->as_if<ast::PortSymbol>();
                return port && port->internalSymbol ? port->internalSymbol : ports[index];
            }
        }
        return nullptr;
    }

    auto* argument = node ? node->as_if<syntax::ArgumentSyntax>() : nullptr;
    auto* arguments = argument && argument->parent
                          ? argument->parent->as_if<syntax::ArgumentListSyntax>()
                          : nullptr;
    if (!argument || !arguments)
        return nullptr;

    auto formals = getCallArguments(*arguments);
    if (auto* named = argument->as_if<syntax::NamedArgumentSyntax>()) {
        auto formal = std::ranges::find(formals, named->name.valueText(),
                                        [](const auto* arg) { return arg->name; });
        return formal != formals.end() ? *formal : nullptr;
    }

    for (size_t index = 0; index < arguments->parameters.size(); index++) {
        if (arguments->parameters[index] == argument)
            return index < formals.size() ? formals[index] : nullptr;
    }
    return nullptr;
}

std::span<const ast::FormalArgumentSymbol* const> ShallowAnalysis::getCallArguments(
    const syntax::ArgumentListSyntax& arguments) const {
    auto* owner = arguments.parent.get();
    if (!owner)
        return {};
    const parsing::Token* callee = nullptr;
    if (auto* invocation = owner->as_if<syntax::InvocationExpressionSyntax>())
        callee = invocation->left->getLastTokenPtr();
    else if (auto* constructor = owner->as_if<syntax::NewClassExpressionSyntax>())
        callee = constructor->scopedNew->getLastTokenPtr();
    auto* target = getSymbolAtToken(callee);
    if (auto* subroutine = target ? target->as_if<ast::SubroutineSymbol>() : nullptr) {
        // Pure virtual stubs clone arguments without retaining their declaration syntax.
        auto* prototype = subroutine->getPrototype();
        return prototype ? prototype->getArguments() : subroutine->getArguments();
    }
    if (auto* prototype = target ? target->as_if<ast::MethodPrototypeSymbol>() : nullptr)
        return prototype->getArguments();
    return {};
}

const ast::Scope* ShallowAnalysis::getAssignmentPatternTargetScope(
    const syntax::AssignmentPatternExpressionSyntax& pattern) const {
    return getScopeFromSym(getAssignmentPatternTargetSymbol(pattern));
}

const ast::Scope* ShallowAnalysis::getAssignmentPatternKeyScope(SourceLocation loc) const {
    return getAssignmentPatternScopeAt(loc, false);
}

const ast::Scope* ShallowAnalysis::getAssignmentPatternCompletionScope(SourceLocation loc) const {
    return getAssignmentPatternScopeAt(loc, true);
}

const ast::Scope* ShallowAnalysis::getAssignmentPatternScopeAt(SourceLocation loc,
                                                               bool allowIncompleteKey) const {
    auto* syntax = syntaxes.getSyntaxAt(loc);
    if (!syntax) {
        auto* previous = syntaxes.getTokenBefore(loc);
        syntax = syntaxes.getTokenParent(previous);
        if (!syntax)
            return nullptr;
    }

    const syntax::AssignmentPatternExpressionSyntax* expression = nullptr;
    const syntax::AssignmentPatternSyntax* pattern = nullptr;
    const syntax::SyntaxNode* child = syntax;
    bool isKey = false;
    bool isValue = false;

    for (auto* node = syntax; node; child = node, node = node->parent) {
        if (auto* item = node->as_if<syntax::AssignmentPatternItemSyntax>()) {
            isKey = child == item->key.get() || (child == item && loc <= item->colon.location());
            isValue = !isKey;
        }
        if (syntax::AssignmentPatternSyntax::isKind(node->kind))
            pattern = &node->as<syntax::AssignmentPatternSyntax>();
        if (auto* candidate = node->as_if<syntax::AssignmentPatternExpressionSyntax>()) {
            expression = candidate;
            break;
        }
    }

    if (!expression || !pattern || isValue)
        return nullptr;

    if (!isKey && allowIncompleteKey) {
        auto* previous = syntaxes.getTokenBefore(loc);
        isKey = previous && (previous->kind == parsing::TokenKind::ApostropheOpenBrace ||
                             previous->kind == parsing::TokenKind::OpenBrace ||
                             previous->kind == parsing::TokenKind::Comma);

        if (!isKey && pattern->kind == syntax::SyntaxKind::SimpleAssignmentPattern) {
            auto* keySyntax = syntax;
            if (previous && previous->kind == parsing::TokenKind::Identifier &&
                previous->range().end() == loc) {
                keySyntax = syntaxes.getTokenParent(previous);
            }
            for (auto* node = keySyntax; node && node != pattern; node = node->parent) {
                if (node->parent.get() == pattern && syntax::ExpressionSyntax::isKind(node->kind)) {
                    isKey = true;
                    break;
                }
            }
        }
    }

    return isKey ? getAssignmentPatternTargetScope(*expression) : nullptr;
}

/// @brief Visitor that finds and stores a specific token and its syntax node at an offset
struct OffsetFinder {
    OffsetFinder(uint32_t targetOffset) : targetOffset(targetOffset) {}

    void visit(const syntax::SyntaxNode& node) {
        for (uint32_t i = 0; i < node.getChildCount(); i++) {
            auto child = node.childNode(i);
            if (child) {
                visit(*child);
            }
            else {
                auto token = const_cast<slang::syntax::SyntaxNode&>(node).childTokenPtr(i);
                if (token && token->location().offset() == targetOffset) {
                    foundSyntax = &node;
                    foundToken = token;
                    return;
                }
            }
        }
    }

    uint32_t targetOffset;
    const syntax::SyntaxNode* foundSyntax = nullptr;
    const parsing::Token* foundToken = nullptr;
};

const ShallowAnalysis::GenvarElaboration* ShallowAnalysis::getGenvarElaborationAtToken(
    const parsing::Token* declTok) const {
    if (!declTok)
        return nullptr;

    auto* syntax = syntaxes.getTokenParent(declTok);
    if (!syntax)
        return nullptr;

    while (syntax && (syntax->kind != syntax::SyntaxKind::LoopGenerate ||
                      syntax->as<syntax::LoopGenerateSyntax>().identifier.valueText() !=
                          declTok->valueText()))
        syntax = syntax->parent;
    if (!syntax)
        return nullptr;

    auto& loop = syntax->as<syntax::LoopGenerateSyntax>();
    auto& elaboration = m_genvarElaborations[&loop];
    if (elaboration.initialized)
        return elaboration.source ? &elaboration : nullptr;
    elaboration.initialized = true;

    for (auto* scope : m_symbolIndexer.getScopesForSyntax(loop)) {
        auto* array = scope->asSymbol().as_if<ast::GenerateBlockArraySymbol>();
        if (!array)
            continue;

        auto* genvar = array->find(loop.identifier.valueText());
        if ((!genvar || genvar->kind != ast::SymbolKind::Genvar) && array->getParentScope())
            genvar = array->getParentScope()->find(loop.identifier.valueText());
        if (!genvar || genvar->kind != ast::SymbolKind::Genvar)
            continue;

        if (!elaboration.source)
            elaboration.source = &genvar->as<ast::GenvarSymbol>();

        for (auto* entry : array->entries) {
            auto* symbol = entry->find(loop.identifier.valueText());
            auto* parameter = symbol ? symbol->as_if<ast::ParameterSymbol>() : nullptr;
            if (parameter && parameter->isFromGenvar() &&
                std::ranges::find(elaboration.parameters, parameter) ==
                    elaboration.parameters.end()) {
                elaboration.parameters.push_back(parameter);
            }
        }
    }

    return elaboration.source ? &elaboration : nullptr;
}

std::span<const ast::ParameterSymbol* const> ShallowAnalysis::getGenvarIterationParametersAtToken(
    const parsing::Token* declTok) const {
    auto* elaboration = getGenvarElaborationAtToken(declTok);
    if (!elaboration)
        return {};
    return {elaboration->parameters.data(), elaboration->parameters.size()};
}

slang::SmallVector<const ast::Symbol*, 2> ShallowAnalysis::getSymbolsAtToken(
    const parsing::Token* declTok) const {
    slang::SmallVector<const ast::Symbol*, 2> symbols;
    auto addSymbol = [&](const ast::Symbol* symbol) {
        auto addOne = [&](const ast::Symbol* candidate) {
            if (!candidate)
                return;

            if (candidate->kind == ast::SymbolKind::Genvar) {
                if (auto* elaboration = getGenvarElaborationAtToken(declTok))
                    candidate = elaboration->source;
            }

            if (std::ranges::find(symbols, candidate) == symbols.end())
                symbols.push_back(candidate);
        };

        if (!symbol)
            return;

        switch (symbol->kind) {
            case ast::SymbolKind::InstanceBody:
                addOne(&symbol->as<ast::InstanceBodySymbol>().getDefinition());
                break;
            case ast::SymbolKind::Port: {
                // The internal symbol carries the declared type and is the symbol used by
                // references inside the instance.
                auto& port = symbol->as<ast::PortSymbol>();
                addOne(port.internalSymbol ? port.internalSymbol : symbol);
                break;
            }
            case ast::SymbolKind::ModportPort: {
                // A named modport port has both an underlying typed symbol and a directional
                // declaration in the modport.
                auto& port = symbol->as<ast::ModportPortSymbol>();
                addOne(symbol);
                addOne(port.internalSymbol);
                break;
            }
            case ast::SymbolKind::MethodPrototype: {
                auto& prototype = symbol->as<ast::MethodPrototypeSymbol>();
                addOne(symbol);
                if (symbol->getSyntax() &&
                    symbol->getSyntax()->kind == syntax::SyntaxKind::ModportSubroutinePort) {
                    addOne(prototype.getSubroutine());
                }
                break;
            }
            default:
                addOne(symbol);
                break;
        }
    };

    if (!declTok) {
        return symbols;
    }

    auto syntax = syntaxes.getTokenParent(declTok);
    if (!syntax) {
        return symbols;
    }
    if (syntax->kind == syntax::SyntaxKind::IdentifierName &&
        (!syntax->parent || !syntax::ScopedNameSyntax::isKind(syntax->parent->kind) ||
         syntax->parent->as<syntax::ScopedNameSyntax>().left == syntax)) {
        for (auto* iterator : getArrayMethodIterators(*syntax)) {
            if (iterator->name == declTok->valueText()) {
                addSymbol(iterator);
                return symbols;
            }
        }
    }
    if (auto* named = syntax->as_if<syntax::NamedArgumentSyntax>();
        named && named->name == *declTok) {
        auto* arguments = named->parent ? named->parent->as_if<syntax::ArgumentListSyntax>()
                                        : nullptr;
        if (arguments) {
            for (auto* formal : getCallArguments(*arguments)) {
                if (formal->name == named->name.valueText())
                    addSymbol(formal);
            }
        }
        return symbols;
    }
    if (syntax->kind == syntax::SyntaxKind::SuperHandle) {
        // Slang only accepts 'super' as part of a qualified lookup, while completion
        // queries need the receiver alone, including when the member is unfinished.
        for (auto* scope : m_symbolIndexer.getScopesForSyntax(*syntax)) {
            auto [classType, inStatic] = ast::Lookup::getContainingClass(*scope);
            if (classType && !inStatic)
                addSymbol(classType->getBaseClass());
        }
        return symbols;
    }

    auto* virtualType = syntax->as_if<syntax::VirtualInterfaceTypeSyntax>();
    if (!virtualType && syntax->kind == syntax::SyntaxKind::DotMemberClause && syntax->parent)
        virtualType = syntax->parent->as_if<syntax::VirtualInterfaceTypeSyntax>();
    if (!virtualType && syntax->kind == syntax::SyntaxKind::NamedParamAssignment &&
        syntax->parent && syntax->parent->parent)
        virtualType = syntax->parent->parent->as_if<syntax::VirtualInterfaceTypeSyntax>();
    if (virtualType) {
        // Type arguments belong to the interface, not the enclosing parameterized class name.
        for (auto* scope : m_symbolIndexer.getScopesForSyntax(*virtualType)) {
            auto* definition = getCompilation()
                                   ->tryGetDefinition(virtualType->name.valueText(), *scope)
                                   .definition;
            if (!definition || definition->kind != ast::SymbolKind::Definition ||
                definition->as<ast::DefinitionSymbol>().definitionKind !=
                    ast::DefinitionKind::Interface)
                continue;
            if (syntax == virtualType) {
                addSymbol(definition);
            }
            else {
                ast::ASTContext context(*scope, ast::LookupLocation::max);
                auto& type = ast::VirtualInterfaceType::fromSyntax(context, *virtualType);
                if (auto* iface = type.as_if<ast::VirtualInterfaceType>())
                    addSymbol(iface->iface.body.find(declTok->valueText()));
            }
        }
        return symbols;
    }

    // Handle macro args
    std::shared_ptr<syntax::SyntaxTree> tokTree; // syntax needs to live for this function
    if (syntax->kind == syntax::SyntaxKind::MacroActualArgument) {
        // parse the token list, and use those name syntaxes for lookups
        // TODO: be more precise; handle args that produce lhs ids
        // they may not refer to
        // anything, like if being used to make a lhs id name.

        auto& macroArgSyntax = syntax->as<syntax::MacroActualArgumentSyntax>();

        auto firstToken = macroArgSyntax.getFirstToken();
        auto lastToken = macroArgSyntax.getLastToken();
        size_t startOffset = firstToken.location().offset();
        size_t endOffset = lastToken.location().offset() + lastToken.rawText().size();
        auto macroArgText = m_sourceManager.getSourceText(SourceRange{
            SourceLocation(m_buffer, startOffset), SourceLocation(m_buffer, endOffset)});

        // These will overwrite the same assigned source, but it's ok since they are temporary,
        // and the source manager should be thread safe (for when we do threaded async)
        tokTree = syntax::SyntaxTree::fromText(macroArgText, m_sourceManager);
        tokTree->root().parent = macroArgSyntax.parent;
        OffsetFinder visitor(declTok->location().offset() -
                             macroArgSyntax.getFirstToken().location().offset());
        visitor.visit(tokTree->root());
        if (visitor.foundSyntax && visitor.foundToken) {
            syntax = visitor.foundSyntax;
            declTok = visitor.foundToken;
        }
        else {
            ERROR("Failed to grab syntax/token pair for macro arg '{}'", declTok->rawText());
        }
        // set declTok to the new one. they should have the same raw text
    }
    else if (syntax->kind == syntax::SyntaxKind::PackageExportDeclaration ||
             syntax->kind == syntax::SyntaxKind::PackageImportItem) {
        auto pkg = getCompilation()->getPackage(syntax->getFirstToken().valueText());
        if (!pkg) {
            return symbols;
        }
        if (syntax->getFirstToken() == *declTok) {
            addSymbol(pkg);
        }
        else {
            addSymbol(pkg->find(declTok->valueText()));
        }
        return symbols;
    }
    else if (auto* patternScope = getAssignmentPatternKeyScope(declTok->location())) {
        auto* member = patternScope->find(declTok->valueText());
        if (member && ast::FieldSymbol::isKind(member->kind)) {
            addSymbol(member);
            return symbols;
        }
    }
    else if (auto indexed = m_symbolIndexer.getSymbols(declTok); !indexed.empty()) {
        if (syntax->kind == syntax::SyntaxKind::NamedPortConnection &&
            !syntax->as<syntax::NamedPortConnectionSyntax>().openParen) {
            if (indexed.size() > 1) {
                symbols.append(indexed.begin(), indexed.end());
            }
            else {
                for (auto* scope : m_symbolIndexer.getScopesForSyntax(*syntax))
                    addSymbol(scope->lookupName(declTok->valueText()));
                addSymbol(indexed.front());
            }
            return symbols;
        }

        // Keep the selected facade kind while retaining distinct elaborations of that kind.
        auto legacyKind = indexed.back()->kind;
        for (auto* symbol : indexed) {
            if (symbol->kind == legacyKind)
                addSymbol(symbol);
        }
        return symbols;
    }

    if (declTok->kind == parsing::TokenKind::NewKeyword && syntax->parent &&
        syntax->parent->kind == syntax::SyntaxKind::NewClassExpression) {
        auto* expression = syntax->parent.get();
        auto* parent = expression->parent.get();
        const parsing::Token* target = nullptr;
        if (auto* assignment = parent ? parent->as_if<syntax::BinaryExpressionSyntax>() : nullptr;
            assignment && assignment->right == expression &&
            syntax::SyntaxFacts::isAssignmentOperator(assignment->kind)) {
            target = syntaxes.getTokenAt(assignment->left->getLastToken().location());
        }
        else if (auto* value = parent ? parent->as_if<syntax::EqualsValueClauseSyntax>() : nullptr;
                 value && value->parent) {
            if (auto* declarator = value->parent->as_if<syntax::DeclaratorSyntax>())
                target = &declarator->name;
        }
        if (auto* scope = getScopeFromSym(getSymbolAtToken(target))) {
            if (scope->asSymbol().kind == ast::SymbolKind::ClassType)
                addSymbol(scope->asSymbol().as<ast::ClassType>().getConstructor());
        }
        if (!symbols.empty())
            return symbols;
    }

    auto recoverMembers = [&](const syntax::SyntaxNode& left, std::string_view name) {
        auto leftToken = syntaxes.getTokenAt(left.getLastToken().location());
        if (auto* type = getExpressionTypeAtToken(leftToken)) {
            if (auto* scope = getScopeFromSym(type)) {
                addSymbol(scope->find(name));
                return;
            }
        }
        for (auto* receiver : getSymbolsAtToken(leftToken)) {
            if (auto* receiverScope = getScopeFromSym(receiver))
                addSymbol(receiverScope->find(name));
        }
    };

    if (syntax->kind == syntax::SyntaxKind::MemberAccessExpression) {
        auto& access = syntax->as<syntax::MemberAccessExpressionSyntax>();
        if (access.name == *declTok) {
            recoverMembers(*access.left, access.name.valueText());
            if (!symbols.empty())
                return symbols;
        }
    }
    else if (syntax->kind == syntax::SyntaxKind::IdentifierName && syntax->parent) {
        auto scoped = syntax->parent->as_if<syntax::ScopedNameSyntax>();
        if (scoped && scoped->right == syntax &&
            scoped->separator.kind == parsing::TokenKind::Dot) {
            recoverMembers(*scoped->left, declTok->valueText());
            if (!symbols.empty())
                return symbols;
        }
    }

    auto scopes = m_symbolIndexer.getScopesForSyntax(*syntax);

    if (syntax->kind == syntax::SyntaxKind::LoopGenerate &&
        syntax->as<syntax::LoopGenerateSyntax>().identifier == *declTok) {
        if (auto* elaboration = getGenvarElaborationAtToken(declTok))
            addSymbol(elaboration->source);
        if (!symbols.empty())
            return symbols;
    }

    if (scopes.empty()) {
        INFO("No scope found for syntax {}, using root scope", syntax->toString());
        scopes.push_back(&getCompilation()->getRoot().as<ast::Scope>());
    }

    auto resolveInScope = [&](const ast::Scope* scope) -> const ast::Symbol* {
        // Perform name lookup; this should be most gotos.
        auto nameSyntax = findNameSyntax(*syntax);
        if (!nameSyntax) {
            if (declTok->kind != parsing::TokenKind::Identifier ||
                syntax->kind == syntax::SyntaxKind::AttributeSpec) {
                return nullptr;
            }
            if (syntax->kind == syntax::SyntaxKind::DotMemberClause)
                return handleInterfacePortHeader(declTok, syntax, scope);
            if (auto def = getCompilation()->tryGetDefinition(declTok->valueText(), *scope);
                def.definition) {
                return def.definition;
            }
            return getCompilation()->getPackage(declTok->valueText());
        }

        auto scopedName = nameSyntax->as_if<slang::syntax::ScopedNameSyntax>();
        if (scopedName && scopedName->separator == *declTok) {
            return nullptr;
        }

        ast::ASTContext context(*scope, ast::LookupLocation::max);
        bitmask<ast::LookupFlags> flags = ast::LookupFlags::None;
        if (getCompilation()->hasFlag(ast::CompilationFlags::AllowUseBeforeDeclare))
            flags |= ast::LookupFlags::AllowDeclaredAfter;

        // Match Expression::bindName for every component of a call's receiver and name.
        const syntax::SyntaxNode* fullName = nameSyntax;
        while (fullName->parent && fullName->parent->kind == syntax::SyntaxKind::ScopedName)
            fullName = fullName->parent;
        if (auto* invocation = fullName->parent
                                   ? fullName->parent->as_if<syntax::InvocationExpressionSyntax>()
                                   : nullptr;
            invocation && invocation->left == fullName && invocation->arguments) {
            flags |= ast::LookupFlags::AllowDeclaredAfter | ast::LookupFlags::AlwaysAllowUpward;
        }

        ast::LookupResult result;
        ast::Lookup::name(*nameSyntax, context, flags, result);
        if (!result.found) {
            if (auto* selected = nameSyntax->as_if<syntax::IdentifierSelectNameSyntax>()) {
                auto* symbol = ast::Lookup::unqualified(*scope, selected->identifier.valueText(),
                                                        flags);
                if (symbol && symbol->kind == ast::SymbolKind::InstanceArray) {
                    if (selected->identifier == *declTok)
                        return symbol;
                    for (auto* selector : selected->selectors) {
                        auto* array = symbol->as_if<ast::InstanceArraySymbol>();
                        if (!array || !selector->selector ||
                            selector->selector->kind != syntax::SyntaxKind::BitSelect)
                            return nullptr;
                        if (array->elements.empty()) {
                            // Slang retains uninstantiated members separately from real elements.
                            auto members = array->members();
                            if (members.begin() == members.end())
                                return nullptr;
                            symbol = &*members.begin();
                        }
                        else {
                            ast::LookupResult selection;
                            symbol = ast::Lookup::selectChild(*array, {&selector, 1}, context,
                                                              selection);
                            if (!symbol)
                                return nullptr;
                        }
                    }
                    return symbol->kind == ast::SymbolKind::InstanceArray ? nullptr : symbol;
                }
            }
        }
        if (result.found) {
            if (syntax->kind == syntax::SyntaxKind::NamedParamAssignment &&
                syntax->as<syntax::NamedParamAssignmentSyntax>().name == *declTok) {
                auto* parameterScope = getScopeFromSym(result.found);
                return parameterScope ? parameterScope->find(declTok->valueText()) : nullptr;
            }
            if (isOverSelector(declTok, result)) {
                const slang::ast::Symbol* cur = result.found;
                size_t remainingInterfaceDimensions = 0;
                bool hasInterfaceDimensions = false;

                auto loadInterfaceDimensions = [&] {
                    if (hasInterfaceDimensions)
                        return true;

                    auto portSyntax = cur->getSyntax();
                    auto declarator = portSyntax ? portSyntax->as_if<syntax::DeclaratorSyntax>()
                                                 : nullptr;
                    if (!declarator)
                        return false;

                    remainingInterfaceDimensions = declarator->dimensions.size();
                    hasInterfaceDimensions = true;
                    return true;
                };

                // Proper selector resolution is in
                // Expression::bindLookupResult, however that modifies the compilation at the
                // moment
                for (auto& sel : result.selectors) {
                    if (auto member = std::get_if<ast::LookupResult::MemberSelector>(&sel)) {
                        if (ast::InterfacePortSymbol::isKind(cur->kind) &&
                            (!loadInterfaceDimensions() || remainingInterfaceDimensions != 0)) {
                            return nullptr;
                        }

                        const ast::Scope* scope = getScopeFromSym(cur);
                        if (!scope) {
                            INFO("No scope found for sym {} : {}", cur->getHierarchicalPath(),
                                 toString(cur->kind));
                            return nullptr;
                        }
                        cur = scope->find(member->name);
                        hasInterfaceDimensions = false;

                        if (member->nameRange == declTok->range()) {
                            return cur;
                        }
                    }
                    else {
                        if (ast::InterfacePortSymbol::isKind(cur->kind)) {
                            // Preserve the port while consuming unevaluated interface dimensions.
                            auto* select = std::get<const syntax::ElementSelectSyntax*>(sel);
                            if (!loadInterfaceDimensions() || remainingInterfaceDimensions == 0 ||
                                !select->selector ||
                                select->selector->kind != syntax::SyntaxKind::BitSelect) {
                                return nullptr;
                            }
                            remainingInterfaceDimensions--;
                            continue;
                        }

                        const auto* type = getSymbolType(*cur);
                        if (type && type->isError()) {
                            auto* select = std::get<const syntax::ElementSelectSyntax*>(sel);
                            if (!select->selector ||
                                select->selector->kind != syntax::SyntaxKind::BitSelect)
                                return nullptr;
                        }
                        cur = type ? type->getArrayElementType(/* allowError */ true) : nullptr;
                        hasInterfaceDimensions = false;
                    }
                    if (!cur) {
                        WARN("No members found in scope {}",
                             scope->asSymbol().getHierarchicalPath());
                        return nullptr;
                    }
                }
                if (hasInterfaceDimensions && remainingInterfaceDimensions != 0)
                    return nullptr;
                return cur;
            }
            // with IdentifierSelectNameSyntax (instance arrays) result.found will be the final
            // element, when we may want the array. In the case of the selectors being the token, we
            // do want the element for completions
            auto* selectedSyntax = syntax;
            while (selectedSyntax != nameSyntax &&
                   selectedSyntax->kind != syntax::SyntaxKind::IdentifierSelectName)
                selectedSyntax = selectedSyntax->parent;
            if (auto* idSelect = selectedSyntax->as_if<syntax::IdentifierSelectNameSyntax>();
                idSelect && (result.found->kind == slang::ast::SymbolKind::Instance ||
                             result.found->kind == slang::ast::SymbolKind::InstanceArray ||
                             result.found->kind == slang::ast::SymbolKind::GenerateBlock)) {
                if (idSelect->identifier == *declTok) {
                    return result.path.at(result.path.size() - 1 - idSelect->selectors.size())
                        .symbol.get();
                }
                if (result.found->kind == ast::SymbolKind::InstanceArray)
                    return nullptr;
            }
            return result.found;
        }

        // Try scoped name lookup with the same flags
        if (auto scopedResult = handleScopedNameLookup(nameSyntax, context, flags)) {
            return scopedResult;
        }

        if (declTok->kind != parsing::TokenKind::Identifier ||
            syntax->kind == syntax::SyntaxKind::AttributeSpec) {
            return nullptr;
        }

        if (syntax->kind == syntax::SyntaxKind::DotMemberClause) {
            return handleInterfacePortHeader(declTok, syntax, scope);
        }
        // Try getting a definition as a last resort.
        auto def = getCompilation()->tryGetDefinition(declTok->valueText(), *scope);
        if (def.definition) {
            return def.definition;
        }

        return getCompilation()->getPackage(declTok->valueText());
    };

    for (auto* scope : scopes)
        addSymbol(resolveInScope(scope));
    return symbols;
}

std::optional<ShallowAnalysis::ImplicitPort> ShallowAnalysis::getImplicitPort(
    const parsing::Token* token) const {
    auto* syntax = syntaxes.getTokenParent(token);
    auto* connection = syntax ? syntax->as_if<syntax::NamedPortConnectionSyntax>() : nullptr;
    if (!connection || connection->openParen)
        return std::nullopt;

    // An unknown port isn't indexed, and the token would resolve to the signal alone
    ImplicitPort result;
    if (m_symbolIndexer.getSymbols(token).empty())
        return result;

    // A signal that is in scope is listed before the port
    auto symbols = getSymbolsAtToken(token);
    result.port = symbols.back();
    if (symbols.size() > 1)
        result.signal = symbols.front();
    return result;
}

const ast::Symbol* ShallowAnalysis::getSymbolAtToken(const parsing::Token* declTok) const {
    auto symbols = getSymbolsAtToken(declTok);
    if (declTok) {
        auto* syntaxNode = syntaxes.getTokenParent(declTok);
        if (syntaxNode && syntaxNode->kind == syntax::SyntaxKind::NamedPortConnection &&
            !syntaxNode->as<syntax::NamedPortConnectionSyntax>().openParen) {
            if (symbols.size() > 1)
                return symbols[1];
            return symbols.empty() ? nullptr : symbols.front();
        }
    }
    if (auto it = std::ranges::find_if(symbols,
                                       [](const ast::Symbol* symbol) {
                                           return symbol->kind == ast::SymbolKind::ModportPort;
                                       });
        it != symbols.end()) {
        return *it;
    }
    return symbols.empty() ? nullptr : symbols.back();
}

const ast::Symbol* ShallowAnalysis::getDefinition(std::string_view name) const {
    auto def = getCompilation()->tryGetDefinition(name, getCompilation()->getRoot());
    return def.definition;
}

const ast::Symbol* ShallowAnalysis::getSymbolAt(SourceLocation loc) const {
    auto node = syntaxes.getWordTokenAt(loc);
    if (!node) {
        return nullptr;
    }
    return getSymbolAtToken(node);
}

const ast::Scope* ShallowAnalysis::getScopeAt(SourceLocation loc) const {
    auto syntax = syntaxes.getSyntaxAt(loc);
    if (!syntax) {
        return nullptr;
    }
    return m_symbolIndexer.getScopeForSyntax(*syntax);
}

std::vector<lsp::InlayHint> ShallowAnalysis::getInlayHints(lsp::Range range,
                                                           const Config::InlayHints& config) {
    // query inlay hints within range
    InlayHintCollector collector(*this, range, config);
    collector.collectHints();
    return collector.result;
}

void ShallowAnalysis::addLocalReferences(std::vector<lsp::Location>& references,
                                         SourceLocation targetLocation,
                                         std::string_view targetName) const {
    // Get the token and symbol at the target location (may be in a different buffer)

    auto it = syntaxes.collected.begin();
    auto end = syntaxes.collected.end();

    const ast::Symbol* targetSymbol = nullptr;
    // First loop: find the target symbol by matching the token location
    for (; it != end; ++it) {
        const auto* token = *it;
        if (token->valueText() != targetName) {
            continue;
        }

        // Check if this is the token at the target location
        auto tokenSymbols = getSymbolsAtToken(token);
        auto targetIt = std::ranges::find_if(tokenSymbols, [&](const ast::Symbol* symbol) {
            return symbol->location == targetLocation;
        });
        if (targetIt != tokenSymbols.end()) {
            targetSymbol = *targetIt;
            break;
        }
    }

    if (!targetSymbol) {
        return;
    }

    // Second loop: continue from where we left off to find all references
    auto path = m_sourceManager.getFullPath(m_buffer);
    for (; it != end; ++it) {
        const auto* token = *it;
        if (token->valueText() != targetName) {
            continue;
        }

        auto tokenSymbols = getSymbolsAtToken(token);
        if (std::ranges::none_of(tokenSymbols, [&](const ast::Symbol* symbol) {
                return symbolsMatch(symbol, targetSymbol);
            })) {
            continue;
        }

        references.push_back(lsp::Location{
            .uri = URI::fromFile(path),
            .range = toRange(token->range(), m_sourceManager),
        });
    }
}

std::vector<lsp::DocumentLink> ShallowAnalysis::getDocLinks() const {
    std::vector<lsp::DocumentLink> links;
    for (auto& inc : m_shallowCompilation->getSyntaxTree()->getIncludeDirectives()) {
        if (!inc.buffer || inc.syntax->fileName.location().buffer() != m_buffer) {
            continue;
        }
        links.push_back(lsp::DocumentLink{
            .range = toRange(inc.syntax->fileName.range(), m_sourceManager),
            .target = URI::fromFile(m_sourceManager.getFullPath(inc.buffer.id)),
        });
    }
    return links;
}

std::optional<BufferID> ShallowAnalysis::getIncludedBuffer(
    const syntax::IncludeDirectiveSyntax& syntax) const {
    const auto& tree = m_shallowCompilation->getSyntaxTree();
    for (auto& inc : tree->getIncludeDirectives()) {
        if (inc.syntax != &syntax) {
            continue;
        }
        if (inc.buffer)
            return inc.buffer.id;
        if (auto cached = m_resolvedIncludes.find(&syntax); cached != m_resolvedIncludes.end())
            return cached->second;

        // Headers skipped by include guards have no buffer in the preprocessor metadata.
        auto location = m_sourceManager.getFullyExpandedLoc(syntax.directive.location());
        auto options = tree->options().getOrDefault<parsing::PreprocessorOptions>();
        auto buffer = m_sourceManager.readHeader(inc.path, location,
                                                 m_sourceManager.getLibraryFor(location.buffer()),
                                                 inc.isSystem, options.additionalIncludePaths);
        if (!buffer)
            return std::nullopt;
        m_resolvedIncludes.emplace(&syntax, buffer->id);
        return buffer->id;
    }
    return std::nullopt;
}

#ifdef SLANG_SERVER_DEBUG
markup::Paragraph ShallowAnalysis::getDebugHover(const SourceLocation& loc) const {
    markup::Paragraph para;
    auto tok = syntaxes.getTokenAt(loc);
    // Token info header
    if (tok) {
        para.appendBold("Token:").appendCode(toString(tok->kind)).newLine();
    }

    // Walk up the syntax tree
    auto node = syntaxes.getSyntaxAt(loc);
    for (auto nodePtr = node; nodePtr; nodePtr = nodePtr->parent) {
        // In case of bad memory
        if (nodePtr->kind > syntax::SyntaxKind::XorAssignmentExpression) {
            break;
        }

        auto kindStr = toString(nodePtr->kind);
        if (kindStr.empty()) {
            para.appendText("Unknown syntax kind");
            break;
        }

        // Show syntax kind
        para.appendBold(kindStr).appendText(": ");

        // Show source text preview
        auto range = nodePtr->sourceRange();
        if (range != SourceRange::NoLocation) {
            auto svText = nodePtr->toString();
            if (svText.size() > 40) {
                svText = svText.substr(0, 18) + "..." + svText.substr(svText.size() - 18);
            }
            para.appendCode(svText);
        }
        else {
            para.appendText("(no source)");
        }
        para.newLine();

        // Check if we've reached a symbol
        auto sym = m_symbolIndexer.getSymbol(nodePtr);
        if (sym) {
            para.appendText("  - ")
                .appendText(toString(sym->kind))
                .appendText(" ")
                .appendCode(sym->name)
                .newLine()
                .newLine();
        }
    }

    return para;
}
#endif

} // namespace server
