//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClikeDWARFUtils.h"

#include "Plugins/SymbolFile/DWARF/DWARFDIE.h"
#include "Plugins/SymbolFile/DWARF/DWARFDefines.h"
#include "Plugins/SymbolFile/DWARF/DWARFFormValue.h"
#include "Plugins/SymbolFile/DWARF/DWARFUnit.h"

#include "Plugins/TypeSystem/Clike/Type.h"

#include "lldb/Core/Declaration.h"
#include "lldb/Symbol/CompileUnit.h"
#include "lldb/Symbol/CompilerType.h"
#include "lldb/Symbol/Type.h"
#include "lldb/Utility/DataExtractor.h"
#include "lldb/Utility/Scalar.h"

#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/DebugInfo/DWARF/DWARFTypePrinter.h"

#include <algorithm>

using namespace lldb;
using namespace lldb_private;
using namespace lldb_private::plugin::dwarf;
using namespace llvm::dwarf;

namespace lldb_private::plugin::dwarf::clike_dwarf {

unsigned GetThisPointeeQualifiers(const DWARFDIE &this_param) {
  DWARFDIE type_die = this_param.GetAttributeValueAsReferenceDIE(DW_AT_type);
  if (!type_die)
    return 0;
  Type *this_type = this_param.ResolveTypeUID(type_die);
  if (!this_type)
    return 0;
  return this_type->GetForwardCompilerType()
      .GetPointeeType()
      .GetTypeQualifiers();
}

Declaration GetDIEDeclaration(const DWARFDIE &die) {
  Declaration decl;
  if (!die)
    return decl;
  DWARFAttributes attributes = die.GetAttributes();
  for (size_t i = 0; i < attributes.Size(); ++i) {
    DWARFFormValue form_value;
    if (!attributes.ExtractFormValueAtIndex(i, form_value))
      continue;
    switch (attributes.AttributeAtIndex(i)) {
    case DW_AT_decl_file:
      if (DWARFUnit *cu = attributes.CompileUnitAtIndex(i))
        decl.SetFile(cu->GetFile(form_value.Unsigned()));
      break;
    case DW_AT_decl_line:
      decl.SetLine(form_value.Unsigned());
      break;
    case DW_AT_decl_column:
      decl.SetColumn(form_value.Unsigned());
      break;
    default:
      break;
    }
  }
  return decl;
}

DWARFDIE GetFunctionDeclarationDIE(DWARFDIE function) {
  // Guard against pathological cycles in the debug info.
  for (unsigned depth = 0; depth < 8; ++depth) {
    if (DWARFDIE origin = function.GetReferencedDIE(DW_AT_abstract_origin))
      function = origin;
    else if (DWARFDIE spec = function.GetReferencedDIE(DW_AT_specification))
      function = spec;
    else
      break;
  }
  return function;
}

/// Collect the scopes that qualify the name of the type \p die, outermost
/// first, like clang's NamedDecl::printNestedNameSpecifier. A type directly in
/// a function is unqualified, but one nested in a function-local class is
/// qualified by the function. Lexical blocks and DW_TAG_module are skipped.
static void CollectNameScopes(const DWARFDIE &die,
                              llvm::SmallVectorImpl<DWARFDIE> &scopes) {
  DWARFDIE direct_scope = die.GetParent();
  while (direct_scope && direct_scope.Tag() == DW_TAG_lexical_block)
    direct_scope = direct_scope.GetParent();
  if (direct_scope && direct_scope.Tag() == DW_TAG_subprogram)
    return;

  for (DWARFDIE scope = die.GetParent(); scope; scope = scope.GetParent()) {
    switch (scope.Tag()) {
    case DW_TAG_compile_unit:
    case DW_TAG_type_unit:
    case DW_TAG_skeleton_unit:
      break;
    case DW_TAG_module:
    case DW_TAG_lexical_block:
      continue;
    case DW_TAG_subprogram:
      // Continue with the semantic scope of the function's declaration.
      scope = GetFunctionDeclarationDIE(scope);
      scopes.push_back(scope);
      continue;
    default:
      scopes.push_back(scope);
      continue;
    }
    break;
  }
  std::reverse(scopes.begin(), scopes.end());
}

void AppendFunctionScopeName(llvm::DWARFTypePrinter<DWARFDIE> &printer,
                             llvm::raw_ostream &os, const DWARFDIE &function) {
  llvm::StringRef name = function.GetName() ? function.GetName() : "";
  // Drop the template arguments of a function template specialization. The
  // name of an operator (e.g. "operator<" or "operator->") may end in '>'
  // without carrying any.
  if (name.ends_with('>') && !name.starts_with("operator")) {
    unsigned depth = 0;
    for (size_t i = name.size(); i-- > 0;) {
      if (name[i] == '>')
        ++depth;
      else if (name[i] == '<' && --depth == 0) {
        name = name.take_front(i);
        break;
      }
    }
  }
  os << name << '(';
  llvm::ListSeparator sep;
  for (DWARFDIE child : function.children()) {
    if (child.Tag() == DW_TAG_unspecified_parameters) {
      os << sep << "...";
      continue;
    }
    if (child.Tag() != DW_TAG_formal_parameter ||
        child.GetAttributeValueAsUnsigned(DW_AT_artificial, 0))
      continue;
    os << sep;
    printer.appendQualifiedName(
        child.GetAttributeValueAsReferenceDIE(DW_AT_type));
  }
  os << ')';
}

/// Append the "Scope::" prefix of the type \p die: the spelling of the scopes
/// collected by CollectNameScopes, each followed by "::".
static void AppendDIEScopes(llvm::DWARFTypePrinter<DWARFDIE> &printer,
                            llvm::raw_ostream &os, const DWARFDIE &die) {
  llvm::SmallVector<DWARFDIE, 8> scopes;
  CollectNameScopes(die, scopes);
  for (const DWARFDIE &scope : scopes) {
    switch (scope.Tag()) {
    case DW_TAG_subprogram:
      AppendFunctionScopeName(printer, os, scope);
      break;
    case DW_TAG_structure_type:
    case DW_TAG_class_type:
    case DW_TAG_union_type:
      // An unnamed record (e.g. a lambda closure type) prints like clang's
      // TagDecl::printName.
      if (!scope.GetName()) {
        os << (scope.Tag() == DW_TAG_union_type   ? "(unnamed union)"
               : scope.Tag() == DW_TAG_class_type ? "(unnamed class)"
                                                  : "(unnamed struct)");
        break;
      }
      [[fallthrough]];
    default:
      printer.appendUnqualifiedName(scope);
      break;
    }
    os << "::";
  }
}

std::string GetDIEQualifiedName(const DWARFDIE &die) {
  // A DIE with no DW_AT_name is an unnamed type (e.g. a function-local unnamed
  // struct/union/enum). llvm::DWARFTypePrinter::appendQualifiedName would emit
  // a bogus bare tag keyword (e.g. "structure ") for it, so return an empty
  // name and let the type system supply an "(unnamed ...)" display name.
  if (!die.GetName())
    return std::string();
  std::string name;
  llvm::raw_string_ostream os(name);
  llvm::DWARFTypePrinter<DWARFDIE> printer(os);
  AppendDIEScopes(printer, os, die);
  printer.appendUnqualifiedName(die);
  return name;
}

std::string GetDIEUnqualifiedName(const DWARFDIE &die) {
  // llvm::DWARFTypePrinter would print a bare tag keyword (e.g. "class ") for
  // an unnamed type. Let the type system supply an "(unnamed ...)" name.
  if (!die.GetName())
    return std::string();

  // If the DW_AT_name already carries the template arguments, use it verbatim
  // so we don't reconstruct and duplicate them.
  const char *name = die.GetName();
  if (llvm::StringRef(name).contains('<'))
    return name;

  std::string result;
  llvm::raw_string_ostream os(result);
  llvm::DWARFTypePrinter<DWARFDIE>(os).appendUnqualifiedName(die);
  return result;
}

llvm::APSInt ExtractConstValue(const DWARFFormValue &form_value,
                               unsigned bit_width, bool is_signed) {
  llvm::APInt value(64, form_value.Unsigned());
  bool sign_extend = is_signed;
  switch (form_value.Form()) {
  case DW_FORM_sdata:
  case DW_FORM_implicit_const:
    sign_extend = true;
    break;
  case DW_FORM_data1:
    value = value.trunc(8);
    break;
  case DW_FORM_data2:
    value = value.trunc(16);
    break;
  case DW_FORM_data4:
    value = value.trunc(32);
    break;
  case DW_FORM_data8:
    break;
  default:
    if (!DWARFFormValue::IsBlockForm(form_value.Form())) {
      sign_extend = false;
      break;
    }
    if (form_value.Unsigned() == 0)
      break;
    const DWARFUnit *unit = form_value.GetUnit();
    DataExtractor data(form_value.BlockData(), form_value.Unsigned(),
                       unit->GetByteOrder(), unit->GetAddressByteSize());
    Scalar scalar;
    if (scalar.SetValueFromData(data, lldb::eEncodingUint, data.GetByteSize())
            .Success())
      value = scalar.GetAPSInt();
  }
  value =
      sign_extend ? value.sextOrTrunc(bit_width) : value.zextOrTrunc(bit_width);
  return llvm::APSInt(value, !is_signed);
}

llvm::APSInt ExtractConstValue(const DWARFFormValue &form_value,
                               const clike::Type *type) {
  uint64_t bit_width = 64;
  bool is_signed = true;
  if (type) {
    const clike::Type *desugared = type->Desugar();
    if (std::optional<uint64_t> byte_size = desugared->GetByteSize();
        byte_size && *byte_size)
      bit_width = *byte_size * 8;
    is_signed = desugared->GetEncoding() == lldb::eEncodingSint;
  }
  return ExtractConstValue(form_value, bit_width, is_signed);
}

} // namespace lldb_private::plugin::dwarf::clike_dwarf
