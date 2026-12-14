//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "DWARFASTParserClike.h"

#include "ClikeDWARFUtils.h"
#include "ClikeDeclContext.h"
#include "ClikeRecordParser.h"

#include "Plugins/SymbolFile/DWARF/DWARFASTParser.h"
#include "Plugins/SymbolFile/DWARF/DWARFDIE.h"
#include "Plugins/SymbolFile/DWARF/DWARFDeclContext.h"
#include "Plugins/SymbolFile/DWARF/DWARFDefines.h"
#include "Plugins/SymbolFile/DWARF/DWARFFormValue.h"
#include "Plugins/SymbolFile/DWARF/DWARFUnit.h"
#include "Plugins/SymbolFile/DWARF/SymbolFileDWARF.h"
#include "Plugins/SymbolFile/DWARF/SymbolFileDWARFDebugMap.h"

#include "Plugins/TypeSystem/Clike/Builder.h"
#include "Plugins/TypeSystem/Clike/C/CVQualifiedType.h"
#include "Plugins/TypeSystem/Clike/C/EnumType.h"
#include "Plugins/TypeSystem/Clike/C/TypedefType.h"
#include "Plugins/TypeSystem/Clike/Cpp/ClassType.h"
#include "Plugins/TypeSystem/Clike/Cpp/Namespace.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Core/Declaration.h"
#include "lldb/Core/Mangled.h"
#include "lldb/Core/Module.h"
#include "lldb/Expression/DWARFExpressionList.h"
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
#include "llvm/ADT/SmallVector.h"
#include "llvm/DebugInfo/DWARF/DWARFTypePrinter.h"

#include <vector>

using namespace lldb;
using namespace lldb_private;
using namespace lldb_private::plugin::dwarf;
using namespace llvm::dwarf;
using namespace lldb_private::plugin::dwarf::clike_dwarf;

char DWARFASTParserClike::ID;

DWARFASTParserClike::DWARFASTParserClike(TypeSystemClike &ts)
    : m_ts(ts),
      m_record_parser(std::make_unique<ClikeRecordParser>(*this, ts)) {}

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
             name && llvm::StringRef(name) != "main") {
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

/// Map a DWARF DW_AT_encoding value to a display format. Only a fallback for
/// base types that don't match a builtin; char and bool share the integer
/// encodings, so they are distinguished here.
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

TypeSP DWARFASTParserClike::ParseBaseType(const DWARFDIE &die) {
  SymbolFileDWARF *dwarf = die.GetDWARF();
  llvm::StringRef name(die.GetName());
  // Mirror DWARFASTParserClang, which maps the DWARF `_Float16` base type onto
  // clang's half type, whose canonical spelling is `__fp16`. This keeps both
  // the type name and reconstructed template-argument display names consistent
  // with TypeSystemClang.
  if (name == "_Float16")
    name = "__fp16";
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
      dw_ate == DW_ATE_lo_user && name.contains("complex");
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
    return dwarf->MakeType(die.GetID(), name.str(), byte_size,
                           /*context=*/nullptr, LLDB_INVALID_UID,
                           Type::eEncodingIsUID, decl, complex_type,
                           Type::ResolveState::Full);
  }

  // Map this base type onto the matching canonical builtin type, falling back
  // to a bespoke type (using the format derived above) if it is not one of the
  // enumerated builtins.
  CompilerType compiler_type =
      clike::Builder(m_ts).GetBuiltinType(name, byte_size, encoding, format);

  Declaration decl = GetDIEDeclaration(die);
  return dwarf->MakeType(
      die.GetID(), name.str(), byte_size, /*context=*/nullptr, LLDB_INVALID_UID,
      Type::eEncodingIsUID, decl, compiler_type, Type::ResolveState::Full);
}

