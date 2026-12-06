//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "DWARFASTParserClike.h"

#include "DWARFASTParser.h"
#include "DWARFDIE.h"
#include "DWARFDeclContext.h"
#include "DWARFDefines.h"
#include "DWARFUnit.h"
#include "SymbolFileDWARF.h"
#include "SymbolFileDWARFDebugMap.h"

#include "Plugins/TypeSystem/Clike/Builder.h"
#include "Plugins/TypeSystem/Clike/C/CVQualifiedType.h"
#include "Plugins/TypeSystem/Clike/C/ComplexType.h"
#include "Plugins/TypeSystem/Clike/C/EnumType.h"
#include "Plugins/TypeSystem/Clike/C/TypedefType.h"
#include "Plugins/TypeSystem/Clike/Cpp/ClassType.h"
#include "Plugins/TypeSystem/Clike/Cpp/Namespace.h"
#include "Plugins/TypeSystem/Clike/ObjC/Interface.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "Plugins/Language/ObjC/ObjCLanguage.h"

#include "lldb/Core/Declaration.h"
#include "lldb/Core/Mangled.h"
#include "lldb/Core/Module.h"
#include "lldb/Expression/DWARFExpressionList.h"
#include "lldb/Expression/Expression.h"
#include "lldb/Symbol/CompileUnit.h"
#include "lldb/Symbol/CompilerDeclContext.h"
#include "lldb/Symbol/CompilerType.h"
#include "lldb/Symbol/Function.h"
#include "lldb/Symbol/ObjectFile.h"
#include "lldb/Symbol/Type.h"
#include "lldb/Symbol/TypeMap.h"
#include "lldb/Target/Language.h"
#include "lldb/Utility/StreamString.h"

#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/DebugInfo/DWARF/DWARFTypePrinter.h"

#include <algorithm>
#include <future>
#include <vector>

using namespace lldb;
using namespace lldb_private;
using namespace lldb_private::plugin::dwarf;
using namespace llvm::dwarf;

// Launch policy for resolving a record's referenced member/base types while
// completing it. The DWARF/SymbolFile side is not thread safe here:
// SymbolFileDWARF guards itself with the Module's recursive_mutex, which
// CompleteType already holds while CompleteTypeFromDWARF runs. A worker thread
// calling ResolveTypeUID would block trying to re-acquire that mutex
// (recursive_mutex only re-enters on the owning thread) while this thread waits
// on the worker -- a deadlock.
//
// So the resolutions run with std::launch::deferred: each future executes
// inline, on this thread, when its result is needed. Since that makes this
// single-threaded, TypeSystemClike itself does no locking (see
// clike::Builder). The work is nevertheless structured as independent
// futures, so it can be spread across cores once the DWARF reads no longer
// require the Module mutex to be held across completion -- but that will also
// mean giving TypeSystemClike its serialization back.
static constexpr std::launch kMemberResolutionPolicy = std::launch::deferred;

char DWARFASTParserClike::ID;

DWARFASTParserClike::DWARFASTParserClike(TypeSystemClike &ts) : m_ts(ts) {}

DWARFASTParserClike::~DWARFASTParserClike() = default;

std::unique_ptr<DWARFASTParser>
DWARFASTParserClike::CreateInstance(TypeSystem &type_system) {
  if (auto *ts = llvm::dyn_cast<TypeSystemClike>(&type_system))
    return std::make_unique<DWARFASTParserClike>(*ts);
  return nullptr;
}

Function *DWARFASTParserClike::ParseFunctionFromDWARF(
    CompileUnit &comp_unit, const DWARFDIE &die, AddressRanges func_ranges) {
  if (die.Tag() != DW_TAG_subprogram)
    return nullptr;

  if (!IsSupportedDWARFVersion(die))
    return nullptr;

  llvm::DWARFAddressRangesVector unused_func_ranges;
  const char *name = nullptr;
  const char *mangled = nullptr;
  std::optional<int> decl_file, decl_line, decl_column;
  std::optional<int> call_file, call_line, call_column;
  DWARFExpressionList frame_base;

  if (!die.GetDIENamesAndRanges(name, mangled, unused_func_ranges, decl_file,
                                decl_line, decl_column, call_file, call_line,
                                call_column, &frame_base))
    return nullptr;

  Mangled func_name;
  if (mangled && name &&
      Mangled::GetManglingScheme(mangled) == Mangled::eManglingSchemeNone) {
    // The linkage name is present but is not actually a mangled name. Display
    // the source name (DW_AT_name) and keep the linkage name as the symbol so
    // lookups by either name still resolve.
    func_name.SetDemangledName(ConstString(name));
    func_name.SetMangledName(ConstString(mangled));
  } else if (mangled) {
    func_name.SetValue(ConstString(mangled));
  } else if ((die.GetParent().Tag() == DW_TAG_compile_unit ||
              die.GetParent().Tag() == DW_TAG_partial_unit) &&
             Language::LanguageIsCPlusPlus(
                 SymbolFileDWARF::GetLanguage(*die.GetCU())) &&
             !Language::LanguageIsObjC(
                 SymbolFileDWARF::GetLanguage(*die.GetCU())) &&
             name && strcmp(name, "main") != 0) {
    // No mangled name in the DWARF: synthesize the demangled name from the decl
    // context (skipping `main`, which is never mangled), and keep DW_AT_name as
    // the symbol so a lookup by that name still resolves.
    func_name.SetDemangledName(ConstructDemangledNameFromDWARF(die));
    func_name.SetMangledName(ConstString(name));
  } else if (name) {
    func_name.SetValue(ConstString(name));
  }

  SymbolFileDWARF *dwarf = die.GetDWARF();
  // Supply the type _only_ if it has already been parsed.
  Type *func_type = dwarf->GetDIEToType().lookup(die.GetDIE());
  const user_id_t func_user_id = die.GetID();
  Address func_addr = func_ranges[0].GetBaseAddress();

  auto func_sp = std::make_shared<Function>(
      &comp_unit, func_user_id, func_user_id, func_name, func_type,
      std::move(func_addr), std::move(func_ranges));

  if (frame_base.IsValid())
    func_sp->GetFrameBaseExpression() = frame_base;
  comp_unit.AddFunction(func_sp);
  return func_sp.get();
}

/// Map a DWARF DW_AT_encoding value to an lldb::Encoding.
static lldb::Encoding GetEncodingFromDWARF(uint64_t dw_ate) {
  switch (dw_ate) {
  case DW_ATE_signed:
  case DW_ATE_signed_char:
    return eEncodingSint;
  case DW_ATE_boolean:
  case DW_ATE_unsigned:
  case DW_ATE_unsigned_char:
  // char8_t/char16_t/char32_t are unsigned; Clang emits them as DW_ATE_UTF
  // (and, historically, DW_ATE_UCS). Treat them as unsigned integers so they
  // match the canonical builtin instances.
  case DW_ATE_UTF:
  case DW_ATE_UCS:
    return eEncodingUint;
  case DW_ATE_float:
    return eEncodingIEEE754;
  default:
    return eEncodingInvalid;
  }
}

/// Map a DWARF DW_AT_encoding value to the format used to display the type's
/// values. This is only needed as a fallback: base types matching an
/// enumerated builtin get their format from TypeSystemClike's canonical
/// instance. Char and boolean types share the integer encodings and so need
/// to be distinguished here (mirroring TypeSystemClang::GetFormat).
static lldb::Format GetFormatFromDWARF(uint64_t dw_ate) {
  switch (dw_ate) {
  case DW_ATE_signed_char:
  case DW_ATE_unsigned_char:
    return eFormatChar;
  case DW_ATE_boolean:
    return eFormatBoolean;
  case DW_ATE_signed:
    return eFormatDecimal;
  case DW_ATE_unsigned:
    return eFormatUnsigned;
  case DW_ATE_float:
    return eFormatFloat;
  default:
    return eFormatDefault;
  }
}

