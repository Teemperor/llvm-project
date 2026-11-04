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

std::string clike::BuildDisplayName(const Type &t) {
  return t.GetDisplayName();
}

std::string clike::BuildFunctionName(const Type &fn, llvm::StringRef decl) {
  return llvm::cast<FunctionType>(fn).GetDeclaratorName(decl);
}

std::string clike::Type::GetDisplayName() const {
  // A named type.
  return GetUnqualifiedName().GetName().str();
}

std::string clike::Type::GetPointeeDisplayName(llvm::StringRef sigil) const {
  // `void *` needs no special case: its pointee is the `void` builtin, whose
  // name is "void".
  return AppendDeclaratorSigil(GetDisplayName(), sigil);
}

std::string clike::Type::GetPointeeName(llvm::StringRef sigil) const {
  return AppendDeclaratorSigil(GetName(), sigil);
}

} // namespace lldb_private
