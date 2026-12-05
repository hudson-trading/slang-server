//------------------------------------------------------------------------------
// SlangExtensions.cpp
// Functions that only deal with slang objects and could potentially go upstream
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------

#include "util/SlangExtensions.h"

#include "slang/ast/types/AllTypes.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxKind.h"
#include "slang/syntax/SyntaxNode.h"

namespace server {

using namespace slang;

const syntax::DeclaratorSyntax* getRangedEnumDeclarator(const ast::Symbol& symbol) {
    if (symbol.kind != ast::SymbolKind::EnumValue || !symbol.getSyntax())
        return nullptr;
    auto* decl = symbol.getSyntax()->as_if<syntax::DeclaratorSyntax>();
    return decl && !decl->dimensions.empty() ? decl : nullptr;
}

bool hasValidBuffers(const SourceManager& sm, const std::shared_ptr<syntax::SyntaxTree>& tree) {
    if (!tree)
        return false;

    // Check the main buffer and included buffers
    auto buffers = tree->getSourceBufferIds();
    for (auto buf : buffers) {
        if (buf.valid() && !sm.isLatestData(buf)) {
            return false;
        }
    }

    return true;
}

const ast::Type& unwrapErrorType(const ast::Type& type) {
    auto& canonicalType = type.getCanonicalType();
    if (canonicalType.kind == ast::SymbolKind::ErrorType) {
        if (auto* child = canonicalType.as<ast::ErrorType>().child)
            return child->getCanonicalType();
    }
    return canonicalType;
}

const ast::Type* getTypeParameterTargetType(const ast::Type& type) {
    auto* alias = type.as_if<ast::TypeAliasType>();
    if (!alias)
        return nullptr;

    auto* aliasSyntax = alias->getSyntax();
    if (!aliasSyntax || !aliasSyntax->parent ||
        aliasSyntax->parent->kind != syntax::SyntaxKind::TypeParameterDeclaration) {
        return nullptr;
    }

    const auto& targetType = alias->targetType.getType();
    return targetType.isError() ? nullptr : &targetType;
}

const ast::Type* getSymbolType(const ast::Symbol& symbol) {
    if (symbol.isType())
        return &unwrapErrorType(symbol.as<ast::Type>());
    if (auto* declaredType = symbol.getDeclaredType())
        return &unwrapErrorType(declaredType->getType());
    return nullptr;
}

} // namespace server
