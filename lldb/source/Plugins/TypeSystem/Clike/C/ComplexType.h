//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_C_COMPLEXTYPE_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_C_COMPLEXTYPE_H

#include <cstdint>
#include <optional>
#include <string>

#include "llvm/Support/ExtensibleRTTI.h"

#include "lldb/lldb-enumerations.h"

#include "Plugins/TypeSystem/Clike/Type.h"

namespace lldb_private {
namespace clike {

/// A C99 `_Complex` type: two contiguous components (real, imaginary) of an
/// element type. Both `_Complex float/double/long double`
/// (DW_ATE_complex_float) and the Clang extension `_Complex int` (a vendor
/// encoding) are modeled here.
class ComplexType : public llvm::RTTIExtends<ComplexType, Type> {
public:
  static char ID;

  explicit ComplexType(TypeRef element_type) : m_element_type(element_type) {}

  Type *GetElementType() const { return &m_element_type.Get(); }

  /// Complex-float when the element is a floating-point type, else
  /// complex-integer.
  bool IsFloat() const {
    return m_element_type.Get().GetEncoding() == lldb::eEncodingIEEE754;
  }

  // A complex value is two contiguous components of the element type. Computed
  // on demand rather than stored (the element size may only be known later).
  std::optional<uint64_t> GetByteSize() const override {
    if (std::optional<uint64_t> element_size =
            m_element_type.Get().GetByteSize())
      return *element_size * 2;
    return std::nullopt;
  }
  std::optional<uint64_t> GetAlignmentInBits() const override {
    return m_element_type.Get().GetAlignmentInBits();
  }

  // No lldb::Encoding value describes a complex type.
  lldb::Encoding GetEncoding() const override { return lldb::eEncodingInvalid; }
  lldb::Format GetFormat() const override {
    return IsFloat() ? lldb::eFormatComplexFloat : lldb::eFormatComplexInteger;
  }
  lldb::TypeClass GetTypeClass() const override {
    return IsFloat() ? lldb::eTypeClassComplexFloat
                     : lldb::eTypeClassComplexInteger;
  }
  uint32_t GetTypeInfo() const override {
    uint32_t info = lldb::eTypeIsBuiltIn | lldb::eTypeHasValue |
                    lldb::eTypeIsComplex | lldb::eTypeIsScalar;
    info |= IsFloat() ? lldb::eTypeIsFloat : lldb::eTypeIsInteger;
    return info;
  }

  std::string GetDisplayName(const DisplayNameOptions &opts) const override;
  std::string GetCanonicalName(bool base_only) const override;

private:
  TypeRef m_element_type;
};

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_C_COMPLEXTYPE_H
