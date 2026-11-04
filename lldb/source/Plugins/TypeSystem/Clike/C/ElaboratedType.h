//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_C_ELABORATEDTYPE_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_C_ELABORATEDTYPE_H

#include <string>

#include "llvm/Support/ExtensibleRTTI.h"

#include "Plugins/TypeSystem/Clike/Identifier.h"
#include "Plugins/TypeSystem/Clike/SugarType.h"
#include "Plugins/TypeSystem/Clike/Type.h"

namespace lldb_private {
namespace clike {

/// Pure display sugar preserving how a type was spelled in the source (e.g.
/// `::Struct`, `$V< ::Struct>`), like clang's elaborated-type / template-type
/// sugar. It is fully transparent: the *display* name uses the stored spelling
/// (so a user's `::Struct` shows as `::Struct`), but the canonical type name
/// desugars past it (so formatters keyed on `Struct` still match), mirroring
/// TypeSystemClang's RemoveWrappingTypes.
class ElaboratedType : public llvm::RTTIExtends<ElaboratedType, SugarType> {
public:
  static char ID;

  ElaboratedType(TypeRef underlying_type, Identifier spelling)
      : RTTIExtends(underlying_type), m_spelling(spelling) {}

  /// The source spelling to use for the display name (e.g. `::Struct`).
  Identifier GetSpelling() const { return m_spelling; }

  Type *StripElaborated() override {
    return GetUnderlyingType()->StripElaborated();
  }

  // The display name shows the source spelling (e.g. `::Struct`) rather than
  // the wrapped type's own name, but the canonical name strips it: the source
  // spelling only affects the *display* name, so a formatter keyed on `Struct`
  // still matches a `::Struct`-spelled value.
  std::string GetDisplayName(const DisplayNameOptions &opts) const override {
    return m_spelling.GetName().str();
  }
  std::string GetCanonicalName(bool base_only) const override {
    return GetUnderlyingType()->GetCanonicalName(base_only);
  }
  bool SpellsCVQualifiersInCanonicalName() const override {
    return GetUnderlyingType()->SpellsCVQualifiersInCanonicalName();
  }

private:
  Identifier m_spelling;
};

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_C_ELABORATEDTYPE_H
