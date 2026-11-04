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

#include "lldb/Core/Declaration.h"
#include "lldb/Symbol/CompileUnit.h"
#include "lldb/Symbol/CompilerType.h"
#include "lldb/Symbol/Type.h"
#include "lldb/Utility/DataExtractor.h"
#include "lldb/Utility/Scalar.h"

#include "llvm/ADT/APSInt.h"
#include "llvm/DebugInfo/DWARF/DWARFTypePrinter.h"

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

/// Emit the "Scope::" prefix for the DIE \p die by walking its ancestors,
/// mirroring llvm::DWARFTypePrinter::appendScopes but SKIPPING DW_TAG_module
/// scopes. In -gmodules debug info, types defined in a PCH/module are nested
/// under a DW_TAG_module scope (named e.g. "pch.h"); that scope is a debug-info
/// container, not a C++ decl context, so it must not appear in the type name
/// (otherwise "IntContainer" would print as "pch.h::IntContainer"). This
/// matches DWARFASTParserClang, which likewise ignores module scopes for
/// naming.
static void
AppendScopesSkippingModules(llvm::DWARFTypePrinter<DWARFDIE> &printer,
                            llvm::raw_ostream &os, DWARFDIE die) {
  if (!die)
    return;
  switch (die.Tag()) {
  case DW_TAG_compile_unit:
  case DW_TAG_type_unit:
  case DW_TAG_skeleton_unit:
  case DW_TAG_subprogram:
  case DW_TAG_lexical_block:
    return;
  case DW_TAG_module:
    // Skip the module container entirely: don't emit it and continue up to its
    // parent so any real enclosing scopes are still printed.
    AppendScopesSkippingModules(printer, os, die.GetParent());
    return;
  default:
    break;
  }
  AppendScopesSkippingModules(printer, os, die.GetParent());
  printer.appendUnqualifiedName(die);
  os << "::";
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
  // Reimplement appendQualifiedName here so we can skip DW_TAG_module scopes
  // (see AppendScopesSkippingModules); the upstream printer would include them.
  AppendScopesSkippingModules(printer, os, die.GetParent());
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

} // namespace lldb_private::plugin::dwarf::clike_dwarf
