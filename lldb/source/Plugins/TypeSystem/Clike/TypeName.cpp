//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "TypeName.h"

#include "C/FunctionType.h"
#include "Type.h"

#include "llvm/Support/Casting.h"

namespace lldb_private {
using namespace lldb_private::clike;

namespace {

// Append a pointer declarator `sigil` to the name of the type it applies to.
static std::string AppendDeclaratorSigil(std::string name,
                                         llvm::StringRef sigil) {
  // Clang omits the space between a pointer sigil and a following '*' (e.g.
  // "int **", "void **"), but keeps it after a plain type name ("int *").
  const bool tight = !name.empty() && name.back() == '*';
  return name + (tight ? "" : " ") + sigil.str();
}

} // namespace

std::string clike::BuildDisplayName(Type *t, bool keep_inline_namespaces) {
  if (!t)
    return "";
  DisplayNameOptions opts;
  opts.keep_inline_namespaces = keep_inline_namespaces;
  return t->GetDisplayName(opts);
}

std::string clike::BuildFunctionName(Type *fn, llvm::StringRef decl,
                                     bool keep_inline_namespaces) {
  return llvm::cast<FunctionType>(fn)->GetDeclaratorName(
      decl, keep_inline_namespaces);
}

std::string clike::Type::GetDisplayName(const DisplayNameOptions &opts) const {
  // A named type.
  return GetUnqualifiedName().GetName().str();
}

std::string
clike::Type::GetPointeeDisplayName(llvm::StringRef sigil,
                                   const DisplayNameOptions &opts) const {
  // `void *` needs no special case: its pointee is the `void` builtin, whose
  // name is "void".
  return AppendDeclaratorSigil(GetDisplayName(opts), sigil);
}

std::string clike::Type::GetPointeeName(llvm::StringRef sigil,
                                        bool base_only) const {
  return AppendDeclaratorSigil(GetName(base_only), sigil);
}

} // namespace lldb_private
