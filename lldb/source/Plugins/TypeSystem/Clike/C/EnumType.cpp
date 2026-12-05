//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/C/EnumType.h"

#include "Plugins/TypeSystem/Clike/TypeName.h"

#include "llvm/ADT/APSInt.h"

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

std::string
EnumType::GetTemplateArgValueName(uint64_t value,
                                  const DisplayNameOptions &opts) const {
  // An enum-typed argument prints as `EnumName::Enumerator` when the value
  // matches one of the enumerators, mirroring clang's TemplateArgument::print
  // (which uses the matching enumerator's name). If no enumerator matches,
  // clang falls back to the cast form `(EnumName)value`.
  std::string enum_name = GetDisplayName(opts);
  for (const Enumerator &e : GetEnumerators()) {
    // The argument is a 64-bit value that is sign-extended for signed types,
    // so bring the enumerator's bits into the same form.
    if (llvm::APSInt(e.GetValue(), !IsSigned()).extOrTrunc(64).getZExtValue() ==
        value)
      return enum_name + "::" + e.GetName().GetName().str();
  }
  std::string value_str = IsSigned()
                              ? std::to_string(static_cast<int64_t>(value))
                              : std::to_string(value);
  return "(" + enum_name + ")" + value_str;
}
