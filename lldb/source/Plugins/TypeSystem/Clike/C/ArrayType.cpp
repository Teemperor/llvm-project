//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/C/ArrayType.h"

#include "Plugins/TypeSystem/Clike/Context.h"

#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/MathExtras.h"

#include <algorithm>

using namespace lldb_private::clike;

// Storage for the LLVM RTTI discriminator. The address (not the value) is what
// identifies the class, so the initializer is irrelevant.
char ArrayType::ID = 0;

std::optional<uint64_t> ArrayType::GetAlignmentInBits() const {
  if (!m_is_vector)
    return m_element_type.Get().GetAlignmentInBits();
  std::optional<uint64_t> byte_size = GetByteSize();
  if (!byte_size)
    return std::nullopt;
  uint64_t alignment =
      std::max<uint64_t>(llvm::PowerOf2Ceil(*byte_size * 8), 8);
  if (uint64_t max_alignment =
          GetOwningContext().GetLanguageOpts().GetMaxVectorAlignInBits())
    alignment = std::min(alignment, max_alignment);
  return alignment;
}

std::string ArrayType::BuildName(
    llvm::function_ref<std::string(const Type &)> element_name) const {
  // A vector type (DW_AT_GNU_vector) is spelled like clang's
  // `<element> __attribute__((ext_vector_type(N)))` rather than as an array
  // (`<element>[N]`), so vector formatters match and array/char-array
  // formatters don't (matching TypeSystemClang's type name for vectors).
  if (m_is_vector)
    return llvm::formatv("{0} __attribute__((ext_vector_type({1})))",
                         element_name(*GetElementType()),
                         GetNumElements().value_or(0))
        .str();
  // For a multidimensional C array the DWARF/type nesting goes
  // outermost-dimension first (`T[2][3]` == array-of-2 of array-of-3 of T),
  // but the element name must be printed innermost-last. Peel the whole
  // array chain collecting dimensions left-to-right, then append them after
  // the innermost element's name so the brackets keep their source order.
  std::string dims;
  const Type *cur = this;
  while (const Type *element = cur->GetArrayElementType()) {
    if (std::optional<uint64_t> n = cur->GetNumElements())
      dims += llvm::formatv("[{0}]", *n).str();
    else
      dims += "[]";
    cur = element;
  }
  return element_name(*cur) + dims;
}

std::string ArrayType::GetDisplayName(const DisplayNameOptions &opts) const {
  return BuildName([&](const Type &t) { return t.GetDisplayName(opts); });
}

std::string ArrayType::GetCanonicalName(bool base_only) const {
  return BuildName(
      [&](const Type &t) { return t.GetCanonicalName(base_only); });
}
