//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_C_PTRAUTHTYPE_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_C_PTRAUTHTYPE_H

#include <optional>
#include <string>

#include "llvm/Support/ExtensibleRTTI.h"

#include "Plugins/TypeSystem/Clike/SugarType.h"
#include "Plugins/TypeSystem/Clike/Type.h"

namespace lldb_private {
namespace clike {

/// A pointer carrying an ARMv8.3 pointer-authentication qualifier
/// (`T *__ptrauth(key, address_discriminated, extra_discriminator)`). It is
/// transparent sugar over the signed type (a pointer or a typedef thereof) for
/// layout/value purposes, but carries the signing schema so LLDB can strip the
/// authentication bits off the raw pointer value and print `__ptrauth(...)`.
class PtrAuthType : public llvm::RTTIExtends<PtrAuthType, SugarType> {
public:
  static char ID;

  PtrAuthType(TypeRef underlying_type, PtrAuthQualifier qualifier)
      : RTTIExtends(underlying_type), m_qualifier(qualifier) {}

  /// See PtrAuthQualifier.
  unsigned GetKey() const { return m_qualifier.GetKey(); }
  bool IsAddressDiscriminated() const {
    return m_qualifier.IsAddressDiscriminated();
  }
  unsigned GetExtraDiscriminator() const {
    return m_qualifier.GetExtraDiscriminator();
  }

  std::optional<PtrAuthQualifier> GetPtrAuthQualifier() const override {
    return m_qualifier;
  }

  std::string GetDisplayName(const DisplayNameOptions &opts) const override;
  std::string GetCanonicalName(bool base_only) const override;

private:
  /// Adds the `__ptrauth(...)` qualifier to \p underlying_name, the name of
  /// the signed type.
  std::string Qualify(std::string underlying_name) const;

  PtrAuthQualifier m_qualifier;
};

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_C_PTRAUTHTYPE_H