/// Build a populated lldb_private::Declaration (source file/line/column) for
/// \p die from its DW_AT_decl_file/DW_AT_decl_line/DW_AT_decl_column
/// attributes. Mirrors the generic handling in
/// DWARFASTParserClang::ParsedDWARFTypeAttributes: walk the *flattened*
/// attribute list from \p die.GetAttributes(), which also follows
/// DW_AT_specification/DW_AT_abstract_origin chains (so a subprogram that only
/// carries decl info on its out-of-line specification DIE still gets it
/// here), and resolve DW_AT_decl_file against the compile unit that attribute
/// actually came from (attributes.CompileUnitAtIndex(i)) rather than die's own
/// CU -- they can differ when DW_AT_specification uses DW_FORM_ref_addr to
/// point into another compile unit. Returns a default (empty) Declaration if
/// \p die is invalid or carries none of these attributes.
static Declaration GetDIEDeclaration(const DWARFDIE &die) {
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

TypeSP DWARFASTParserClike::ParseBaseType(const DWARFDIE &die) {
  SymbolFileDWARF *dwarf = die.GetDWARF();
  ConstString name(die.GetName());
  // Mirror DWARFASTParserClang, which maps the DWARF `_Float16` base type onto
  // clang's half type, whose canonical spelling is `__fp16`. This keeps both
  // the type name and reconstructed template-argument display names consistent
  // with TypeSystemClang.
  if (name.GetStringRef() == "_Float16")
    name = ConstString("__fp16");
  std::optional<uint64_t> byte_size =
      die.GetAttributeValueAsOptionalUnsigned(DW_AT_byte_size);
  uint64_t dw_ate = die.GetAttributeValueAsUnsigned(DW_AT_encoding, 0);
  lldb::Encoding encoding = GetEncodingFromDWARF(dw_ate);
  lldb::Format format = GetFormatFromDWARF(dw_ate);

  // A `_Complex` type: `_Complex float/double/long double`
  // (DW_ATE_complex_float) or the Clang extension `_Complex int` (emitted with
  // the vendor encoding DW_ATE_lo_user and a "complex" name). Model it as a
  // ComplexType over an element builtin of half the total size.
  const bool is_complex_float = dw_ate == DW_ATE_complex_float;
  const bool is_complex_int =
      dw_ate == DW_ATE_lo_user && name.GetStringRef().contains("complex");
  if ((is_complex_float || is_complex_int) && byte_size && *byte_size) {
    uint64_t element_bytes = *byte_size / 2;
    clike::Builder builder(m_ts);
    CompilerType element;
    if (is_complex_float)
      element = builder.GetBuiltinType(element_bytes == 4   ? "float"
                                       : element_bytes == 8 ? "double"
                                                            : "long double",
                                       element_bytes, lldb::eEncodingIEEE754,
                                       lldb::eFormatFloat);
    else {
      // The vendor complex-integer encoding doesn't record the element type, so
      // pick the signed integer builtin of the right size by name (LLDB can't
      // tell `long` from `long long` when they share a size -- see the FIXMEs
      // in the ComplexInt test).
      llvm::StringRef int_name = element_bytes == 1   ? "signed char"
                                 : element_bytes == 2 ? "short"
                                 : element_bytes == 4 ? "int"
                                 : element_bytes == 8 ? "long"
                                                      : "__int128";
      element = builder.GetBuiltinType(
          int_name, element_bytes, lldb::eEncodingSint, lldb::eFormatDecimal);
    }
    CompilerType complex_type = builder.CreateComplexType(element);
    Declaration decl = GetDIEDeclaration(die);
    return dwarf->MakeType(die.GetID(), name, byte_size, /*context=*/nullptr,
                           LLDB_INVALID_UID, Type::eEncodingIsUID, decl,
                           complex_type, Type::ResolveState::Full);
  }

  // Map this base type onto the matching canonical builtin type, falling back
  // to a bespoke type (using the format derived above) if it is not one of the
  // enumerated builtins.
  CompilerType compiler_type = clike::Builder(m_ts).GetBuiltinType(
      name.GetStringRef(), byte_size, encoding, format);

  Declaration decl = GetDIEDeclaration(die);
  return dwarf->MakeType(die.GetID(), name, byte_size, /*context=*/nullptr,
                         LLDB_INVALID_UID, Type::eEncodingIsUID, decl,
                         compiler_type, Type::ResolveState::Full);
}

TypeSP DWARFASTParserClike::ParseUnspecifiedType(const DWARFDIE &die) {
  // The only DW_TAG_unspecified_type LLDB models is `std::nullptr_t`
  // (a.k.a. `decltype(nullptr)`), which Clang emits with that name and no
  // DW_AT_type. Map it onto the canonical nullptr_t builtin.
  SymbolFileDWARF *dwarf = die.GetDWARF();
  ConstString name(die.GetName());
  llvm::StringRef n = name.GetStringRef();
  if (n != "decltype(nullptr)" && n != "std::nullptr_t" && n != "nullptr_t")
    return nullptr;

  const uint64_t ptr_size = m_ts.GetPointerByteSize();
  clike::Builder builder(m_ts);
  CompilerType compiler_type = builder.GetBuiltinType(
      "decltype(nullptr)", ptr_size, lldb::eEncodingUint, lldb::eFormatHex);
  Declaration decl = GetDIEDeclaration(die);
  return dwarf->MakeType(die.GetID(), name, ptr_size, /*context=*/nullptr,
                         LLDB_INVALID_UID, Type::eEncodingIsUID, decl,
                         compiler_type, Type::ResolveState::Full);
}

std::string DWARFASTParserClike::GetDIEClassTemplateParams(DWARFDIE die) {
  if (DWARFDIE signature_die = die.GetReferencedDIE(DW_AT_signature))
    die = signature_die;

  // If the name already carries the template arguments (e.g. "Wrapper<int>"),
  // don't reconstruct and duplicate them.
  const char *name = die.GetName();
  if (name && llvm::StringRef(name).contains('<'))
    return {};

  // Reconstruct the "<...>" suffix from the DW_TAG_template_{type,value}_-
  // parameter children. This covers both type parameters (e.g. "int") and
  // non-type/value parameters (e.g. "3").
  std::string params;
  llvm::raw_string_ostream os(params);
  llvm::DWARFTypePrinter<DWARFDIE>(os).appendAndTerminateTemplateParameters(
      die);
  return params;
}

/// Follow DW_AT_abstract_origin/DW_AT_specification from a DW_TAG_subprogram
/// to the declaration that is nested in the function's semantic scope (e.g.
/// the in-class declaration of an out-of-line member function definition).
static DWARFDIE GetFunctionDeclarationDIE(DWARFDIE function) {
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
/// first: namespaces, records and (for a type nested in a function-local
/// class) functions. This mirrors clang's NamedDecl::printNestedNameSpecifier:
///
/// * A type whose direct context is a function (or a lexical block in one)
///   has no scope at all ("Local", not "func()::Local").
/// * A type nested in a function-local class is qualified by the function
///   ("func()::Local::Nested"), which in turn is qualified by the function's
///   own semantic scope.
/// * Lexical blocks are not scopes of their own.
/// * DW_TAG_module scopes are skipped: in -gmodules debug info, types defined
///   in a PCH/module are nested under a DW_TAG_module (named e.g. "pch.h"),
///   which is a debug-info container rather than a C++ decl context.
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

/// Append the name of the function \p function as it appears in the scope of a
/// type nested in a function-local class: the function's name without
/// template arguments, followed by its parameter types (e.g.
/// "tmpl_func(int)" for `tmpl_func<int>(int)`). A method's cv-qualifiers are
/// not part of the scope.
static void AppendFunctionScopeName(llvm::DWARFTypePrinter<DWARFDIE> &printer,
                                    llvm::raw_ostream &os,
                                    const DWARFDIE &function) {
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

/// The fully-qualified name of a named type DIE, including enclosing namespace,
/// class and function scopes (e.g.
/// "std::__1::vector<int, std::__1::allocator<int> >") and reconstructed
/// template arguments. Producing the scoped spelling is what lets
/// type-name-based data formatters (such as libc++'s container summaries)
/// match our types.
static std::string GetDIEQualifiedName(const DWARFDIE &die) {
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

ConstString
DWARFASTParserClike::ConstructDemangledNameFromDWARF(const DWARFDIE &die) {
  // TypeSystemClike must not touch clang decl contexts, so (unlike
  // DWARFASTParserClang) build the demangled name straight from DWARF: the
  // qualified function name followed by its parameter type spellings and any
  // cv-qualifier on the object parameter.
  // Use the DWARF decl context's qualified name (mirroring
  // DWARFASTParserClang) rather than GetDIEQualifiedName: the former prefixes
  // top-level names with "::" (e.g. "::foo"), which is what the demangled
  // function name is expected to carry.
  StreamString sstr;
  sstr << die.GetDWARFDeclContext().GetQualifiedName();

  bool is_variadic = false;
  bool is_const = false;
  std::vector<std::string> param_types;
  for (DWARFDIE child : die.children()) {
    switch (child.Tag()) {
    case DW_TAG_formal_parameter: {
      DWARFDIE param_type_die =
          child.GetAttributeValueAsReferenceDIE(DW_AT_type);
      // The artificial `this` parameter isn't part of the printed signature,
      // but a `const` method has a `this` whose pointee is const-qualified.
      if (child.GetAttributeValueAsUnsigned(DW_AT_artificial, 0)) {
        if (Type *this_type = die.ResolveTypeUID(param_type_die)) {
          CompilerType pointee =
              this_type->GetForwardCompilerType().GetPointeeType();
          if (pointee.GetTypeQualifiers() & 0x1)
            is_const = true;
        }
        break;
      }
      std::string type_name;
      if (Type *param_type = die.ResolveTypeUID(param_type_die))
        type_name =
            param_type->GetForwardCompilerType().GetTypeName().GetString();
      param_types.push_back(std::move(type_name));
      break;
    }
    case DW_TAG_unspecified_parameters:
      is_variadic = true;
      break;
    default:
      break;
    }
  }

  sstr << "(";
  for (size_t i = 0; i < param_types.size(); ++i) {
    if (i > 0)
      sstr << ", ";
    sstr << param_types[i];
  }
  if (is_variadic) {
    if (!param_types.empty())
      sstr << ", ";
    sstr << "...";
  }
  sstr << ")";
  if (is_const)
    sstr << " const";

  return ConstString(sstr.GetString());
}

/// Build the chain of enclosing namespaces for \p die, marking libc++-style
/// inline namespaces (DWARF's DW_AT_export_symbols) so they can be skipped when
/// printing the type name. Returns the innermost namespace, or null if the type
/// is not (directly) inside a namespace.
static const clike::Namespace *BuildDeclNamespace(const DWARFDIE &die,
                                                  clike::Builder &builder) {
  llvm::SmallVector<DWARFDIE, 4> namespaces;
  for (DWARFDIE parent = die.GetParent(); parent; parent = parent.GetParent()) {
    // Only namespace scopes are modelled here; stop at the CU or any other
    // (e.g. record) scope.
    if (parent.Tag() != DW_TAG_namespace)
      break;
    namespaces.push_back(parent);
  }
  // Build outermost-first so each namespace can reference its parent.
  const clike::Namespace *ns = nullptr;
  for (DWARFDIE ns_die : llvm::reverse(namespaces)) {
    const char *ns_name = ns_die.GetName();
    bool is_inline =
        ns_die.GetAttributeValueAsUnsigned(DW_AT_export_symbols, 0) != 0;
    ns = builder.GetNamespace(ns_name ? ns_name : "", ns, is_inline);
  }
  return ns;
}

/// Resolve a DW_TAG_imported_declaration namespace alias (e.g.
/// `namespace C = B::C;`) to the actual DW_TAG_namespace DIE it ultimately
/// refers to, following chains of aliases (`namespace G = F;` where `F` is
/// itself an alias). Returns an invalid DIE if \p die is not an alias that
/// resolves to a namespace.
static DWARFDIE ResolveNamespaceAliasDIE(DWARFDIE die) {
  // Guard against pathological cycles in the debug info.
  for (unsigned depth = 0; die && depth < 64; ++depth) {
    if (die.Tag() == DW_TAG_namespace)
      return die;
    if (die.Tag() != DW_TAG_imported_declaration)
      return DWARFDIE();
    die = die.GetAttributeValueAsReferenceDIE(DW_AT_import);
  }
  return DWARFDIE();
}

/// Build the interned Namespace for a DW_TAG_namespace DIE \p ns_die itself
/// (i.e. including \p ns_die, not just its parents). Also accepts a
/// DW_TAG_imported_declaration namespace alias, transparently building the
/// namespace it aliases (mirroring Clang, where an alias resolves to the
/// aliased NamespaceDecl). Returns null if \p ns_die is not (or does not alias)
/// a namespace.
static const clike::Namespace *BuildNamespaceForDIE(const DWARFDIE &ns_die,
                                                    clike::Builder &builder) {
  DWARFDIE resolved = ResolveNamespaceAliasDIE(ns_die);
  if (!resolved)
    return nullptr;
  const clike::Namespace *parent = BuildDeclNamespace(resolved, builder);
  const char *name = resolved.GetName();
  bool is_inline =
      resolved.GetAttributeValueAsUnsigned(DW_AT_export_symbols, 0) != 0;
  return builder.GetNamespace(name ? name : "", parent, is_inline);
}

/// The record described by the DW_TAG_structure_type, DW_TAG_class_type or
/// DW_TAG_union_type \p record_die, as the declaration context of the types
/// nested in it. This only parses the (forward-declared) record, not its
/// members. Returns null if the record can't be resolved to a
/// TypeSystemClike record.
static const clike::RecordType *
ResolveRecordDeclContext(const DWARFDIE &record_die) {
  Type *type = record_die.ResolveTypeUID(record_die);
  if (!type)
    return nullptr;
  CompilerType compiler_type = type->GetForwardCompilerType();
  if (!compiler_type.GetTypeSystem().dyn_cast_or_null<TypeSystemClike>())
    return nullptr;
  return llvm::dyn_cast_or_null<clike::RecordType>(
      TypeSystemClike::GetClikeType(compiler_type.GetOpaqueQualType()));
}

/// Build the declaration context that \p die is declared in: the innermost
/// enclosing namespace, record or function (see clike::DeclarationContext).
/// Returns null for the global scope. This walks the same scopes as
/// CollectNameScopes:
///
/// * Lexical blocks are not scopes of their own; a type declared in one is
///   declared in the enclosing function.
/// * A function scope's parent is the semantic scope of the function's
///   declaration (e.g. the class of an out-of-line member function).
/// * DW_TAG_module scopes are skipped (see CollectNameScopes).
static const clike::DeclarationContext *
BuildDeclContext(const DWARFDIE &die, clike::Builder &builder,
                 unsigned depth = 0) {
  // Guard against pathological cycles through DW_AT_specification.
  if (depth > 64)
    return nullptr;
  for (DWARFDIE scope = die.GetParent(); scope; scope = scope.GetParent()) {
    switch (scope.Tag()) {
    case DW_TAG_namespace:
      return BuildNamespaceForDIE(scope, builder);
    case DW_TAG_structure_type:
    case DW_TAG_class_type:
    case DW_TAG_union_type:
      if (const clike::RecordType *record = ResolveRecordDeclContext(scope))
        return record;
      // Should the record not be resolvable, use its enclosing scope, which
      // at least keeps the enclosing namespaces of \p die.
      continue;
    case DW_TAG_subprogram: {
      DWARFDIE function = GetFunctionDeclarationDIE(scope);
      std::string name;
      llvm::raw_string_ostream os(name);
      llvm::DWARFTypePrinter<DWARFDIE> printer(os);
      AppendFunctionScopeName(printer, os, function);
      return builder.GetFunctionScope(
          name, BuildDeclContext(function, builder, depth + 1));
    }
    case DW_TAG_lexical_block:
    case DW_TAG_module:
      continue;
    default:
      return nullptr;
    }
  }
  return nullptr;
}

/// The declaration context of the type described by \p die (see
/// BuildDeclContext), or the global scope if \p die isn't nested in any scope.
static const clike::DeclarationContext &
BuildTypeDeclContext(const DWARFDIE &die, clike::Builder &builder) {
  if (const clike::DeclarationContext *ctx = BuildDeclContext(die, builder))
    return *ctx;
  return builder.GetGlobalScope();
}

/// The unqualified spelling of a named type DIE, including any reconstructed
/// template arguments (e.g. "FwdTemplateClass<int>"). This mirrors
/// GetDIEQualifiedName but omits the enclosing namespace/class scopes, since
/// TypeSystemClike stores the scope separately (see clike::ScopedType) and
/// rebuilds the qualified display name itself.
///
/// For a non-template type, or a type whose DW_AT_name already carries the
/// "<...>" template arguments, this yields the same string as the bare
/// DW_AT_name; it only differs for a template specialization whose DW_AT_name
/// is just the template's base name (e.g. a forward-declared
/// `FwdTemplateClass<int>`, whose declaration DIE is named "FwdTemplateClass"
/// with separate DW_TAG_template_*_parameter children).
static std::string GetDIEUnqualifiedName(const DWARFDIE &die) {
  // A DIE with no DW_AT_name is an unnamed type (e.g. a lambda closure or a
  // function-local unnamed struct/union/enum). llvm::DWARFTypePrinter would
  // emit a bogus bare tag keyword (e.g. "class ") for it -- mirrors the same
  // guard in GetDIEQualifiedName. Let the type system supply an
  // "(unnamed ...)" display name instead.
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

/// The unqualified DW_AT_name spelling of the type \p die describes (empty for
/// an unnamed type), so TypeSystemClike can rebuild the display name while
/// hiding inline namespaces.
static clike::Identifier GetTypeUnqualifiedName(const DWARFDIE &die,
                                                clike::Builder &builder) {
  if (!die.GetName())
    return clike::Identifier();
  return builder.GetIdentifier(GetDIEUnqualifiedName(die));
}

CompilerDeclContext
DWARFASTParserClike::GetDeclContextForUIDFromDWARF(const DWARFDIE &die) {
  // The decl context *of* a DIE. For a namespace DIE that is the namespace
  // itself (this backs SymbolFileDWARF::FindNamespace, which the expression
  // evaluator uses to discover a C++ namespace by name); for any other entity
  // (e.g. a function, so an expression evaluated in a namespaced frame can
  // resolve unqualified names in that namespace) it is the enclosing namespace.
  clike::Builder builder(m_ts);
  const clike::Namespace *ns = (die.Tag() == DW_TAG_namespace ||
                                die.Tag() == DW_TAG_imported_declaration)
                                   ? BuildNamespaceForDIE(die, builder)
                                   : BuildDeclNamespace(die, builder);
  return m_ts.GetCompilerDeclContext(ns);
}

CompilerDeclContext
DWARFASTParserClike::GetDeclContextContainingUIDFromDWARF(const DWARFDIE &die) {
  // The containing context of a DIE is the innermost enclosing namespace (used
  // by DIEInDeclContext to check whether a candidate namespace lives in a given
  // parent scope). A null chain means the global namespace, which has no valid
  // CompilerDeclContext.
  clike::Builder builder(m_ts);
  const clike::Namespace *ns = BuildDeclNamespace(die, builder);
  return m_ts.GetCompilerDeclContext(ns);
}

DWARFDIE DWARFASTParserClike::GetDIEForBlock(Block &block) {
  SymbolFile *sym_file = block.GetSymbolFile();
  // With a debug map the module's SymbolFile is the SymbolFileDWARFDebugMap;
  // the DIE lives in the SymbolFileDWARF of the object file encoded in the
  // block's UID.
  if (auto *debug_map =
          llvm::dyn_cast_or_null<SymbolFileDWARFDebugMap>(sym_file))
    sym_file = debug_map->GetSymbolFileByOSOIndex(
        SymbolFileDWARFDebugMap::GetOSOIndexFromUserID(block.GetID()));
  auto *dwarf = llvm::dyn_cast_or_null<SymbolFileDWARF>(sym_file);
  if (!dwarf)
    return DWARFDIE();
  return dwarf->GetDIE(block.GetID());
}

void DWARFASTParserClike::CollectUsingDirectiveNamespaces(
    const DWARFDIE &block_die, std::vector<CompilerDeclContext> &namespaces) {
  clike::Builder builder(m_ts);
  // Walk the block and its enclosing lexical blocks, function, namespaces and
  // finally the compile unit, innermost first, collecting each
  // `using namespace N;` (DW_TAG_imported_module). File-scope directives must
  // be collected too: the unscoped global search deliberately ignores variables
  // that live in a named namespace (so `NN::a` can't shadow `::a`), so it would
  // never find `N::x` for a bare `x` that a file-scope directive makes visible.
  for (DWARFDIE scope = block_die; scope; scope = scope.GetParent()) {
    for (DWARFDIE child : scope.children()) {
      if (child.Tag() != DW_TAG_imported_module)
        continue;
      DWARFDIE imported = child.GetAttributeValueAsReferenceDIE(DW_AT_import);
      const clike::Namespace *ns = BuildNamespaceForDIE(imported, builder);
      if (ns)
        namespaces.push_back(m_ts.GetCompilerDeclContext(ns));
    }
    if (scope.Tag() == DW_TAG_compile_unit ||
        scope.Tag() == DW_TAG_partial_unit)
      break;
  }
}

void DWARFASTParserClike::CollectUsingDeclarations(
    const DWARFDIE &block_die,
    std::vector<std::pair<ConstString, CompilerDeclContext>> &decls) {
  clike::Builder builder(m_ts);
  // Walk the block and its enclosing lexical blocks, function, namespaces and
  // finally the compile unit, innermost first, collecting each
  // `using ns::name;` (DW_TAG_imported_declaration). File-scope declarations
  // are collected for the same reason as in CollectUsingDirectiveNamespaces.
  for (DWARFDIE scope = block_die; scope; scope = scope.GetParent()) {
    for (DWARFDIE child : scope.children()) {
      if (child.Tag() != DW_TAG_imported_declaration)
        continue;
      DWARFDIE imported = child.GetAttributeValueAsReferenceDIE(DW_AT_import);
      if (!imported)
        continue;
      const char *name = imported.GetName();
      if (!name || !name[0])
        continue;
      // The namespace the imported entity lives in is the innermost enclosing
      // namespace of the imported DIE (e.g. `Single` for `Single::single`).
      const clike::Namespace *ns = BuildDeclNamespace(imported, builder);
      if (!ns)
        continue;
      decls.emplace_back(ConstString(name), m_ts.GetCompilerDeclContext(ns));
    }
    if (scope.Tag() == DW_TAG_compile_unit ||
        scope.Tag() == DW_TAG_partial_unit)
      break;
  }
}

CompilerType DWARFASTParserClike::GetOwningClassForFunctionFromDWARF(
    const DWARFDIE &function_die) {
  if (!function_die)
    return CompilerType();

  // The semantic parent of a member-function DIE (following
  // DW_AT_specification / DW_AT_abstract_origin for out-of-line definitions) is
  // the class/struct/union it belongs to. This holds for static member
  // functions too, which have no `this` pointer to derive the class from.
  DWARFDIE parent = function_die.GetParentDeclContextDIE();
  if (!parent)
    return CompilerType();
  switch (parent.Tag()) {
  case DW_TAG_structure_type:
  case DW_TAG_class_type:
  case DW_TAG_union_type:
    break;
  default:
    return CompilerType();
  }

  Type *class_type = function_die.ResolveTypeUID(parent);
  if (!class_type)
    return CompilerType();
  return class_type->GetForwardCompilerType();
}

/// The asm label (a FunctionCallLabel) for the function described by \p die, so
/// the JIT can resolve the call to the right symbol in the inferior. Mirrors
/// DWARFASTParserClang's MakeLLDBFuncAsmLabel.
static std::string MakeFuncAsmLabel(const DWARFDIE &die) {
  const char *name = die.GetMangledName(/*substitute_name_allowed=*/false);
  if (!name)
    return {};
  SymbolFileDWARF *dwarf = die.GetDWARF();
  if (!dwarf)
    return {};

  auto get_module_id = [&](SymbolFile *sym) -> lldb::user_id_t {
    if (!sym)
      return LLDB_INVALID_UID;
    ObjectFile *obj = sym->GetMainObjectFile();
    if (!obj)
      return LLDB_INVALID_UID;
    lldb::ModuleSP module_sp = obj->GetModule();
    return module_sp ? module_sp->GetID() : LLDB_INVALID_UID;
  };

  lldb::user_id_t module_id = get_module_id(dwarf->GetDebugMapSymfile());
  if (module_id == LLDB_INVALID_UID)
    module_id = get_module_id(dwarf);
  if (module_id == LLDB_INVALID_UID)
    return {};

  const lldb::user_id_t die_id = die.GetID();
  if (die_id == LLDB_INVALID_UID)
    return {};

  return FunctionCallLabel{/*discriminator=*/{}, module_id, die_id, name}
      .toString();
}

/// Return the DW_TAG_module DIE enclosing \p die (the top-most one), or an
/// invalid DIE if \p die is not scoped inside a Clang module. Mirrors
/// DWARFASTParserClang's GetContainingClangModuleDIE.
static DWARFDIE GetContainingClangModuleDIE(const DWARFDIE &die) {
  DWARFDIE top_module_die;
  for (DWARFDIE parent = die.GetParent(); parent; parent = parent.GetParent()) {
    const dw_tag_t tag = parent.Tag();
    if (tag == DW_TAG_module)
      top_module_die = parent;
    else if (tag == DW_TAG_compile_unit || tag == DW_TAG_partial_unit)
      break;
  }
  return top_module_die;
}

/// If \p die is nested inside a DW_TAG_module (a -gmodules/PCH container),
/// find the type it names in the external module/PCH DWARF and return that
/// module's type for it: the definition of a forward-declared record or enum,
/// or the module's typedef. The type stays owned by the module's
/// TypeSystemClike, and the parts of it that are parsed lazily (a record's
/// members) are parsed from the module's own DWARF. Returns null if \p die is
/// not in a module or the module has no such type. Mirrors
/// DWARFASTParserClang::ParseTypeFromClangModule.
TypeSP DWARFASTParserClike::FindClangModuleDefinitionType(const DWARFDIE &die) {
  DWARFDIE module_die = GetContainingClangModuleDIE(die);
  if (!module_die)
    return TypeSP();

  SymbolFileDWARF *dwarf = die.GetDWARF();
  if (!dwarf)
    return TypeSP();

  const char *module_name = module_die.GetName();
  if (!module_name)
    return TypeSP();

  // The complete definition lives in the .pcm/.pch DWARF referenced by this
  // module. Look it up there (and in the modules it imports) by decl context.
  ModuleSP clang_module_sp = dwarf->GetExternalModule(ConstString(module_name));
  if (!clang_module_sp)
    return TypeSP();

  std::vector<CompilerContext> die_context = die.GetDeclContext();
  TypeQuery query(die_context, TypeQueryOptions::e_module_search |
                                   TypeQueryOptions::e_find_one);
  query.AddLanguage(SymbolFileDWARF::GetLanguageFamily(*die.GetCU()));

  TypeResults results;
  clang_module_sp->FindTypes(query, results);
  TypeSP pcm_type_sp = results.GetTypeMap().FirstType();
  if (!pcm_type_sp) {
    // Also search modules imported by this symbol file (the definition may be
    // in a transitively imported module).
    results.AlreadySearched(dwarf);
    if (CompileUnit *cu = die.GetCU()->GetLLDBCompUnit())
      dwarf->ForEachExternalModule(
          *cu, results.GetSearchedSymbolFiles(), [&](Module &module) {
            module.FindTypes(query, results);
            pcm_type_sp = results.GetTypeMap().FirstType();
            return (bool)pcm_type_sp;
          });
  }

  if (!pcm_type_sp)
    return TypeSP();

  // Reuse the module's TypeSP for this DIE so callers see its definition.
  dwarf->GetDIEToType()[die.GetDIE()] = pcm_type_sp.get();
  return pcm_type_sp;
}

TypeSP DWARFASTParserClike::ParseStructureType(const DWARFDIE &die) {
  // A record that is only forward-declared inside a DW_TAG_module (a
  // -gmodules/PCH debug-info container) has its complete definition in the
  // separate module/PCH DWARF. Find that definition and use it, so the record
  // is completable on the frame-variable / value-object path too (the
  // expression evaluator finds the cross-module definition separately). This
  // mirrors DWARFASTParserClang::ParseTypeFromClangModule.
  if (die.GetAttributeValueAsUnsigned(DW_AT_declaration, 0))
    if (TypeSP module_def = FindClangModuleDefinitionType(die))
      return module_def;

  SymbolFileDWARF *dwarf = die.GetDWARF();

  // Record the fully-qualified, template-argument-bearing spelling of the type
  // (e.g. the instantiation "Wrapper<int>" or "std::__1::vector<int, ...>")
  // rather than the bare DW_AT_name ("Wrapper" / "vector").
  ConstString name(GetDIEQualifiedName(die));
  std::optional<uint64_t> byte_size =
      die.GetAttributeValueAsOptionalUnsigned(DW_AT_byte_size);

  // An Objective-C class (`@interface`) carries DW_AT_APPLE_runtime_class. It
  // is modeled by a dedicated ObjCInterfaceType (ivars are added as fields, the
  // superclass as its one base class) rather than a C/C++ record.
  const bool is_objc_class =
      die.GetAttributeValueAsOptionalUnsigned(DW_AT_APPLE_runtime_class)
          .has_value();
  if (is_objc_class) {
    // A CU that merely *uses* an ObjC class emits an incomplete stub for it
    // (no ivars, and no DW_AT_APPLE_objc_complete_type); the real definition
    // with ivars lives in the CU that implements the class. When this DIE is
    // such a stub, find and return the complete definition instead (mirroring
    // DWARFASTParserClang).
    const bool is_complete_objc_class =
        die.GetAttributeValueAsUnsigned(DW_AT_APPLE_objc_complete_type, 0) != 0;
    if (!is_complete_objc_class && name) {
      TypeSP complete =
          dwarf->FindCompleteObjCDefinitionTypeForDIE(die, name, true);
      if (!complete)
        if (SymbolFileDWARFDebugMap *debug_map = dwarf->GetDebugMapSymfile())
          complete =
              debug_map->FindCompleteObjCDefinitionTypeForDIE(die, name, true);
      if (complete)
        return complete;
    }

    CompilerType compiler_type;
    {
      clike::Builder builder(m_ts);
      compiler_type = builder.CreateObjCInterfaceType(
          BuildTypeDeclContext(die, builder), name.GetStringRef(), byte_size,
          GetTypeUnqualifiedName(die, builder));
    }

    Declaration decl = GetDIEDeclaration(die);
    TypeSP type_sp = dwarf->MakeType(
        die.GetID(), name, byte_size, /*context=*/nullptr, LLDB_INVALID_UID,
        Type::eEncodingIsUID, decl, compiler_type, Type::ResolveState::Forward);
    if (std::optional<DIERef> die_ref = die.GetDIERef())
      dwarf->GetForwardDeclCompilerTypeToDIE().insert_or_assign(
          compiler_type.GetOpaqueQualType(), *die_ref);
    return type_sp;
  }

  // In a C++ translation unit even a `struct` may have base classes, so back
  // records with a ClassType (which reserves storage for that C++-only
  // information). Plain C records use the lighter StructType.
  lldb::LanguageType language = SymbolFileDWARF::GetLanguage(*die.GetCU());
  bool is_cpp_class = Language::LanguageIsCPlusPlus(language);
  bool is_union = die.Tag() == DW_TAG_union_type;
  // Both `struct` and `class` are modeled by the same record type, so remember
  // the source keyword to reproduce it in display names (e.g. for an unnamed
  // record: "(unnamed struct)" vs "(unnamed class)").
  bool is_class_keyword = die.Tag() == DW_TAG_class_type;

  CompilerType compiler_type;
  {
    clike::Builder builder(m_ts);
    compiler_type = builder.CreateRecordType(
        BuildTypeDeclContext(die, builder), name.GetStringRef(), byte_size,
        is_cpp_class, is_union, is_class_keyword,
        GetTypeUnqualifiedName(die, builder));
  }

  Declaration decl = GetDIEDeclaration(die);
  // The lldb_private::Type record (unlike the clike::Type above) is
  // named with the bare, unqualified DW_AT_name spelling -- e.g. "valarray"
  // rather than "std::__1::valarray<int>" -- to match TypeSystemClang (whose
  // Type::m_name is the raw DW_AT_name), since e.g. DIL's out-of-bounds-index
  // diagnostic prints this name and is tested against that unqualified form.
  ConstString unqualified_name(GetDIEUnqualifiedName(die));
  TypeSP type_sp = dwarf->MakeType(die.GetID(), unqualified_name, byte_size,
                                   /*context=*/nullptr, LLDB_INVALID_UID,
                                   Type::eEncodingIsUID, decl, compiler_type,
                                   Type::ResolveState::Forward);

  // Remember which DIE backs this (so far incomplete) record so that
  // SymbolFileDWARF::CompleteType can find it and call back into
  // CompleteTypeFromDWARF when the members are needed.
  if (std::optional<DIERef> die_ref = die.GetDIERef())
    dwarf->GetForwardDeclCompilerTypeToDIE().insert_or_assign(
        compiler_type.GetOpaqueQualType(), *die_ref);

  return type_sp;
}

TypeSP DWARFASTParserClike::ParseArrayType(const DWARFDIE &die) {
  SymbolFileDWARF *dwarf = die.GetDWARF();

  DWARFDIE element_die = die.GetAttributeValueAsReferenceDIE(DW_AT_type);
  Type *element_type = die.ResolveTypeUID(element_die);
  if (!element_type)
    return nullptr;

  // A DWARF array can describe multiple dimensions via several subrange
  // children. Build them from the innermost dimension outward so that e.g.
  // `int[2][3]` becomes an array-of-2 of array-of-3 of int.
  std::optional<SymbolFile::ArrayInfo> array_info = ParseChildArrayInfo(die);

  CompilerType array_type = element_type->GetForwardCompilerType();
  bool is_vector = die.GetAttributeValueAsUnsigned(DW_AT_GNU_vector, 0) != 0;
  {
    // Build the (possibly nested) array type(s) through a single Builder.
    clike::Builder ts(m_ts);
    // No bound information means an array of unknown length.
    llvm::SmallVector<std::optional<uint64_t>, 1> dimensions = {std::nullopt};
    if (array_info && !array_info->element_orders.empty())
      dimensions = array_info->element_orders;
    for (size_t i = dimensions.size(); i-- > 0;) {
      // The outermost array remembers the backing DIE so a runtime
      // (variable-length) bound can be re-resolved later (see GetNumChildren).
      // A GCC/Clang vector type (e.g.
      // `float __attribute__((ext_vector_type(4)))`) is described as an array
      // with DW_AT_GNU_vector; mark it so LLDB treats it as a vector type for
      // formatting.
      const bool outermost = i == 0;
      array_type = ts.CreateArrayType(
          array_type, dimensions[i], /*is_vector=*/outermost && is_vector,
          outermost ? die.GetID() : LLDB_INVALID_UID);
    }
  }

  std::optional<uint64_t> byte_size =
      llvm::expectedToOptional(array_type.GetByteSize(nullptr));

  Declaration decl = GetDIEDeclaration(die);
  ConstString empty_name;
  return dwarf->MakeType(die.GetID(), empty_name, byte_size,
                         /*context=*/nullptr, element_die.GetID(),
                         Type::eEncodingIsUID, decl, array_type,
                         Type::ResolveState::Full);
}

CompilerType DWARFASTParserClike::ParseBlockFunctionType(const DWARFDIE &die) {
  // An Apple "blocks" pointer points at a compiler-generated literal struct
  // (marked with DW_AT_APPLE_block) that contains a `__FuncPtr` member: a
  // pointer to the block's invoke function. Follow that member to recover the
  // block's function type.
  if (!die || !die.GetAttributeValueAsUnsigned(DW_AT_APPLE_block, 0))
    return CompilerType();

  for (DWARFDIE child : die.children()) {
    if (child.Tag() != DW_TAG_member)
      continue;
    const char *member_name = child.GetAttributeValueAsString(DW_AT_name, "");
    if (!member_name || strcmp(member_name, "__FuncPtr") != 0)
      continue;

    DWARFDIE func_ptr_type = child.GetAttributeValueAsReferenceDIE(DW_AT_type);
    if (!func_ptr_type)
      return CompilerType();
    DWARFDIE func_type =
        func_ptr_type.GetAttributeValueAsReferenceDIE(DW_AT_type);
    if (!func_type)
      return CompilerType();
    if (Type *function = die.ResolveTypeUID(func_type))
      return function->GetForwardCompilerType();
    return CompilerType();
  }
  return CompilerType();
}

TypeSP DWARFASTParserClike::ParsePointerType(const DWARFDIE &die) {
  SymbolFileDWARF *dwarf = die.GetDWARF();

  std::optional<uint64_t> byte_size =
      die.GetAttributeValueAsOptionalUnsigned(DW_AT_byte_size);

  // Resolve the pointee type. A missing DW_AT_type means `void *`, in which
  // case the pointee stays empty. A pointer may point to an incomplete type,
  // so use the forward-declared CompilerType and don't force completion here.
  DWARFDIE pointee_die = die.GetAttributeValueAsReferenceDIE(DW_AT_type);
  CompilerType pointee_type;
  bool is_block = false;
  if (pointee_die) {
    // An Apple "blocks" pointer (`int (^)(int)`) points at a block-literal
    // struct; model it as a pointer to the block's function type, flagged as a
    // block pointer, rather than a pointer to the literal struct.
    if (CompilerType block_func = ParseBlockFunctionType(pointee_die)) {
      pointee_type = block_func;
      is_block = true;
    } else if (Type *pointee = die.ResolveTypeUID(pointee_die)) {
      pointee_type = pointee->GetForwardCompilerType();
    }
  }

  CompilerType pointer_type =
      is_block ? clike::Builder(m_ts).CreateBlockPointerType(pointee_type)
               : clike::Builder(m_ts).CreatePointerType(pointee_type);

  Declaration decl = GetDIEDeclaration(die);
  ConstString empty_name;
  return dwarf->MakeType(die.GetID(), empty_name, byte_size,
                         /*context=*/nullptr, pointee_die.GetID(),
                         Type::eEncodingIsUID, decl, pointer_type,
                         Type::ResolveState::Full);
}

TypeSP DWARFASTParserClike::ParseReferenceType(const DWARFDIE &die) {
  SymbolFileDWARF *dwarf = die.GetDWARF();

  std::optional<uint64_t> byte_size =
      die.GetAttributeValueAsOptionalUnsigned(DW_AT_byte_size);

  // Resolve the referenced type. A reference may refer to an incomplete type,
  // so use the forward-declared CompilerType and don't force completion here. A
  // reference must refer to something (there is no `void &`), so a missing or
  // unresolvable referent means we can't build this type.
  DWARFDIE pointee_die = die.GetAttributeValueAsReferenceDIE(DW_AT_type);
  if (!pointee_die)
    return nullptr;
  Type *pointee = die.ResolveTypeUID(pointee_die);
  if (!pointee)
    return nullptr;
  CompilerType pointee_type = pointee->GetForwardCompilerType();

  bool is_rvalue = die.Tag() == DW_TAG_rvalue_reference_type;
  CompilerType reference_type =
      clike::Builder(m_ts).CreateReferenceType(pointee_type, is_rvalue);

  Declaration decl = GetDIEDeclaration(die);
  ConstString empty_name;
  return dwarf->MakeType(die.GetID(), empty_name, byte_size,
                         /*context=*/nullptr, pointee_die.GetID(),
                         Type::eEncodingIsUID, decl, reference_type,
                         Type::ResolveState::Full);
}

TypeSP DWARFASTParserClike::ParsePointerToMemberType(const DWARFDIE &die) {
  SymbolFileDWARF *dwarf = die.GetDWARF();

  // A pointer-to-member always points at a member (data member or member
  // function) of a class, and both must be resolvable to build this type;
  // clang does not reliably emit DW_AT_byte_size for this DIE (it is
  // ABI-defined -- see Context::CreateMemberPointerType), so it is not read
  // here.
  DWARFDIE pointee_die = die.GetAttributeValueAsReferenceDIE(DW_AT_type);
  DWARFDIE containing_die =
      die.GetAttributeValueAsReferenceDIE(DW_AT_containing_type);
  if (!pointee_die || !containing_die)
    return nullptr;
  Type *pointee = die.ResolveTypeUID(pointee_die);
  Type *containing = die.ResolveTypeUID(containing_die);
  if (!pointee || !containing)
    return nullptr;

  CompilerType member_pointer_type =
      clike::Builder(m_ts).CreateMemberPointerType(
          pointee->GetForwardCompilerType(),
          containing->GetForwardCompilerType());

  std::optional<uint64_t> byte_size =
      llvm::expectedToOptional(member_pointer_type.GetByteSize(nullptr));

  Declaration decl = GetDIEDeclaration(die);
  ConstString empty_name;
  return dwarf->MakeType(die.GetID(), empty_name, byte_size,
                         /*context=*/nullptr, pointee_die.GetID(),
                         Type::eEncodingIsUID, decl, member_pointer_type,
                         Type::ResolveState::Full);
}

TypeSP DWARFASTParserClike::ParseTypedef(const DWARFDIE &die) {
  SymbolFileDWARF *dwarf = die.GetDWARF();
  ConstString name(GetDIEQualifiedName(die));

  // In Objective-C(++) code, the `id`, `Class` and `SEL` typedefs are mapped
  // onto complete builtin types (mirroring DWARFASTParserClang). Debug info
  // only ever forward-declares their opaque pointee records (objc_object /
  // objc_class / objc_selector), so using the DWARF typedef verbatim would
  // leave e.g. `*_cmd` (a `SEL`) dereferencing an incomplete type. The basic
  // type's pointee is a complete empty record, so dereferencing works.
  if (Language::LanguageIsObjC(SymbolFileDWARF::GetLanguage(*die.GetCU())) &&
      name) {
    std::optional<lldb::BasicType> basic_type;
    if (name == "id")
      basic_type = lldb::eBasicTypeObjCID;
    else if (name == "Class")
      basic_type = lldb::eBasicTypeObjCClass;
    else if (name == "SEL")
      basic_type = lldb::eBasicTypeObjCSel;
    if (basic_type) {
      // Reachable both as a fresh top-level DWARF parse and nested inside a
      // record completion (e.g. resolving a member's type), so pick the
      // lock-free entry point when we know we're already nested (tracked by
      // m_completion_depth -- see CompleteTypeFromDWARF).
      CompilerType basic =
          m_completion_depth > 0
              ? m_ts.GetBasicTypeFromASTAssumingWriteLocked(*basic_type)
              : m_ts.GetBasicTypeFromAST(*basic_type);
      if (basic) {
        Declaration decl = GetDIEDeclaration(die);
        return dwarf->MakeType(
            die.GetID(), name,
            llvm::expectedToOptional(basic.GetByteSize(nullptr)),
            /*context=*/nullptr, LLDB_INVALID_UID, Type::eEncodingIsUID, decl,
            basic, Type::ResolveState::Full);
      }
    }
  }

  // Resolve the aliased type. A typedef can alias an incomplete type, so use
  // its forward-declared CompilerType.
  DWARFDIE underlying_die = die.GetAttributeValueAsReferenceDIE(DW_AT_type);

  // A typedef inside a DW_TAG_module whose aliased type is only declared here
  // (-gmodules) is taken from the module as a whole: the aliased type may be an
  // unnamed record (`typedef struct {...} T;`), which has no name to look its
  // definition up by. Mirrors DWARFASTParserClang::ParseTypeModifier.
  if (underlying_die &&
      underlying_die.GetAttributeValueAsUnsigned(DW_AT_declaration, 0))
    if (TypeSP module_def = FindClangModuleDefinitionType(die))
      return module_def;

  CompilerType underlying_type;
  if (underlying_die) {
    Type *underlying = die.ResolveTypeUID(underlying_die);
    if (!underlying)
      return nullptr;
    underlying_type = underlying->GetForwardCompilerType();
  }

  CompilerType typedef_type;
  {
    clike::Builder ts(m_ts);
    // A missing DW_AT_type means the aliased type is `void`.
    if (!underlying_type)
      underlying_type = ts.GetVoidType();
    typedef_type =
        ts.CreateTypedefType(BuildTypeDeclContext(die, ts), name.GetStringRef(),
                             underlying_type, GetTypeUnqualifiedName(die, ts));
  }

  std::optional<uint64_t> byte_size =
      llvm::expectedToOptional(typedef_type.GetByteSize(nullptr));

  Declaration decl = GetDIEDeclaration(die);
  return dwarf->MakeType(die.GetID(), name, byte_size, /*context=*/nullptr,
                         underlying_die.GetID(), Type::eEncodingIsUID, decl,
                         typedef_type, Type::ResolveState::Full);
}

TypeSP DWARFASTParserClike::ParseCVQualifiedType(const DWARFDIE &die) {
  SymbolFileDWARF *dwarf = die.GetDWARF();

  // DWARF nests one qualifier per DIE (e.g. `const volatile int` is a
  // DW_TAG_const_type wrapping a DW_TAG_volatile_type wrapping `int`), so each
  // DIE carries exactly one of const/volatile.
  bool is_const = die.Tag() == DW_TAG_const_type;
  bool is_volatile = die.Tag() == DW_TAG_volatile_type;

  DWARFDIE underlying_die = die.GetAttributeValueAsReferenceDIE(DW_AT_type);
  CompilerType underlying_type;
  if (underlying_die) {
    Type *underlying = die.ResolveTypeUID(underlying_die);
    if (!underlying)
      return nullptr;
    underlying_type = underlying->GetForwardCompilerType();
  }

  CompilerType cv_type;
  {
    clike::Builder ts(m_ts);
    // A missing DW_AT_type means the qualified type is `void` (e.g. the pointee
    // of a `const void *`).
    if (!underlying_type)
      underlying_type = ts.GetVoidType();
    cv_type = ts.CreateCVQualifiedType(underlying_type, is_const, is_volatile);
  }

  std::optional<uint64_t> byte_size =
      llvm::expectedToOptional(cv_type.GetByteSize(nullptr));

  Declaration decl = GetDIEDeclaration(die);
  ConstString empty_name;
  return dwarf->MakeType(die.GetID(), empty_name, byte_size,
                         /*context=*/nullptr, underlying_die.GetID(),
                         Type::eEncodingIsUID, decl, cv_type,
                         Type::ResolveState::Full);
}

TypeSP DWARFASTParserClike::ParseAtomicType(const DWARFDIE &die) {
  SymbolFileDWARF *dwarf = die.GetDWARF();

  // A DW_TAG_atomic_type (`_Atomic(T)`) has the same size, layout and value as
  // its underlying type T. TypeSystemClike doesn't model an atomic qualifier,
  // so treat it transparently as T -- this is enough for value inspection (e.g.
  // a libc++ `std::atomic`'s `__a_value` member is `_Atomic(int)`).
  DWARFDIE underlying_die = die.GetAttributeValueAsReferenceDIE(DW_AT_type);
  CompilerType underlying_type;
  if (underlying_die) {
    Type *underlying = die.ResolveTypeUID(underlying_die);
    if (!underlying)
      return nullptr;
    underlying_type = underlying->GetForwardCompilerType();
  }
  if (!underlying_type) {
    clike::Builder ts(m_ts);
    underlying_type = ts.GetVoidType();
  }

  std::optional<uint64_t> byte_size =
      llvm::expectedToOptional(underlying_type.GetByteSize(nullptr));

  Declaration decl = GetDIEDeclaration(die);
  ConstString empty_name;
  return dwarf->MakeType(die.GetID(), empty_name, byte_size,
                         /*context=*/nullptr, underlying_die.GetID(),
                         Type::eEncodingIsUID, decl, underlying_type,
                         Type::ResolveState::Full);
}

TypeSP DWARFASTParserClike::ParsePtrAuthType(const DWARFDIE &die) {
  SymbolFileDWARF *dwarf = die.GetDWARF();

  // A DW_TAG_LLVM_ptrauth_type wraps a signed pointer (or a typedef of one) and
  // carries the pointer-authentication signing schema.
  DWARFDIE underlying_die = die.GetAttributeValueAsReferenceDIE(DW_AT_type);
  if (!underlying_die)
    return nullptr;
  Type *underlying = die.ResolveTypeUID(underlying_die);
  if (!underlying)
    return nullptr;
  CompilerType underlying_type = underlying->GetForwardCompilerType();

  const unsigned key =
      die.GetAttributeValueAsUnsigned(DW_AT_LLVM_ptrauth_key, 0);
  const bool addr_disc = die.GetAttributeValueAsUnsigned(
                             DW_AT_LLVM_ptrauth_address_discriminated, 0) != 0;
  const unsigned extra = die.GetAttributeValueAsUnsigned(
      DW_AT_LLVM_ptrauth_extra_discriminator, 0);

  CompilerType ptrauth_type;
  {
    clike::Builder ts(m_ts);
    ptrauth_type = ts.CreatePtrAuthType(underlying_type, key, addr_disc, extra);
  }

  std::optional<uint64_t> byte_size =
      llvm::expectedToOptional(ptrauth_type.GetByteSize(nullptr));

  Declaration decl = GetDIEDeclaration(die);
  ConstString empty_name;
  return dwarf->MakeType(die.GetID(), empty_name, byte_size,
                         /*context=*/nullptr, underlying_die.GetID(),
                         Type::eEncodingIsUID, decl, ptrauth_type,
                         Type::ResolveState::Full);
}

TypeSP DWARFASTParserClike::ParseEnum(const DWARFDIE &die) {
  // Like a record (see ParseStructureType), an enum that is only declared
  // inside a DW_TAG_module has its enumerators in the module's DWARF.
  if (die.GetAttributeValueAsUnsigned(DW_AT_declaration, 0))
    if (TypeSP module_def = FindClangModuleDefinitionType(die))
      return module_def;

  SymbolFileDWARF *dwarf = die.GetDWARF();
  ConstString name(GetDIEQualifiedName(die));
  std::optional<uint64_t> byte_size =
      die.GetAttributeValueAsOptionalUnsigned(DW_AT_byte_size);
  bool is_scoped = die.GetAttributeValueAsUnsigned(DW_AT_enum_class, 0) != 0;

  // The enum's underlying integer type, if the producer recorded one.
  DWARFDIE underlying_die = die.GetAttributeValueAsReferenceDIE(DW_AT_type);
  CompilerType underlying_type;
  if (underlying_die) {
    if (Type *underlying = die.ResolveTypeUID(underlying_die))
      underlying_type = underlying->GetForwardCompilerType();
  }

  // An opaque/forward-declared enum carries neither a DW_AT_byte_size nor an
  // underlying type. C enums default to `int`, so fall back to that (mirroring
  // TypeSystemClang) -- otherwise a pointer to such an enum has an unknown-size
  // pointee and can't be dereferenced (e.g. to report "<parent is NULL>").
  if (!byte_size) {
    if (underlying_type)
      byte_size =
          llvm::expectedToOptional(underlying_type.GetByteSize(nullptr));
    if (!byte_size)
      byte_size = 4;
  }

  // An enum always has an integer type backing it (see EnumType), so supply
  // the one C would have chosen when the producer recorded none: a signed
  // integer of the recorded width, or plain `int` when there was no width
  // either. Mirrors DWARFASTParserClang::ParseEnum.
  if (!underlying_type)
    underlying_type = m_ts.GetBuiltinTypeForEncodingAndBitSize(
        lldb::eEncodingSint, *byte_size * 8);

  CompilerType enum_type;
  {
    clike::Builder ts(m_ts);
    // Enumerators are few and cheap, so parse them eagerly here rather than
    // deferring to lazy completion.
    std::vector<clike::Enumerator> enumerators;
    bool is_signed = true;
    underlying_type.IsIntegerType(is_signed);
    for (DWARFDIE child : die.children()) {
      if (child.Tag() != DW_TAG_enumerator)
        continue;
      const char *enumerator_name = child.GetName();
      if (!enumerator_name || !enumerator_name[0])
        continue;
      // The raw 64-bit value carries the two's-complement bits for signed
      // enumerators. Bring it to the width of the enumeration, sign-extending
      // it for signed enumerations that are wider than 64 bits.
      uint64_t value = child.GetAttributeValueAsUnsigned(DW_AT_const_value, 0);
      enumerators.emplace_back(ts.GetIdentifier(enumerator_name),
                               llvm::APInt(*byte_size * 8, value, is_signed,
                                           /*implicitTrunc=*/true));
    }
    enum_type = ts.CreateEnumType(
        BuildTypeDeclContext(die, ts), name.GetStringRef(), byte_size,
        underlying_type, is_scoped, std::move(enumerators),
        GetTypeUnqualifiedName(die, ts));
  }

  Declaration decl = GetDIEDeclaration(die);
  return dwarf->MakeType(die.GetID(), name, byte_size, /*context=*/nullptr,
                         underlying_die.GetID(), Type::eEncodingIsUID, decl,
                         enum_type, Type::ResolveState::Full);
}

TypeSP DWARFASTParserClike::ParseFunctionType(const DWARFDIE &die) {
  SymbolFileDWARF *dwarf = die.GetDWARF();

  // Resolve the return type (a missing DW_AT_type means `void`).
  DWARFDIE return_die = die.GetAttributeValueAsReferenceDIE(DW_AT_type);
  CompilerType return_type;
  if (return_die)
    if (Type *ret = die.ResolveTypeUID(return_die))
      return_type = ret->GetForwardCompilerType();

  // Resolve the parameter types, skipping the implicit object (`this`)
  // parameter (DW_AT_artificial) so a method's signature matches its
  // clang::CXXMethodDecl.
  std::vector<CompilerType> params;
  std::vector<llvm::StringRef> param_names;
  bool is_variadic = false;
  for (DWARFDIE child : die.children()) {
    if (child.Tag() == DW_TAG_formal_parameter) {
      if (child.GetAttributeValueAsUnsigned(DW_AT_artificial, 0))
        continue;
      DWARFDIE param_die = child.GetAttributeValueAsReferenceDIE(DW_AT_type);
      if (param_die)
        if (Type *p = die.ResolveTypeUID(param_die)) {
          params.push_back(p->GetForwardCompilerType());
          // Preserve the parameter's declared name (DW_AT_name) so the
          // synthesized clang ParmVarDecl carries it into diagnostics (e.g.
          // "requires single argument 'x'").
          const char *name = child.GetName();
          param_names.push_back(name ? name : "");
        }
    } else if (child.Tag() == DW_TAG_unspecified_parameters) {
      is_variadic = true;
    }
  }

  // An empty, non-variadic parameter list should be spelled `(void)` rather
  // than `()` when the function is explicitly prototyped (DW_AT_prototyped)
  // and the owning compile unit's language is plain C: in C++ (and
  // Objective-C/Objective-C++, which are never K&R-style) `int foo();`
  // already means an empty prototype, but in C it means "unspecified
  // parameters" (K&R), so `(void)` is needed to say "takes no arguments".
  // Mirrors clang's PrintingPolicy::UseVoidForZeroParams (true iff !CPlusPlus,
  // but clang has a separate ASTContext per language and so never has to
  // reconsider ObjC here); TypeSystemClike instead has one Context shared
  // across languages, so this is decided per-DIE and must explicitly exclude
  // ObjC/ObjC++ via LanguageIsC rather than just negating LanguageIsCPlusPlus.
  // DW_AT_prototyped is looked up with check_elaborating_dies=true (bypassing
  // the DWARFBaseDIE convenience wrapper, which hardcodes it to false) because
  // it commonly lives on an out-of-line DW_AT_specification DIE rather than the
  // DW_TAG_subprogram actually being parsed here (see
  // DWARFASTParserClang::GetObjectParameter for the same pattern).
  DWARFFormValue prototyped_form_value;
  bool is_prototyped = die.GetDIE()->GetAttributeValue(
      die.GetCU(), DW_AT_prototyped, prototyped_form_value,
      /*end_attr_offset_ptr=*/nullptr, /*check_elaborating_dies=*/true);
  bool use_void_for_empty_params =
      !is_variadic && params.empty() && is_prototyped &&
      Language::LanguageIsC(SymbolFileDWARF::GetLanguage(*die.GetCU()));

  CompilerType function_type;
  {
    // An absent return type is `void` -- CreateFunctionType fills that in.
    clike::Builder builder(m_ts);
    function_type =
        builder.CreateFunctionType(return_type, params, is_variadic,
                                   use_void_for_empty_params, param_names);
    // A parameter type that can't be referenced would leave the function
    // with a silently shortened signature, which is worse than having no
    // function type at all (a caller would type-check a call against it).
    if (!function_type)
      return nullptr;
  }

  Declaration decl = GetDIEDeclaration(die);
  ConstString empty_name;
  return dwarf->MakeType(die.GetID(), empty_name, /*byte_size=*/std::nullopt,
                         /*context=*/nullptr, LLDB_INVALID_UID,
                         Type::eEncodingIsUID, decl, function_type,
                         Type::ResolveState::Full);
}

/// The oldest DWARF version TypeSystemClike knows how to read. See
/// IsSupportedDWARFVersion for why older ones are refused rather than
/// approximated.
static constexpr uint16_t kOldestSupportedDWARFVersion = 4;

bool DWARFASTParserClike::IsSupportedDWARFVersion(const DWARFDIE &die) {
  DWARFUnit *unit = die.GetCU();
  if (!unit)
    return false;
  const uint16_t version = unit->GetVersion();
  if (version >= kOldestSupportedDWARFVersion)
    return true;

  SymbolFileDWARF *dwarf = die.GetDWARF();
  ObjectFile *obj_file = dwarf ? dwarf->GetObjectFile() : nullptr;
  if (Module *module = obj_file ? obj_file->GetModule().get() : nullptr) {
    std::call_once(m_unsupported_version_warning, [&] {
      module->ReportWarning(
          "DWARF version {0} is not supported; types from this module will be "
          "missing. Recompile with -gdwarf-{1} or later, or set "
          "symbols.experimental.enable-typesystem-clike to false.",
          version, kOldestSupportedDWARFVersion);
    });
  }
  return false;
}

TypeSP DWARFASTParserClike::ParseTypeFromDWARF(const SymbolContext &sc,
                                               const DWARFDIE &die,
                                               bool *type_is_new_ptr) {
  if (type_is_new_ptr)
    *type_is_new_ptr = false;

  if (!die)
    return nullptr;

  if (!IsSupportedDWARFVersion(die))
    return nullptr;

  SymbolFileDWARF *dwarf = die.GetDWARF();

  // Detect and break cycles, and reuse already-parsed types.
  if (auto [it, inserted] =
          dwarf->GetDIEToType().try_emplace(die.GetDIE(), DIE_IS_BEING_PARSED);
      !inserted) {
    if (it->getSecond() == nullptr || it->getSecond() == DIE_IS_BEING_PARSED)
      return nullptr;
    return it->getSecond()->shared_from_this();
  }

  TypeSP type_sp;
  switch (die.Tag()) {
  case DW_TAG_base_type:
    type_sp = ParseBaseType(die);
    break;
  case DW_TAG_structure_type:
  case DW_TAG_class_type:
  case DW_TAG_union_type:
    type_sp = ParseStructureType(die);
    break;
  case DW_TAG_array_type:
    type_sp = ParseArrayType(die);
    break;
  case DW_TAG_pointer_type:
    type_sp = ParsePointerType(die);
    break;
  case DW_TAG_reference_type:
  case DW_TAG_rvalue_reference_type:
    type_sp = ParseReferenceType(die);
    break;
  case DW_TAG_ptr_to_member_type:
    type_sp = ParsePointerToMemberType(die);
    break;
  case DW_TAG_typedef:
  case DW_TAG_template_alias:
    type_sp = ParseTypedef(die);
    break;
  case DW_TAG_const_type:
  case DW_TAG_volatile_type:
    type_sp = ParseCVQualifiedType(die);
    break;
  case DW_TAG_LLVM_ptrauth_type:
    type_sp = ParsePtrAuthType(die);
    break;
  case DW_TAG_atomic_type:
    type_sp = ParseAtomicType(die);
    break;
  case DW_TAG_enumeration_type:
    type_sp = ParseEnum(die);
    break;
  case DW_TAG_subroutine_type:
  case DW_TAG_subprogram:
    type_sp = ParseFunctionType(die);
    break;
  case DW_TAG_unspecified_type:
    type_sp = ParseUnspecifiedType(die);
    break;
  default:
    break;
  }

  if (type_sp) {
    if (type_is_new_ptr)
      *type_is_new_ptr = true;
    dwarf->GetDIEToType()[die.GetDIE()] = type_sp.get();
  }
  return type_sp;
}

clike::Type *
DWARFASTParserClike::ResolveReferencedType(const DWARFDIE &referencing_die,
                                           const DWARFDIE &type_die) {
  if (!type_die)
    return nullptr;

  // This drives both the DWARF type bookkeeping (SymbolFileDWARF's DIE->type
  // map) and the TypeSystemClike mutation, hence the Builder.
  clike::Builder ts(m_ts);
  Type *resolved = referencing_die.ResolveTypeUID(type_die);
  if (!resolved)
    return nullptr;
  CompilerType forward = resolved->GetForwardCompilerType();
  return TypeSystemClike::GetClikeType(forward.GetOpaqueQualType());
}

/// A virtual base's DW_AT_data_member_location under the Itanium ABI is a
/// location expression of the form
///   DW_OP_dup DW_OP_deref DW_OP_constu N DW_OP_minus DW_OP_deref DW_OP_plus
/// which computes `obj + *(int*)(*(void**)obj - N)`: read the object's vtable
/// pointer, step back N bytes to the slot holding this base's offset, and add
/// that offset to the object address. Recognize exactly that shape and return
/// N, so a live object can be walked to the virtual base at value-inspection
/// time (see TypeSystemClike::GetChildAtIndex). Returns nullopt for
/// any other expression (e.g. a plain constant, or a non-Itanium form), in
/// which case the caller falls back to the constant byte offset.
static std::optional<uint64_t>
ExtractVBaseOffsetOffset(const DWARFDIE &die,
                         const DWARFFormValue &form_value) {
  const uint8_t *block = form_value.BlockData();
  if (!block)
    return std::nullopt;
  const uint64_t block_length = form_value.Unsigned();
  const DWARFDataExtractor &debug_info_data = die.GetData();
  lldb::offset_t block_offset = block - debug_info_data.GetDataStart();
  lldb::offset_t end = block_offset + block_length;

  auto next_op = [&](uint8_t expected) {
    return block_offset < end &&
           debug_info_data.GetU8(&block_offset) == expected;
  };

  if (!next_op(DW_OP_dup) || !next_op(DW_OP_deref))
    return std::nullopt;
  if (block_offset >= end ||
      debug_info_data.GetU8(&block_offset) != DW_OP_constu)
    return std::nullopt;
  uint64_t n = debug_info_data.GetULEB128(&block_offset);
  if (!next_op(DW_OP_minus) || !next_op(DW_OP_deref) || !next_op(DW_OP_plus))
    return std::nullopt;
  // The expression must end here (no trailing opcodes) to match exactly.
  if (block_offset != end)
    return std::nullopt;
  return n;
}

/// A member or nested type of a record DIE, along with the DWARF reference to
/// its type.
struct DWARFASTParserClike::RecordMemberInfo {
  enum class Kind {
    Field,
    Base,
    TemplateType,
    TemplateValue,
    TemplateTemplate,
    NestedType,
    StaticDataMember
  } kind;
  llvm::StringRef name; // Field/nested-type/static-member name; else empty.
  uint64_t byte_offset = 0;
  uint64_t value = 0; // Value of a non-type template argument.
  DWARFDIE referencing_die;
  DWARFDIE type_die;
  uint32_t bit_size = 0; // DW_AT_bit_size of a bitfield member (0 if none).
  // DW_AT_data_bit_offset of a bitfield member, or UINT64_MAX if absent.
  uint64_t data_bit_offset = UINT64_MAX;
  // For a template argument: true if it was defaulted (DW_AT_default_value).
  bool is_default = false;
  // For a base class: true if it is a virtual base (DW_AT_virtuality).
  bool is_virtual = false;
  // For a virtual base: the vtable-pointer-relative byte offset extracted
  // from its DW_AT_data_member_location expression (see BaseClass), if
  // recognized.
  std::optional<uint64_t> vbase_offset_offset = std::nullopt;
  // For a static data member: its DW_AT_const_value, if present.
  std::optional<uint64_t> const_value = std::nullopt;
};

/// The children of a record DIE, as collected by ParseRecordChildren.
struct DWARFASTParserClike::RecordChildren {
  std::vector<RecordMemberInfo> members;
  // If the record starts with an artificial vtable pointer (which we skip as a
  // field, since Clang re-creates it), this holds the bit offset just past it.
  // The unnamed-bitfield gap detection uses it to avoid synthesizing a
  // spurious padding field between the vtable pointer and the first bitfield
  // (mirroring DWARFASTParserClang, where the vptr advances last_field_end).
  uint64_t vtable_ptr_end_bits = 0;
  // True if this record is a polymorphic C++ class: it has an artificial
  // `_vptr$` member (a direct vtable pointer) or a virtual base class. Recorded
  // eagerly here (during completion) so C++ dynamic-type detection does not
  // have to force lazy member-function parsing (see ClassType::IsPolymorphic).
  bool has_vtable = false;
  // True once we see any template-parameter DIE (type/value parameter or a
  // GNU parameter pack), i.e. this record is a class-template instantiation.
  // An instantiation over an *empty* pack (e.g. `TypePack<>`) emits an empty
  // DW_TAG_GNU_template_parameter_pack and no argument DIEs, so it has zero
  // modeled arguments yet must still be recognised as a template so it prints
  // an (empty) `<>` argument list.
  bool is_template = false;
};

/// Compilers omit unnamed bitfields (padding) from DWARF, but LLDB
/// reconstructs them so the gaps between named bitfields are visible when
/// inspecting a value. We track where the previous field ended (in bits) and,
/// whenever a bitfield starts past that point, synthesize a padding member for
/// the hole. This mirrors DWARFASTParserClang's unnamed-bitfield handling.
struct DWARFASTParserClike::FieldLayoutState {
  clike::Type *padding_type = nullptr;
  // State of the previous field, in absolute bits from the start of the record.
  uint64_t last_field_end = 0;
  bool seen_field = false;
  // Whether `last_field_end` is trustworthy. A member whose type has no known
  // size yet (a lazily forward-declared record whose definition lives in
  // another compile unit) tells us nothing about where it ends, so the gap
  // before a following bitfield cannot be computed and no padding member may be
  // synthesized from it -- otherwise the "gap" spans the whole unsized member
  // and we invent a bitfield hundreds of bits wide (which then trips the
  // bit-extraction asserts when the value is printed).
  bool last_field_end_known = true;
  // Whether padding may be synthesized before the first field; see
  // CanPadBeforeFirstField.
  bool can_pad_before_first_field = true;

  // Advance the running field-end used for gap detection. A field with a
  // known end that reaches past everything seen so far makes the running end
  // trustworthy again; an unsized one leaves it unknown.
  void Advance(uint64_t end, bool end_known) {
    if (end > last_field_end || !seen_field) {
      last_field_end = end;
      last_field_end_known = end_known;
    } else if (!end_known) {
      last_field_end_known = false;
    }
    seen_field = true;
  }
};

/// The synthetic padding member is an `int` (matching TypeSystemClang, which
/// uses a signed word-width builtin).
static constexpr uint64_t kPaddingWordWidth = 32;

/// How a record is passed and returned by value according to its
/// DW_AT_calling_convention, or nullopt if it doesn't say.
static std::optional<clike::RecordType::ArgPassingKind>
GetArgPassingKind(const DWARFDIE &die) {
  switch (die.GetAttributeValueAsUnsigned(DW_AT_calling_convention,
                                          llvm::dwarf::DW_CC_normal)) {
  case llvm::dwarf::DW_CC_pass_by_value:
    return clike::RecordType::ArgPassingKind::PassByValue;
  case llvm::dwarf::DW_CC_pass_by_reference:
    return clike::RecordType::ArgPassingKind::CannotPassInRegs;
  default:
    return std::nullopt;
  }
}

void DWARFASTParserClike::ParseDataMember(const DWARFDIE &die,
                                          RecordChildren &children) {
  // Skip the artificial vtable pointer (`_vptr$Class`): Clang re-creates it
  // itself for a polymorphic class, so adding it as a field here would
  // duplicate it and overlap at offset 0 in the record layout.
  if (die.GetAttributeValueAsUnsigned(DW_AT_artificial, 0)) {
    const char *member_name = die.GetName();
    llvm::StringRef member_name_ref(member_name ? member_name : "");
    if (member_name_ref.starts_with("_vptr$") ||
        member_name_ref.starts_with("_vptr.")) {
      // Record where the vtable pointer ends so gap detection does not treat
      // the space it occupies as an unnamed bitfield.
      uint64_t vptr_offset =
          die.GetAttributeValueAsUnsigned(DW_AT_data_member_location, 0);
      children.vtable_ptr_end_bits =
          vptr_offset * 8 + die.GetCU()->GetAddressByteSize() * 8;
      children.has_vtable = true;
      return;
    }
  }
  std::optional<uint64_t> data_member_location =
      die.GetAttributeValueAsOptionalUnsigned(DW_AT_data_member_location);
  std::optional<uint64_t> data_bit_offset =
      die.GetAttributeValueAsOptionalUnsigned(DW_AT_data_bit_offset);
  // A static data member occupies no storage in the object, so it has
  // neither a DW_AT_data_member_location nor a DW_AT_data_bit_offset and
  // (pre-DWARFv5) is marked DW_AT_declaration. Model it as a static data
  // member rather than a field (a field would get a bogus offset of 0 and
  // overlap the real members). DWARFv5 emits static data members as
  // DW_TAG_variable, handled in ParseRecordChildren.
  if (!data_member_location && !data_bit_offset &&
      die.GetAttributeValueAsUnsigned(DW_AT_declaration, 0)) {
    ParseStaticDataMember(die, children.members);
    return;
  }
  children.members.push_back(
      {RecordMemberInfo::Kind::Field, die.GetName(),
       data_member_location.value_or(0),
       /*value=*/0, die, die.GetAttributeValueAsReferenceDIE(DW_AT_type),
       /*bit_size=*/
       static_cast<uint32_t>(
           die.GetAttributeValueAsUnsigned(DW_AT_bit_size, 0)),
       data_bit_offset.value_or(UINT64_MAX)});
}

void DWARFASTParserClike::ParseBaseClass(const DWARFDIE &die,
                                         RecordChildren &children) {
  // A virtual base's DW_AT_data_member_location is a location expression
  // (evaluated against a live object), not a constant, so the byte offset
  // read below is meaningless for it; mark it virtual and let the record
  // layout supply the real offset (mirroring DWARFASTParserClang, which
  // likewise omits a constant offset for virtual bases).
  const bool base_is_virtual =
      die.GetAttributeValueAsUnsigned(DW_AT_virtuality, 0) != 0;
  // For a virtual base, recover the vtable-pointer-relative offset from its
  // location expression so a live object can be walked to it later.
  std::optional<uint64_t> vbase_offset_offset;
  if (base_is_virtual) {
    if (std::optional<DWARFFormValue> loc =
            die.find(DW_AT_data_member_location))
      vbase_offset_offset = ExtractVBaseOffsetOffset(die, *loc);
  }
  children.members.push_back(
      {RecordMemberInfo::Kind::Base, /*name=*/{},
       die.GetAttributeValueAsUnsigned(DW_AT_data_member_location, 0),
       /*value=*/0, die, die.GetAttributeValueAsReferenceDIE(DW_AT_type)});
  children.members.back().is_virtual = base_is_virtual;
  children.members.back().vbase_offset_offset = vbase_offset_offset;
  // A virtual base is reached through the vtable (its offset lives in the
  // vtable), so the class is polymorphic.
  if (base_is_virtual)
    children.has_vtable = true;
}

void DWARFASTParserClike::ParseStaticDataMember(
    const DWARFDIE &die, std::vector<RecordMemberInfo> &members) {
  const char *member_name = die.GetName();
  if (!member_name || !member_name[0])
    return;
  RecordMemberInfo info{RecordMemberInfo::Kind::StaticDataMember,
                        member_name,
                        /*byte_offset=*/0,
                        /*value=*/0,
                        die,
                        die.GetAttributeValueAsReferenceDIE(DW_AT_type)};
  info.const_value = die.GetAttributeValueAsOptionalUnsigned(DW_AT_const_value);
  members.push_back(info);
}

/// Add the template argument described by a DW_TAG_template_{type,value}_-
/// parameter DIE. Shared so it can also be applied to the parameters nested
/// inside a DW_TAG_GNU_template_parameter_pack (a variadic `Ss...`), which the
/// compiler emits as a wrapper DIE around one child per expanded argument.
void DWARFASTParserClike::ParseTemplateParameter(
    const DWARFDIE &param, std::vector<RecordMemberInfo> &members) {
  if (param.Tag() == DW_TAG_template_type_parameter) {
    members.push_back({RecordMemberInfo::Kind::TemplateType, param.GetName(),
                       /*byte_offset=*/0,
                       /*value=*/0, param,
                       param.GetAttributeValueAsReferenceDIE(DW_AT_type)});
  } else if (param.Tag() == DW_TAG_GNU_template_template_param) {
    // A template-template argument (e.g. the `T1` in `C<float, T1>`). It is
    // not a modeled type; only its spelling (DW_AT_GNU_template_name) is kept
    // so the instantiation's name can be reconstructed.
    const char *template_name =
        param.GetAttributeValueAsString(DW_AT_GNU_template_name, nullptr);
    members.push_back({RecordMemberInfo::Kind::TemplateTemplate,
                       llvm::StringRef(template_name ? template_name : ""),
                       /*byte_offset=*/0, /*value=*/0, param, DWARFDIE()});
  } else {
    members.push_back({RecordMemberInfo::Kind::TemplateValue, param.GetName(),
                       /*byte_offset=*/0,
                       param.GetAttributeValueAsUnsigned(DW_AT_const_value, 0),
                       param,
                       param.GetAttributeValueAsReferenceDIE(DW_AT_type)});
  }
  members.back().is_default =
      param.GetAttributeValueAsUnsigned(DW_AT_default_value, 0) != 0;
}

/// Collect the base classes, members and template arguments of the record
/// \p die in declaration order, along with the DWARF reference to each one's
/// type. Only the (heavier) type resolution in ResolveMemberTypes is
/// structured to be spread out; this DWARF traversal is not.
DWARFASTParserClike::RecordChildren
DWARFASTParserClike::ParseRecordChildren(const DWARFDIE &die,
                                         const clike::RecordType &record) {
  RecordChildren children;
  std::vector<RecordMemberInfo> &members = children.members;
  for (DWARFDIE child : die.children()) {
    const dw_tag_t tag = child.Tag();
    if (tag == DW_TAG_inheritance) {
      // Base classes exist on C++ class types; an ObjC interface records its
      // single superclass the same way (integrated via SetObjCSuperClass).
      if (llvm::isa<clike::ClassType, clike::ObjCInterfaceType>(record))
        ParseBaseClass(child, children);
    } else if (tag == DW_TAG_member) {
      ParseDataMember(child, children);
    } else if (tag == DW_TAG_template_type_parameter ||
               tag == DW_TAG_template_value_parameter ||
               tag == DW_TAG_GNU_template_template_param) {
      children.is_template = true;
      ParseTemplateParameter(child, members);
    } else if (tag == DW_TAG_GNU_template_parameter_pack) {
      // A variadic template parameter pack (`Ss...`): each expanded argument is
      // a child DW_TAG_template_{type,value}_parameter (or a template-template
      // parameter). Add them individually so they appear in the reconstructed
      // name (e.g. "FooPack<char, int>" or "C<float, T1>"). The pack itself
      // (even when empty) marks this as a template instantiation.
      children.is_template = true;
      for (DWARFDIE pack_param : child.children())
        if (pack_param.Tag() == DW_TAG_template_type_parameter ||
            pack_param.Tag() == DW_TAG_template_value_parameter ||
            pack_param.Tag() == DW_TAG_GNU_template_template_param)
          ParseTemplateParameter(pack_param, members);
    } else if (tag == DW_TAG_typedef || tag == DW_TAG_template_alias ||
               tag == DW_TAG_structure_type || tag == DW_TAG_class_type ||
               tag == DW_TAG_union_type || tag == DW_TAG_enumeration_type) {
      // A type declared inside this record. Resolving the child DIE itself
      // yields the nested type; data formatters look these up by name (e.g. a
      // container's "__node_pointer"). Skip anonymous ones.
      const char *nested_name = child.GetName();
      if (nested_name && nested_name[0])
        members.push_back({RecordMemberInfo::Kind::NestedType, nested_name,
                           /*byte_offset=*/0, /*value=*/0, die, child});
    } else if (tag == DW_TAG_variable) {
      // A DW_TAG_variable child of a record is a static data member (DWARFv5;
      // pre-DWARFv5 they appear as declaration-only DW_TAG_member, handled
      // in ParseDataMember). It occupies no storage in the object.
      ParseStaticDataMember(child, members);
    }
  }
  return children;
}

std::vector<clike::Type *> DWARFASTParserClike::ResolveMemberTypes(
    llvm::ArrayRef<RecordMemberInfo> members) {
  // Resolve each referenced type. These run inline (deferred) today -- see
  // kMemberResolutionPolicy.
  std::vector<std::future<clike::Type *>> resolved;
  resolved.reserve(members.size());
  for (const RecordMemberInfo &member : members) {
    DWARFDIE referencing_die = member.referencing_die;
    DWARFDIE type_die = member.type_die;
    resolved.push_back(
        std::async(kMemberResolutionPolicy, [this, referencing_die, type_die] {
          return ResolveReferencedType(referencing_die, type_die);
        }));
  }

  // Force each deferred resolution to run, in order.
  std::vector<clike::Type *> member_types(members.size());
  for (size_t i = 0; i < members.size(); ++i)
    member_types[i] = resolved[i].get();
  return member_types;
}

/// A forward-declared/incomplete base doesn't have SetRecordPolymorphic
/// applied yet -- IsPolymorphic() would read the not-yet-populated default of
/// false -- so force completion first (mirroring
/// TypeSystemClike::IsPolymorphicClass, which has the identical requirement).
/// This recurses into CompleteTypeFromDWARF for the base on this same thread
/// (not a worker thread), so it re-enters the Module's recursive_mutex rather
/// than deadlocking on it -- see the launch-policy comment above
/// kMemberResolutionPolicy.
bool DWARFASTParserClike::CompleteAndCheckPolymorphic(clike::Type *base) {
  if (!base)
    return false;
  m_ts.CompleteTypeAssumingWriteLocked(base);
  return base->IsPolymorphic();
}

/// True if any direct base class is itself a polymorphic C++ class -- i.e.
/// this class is dynamic (dynamic_cast-able etc.) because it inherits
/// virtual functions, regardless of whether that base's vtable pointer ends
/// up shared with this record (see HasNearlyEmptyPolymorphicBase).
bool DWARFASTParserClike::InheritsPolymorphicBase(
    llvm::ArrayRef<RecordMemberInfo> members,
    llvm::ArrayRef<clike::Type *> member_types) {
  for (size_t i = 0; i < members.size(); ++i)
    if (members[i].kind == RecordMemberInfo::Kind::Base &&
        CompleteAndCheckPolymorphic(member_types[i]))
      return true;
  return false;
}

/// Recognize an *implicit* vtable pointer: per the Itanium C++ ABI, when
/// this record has no local explicit vtable pointer (no `_vptr$Class` DWARF
/// member was found), it may still implicitly share one with a
/// "nearly empty" direct base (one whose entire footprint IS its vtable
/// pointer, with no data of its own): such a base is selected as the
/// "primary base" and the compiler places its vtable pointer at this
/// record's own offset 0, so clang's debug-info emitter omits this record's
/// own `_vptr$Derived` DWARF member entirely (see
/// CGDebugInfo::CollectVTableInfo). Without accounting for that, LLDB's
/// unnamed-bitfield-gap reconstruction has nothing in its model to
/// explain the leading pointer-width bits, and handing Clang's
/// expression-evaluator codegen a bitfield starting at a non-byte-aligned
/// offset with nothing preceding it trips one of the sibling asserts in
/// CGRecordLayoutBuilder.cpp.
///
/// Deliberately gated on the base being nearly empty (byte size no larger
/// than a pointer): a base with real data of its own (e.g. its own extra
/// fields) can still be selected as primary the same way, but then more
/// than just a vtable pointer's worth of storage at the front of this
/// record is spoken for -- how much exactly depends on where any *other*
/// bases' real data ends, which base-class tail-padding reuse can place
/// earlier than that other base's own full (padded) byte size. Getting that
/// wrong risks synthesizing a bogus padding field that overlaps a real
/// base's storage (a different, worse failure than the one this is fixing).
/// That fuller case is not handled here; nearly-emptiness is exactly the
/// condition under which "the first pointer-width bits, and nothing more or
/// less, are spoken for" is unconditionally true regardless of which base
/// ends up primary or whether it is inherited virtually or non-virtually.
bool DWARFASTParserClike::HasNearlyEmptyPolymorphicBase(
    llvm::ArrayRef<RecordMemberInfo> members,
    llvm::ArrayRef<clike::Type *> member_types, uint64_t ptr_bits) {
  for (size_t i = 0; i < members.size(); ++i) {
    const RecordMemberInfo &member = members[i];
    if (member.kind != RecordMemberInfo::Kind::Base)
      continue;
    clike::Type *base = member_types[i];
    if (!CompleteAndCheckPolymorphic(base))
      continue;
    uint64_t base_bits = base->GetByteSize().value_or(0) * 8;
    if (base_bits == 0 || base_bits > ptr_bits)
      continue;
    return true;
  }
  return false;
}

/// The known-occupied leading prefix of the record, from every direct
/// NON-VIRTUAL base's own fully-known real extent: [byte_offset, byte_offset +
/// byte_size). A non-virtual base's DW_AT_data_member_location is always a
/// real constant offset (unlike a virtual base's, which is a location
/// expression evaluated against a live object -- excluded for that
/// reason), and its own byte_size is that base's complete, standalone size
/// -- the most it could ever occupy as a subobject. Itanium tail-padding
/// reuse can let a *later* member start earlier than this (inside what
/// would otherwise be the base's own trailing alignment padding), but it
/// can never make the base spill past its own declared size -- so
/// `byte_offset + byte_size` is always a safe (never-underestimating)
/// upper bound on that base's real storage, regardless of whether the base
/// is polymorphic, nearly-empty, or has substantial data of its own. This is
/// what a class with two ordinary (ABI "primary" and non-primary),
/// non-nearly-empty polymorphic bases needs -- e.g.
/// `kmodel::Process : public KObject, public Schedulable` (a torture-fuzzer
/// finding, see torture/findings/crash-seed377059235-prog016): neither base
/// is nearly-empty, so the implicit-vtable-pointer seed never fires,
/// but both have their own explicit `_vptr$` DWARF member and a fully known
/// size, so their real extents alone -- no vtable-pointer reasoning
/// whatsoever -- safely explain the leading part of Process's own layout
/// and let the gap before its first bitfield (`ring_`) be filled like any
/// other.
///
/// Bails (returns nullopt) if there is no non-virtual base or any non-virtual
/// base's size can't be determined (an incomplete/lazily-unresolved record):
/// such a base could in principle occupy more than is currently visible, and
/// trusting a too-small anchor risks the exact overlap this whole mechanism
/// exists to avoid. The pre-existing, narrower vtable_ptr_end_bits-only check
/// in CanPadBeforeFirstField remains as a fallback for that case.
std::optional<uint64_t> DWARFASTParserClike::GetBasesExtentInBits(
    llvm::ArrayRef<RecordMemberInfo> members,
    llvm::ArrayRef<clike::Type *> member_types) {
  uint64_t bases_extent_bits = 0;
  bool have_nonvirtual_base = false;
  for (size_t i = 0; i < members.size(); ++i) {
    const RecordMemberInfo &member = members[i];
    if (member.kind != RecordMemberInfo::Kind::Base || member.is_virtual)
      continue;
    clike::Type *base = member_types[i];
    if (base)
      m_ts.CompleteTypeAssumingWriteLocked(base);
    std::optional<uint64_t> base_byte_size =
        base ? base->GetByteSize() : std::nullopt;
    if (!base_byte_size)
      return std::nullopt;
    have_nonvirtual_base = true;
    bases_extent_bits = std::max(bases_extent_bits,
                                 member.byte_offset * 8 + *base_byte_size * 8);
  }
  if (!have_nonvirtual_base)
    return std::nullopt;
  return bases_extent_bits;
}

/// Whether it is safe to synthesize padding to fill the gap immediately
/// before this record's first own field, when this record has one or more
/// bases: true once every non-virtual base's real storage is confirmed to
/// lie entirely within a known extent -- either the general, base-extent
/// -derived one computed by GetBasesExtentInBits (which folds in, and can only
/// enlarge, whatever \p leading_extent_bits already holds from an explicit
/// local `_vptr$` member or the implicit-sharing seed), or, if that
/// couldn't be fully determined for every non-virtual base, the narrower
/// pre-existing check that every non-virtual base's [byte_offset,
/// byte_offset + byte_size) fits inside whatever \p leading_extent_bits was
/// set to by those narrower mechanisms alone. Otherwise a base's own real
/// data could sit anywhere in the apparent "gap" before the first field,
/// and blindly filling that gap with a synthetic padding field would
/// fabricate a field that overlaps that base's storage -- a *worse*
/// failure than the one being avoided here. This is a real,
/// previously-passing case: `DerivedWithVTable` in TestCppBitfields.py has
/// an explicit local vptr immediately followed by a non-empty,
/// non-polymorphic base (`Base`) that has nothing to do with any
/// vtable-pointer sharing at all -- but `Base`'s own real extent covers it
/// exactly, so this still works out safely rather than needing to stay
/// suppressed.
///
/// A virtual base is excluded from both checks: it has no fixed
/// compile-time offset in the leading part of the object -- its real
/// storage is not laid out contiguously with fields the way a non-virtual
/// base's is (see the architecture note on ClangASTGenerator::LayoutRecord
/// omitting virtual bases from base_offsets) -- so it cannot itself
/// explain, or conflict with, a gap in the leading, non-virtual part of the
/// record's layout. (A nearly-empty virtual base used as the Itanium
/// "primary base" is the one exception, already covered by the
/// implicit-sharing seed, which does not distinguish virtual from
/// non-virtual.)
///
/// When neither mechanism can establish an extent (no non-virtual base's
/// size is known here, and \p leading_extent_bits is 0), this conservatively
/// matches the original, unconditional suppression: any base at all means
/// "not safe", exactly as before this whole implicit-vtable-pointer
/// handling existed.
bool DWARFASTParserClike::CanPadBeforeFirstField(
    llvm::ArrayRef<RecordMemberInfo> members,
    llvm::ArrayRef<clike::Type *> member_types, uint64_t &leading_extent_bits) {
  bool have_base = llvm::any_of(members, [](const RecordMemberInfo &member) {
    return member.kind == RecordMemberInfo::Kind::Base;
  });
  if (!have_base)
    return true;
  if (std::optional<uint64_t> bases_extent =
          GetBasesExtentInBits(members, member_types)) {
    leading_extent_bits = std::max(leading_extent_bits, *bases_extent);
    return true;
  }
  if (leading_extent_bits == 0)
    return false;
  for (size_t i = 0; i < members.size(); ++i) {
    const RecordMemberInfo &member = members[i];
    if (member.kind != RecordMemberInfo::Kind::Base || member.is_virtual)
      continue;
    clike::Type *base = member_types[i];
    if (base)
      m_ts.CompleteTypeAssumingWriteLocked(base);
    uint64_t base_bits = base ? base->GetByteSize().value_or(0) * 8 : 0;
    if (member.byte_offset * 8 + base_bits > leading_extent_bits)
      return false;
  }
  return true;
}

/// Fill the gap [gap_start, gap_end) (in bits) in \p record with synthetic
/// unnamed bitfields of type \p padding_type.
static void AddPaddingBitfields(clike::Builder &ts, clike::RecordType &record,
                                clike::Type *padding_type, uint64_t gap_start,
                                uint64_t gap_end) {
  // Emit the padding one storage unit at a time. A gap can be wider than the
  // padding type (several consecutive unnamed bitfields in the source collapse
  // into a single hole here), and a bitfield wider than its own storage unit
  // can neither be laid out nor have its value extracted, so split the hole
  // into word-sized pieces rather than describing it as one huge bitfield.
  for (uint64_t pad_pos = gap_start; pad_pos < gap_end;) {
    uint32_t pad_bit_in_word =
        static_cast<uint32_t>(pad_pos % kPaddingWordWidth);
    uint64_t pad_bits = std::min<uint64_t>(gap_end - pad_pos,
                                           kPaddingWordWidth - pad_bit_in_word);
    ts.AddField(record, ts.GetIdentifier(llvm::StringRef()), padding_type,
                (pad_pos - pad_bit_in_word) / 8,
                static_cast<uint32_t>(pad_bits), pad_bit_in_word);
    pad_pos += pad_bits;
  }
}

void DWARFASTParserClike::AddRecordField(clike::Builder &ts,
                                         clike::RecordType &record,
                                         const RecordMemberInfo &member,
                                         clike::Type &member_type,
                                         FieldLayoutState &layout) {
  // For a bitfield, translate the DWARF bit position into the storage unit's
  // byte offset plus the bit offset within it (mirroring TypeSystemClang and
  // what GetChildAtIndex expects).
  uint64_t byte_offset = member.byte_offset;
  uint32_t bitfield_bit_size = 0;
  uint32_t bitfield_bit_offset = 0;
  // Absolute bit offset/end of this field within the record, used to detect
  // unnamed-bitfield gaps.
  uint64_t abs_bit_offset;
  uint64_t this_bit_size;
  // Whether this field's end (offset + size) is known; see
  // `FieldLayoutState::last_field_end_known`.
  bool this_field_end_known = true;
  const bool is_bitfield = member.bit_size > 0;
  if (is_bitfield) {
    bitfield_bit_size = member.bit_size;
    abs_bit_offset = member.data_bit_offset != UINT64_MAX
                         ? member.data_bit_offset
                         : member.byte_offset * 8;
    this_bit_size = member.bit_size;
    uint64_t storage_bits = member_type.GetByteSize().value_or(0) * 8;
    if (storage_bits) {
      bitfield_bit_offset = abs_bit_offset % storage_bits;
      byte_offset = (abs_bit_offset - bitfield_bit_offset) / 8;
    } else {
      byte_offset = abs_bit_offset / 8;
    }
  } else {
    abs_bit_offset = member.byte_offset * 8;
    std::optional<uint64_t> member_byte_size = member_type.GetByteSize();
    this_bit_size = member_byte_size.value_or(0) * 8;
    this_field_end_known = member_byte_size.has_value();
  }

  // Fill any gap before a bitfield with a synthetic unnamed bitfield.
  if (is_bitfield && layout.padding_type && layout.last_field_end_known) {
    // `gap_start` is simply where the previous field ended: unlike
    // DWARFASTParserClang's ShouldCreateUnnamedBitfield/
    // AddUnnamedBitfieldToRecordTypeIfNeeded (which this used to
    // mirror), there is no need to round a non-bitfield's end up to
    // the next word boundary here to account for "its own trailing
    // alignment padding". Both ends of the potential gap are already
    // exact, DWARF-derived values -- `last_field_end` is the previous
    // field's real (byte_offset/size- or data_bit_offset-derived) end,
    // and `abs_bit_offset` below is this bitfield's real
    // DW_AT_data_bit_offset -- so the true gap is simply their
    // difference, with no alignment assumption needed. Rounding up
    // unconditionally is actively wrong in general: real (Itanium ABI)
    // bitfield packing does not always extend a non-bitfield's padding
    // out to a full word (e.g. a `char` field followed by an unnamed
    // 6-bit bitfield then a named 3-bit bitfield can leave the named
    // bitfield at a non-word-aligned, *non-byte-aligned* offset, with
    // a genuine narrower gap before it) -- rounding past such a real,
    // narrower gap makes this code believe there is nothing to pad,
    // which then feeds Clang's expression-evaluator codegen a
    // self-inconsistent layout (a bitfield run "starting" at a
    // non-byte-aligned offset with no padding before it), tripping
    // `accumulateBitFields`'s "Not at start of char" assert.
    uint64_t gap_start = layout.last_field_end;

    const bool this_is_first_field = !layout.seen_field;
    // Suppress synthesizing padding for the very first field when the record
    // has a base and any base's real storage might not be fully accounted for
    // by the vtable pointer extent (see CanPadBeforeFirstField): a base's own
    // tail might legitimately be reused there and we have no way to know how
    // much of it is free. This does NOT apply once every base's storage is
    // confirmed to lie entirely within the seeded vtable-pointer extent -- in
    // which case the gap past it is a genuine, computable hole and should be
    // filled like any other.
    if (abs_bit_offset > gap_start &&
        !(this_is_first_field && !layout.can_pad_before_first_field))
      AddPaddingBitfields(ts, record, layout.padding_type, gap_start,
                          abs_bit_offset);
  }

  // Intern the member name through the type system's Context so its storage
  // is owned alongside the types (rather than pointing into DWARF data).
  ts.AddField(record, ts.GetIdentifier(member.name), &member_type, byte_offset,
              bitfield_bit_size, bitfield_bit_offset);

  // An unnamed data member (no DW_AT_name, and not an unnamed bitfield) whose
  // type is an unnamed record is an anonymous struct/union: its members are
  // injected into this record's scope. Mark the member's record type so
  // SBType::IsAnonymousType reports it (mirroring clang's
  // RecordDecl::isAnonymousStructOrUnion). A merely unnamed record given a
  // member name (`struct { int x; } m;`) is not anonymous.
  if (!is_bitfield && member.name.empty())
    if (auto *field_record = llvm::dyn_cast<clike::RecordType>(&member_type))
      if (field_record->GetName().GetName().empty())
        ts.SetRecordAnonymousStructOrUnion(*field_record);

  layout.Advance(abs_bit_offset + this_bit_size, this_field_end_known);
}

void DWARFASTParserClike::AddStaticDataMember(clike::Builder &ts,
                                              clike::ClassType &clike_class,
                                              const RecordMemberInfo &member,
                                              clike::Type &member_type) {
  // The linkage name used to resolve the member's runtime address. The
  // declaration DIE usually carries none (the definition, a separate
  // CU-scope DW_TAG_variable, does), in which case clang's mangler
  // reconstructs it from the record's qualified name when building the
  // VarDecl. Pass through any DW_AT_linkage_name the declaration does
  // have.
  const char *mangled = member.referencing_die.GetMangledName(
      /*substitute_name_allowed=*/false);
  // A constant is only folded when it actually fits what the model can
  // hold (see StaticDataMember::const_value, a uint64_t). A wider one --
  // an `__int128` member's DW_AT_const_value, emitted as a 16-byte block
  // -- would otherwise be read as a meaningless 64-bit number and
  // reported as the member's value. Dropping it instead leaves the member
  // with no constant, so it resolves through its runtime address like any
  // other and reports an honest error when there isn't one. Matches
  // TypeSystemClang, which also declines to fold these.
  std::optional<uint64_t> const_value = member.const_value;
  if (const_value) {
    std::optional<uint64_t> byte_size = member_type.Desugar()->GetByteSize();
    if (!byte_size || *byte_size > sizeof(uint64_t))
      const_value = std::nullopt;
  }
  ts.AddStaticDataMember(clike_class, member.name, &member_type,
                         mangled ? mangled : "", const_value);
}

void DWARFASTParserClike::AddRecordMember(clike::Builder &ts,
                                          clike::RecordType &record,
                                          const RecordMemberInfo &member,
                                          clike::Type *member_type,
                                          FieldLayoutState &layout) {
  switch (member.kind) {
  case RecordMemberInfo::Kind::Field:
    if (member_type)
      AddRecordField(ts, record, member, *member_type, layout);
    break;
  case RecordMemberInfo::Kind::Base:
    if (!member_type)
      break;
    // An Objective-C class stores its (single) superclass separately.
    if (auto *objc_interface =
            llvm::dyn_cast<clike::ObjCInterfaceType>(&record))
      ts.SetObjCSuperClass(*objc_interface, member_type);
    else if (auto *clike_class = llvm::dyn_cast<clike::ClassType>(&record))
      ts.AddBaseClass(*clike_class, member_type, member.byte_offset,
                      member.is_virtual, member.vbase_offset_offset);
    break;
  case RecordMemberInfo::Kind::TemplateType:
    // Template arguments, template-template arguments and static data
    // members are C++-only; they only ever appear on a ClassType.
    if (auto *clike_class = llvm::dyn_cast<clike::ClassType>(&record))
      ts.AddTemplateArgument(*clike_class, lldb::eTemplateArgumentKindType,
                             member_type, /*integral_value=*/0,
                             member.is_default);
    break;
  case RecordMemberInfo::Kind::TemplateValue:
    if (auto *clike_class = llvm::dyn_cast<clike::ClassType>(&record))
      ts.AddTemplateArgument(*clike_class, lldb::eTemplateArgumentKindIntegral,
                             member_type, member.value, member.is_default);
    break;
  case RecordMemberInfo::Kind::TemplateTemplate:
    if (auto *clike_class = llvm::dyn_cast<clike::ClassType>(&record))
      ts.AddTemplateTemplateArgument(*clike_class, member.name,
                                     member.is_default);
    break;
  case RecordMemberInfo::Kind::NestedType:
    if (member_type)
      ts.AddNestedType(record, ts.GetIdentifier(member.name), member_type);
    break;
  case RecordMemberInfo::Kind::StaticDataMember:
    if (auto *clike_class = llvm::dyn_cast<clike::ClassType>(&record))
      if (member_type)
        AddStaticDataMember(ts, *clike_class, member, *member_type);
    break;
  }
}

bool DWARFASTParserClike::CompleteTypeFromDWARF(
    const DWARFDIE &die, Type *type, const CompilerType &compiler_type) {
  // Entering here always means TypeSystemClike::GetCompleteType already holds
  // the write lock on this same thread (this is SymbolFile::CompleteType's
  // delegate). Track that with an explicit counter (rather than a recursive
  // lock) so nested completion calls below know to use the lock-free
  // "AssumingWriteLocked" entry points instead of re-entering the public,
  // locking ones.
  ++m_completion_depth;
  llvm::scope_exit depth_guard([&] { --m_completion_depth; });

  if (!die)
    return false;

  if (!IsSupportedDWARFVersion(die))
    return false;

  // A DW_TAG_structure/class/union DIE is always backed by a RecordType.
  clike::Type *clike_type =
      TypeSystemClike::GetClikeType(compiler_type.GetOpaqueQualType());
  if (!clike_type || !clike_type->IsAggregate())
    return false;
  auto *record = static_cast<clike::RecordType *>(clike_type);

  // SymbolFileDWARF::CompleteType falls back to the declaration DIE when it
  // can't find a defining DIE anywhere in the debug info (e.g. a type that is
  // only ever forward declared, like `struct FwdClass;`). Such a DIE still
  // carries DW_AT_declaration and has no members to add, so leave the record
  // incomplete instead of marking a declaration-only record complete. This is
  // what lets SBType::IsTypeComplete correctly report a forward-declared type
  // (or the pointee of a pointer to one) as incomplete.
  if (die.GetAttributeValueAsUnsigned(DW_AT_declaration, 0))
    return false;

  // Remember the DIE that defines this record so that its member functions can
  // be parsed on demand later. Unlike fields and base classes, member functions
  // are not parsed here (they are only needed to call methods from an
  // expression); see CompleteMemberFunctionsFromDWARF.
  m_record_defining_die.insert_or_assign(record, die);

  // Mark complete up front so that a member whose type (indirectly) refers back
  // to this record doesn't recurse forever, and so that a re-entrant completion
  // of the same record bails out here.
  {
    clike::Builder ts(m_ts);
    if (record->IsComplete())
      return true;
    // The record may have been created from a forward-declaration DIE (which
    // carries no DW_AT_byte_size); the definition DIE we are completing against
    // has the real size, so record it now. Without this a record defined in a
    // different compile unit than its forward declaration keeps a null byte
    // size after completion, which breaks dereferencing pointers to it and the
    // expression-parser record layout.
    if (!record->GetByteSize())
      if (std::optional<uint64_t> byte_size =
              die.GetAttributeValueAsOptionalUnsigned(DW_AT_byte_size))
        ts.SetRecordByteSize(*record, *byte_size);
    // An explicit `DW_AT_alignment` (e.g. from `alignas(...)`) cannot be
    // recovered from the size, so record it for GetTypeBitAlign.
    if (std::optional<uint64_t> align =
            die.GetAttributeValueAsOptionalUnsigned(DW_AT_alignment))
      ts.SetRecordExplicitAlignmentInBits(*record, *align * 8);
    ts.SetRecordComplete(*record);

    // DW_AT_calling_convention on the record describes how it is passed and
    // returned by value. Record it so ClangASTGenerator can reproduce the ABI
    // when the expression evaluator calls a function that takes/returns this
    // record by value (e.g. a struct with a non-trivial copy constructor is
    // passed by reference / returned via sret). Mirrors DWARFASTParserClang.
    if (std::optional<clike::RecordType::ArgPassingKind> kind =
            GetArgPassingKind(die))
      ts.SetRecordArgPassingKind(*record, *kind);
  }

  // C++-only information (base classes) is only stored on ClassType.
  auto *clike_class = llvm::dyn_cast<clike::ClassType>(record);

  RecordChildren children = ParseRecordChildren(die, *record);
  std::vector<RecordMemberInfo> &members = children.members;
  std::vector<clike::Type *> member_types = ResolveMemberTypes(members);

  // Integrate the resolved base classes, members and template arguments into
  // the record, in declaration order.
  clike::Builder ts(m_ts);

  // Record whether this is a class-template instantiation (see `is_template`).
  // Only a C++ class can be one, so this is routed through the ClassType.
  if (children.is_template && clike_class)
    ts.SetRecordTemplateInstantiation(*clike_class);

  // Recognize an *implicit* vtable pointer shared with a nearly empty primary
  // base (see HasNearlyEmptyPolymorphicBase).
  if (children.vtable_ptr_end_bits == 0 && clike_class) {
    const uint64_t ptr_bits = die.GetCU()->GetAddressByteSize() * 8;
    if (HasNearlyEmptyPolymorphicBase(members, member_types, ptr_bits)) {
      children.vtable_ptr_end_bits = ptr_bits;
      children.has_vtable = true;
    }
  }

  FieldLayoutState layout;
  // If a vtable pointer was skipped, treat it as the previous (non-bitfield)
  // field so the space it occupies is not mistaken for a gap that needs a
  // synthetic unnamed bitfield.
  layout.last_field_end = children.vtable_ptr_end_bits;
  layout.can_pad_before_first_field =
      CanPadBeforeFirstField(members, member_types, layout.last_field_end);
  layout.padding_type = static_cast<clike::Type *>(
      ts.GetBuiltinType("int", kPaddingWordWidth / 8, lldb::eEncodingSint,
                        lldb::eFormatDecimal)
          .GetOpaqueQualType());

  for (size_t i = 0; i < members.size(); ++i)
    AddRecordMember(ts, *record, members[i], member_types[i], layout);

  // Mark the class polymorphic if it has its own vtable pointer / a virtual
  // base, or if it inherits a vtable from a (direct) polymorphic base --
  // regardless of whether that base's vtable pointer ends up implicitly
  // shared with this record (the narrower condition seeding
  // vtable_ptr_end_bits above). Recorded eagerly so C++ dynamic-type
  // detection (IsPossibleDynamicType) works without forcing lazy
  // member-function parsing (see ClassType::IsPolymorphic).
  if (clike_class) {
    if (!children.has_vtable)
      children.has_vtable = InheritsPolymorphicBase(members, member_types);
    if (children.has_vtable)
      ts.SetRecordPolymorphic(*clike_class);
  }

  return true;
}

void DWARFASTParserClike::CompleteMemberFunctionsFromDWARF(clike::Type &type) {
  // Only a record has member functions.
  auto *record_ptr = llvm::dyn_cast<clike::RecordType>(&type);
  if (!record_ptr)
    return;
  clike::RecordType &record = *record_ptr;

  // Same reentrancy tracking as CompleteTypeFromDWARF: entering here always
  // means TypeSystemClike::CompleteMemberFunctions already holds the write
  // lock on this same thread.
  ++m_completion_depth;
  llvm::scope_exit depth_guard([&] { --m_completion_depth; });

  // Serialize under the type-system lock, matching CompleteTypeFromDWARF. Parse
  // the member functions at most once (parsing again would append duplicates),
  // so mark them parsed up front.
  clike::Builder ts(m_ts);
  if (record.AreMemberFunctionsParsed())
    return;
  ts.SetRecordMemberFunctionsParsed(record);

  // The defining DIE was recorded when the record was completed. If the record
  // wasn't completed from DWARF (e.g. an expression-synthesized record) there
  // is nothing to parse.
  auto die_it = m_record_defining_die.find(&record);
  if (die_it == m_record_defining_die.end())
    return;
  DWARFDIE die = die_it->second;

  // An Objective-C interface's "member functions" are its methods, which are
  // messaged (not called directly). They live in DWARF both as child
  // DW_TAG_subprogram declarations of the class DIE and as standalone
  // definitions (named `+[Class sel:]` / `-[Class sel:]`) reachable through the
  // ObjC-method index. Parse both so the expression parser can type-check and
  // lower a message send.
  if (auto *objc_iface = llvm::dyn_cast<clike::ObjCInterfaceType>(&record)) {
    CompleteObjCMethodsFromDWARF(*objc_iface, die, ts);
    return;
  }

  // Any remaining record with (C++) member functions is a ClassType; a plain C
  // struct has none. Member-function storage lives on ClassType.
  auto *clike_class = llvm::dyn_cast<clike::ClassType>(&record);
  if (!clike_class)
    return;

  // The record's unqualified base name (no template arguments), used to detect
  // constructors: a member subprogram whose unqualified name equals the class
  // name (and which has no return type) is a constructor. A destructor's name
  // begins with `~`. This mirrors how DWARFASTParserClang / TypeSystemClang
  // decide is_constructor / is_destructor.
  llvm::StringRef record_base_name = record.GetUnqualifiedName().GetName();
  if (record_base_name.empty())
    record_base_name = record.GetName().GetName();
  record_base_name =
      record_base_name.take_until([](char c) { return c == '<'; });

  // Member functions: parse the class's DW_TAG_subprogram children so calls
  // like `obj.method()` / `this->method()` can be resolved and JIT-called.
  for (DWARFDIE child : die.children()) {
    if (child.Tag() != DW_TAG_subprogram)
      continue;
    const char *method_name = child.GetName();
    if (!method_name || !method_name[0])
      continue;
    // Skip compiler-generated special members (implicit ctors/etc.), except
    // an implicit destructor. Unlike other implicit special members, every
    // class in a hierarchy that needs a destructor gets its own (distinctly
    // mangled D0/D1/D2) destructor even when it's not user-declared, and
    // when it's virtual it must be modeled as its own CXXMethodDecl so
    // AddOverridesForMethod (ClangASTGenerator.cpp) can link it into the
    // override chain below the base's virtual destructor. Skipping it here
    // (as if it didn't exist) left the chain rooted at the base's destructor
    // in every subobject, which made clang's VTableBuilder treat a diamond's
    // shared virtual-base destructor slot as an unused duplicate in one of
    // the two paths reaching it and assert (MakeUnusedFunction refuses to
    // represent an "unused" destructor) -- see
    // other-bugs/lldb-diamond-vtable-unused-destructor.
    llvm::StringRef name_ref(method_name);
    if (child.GetAttributeValueAsUnsigned(DW_AT_artificial, 0) &&
        !name_ref.starts_with("~"))
      continue;

    Type *func_type = die.ResolveTypeUID(child);
    if (!func_type)
      continue;

    bool is_virtual =
        child.GetAttributeValueAsUnsigned(DW_AT_virtuality, 0) != 0;
    // Ref-qualifier (`&`/`&&`): DWARF encodes the lvalue one via
    // DW_AT_reference and the rvalue one via DW_AT_rvalue_reference. A class
    // can overload on it, so it must be carried through to the synthesized
    // CXXMethodDecl.
    clike::RefQualifier ref_qualifier = clike::RefQualifier::None;
    if (child.GetAttributeValueAsUnsigned(DW_AT_rvalue_reference, 0))
      ref_qualifier = clike::RefQualifier::RValue;
    else if (child.GetAttributeValueAsUnsigned(DW_AT_reference, 0))
      ref_qualifier = clike::RefQualifier::LValue;
    // A non-static method has an artificial `this` parameter; a `const` /
    // `volatile` method has a `this` whose pointee is cv-qualified.
    bool is_static = true;
    bool is_const = false;
    bool is_volatile = false;
    for (DWARFDIE param : child.children()) {
      if (param.Tag() != DW_TAG_formal_parameter ||
          !param.GetAttributeValueAsUnsigned(DW_AT_artificial, 0))
        continue;
      is_static = false;
      if (DWARFDIE this_die = param.GetAttributeValueAsReferenceDIE(DW_AT_type))
        if (Type *this_type = die.ResolveTypeUID(this_die)) {
          CompilerType pointee =
              this_type->GetForwardCompilerType().GetPointeeType();
          // clang CVR bit layout: Const = 0x1, Volatile = 0x4.
          unsigned quals = pointee.GetTypeQualifiers();
          is_const = (quals & 0x1) != 0;
          is_volatile = (quals & 0x4) != 0;
        }
      break;
    }

    const std::string asm_label = MakeFuncAsmLabel(child);
    const char *mangled_name = child.GetMangledName(
        /*substitute_name_allowed=*/false);

    // Classify constructors/destructors so the expression evaluator can build
    // the proper C++ declaration name (`Foo(2)` must resolve to a constructor).
    // A destructor's name begins with `~`; a constructor's unqualified name
    // equals the class's base name (matching how DWARFASTParserClang /
    // TypeSystemClang compare the method name against the record decl name).
    clike::MemberFunctionKind kind = clike::MemberFunctionKind::Method;
    if (name_ref.starts_with("~"))
      kind = clike::MemberFunctionKind::Destructor;
    else if (!record_base_name.empty() && name_ref == record_base_name)
      kind = clike::MemberFunctionKind::Constructor;

    ts.AddMemberFunction(*clike_class, method_name,
                         func_type->GetForwardCompilerType(), asm_label,
                         mangled_name ? mangled_name : "", is_static, is_const,
                         is_volatile, is_virtual, ref_qualifier, kind);
  }
}

void DWARFASTParserClike::CompleteObjCMethodsFromDWARF(
    clike::ObjCInterfaceType &iface, const DWARFDIE &class_die,
    clike::Builder &ts) {
  llvm::StringRef class_name = iface.GetName().GetName();

  // Track which method DIEs we've already added so a method that appears both
  // as a child declaration of the class DIE and as a standalone definition
  // (reachable via the index) is only added once.
  llvm::DenseSet<dw_offset_t> seen;
  // Full ObjC method names (`-[Class sel]`) already added, so a property
  // accessor synthesized below isn't duplicated by an explicit method (or vice
  // versa).
  llvm::StringSet<> seen_names;

  auto add_method = [&](const DWARFDIE &method_die) {
    const char *name = method_die.GetName();
    if (!name || !name[0])
      return;
    std::optional<const ObjCLanguage::ObjCMethodName> objc_name =
        ObjCLanguage::ObjCMethodName::Create(name, /*strict=*/true);
    if (!objc_name)
      return;
    // Only methods of this interface.
    if (objc_name->GetClassName() != class_name)
      return;
    if (!seen.insert(method_die.GetOffset()).second)
      return;

    // The FunctionType parsed from the DIE already strips the artificial
    // self/_cmd parameters (see ParseFunctionType), matching what a
    // clang::ObjCMethodDecl expects (one parameter per selector argument).
    Type *func_type = class_die.ResolveTypeUID(method_die);
    if (!func_type)
      return;

    bool is_variadic = false;
    for (DWARFDIE param : method_die.children())
      if (param.Tag() == DW_TAG_unspecified_parameters)
        is_variadic = true;

    const bool is_direct =
        method_die.GetAttributeValueAsUnsigned(DW_AT_APPLE_objc_direct, 0) != 0;

    const std::string asm_label = MakeFuncAsmLabel(method_die);

    seen_names.insert(name);
    ts.AddObjCMethod(iface, name, func_type->GetForwardCompilerType(),
                     asm_label, objc_name->IsClassMethod(), is_variadic,
                     is_direct);
  };

  // An Objective-C `@property` is recorded as DW_TAG_APPLE_property, not a
  // DW_TAG_subprogram, but the compiler stores the property's *typed* accessor
  // signature here -- e.g. `NSString`'s `length` property is
  // `DW_AT_type -> NSUInteger`. The ObjC runtime's method type-encodings can't
  // preserve such typedef names (`length` encodes as the underlying integer),
  // so synthesize the getter (and, unless read-only, the setter) as methods
  // from the DWARF property to keep the `NSUInteger` sugar for `[obj length]`.
  auto selector_basename = [](const char *n) -> std::string {
    // A getter/setter attribute is usually a bare selector, but may be spelled
    // as a full `-[Class sel]` name; reduce it to the selector.
    if (n && n[0] == '-')
      if (std::optional<const ObjCLanguage::ObjCMethodName> m =
              ObjCLanguage::ObjCMethodName::Create(n, /*strict=*/true))
        return std::string(m->GetSelector());
    return n ? std::string(n) : std::string();
  };
  auto add_accessor = [&](const std::string &selector,
                          CompilerType function_type) {
    if (selector.empty())
      return;
    std::string full = ("-[" + class_name + " " + selector + "]").str();
    if (!seen_names.insert(full).second)
      return;
    ts.AddObjCMethod(iface, full, function_type, /*asm_label=*/"",
                     /*is_class_method=*/false, /*is_variadic=*/false,
                     /*is_direct=*/false);
  };
  auto add_property = [&](const DWARFDIE &prop_die) {
    const char *prop_name =
        prop_die.GetAttributeValueAsString(DW_AT_APPLE_property_name, nullptr);
    if (!prop_name || !prop_name[0])
      return;
    DWARFDIE type_die = prop_die.GetAttributeValueAsReferenceDIE(DW_AT_type);
    Type *prop_type = type_die ? class_die.ResolveTypeUID(type_die) : nullptr;
    if (!prop_type)
      return;
    CompilerType prop_ct = prop_type->GetForwardCompilerType();
    if (!prop_ct)
      return;
    const uint32_t attrs =
        prop_die.GetAttributeValueAsUnsigned(DW_AT_APPLE_property_attribute, 0);

    // Getter: an explicit DW_AT_APPLE_property_getter selector, else the
    // property name.
    std::string getter = selector_basename(prop_die.GetAttributeValueAsString(
        DW_AT_APPLE_property_getter, nullptr));
    if (getter.empty())
      getter = prop_name;
    add_accessor(getter,
                 ts.CreateFunctionType(prop_ct, {}, /*is_variadic=*/false));

    // Setter (unless read-only): an explicit DW_AT_APPLE_property_setter
    // selector, else `set<Name>:`.
    if (!(attrs & DW_APPLE_PROPERTY_readonly)) {
      std::string setter = selector_basename(prop_die.GetAttributeValueAsString(
          DW_AT_APPLE_property_setter, nullptr));
      if (setter.empty())
        setter = (llvm::Twine("set") +
                  llvm::Twine(char(std::toupper(prop_name[0]))) +
                  (prop_name + 1) + ":")
                     .str();
      if (CompilerType setter_ft = ts.CreateFunctionType(
              ts.GetVoidType(), {prop_ct}, /*is_variadic=*/false))
        add_accessor(setter, setter_ft);
    }
  };

  // Method declarations that are children of the class DIE.
  for (DWARFDIE child : class_die.children())
    if (child.Tag() == DW_TAG_subprogram)
      add_method(child);

  // Standalone method definitions (and declarations in other CUs) reachable
  // through the ObjC-method index (mirrors DWARFASTParserClang, which calls
  // dwarf->GetObjCMethods to find every `+[Class sel]` / `-[Class sel]` DIE).
  if (SymbolFileDWARF *dwarf = class_die.GetDWARF())
    dwarf->GetObjCMethods(ConstString(class_name), [&](DWARFDIE method_die) {
      add_method(method_die);
      return IterationAction::Continue;
    });

  // Property accessors (DW_TAG_APPLE_property children of the class DIE).
  for (DWARFDIE child : class_die.children())
    if (child.Tag() == DW_TAG_APPLE_property)
      add_property(child);
}