TypeSP DWARFASTParserClike::ParseUnspecifiedType(const DWARFDIE &die) {
  // The only DW_TAG_unspecified_type LLDB models is `std::nullptr_t`
  // (a.k.a. `decltype(nullptr)`), which Clang emits with that name and no
  // DW_AT_type. Map it onto the canonical nullptr_t builtin.
  SymbolFileDWARF *dwarf = die.GetDWARF();
  llvm::StringRef name(die.GetName());
  if (name != "decltype(nullptr)" && name != "std::nullptr_t" &&
      name != "nullptr_t")
    return nullptr;

  const uint64_t ptr_size = m_ts.GetPointerByteSize();
  clike::Builder builder(m_ts);
  CompilerType compiler_type = builder.GetBuiltinType(
      "decltype(nullptr)", ptr_size, lldb::eEncodingUint, lldb::eFormatHex);
  Declaration decl = GetDIEDeclaration(die);
  return dwarf->MakeType(die.GetID(), name.str(), ptr_size, /*context=*/nullptr,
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

ConstString
DWARFASTParserClike::ConstructDemangledNameFromDWARF(const DWARFDIE &die) {
  // Build the name straight from DWARF as TypeSystemClike can't use clang decl
  // contexts. The DWARF decl context's qualified name prefixes top-level names
  // with "::" (e.g. "::foo"), as expected for a demangled function name.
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
        if (GetThisPointeeQualifiers(child) & 0x1)
          is_const = true;
        break;
      }
      std::string type_name;
      if (Type *param_type = die.ResolveTypeUID(param_type_die))
        type_name = param_type->GetForwardCompilerType().GetTypeName();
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

CompilerDeclContext
DWARFASTParserClike::GetDeclContextForUIDFromDWARF(const DWARFDIE &die) {
  // For a function or a block in it this is the scope of the function body.
  // For a namespace DIE this is the namespace itself; for any other entity it
  // is the enclosing namespace.
  clike::Builder builder(m_ts);
  DWARFDIE function = die;
  while (function && function.Tag() == DW_TAG_lexical_block)
    function = function.GetParent();
  if (function && (function.Tag() == DW_TAG_subprogram ||
                   function.Tag() == DW_TAG_inlined_subroutine)) {
    const clike::FunctionScope &scope = BuildFunctionScope(function, builder);
    std::lock_guard<std::mutex> guard(m_function_scope_die_mutex);
    m_function_scope_die.insert_or_assign(&scope, function);
    return m_ts.GetCompilerDeclContext(&scope);
  }
  const clike::Namespace *ns = (die.Tag() == DW_TAG_namespace ||
                                die.Tag() == DW_TAG_imported_declaration)
                                   ? BuildNamespaceForDIE(die, builder)
                                   : BuildDeclNamespace(die, builder);
  return m_ts.GetCompilerDeclContext(ns);
}

CompilerDeclContext
DWARFASTParserClike::GetDeclContextContainingUIDFromDWARF(const DWARFDIE &die) {
  // The containing context of a DIE is the innermost enclosing namespace. A
  // null chain means the global namespace, which has no valid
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
  // Walk innermost-first up to the compile unit. File-scope directives are
  // needed too: the unscoped global variable lookup ignores variables in named
  // namespaces, so it wouldn't find `N::x` for a bare `x`.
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

/// The scope that DeclContextFindDeclByName treats as a level of its search,
/// i.e. null for the global scope.
static const clike::DeclarationContext *
GetLookupLevel(const clike::DeclarationContext *ctx) {
  return llvm::isa_and_nonnull<clike::GlobalScope>(ctx) ? nullptr : ctx;
}

/// The innermost scope enclosing both \p a and \p b, or null.
static const clike::DeclarationContext *
GetCommonAncestor(const clike::DeclarationContext *a,
                  const clike::DeclarationContext *b) {
  llvm::SmallPtrSet<const clike::DeclarationContext *, 8> b_scopes;
  for (; b; b = GetLookupLevel(b->GetParent()))
    b_scopes.insert(b);
  for (; a; a = GetLookupLevel(a->GetParent()))
    if (b_scopes.contains(a))
      return a;
  return nullptr;
}

static bool IsTypeDeclTag(dw_tag_t tag) {
  switch (tag) {
  case DW_TAG_structure_type:
  case DW_TAG_class_type:
  case DW_TAG_union_type:
  case DW_TAG_enumeration_type:
  case DW_TAG_typedef:
    return true;
  default:
    return false;
  }
}

/// The declarations found in one level of DeclContextFindDeclByName's search.
/// Like in TypeSystemClang, a type found under several names (e.g.
/// `typedef struct TD {} TD;`) is only reported once.
struct DWARFASTParserClike::FoundDecls {
  TypeSystemClike &ts;
  CompilerContextKind kinds;
  std::vector<CompilerDecl> decls;
  llvm::SmallPtrSet<const void *, 4> seen;

  void AddNamespace(const clike::Namespace &ns) {
    if ((kinds & CompilerContextKind::Namespace) ==
        CompilerContextKind::Invalid)
      return;
    if (seen.insert(&ns).second)
      decls.push_back(ts.GetCompilerDecl(&ns));
  }

  void AddType(const CompilerType &compiler_type) {
    if (compiler_type.GetTypeSystem().GetSharedPointer().get() != &ts)
      return;
    const clike::Type *type =
        TypeSystemClike::GetClikeType(compiler_type.GetOpaqueQualType());
    if (!type || (TypeSystemClike::GetDeclKind(*type) & kinds) ==
                     CompilerContextKind::Invalid)
      return;
    if (seen.insert(type->Desugar()).second)
      decls.push_back(ts.GetCompilerDecl(type));
  }
};

void DWARFASTParserClike::LookupDeclsInScope(
    const clike::DeclarationContext *scope, llvm::StringRef name,
    FoundDecls &found) {
  SymbolFile *sym_file = m_ts.GetSymbolFile();
  if (!sym_file)
    return;
  // The DWARF index can't look up the types declared in a function by the
  // function's scope.
  if (llvm::isa_and_nonnull<clike::FunctionScope>(scope))
    return;

  if (!scope || llvm::isa<clike::Namespace>(scope)) {
    CompilerDeclContext ns_ctx = sym_file->FindNamespace(
        ConstString(name), m_ts.GetCompilerDeclContext(scope),
        /*only_root_namespaces=*/!scope);
    const auto *ns = ns_ctx.GetTypeSystem() == &m_ts
                         ? llvm::dyn_cast_or_null<clike::Namespace>(
                               TypeSystemClike::GetDeclarationContext(
                                   ns_ctx.GetOpaqueDeclContext()))
                         : nullptr;
    if (ns && ns->GetParent() == scope)
      found.AddNamespace(*ns);
  }

  const CompilerContextKind type_kinds =
      found.kinds &
      (CompilerContextKind::ClassOrStruct | CompilerContextKind::Union |
       CompilerContextKind::Enum | CompilerContextKind::Typedef);
  if (type_kinds == CompilerContextKind::Invalid)
    return;
  std::vector<CompilerContext> context;
  {
    auto read_lock = m_ts.LockForRead();
    context = TypeSystemClike::GetCompilerContextOf(scope);
  }
  context.emplace_back(type_kinds, ConstString(name));
  TypeQuery query(context, TypeQueryOptions::e_exact_match);
  TypeResults results;
  sym_file->FindTypes(query, results);
  results.GetTypeMap().ForEach([&](const lldb::TypeSP &type_sp) {
    found.AddType(type_sp->GetForwardCompilerType());
    return true;
  });
}

/// The namespaces nominated by `using namespace` directives, keyed by the
/// scope whose lookup they join: the innermost one enclosing both the directive
/// and the namespace. Also the `using` declarations, keyed by the scope they
/// are in.
struct DWARFASTParserClike::UsingDecls {
  std::vector<std::pair<const clike::DeclarationContext *,
                        const clike::DeclarationContext *>>
      nominated;
  std::vector<std::pair<const clike::DeclarationContext *, DWARFDIE>>
      using_decls;
};

void DWARFASTParserClike::CollectUsingDecls(
    const clike::DeclarationContext *ctx, const DWARFDIE &function,
    UsingDecls &usings) {
  clike::Builder builder(m_ts);
  std::vector<std::pair<const clike::DeclarationContext *, DWARFDIE>> scopes;
  scopes.emplace_back(ctx, function);
  // The lexical scopes of the definition and the semantic scopes of its
  // declaration (they differ for an out-of-line member function).
  for (DWARFDIE start : {function, GetFunctionDeclarationDIE(function)}) {
    for (DWARFDIE parent = start.GetParent(); parent;
         parent = parent.GetParent()) {
      if (parent.Tag() == DW_TAG_namespace) {
        scopes.emplace_back(BuildNamespaceForDIE(parent, builder), parent);
      } else if (parent.Tag() == DW_TAG_compile_unit ||
                 parent.Tag() == DW_TAG_partial_unit) {
        scopes.emplace_back(nullptr, parent);
        break;
      }
    }
  }
  llvm::DenseSet<lldb::user_id_t> visited;
  for (auto [level, scope_die] : scopes) {
    if (!visited.insert(scope_die.GetID()).second)
      continue;
    for (DWARFDIE child : scope_die.children()) {
      if (child.Tag() == DW_TAG_imported_declaration) {
        usings.using_decls.emplace_back(level, child);
        continue;
      }
      if (child.Tag() != DW_TAG_imported_module)
        continue;
      if (const clike::Namespace *ns = BuildNamespaceForDIE(
              child.GetAttributeValueAsReferenceDIE(DW_AT_import), builder))
        usings.nominated.emplace_back(GetCommonAncestor(ns, level), ns);
    }
  }
}

void DWARFASTParserClike::LookupUsingDeclaration(const DWARFDIE &using_die,
                                                 llvm::StringRef name,
                                                 FoundDecls &found) {
  DWARFDIE imported = using_die.GetAttributeValueAsReferenceDIE(DW_AT_import);
  const char *decl_name =
      using_die.GetName() ? using_die.GetName() : imported.GetName();
  if (!imported || !decl_name || name != decl_name)
    return;
  if (ResolveNamespaceAliasDIE(imported)) {
    clike::Builder builder(m_ts);
    found.AddNamespace(*BuildNamespaceForDIE(imported, builder));
    return;
  }
  if (!IsTypeDeclTag(imported.Tag()))
    return;
  if (Type *type = imported.ResolveTypeUID(imported))
    found.AddType(type->GetForwardCompilerType());
}

std::vector<CompilerDecl> DWARFASTParserClike::FindDeclsByName(
    const clike::DeclarationContext *ctx, llvm::StringRef name,
    bool ignore_using_decls, CompilerContextKind kinds) {
  if (name.empty())
    return {};
  // Only namespaces and types are modeled as declarations here.
  if (kinds == CompilerContextKind::Invalid)
    kinds = CompilerContextKind::Namespace |
            CompilerContextKind::ClassOrStruct | CompilerContextKind::Union |
            CompilerContextKind::Enum | CompilerContextKind::Typedef;
  ctx = GetLookupLevel(ctx);

  DWARFDIE function;
  if (const auto *scope = llvm::dyn_cast_or_null<clike::FunctionScope>(ctx)) {
    std::lock_guard<std::mutex> guard(m_function_scope_die_mutex);
    function = m_function_scope_die.lookup(scope);
  }
  // Only the `using` directives and declarations in the function itself and
  // its enclosing namespaces are known, not the ones in nested blocks.
  UsingDecls usings;
  if (function && !ignore_using_decls)
    CollectUsingDecls(ctx, function, usings);

  // Search the scopes from the innermost outwards and stop at the first that
  // declares the name.
  for (const clike::DeclarationContext *level = ctx;;
       level = GetLookupLevel(level->GetParent())) {
    FoundDecls found{m_ts, kinds, {}, {}};
    LookupDeclsInScope(level, name, found);
    for (auto [nominating_level, ns] : usings.nominated)
      if (nominating_level == level)
        LookupDeclsInScope(ns, name, found);
    for (auto [decl_level, using_die] : usings.using_decls)
      if (decl_level == level)
        LookupUsingDeclaration(using_die, name, found);
    if (!found.decls.empty())
      return std::move(found.decls);
    if (!level)
      return {};
  }
}

CompilerType DWARFASTParserClike::GetOwningClassForFunctionFromDWARF(
    const DWARFDIE &function_die) {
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

/// If \p die is nested in a DW_TAG_module, return the type it names in the
/// external module/PCH DWARF (a record/enum definition or a typedef), or null.
/// The type stays owned by the module's TypeSystemClike and its lazily parsed
/// parts (e.g. record members) are parsed from the module's DWARF.
TypeSP DWARFASTParserClike::FindClangModuleDefinitionType(const DWARFDIE &die) {
  DWARFDIE module_die = GetContainingClangModuleDIE(die);
  if (!module_die)
    return TypeSP();

  SymbolFileDWARF *dwarf = die.GetDWARF();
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

  return pcm_type_sp;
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
      // The outermost array remembers its DIE so a variable-length bound can
      // be re-resolved later. DW_AT_GNU_vector marks a vector type (e.g.
      // `float __attribute__((ext_vector_type(4)))`).
      const bool outermost = i == 0;
      array_type = ts.CreateArrayType(
          array_type, dimensions[i], /*is_vector=*/outermost && is_vector,
          outermost ? die.GetID() : LLDB_INVALID_UID);
    }
  }

  std::optional<uint64_t> byte_size =
      llvm::expectedToOptional(array_type.GetByteSize(nullptr));

  Declaration decl = GetDIEDeclaration(die);
  return dwarf->MakeType(die.GetID(), /*name=*/"", byte_size,
                         /*context=*/nullptr, element_die.GetID(),
                         Type::eEncodingIsUID, decl, array_type,
                         Type::ResolveState::Full);
}

CompilerType DWARFASTParserClike::ParseBlockFunctionType(const DWARFDIE &die) {
  // An Apple "blocks" pointer points at a compiler-generated literal struct
  // (marked with DW_AT_APPLE_block) that contains a `__FuncPtr` member: a
  // pointer to the block's invoke function. Follow that member to recover the
  // block's function type.
  if (!die.GetAttributeValueAsUnsigned(DW_AT_APPLE_block, 0))
    return CompilerType();

  for (DWARFDIE child : die.children()) {
    if (child.Tag() != DW_TAG_member)
      continue;
    llvm::StringRef member_name =
        child.GetAttributeValueAsString(DW_AT_name, "");
    if (member_name != "__FuncPtr")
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
  return dwarf->MakeType(die.GetID(), /*name=*/"", byte_size,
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
  return dwarf->MakeType(die.GetID(), /*name=*/"", byte_size,
                         /*context=*/nullptr, pointee_die.GetID(),
                         Type::eEncodingIsUID, decl, reference_type,
                         Type::ResolveState::Full);
}

TypeSP DWARFASTParserClike::ParsePointerToMemberType(const DWARFDIE &die) {
  SymbolFileDWARF *dwarf = die.GetDWARF();

  // The size is ABI-defined and clang doesn't reliably emit DW_AT_byte_size
  // here, so it is computed from the type instead.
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
  return dwarf->MakeType(die.GetID(), /*name=*/"", byte_size,
                         /*context=*/nullptr, pointee_die.GetID(),
                         Type::eEncodingIsUID, decl, member_pointer_type,
                         Type::ResolveState::Full);
}

TypeSP DWARFASTParserClike::ParseTypedef(const DWARFDIE &die) {
  SymbolFileDWARF *dwarf = die.GetDWARF();
  std::string name = GetDIEQualifiedName(die);

  // Debug info only forward-declares the pointee records of the ObjC `id`,
  // `Class` and `SEL` typedefs, so map them onto the builtin types whose
  // pointees are complete (empty) records and can be dereferenced.
  if (Language::LanguageIsObjC(SymbolFileDWARF::GetLanguage(*die.GetCU())) &&
      !name.empty()) {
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
        ts.CreateTypedefType(BuildTypeDeclContext(die, ts),
                             GetDIEUnqualifiedName(die), underlying_type);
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
  return dwarf->MakeType(die.GetID(), /*name=*/"", byte_size,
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
  return dwarf->MakeType(die.GetID(), /*name=*/"", byte_size,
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
  return dwarf->MakeType(die.GetID(), /*name=*/"", byte_size,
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
  std::string name = GetDIEQualifiedName(die);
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
      llvm::APInt value(*byte_size * 8, 0);
      if (std::optional<DWARFFormValue> form_value =
              child.find(DW_AT_const_value))
        value = ExtractConstValue(*form_value, *byte_size * 8, is_signed);
      enumerators.emplace_back(ts.GetIdentifier(enumerator_name),
                               std::move(value));
    }
    enum_type = ts.CreateEnumType(
        BuildTypeDeclContext(die, ts), GetDIEUnqualifiedName(die), byte_size,
        underlying_type, is_scoped, std::move(enumerators));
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
  // parameter (DW_AT_artificial).
  std::vector<CompilerType> params;
  std::vector<llvm::StringRef> param_names;
  bool is_variadic = false;
  for (DWARFDIE child : die.children()) {
    if (child.Tag() == DW_TAG_formal_parameter) {
      if (child.GetAttributeValueAsUnsigned(DW_AT_artificial, 0))
        continue;
      // An unresolvable parameter type stays invalid, so CreateFunctionType
      // refuses the signature below.
      CompilerType param_type;
      if (DWARFDIE param_die =
              child.GetAttributeValueAsReferenceDIE(DW_AT_type))
        if (Type *p = die.ResolveTypeUID(param_die))
          param_type = p->GetForwardCompilerType();
      params.push_back(param_type);
      const char *name = child.GetName();
      param_names.push_back(name ? name : "");
    } else if (child.Tag() == DW_TAG_unspecified_parameters) {
      is_variadic = true;
    }
  }

  // In C, unlike C++/ObjC, `()` means unspecified parameters, so a prototyped
  // function with no parameters is spelled `(void)`. DW_AT_prototyped often
  // lives on the DW_AT_specification DIE, hence check_elaborating_dies.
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
  return dwarf->MakeType(die.GetID(), /*name=*/"", /*byte_size=*/std::nullopt,
                         /*context=*/nullptr, LLDB_INVALID_UID,
                         Type::eEncodingIsUID, decl, function_type,
                         Type::ResolveState::Full);
}

/// The oldest DWARF version TypeSystemClike supports. DWARF <4 encodes a few
/// language features such a bitfields in a way that would make a DWARF 4/5
/// parser produce wrong output, so reject them.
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
          "missing. Recompile with -gdwarf-{1} or later.",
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
    type_sp = m_record_parser->ParseStructureType(die);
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

  Type *resolved = referencing_die.ResolveTypeUID(type_die);
  if (!resolved)
    return nullptr;
  CompilerType forward = resolved->GetForwardCompilerType();
  return TypeSystemClike::GetClikeType(forward.GetOpaqueQualType());
}

bool DWARFASTParserClike::CompleteTypeFromDWARF(
    const DWARFDIE &die, Type *type, const CompilerType &compiler_type) {
  return m_record_parser->CompleteTypeFromDWARF(die, type, compiler_type);
}

void DWARFASTParserClike::CompleteMemberFunctionsFromDWARF(clike::Type &type) {
  m_record_parser->CompleteMemberFunctionsFromDWARF(type);
}
