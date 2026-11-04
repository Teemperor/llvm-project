//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/C/EnumType.h"

#include "Plugins/TypeSystem/Clike/TypeName.h"

using namespace lldb_private::clike;

// Storage for the LLVM RTTI discriminator. The address (not the value) is what
// identifies the class, so the initializer is irrelevant.
char EnumType::ID = 0;

// An unnamed enum (e.g. a function-local `enum { ... } x;`) has no spelling in
// the debug info. Match clang's TagDecl printing, which renders it as
// "(unnamed enum)" (see TagDecl::printName), qualified by the enclosing
// namespace chain.
static constexpr llvm::StringLiteral g_unnamed_enum_name = "(unnamed enum)";

std::string EnumType::GetDisplayName(const DisplayNameOptions &opts) const {
  if (!IsUnnamed())
    return Type::GetDisplayName(opts);
  return BuildUnnamedTagScopePrefix(*this, opts.keep_inline_namespaces) +
         g_unnamed_enum_name.str();
}

std::string EnumType::GetCanonicalName(bool base_only) const {
  if (!IsUnnamed())
    return Type::GetCanonicalName(base_only);
  // `base_only` asks for the unqualified spelling, so skip the prefix then.
  if (base_only)
    return g_unnamed_enum_name.str();
  return BuildUnnamedTagScopePrefix(*this, /*keep_inline_namespaces=*/true) +
         g_unnamed_enum_name.str();
}
