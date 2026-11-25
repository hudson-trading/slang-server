//------------------------------------------------------------------------------
// SlangExtensions.h
// Functions that only deal with slang objects and could potentially go upstream
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------

#pragma once

#include <memory>

#include "slang/syntax/SyntaxTree.h"
#include "slang/text/SourceManager.h"

namespace slang::ast {
class Type;
class Symbol;
} // namespace slang::ast

namespace slang::syntax {
struct DeclaratorSyntax;
}

namespace server {

/// Return the shared source declarator for a generated enum value such as ENTRY0.
const slang::syntax::DeclaratorSyntax* getRangedEnumDeclarator(const slang::ast::Symbol& symbol);

/// @brief Check if a syntax tree has valid (latest) buffers in the source manager
/// @param sm The source manager to check against
/// @param tree The syntax tree to validate
/// @return true if all buffers in the tree are up-to-date
bool hasValidBuffers(const slang::SourceManager& sm,
                     const std::shared_ptr<slang::syntax::SyntaxTree>& tree);

/// Return the canonical type, unwrapping a recoverable error type when available.
const slang::ast::Type& unwrapErrorType(const slang::ast::Type& type);

/// Return the canonical type represented by a type or value symbol, if it has one.
const slang::ast::Type* getSymbolType(const slang::ast::Symbol& symbol);

/// Return the resolved target of an alias introduced by a type parameter.
const slang::ast::Type* getTypeParameterTargetType(const slang::ast::Type& type);

} // namespace server
