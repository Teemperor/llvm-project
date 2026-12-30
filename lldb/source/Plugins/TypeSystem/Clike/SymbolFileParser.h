//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_SYMBOLFILEPARSER_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_SYMBOLFILEPARSER_H

#include "lldb/Symbol/CompilerDeclContext.h"
#include "lldb/Symbol/CompilerType.h"
#include "lldb/Utility/ConstString.h"
#include "llvm/ADT/StringRef.h"

#include <utility>
#include <vector>

namespace lldb_private {
class Block;

namespace clike {

class DeclarationContext;
class FunctionScope;
class Namespace;
class Type;

/// The `using` directives and declarations that apply in a function body,
/// each with the scope it is in (null for the global scope).
struct UsingDecls {
  /// The namespaces nominated by `using namespace` directives.
  std::vector<std::pair<const DeclarationContext *, const Namespace *>>
      directives;
  /// The namespaces and types imported by `using` declarations.
  std::vector<std::pair<const DeclarationContext *, const Namespace *>>
      namespace_decls;
  std::vector<std::pair<const DeclarationContext *, CompilerType>> type_decls;
};

/// The queries a TypeSystemClike forwards to the parser that fills it from
/// the debug info of a symbol file. A parser registers itself with
/// TypeSystemClike::SetParser.
class SymbolFileParser {
public:
  virtual ~SymbolFileParser();

  /// Parse the member functions of \p type, which must already be complete.
  /// Member functions are parsed lazily, separate from record completion.
  /// Does nothing for non-record types.
  virtual void CompleteMemberFunctions(Type &type) = 0;

  /// The target namespaces of the `using namespace` directives lexically in
  /// scope at \p block, innermost first.
  virtual std::vector<CompilerDeclContext>
  GetUsingDirectiveNamespaces(Block &block) = 0;

  /// The `using` declarations lexically in scope at \p block, innermost first,
  /// as pairs of the imported name and the namespace declaring it.
  virtual std::vector<std::pair<ConstString, CompilerDeclContext>>
  GetUsingDeclarations(Block &block) = 0;

  /// The class owning the C++ member function (static or not) of
  /// \p function_block, or an invalid CompilerType.
  virtual CompilerType GetOwningClassForFunction(Block &function_block) = 0;

  /// The `using` directives and the `using` declarations of \p name that
  /// apply in the body of the function of \p function_scope.
  virtual UsingDecls GetUsingDecls(const FunctionScope &function_scope,
                                   llvm::StringRef name) = 0;
};

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_SYMBOLFILEPARSER_H
