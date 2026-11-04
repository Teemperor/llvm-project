//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/C/CVQualifiedType.h"

using namespace lldb_private::clike;

// Storage for the LLVM RTTI discriminator. The address (not the value) is what
// identifies the class, so the initializer is irrelevant.
char CVQualifiedType::ID = 0;

std::string
CVQualifiedType::GetDisplayName(const DisplayNameOptions &opts) const {
  std::string qualifier;
  if (m_is_const)
    qualifier += "const";
  if (m_is_volatile)
    qualifier += qualifier.empty() ? "volatile" : " volatile";
  std::string underlying = GetUnderlyingType()->GetDisplayName(opts);
  // A cv-qualifier on a pointer itself is a declarator suffix (`T *const`),
  // not a prefix (`const T *`, which would instead qualify the pointee) --
  // matching clang's own type printer. This only applies to the pointer
  // directly under this qualifier: a qualified pointee (`const T *const`) has
  // already rendered its own leading `const` as part of `underlying` (via the
  // pointee's own CVQualifiedType), so no double-prefixing happens here.
  if (GetUnderlyingType()->IsPointer()) {
    // No space between the `*` and the qualifier (`T *const`), matching
    // clang's declarator-suffix spelling.
    const bool tight = !underlying.empty() && underlying.back() == '*';
    return underlying + (tight ? "" : " ") + qualifier;
  }
  return qualifier + (qualifier.empty() ? "" : " ") + underlying;
}

std::string CVQualifiedType::GetCanonicalName(bool base_only) const {
  // The cv-qualifiers prefix the unqualified name, but only if the underlying
  // type spells them (see Type::SpellsCVQualifiersInCanonicalName).
  std::string underlying_name =
      GetUnderlyingType()->GetCanonicalName(base_only);
  if (!GetUnderlyingType()->SpellsCVQualifiersInCanonicalName())
    return underlying_name;
  std::string result;
  if (m_is_const)
    result += "const ";
  if (m_is_volatile)
    result += "volatile ";
  result += underlying_name;
  return result;
}
