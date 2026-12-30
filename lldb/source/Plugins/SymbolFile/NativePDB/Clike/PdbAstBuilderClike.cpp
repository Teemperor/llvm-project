//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "PdbAstBuilderClike.h"

#include "Plugins/Language/CPlusPlus/MSVCUndecoratedNameParser.h"
#include "Plugins/SymbolFile/NativePDB/PdbIndex.h"
#include "Plugins/SymbolFile/NativePDB/PdbRecordLayout.h"
#include "Plugins/SymbolFile/NativePDB/PdbUtil.h"
#include "Plugins/SymbolFile/NativePDB/SymbolFileNativePDB.h"
#include "Plugins/TypeSystem/Clike/Builder.h"
#include "Plugins/TypeSystem/Clike/C/FunctionType.h"
#include "Plugins/TypeSystem/Clike/Cpp/ClassType.h"
#include "Plugins/TypeSystem/Clike/Cpp/Namespace.h"
#include "Plugins/TypeSystem/Clike/FunctionScope.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"
#include "lldb/Symbol/Block.h"
#include "lldb/Utility/LLDBLog.h"
#include "lldb/Utility/Log.h"
#include "lldb/Utility/Stream.h"

#include "llvm/DebugInfo/CodeView/CVTypeVisitor.h"
#include "llvm/DebugInfo/CodeView/Formatters.h"
#include "llvm/DebugInfo/CodeView/RecordName.h"
#include "llvm/DebugInfo/CodeView/SymbolDeserializer.h"
#include "llvm/DebugInfo/CodeView/TypeDeserializer.h"
#include "llvm/DebugInfo/CodeView/TypeVisitorCallbacks.h"
#include "llvm/DebugInfo/PDB/Native/GlobalsStream.h"
#include "llvm/DebugInfo/PDB/Native/TpiStream.h"
#include "llvm/Demangle/MicrosoftDemangle.h"

#include <optional>
#include <string_view>

using namespace lldb_private;
using namespace lldb_private::npdb;
using namespace llvm::codeview;
using namespace llvm::pdb;

template <typename RecordT>
static std::optional<RecordT> Deserialize(const CVType &cvt, TypeIndex ti) {
  RecordT record(static_cast<TypeRecordKind>(cvt.kind()));
  if (llvm::Error err = TypeDeserializer::deserializeAs<RecordT>(
          const_cast<CVType &>(cvt), record)) {
    LLDB_LOG_ERROR(GetLog(LLDBLog::Symbols), std::move(err),
                   "Failed to deserialize type record {1}: {0}", ti);
    return std::nullopt;
  }
  return record;
}

static bool
AnyScopesHaveTemplateParams(llvm::ArrayRef<llvm::ms_demangle::Node *> scopes) {
  for (llvm::ms_demangle::Node *n : scopes) {
    auto *idn = static_cast<llvm::ms_demangle::IdentifierNode *>(n);
    if (idn->TemplateParams)
      return true;
  }
  return false;
}

/// True if \p scope is the scope of a function in a demangled unique name.
static bool IsFunctionScopeNode(llvm::ms_demangle::Node *scope) {
  std::string name = scope->toString();
  return llvm::StringRef(name).starts_with("`") &&
         !IsAnonymousNamespaceName(name);
}

static std::optional<clike::CallingConvention>
TranslateCallingConvention(CallingConvention cc) {
  switch (cc) {
  case CallingConvention::NearC:
  case CallingConvention::FarC:
    return clike::CallingConvention::C;
  case CallingConvention::NearPascal:
  case CallingConvention::FarPascal:
    return clike::CallingConvention::X86Pascal;
  case CallingConvention::NearFast:
  case CallingConvention::FarFast:
    return clike::CallingConvention::X86FastCall;
  case CallingConvention::NearStdCall:
  case CallingConvention::FarStdCall:
    return clike::CallingConvention::X86StdCall;
  case CallingConvention::ThisCall:
    return clike::CallingConvention::X86ThisCall;
  case CallingConvention::NearVector:
    return clike::CallingConvention::X86VectorCall;
  default:
    return std::nullopt;
  }
}

static clike::Type *GetClikeType(const CompilerType &ct) {
  return TypeSystemClike::GetClikeType(ct.GetOpaqueQualType());
}

char PdbAstBuilderClike::ID;

std::unique_ptr<PdbAstBuilder>
PdbAstBuilderClike::CreateInstance(TypeSystem &type_system) {
  if (auto *ts = llvm::dyn_cast<TypeSystemClike>(&type_system))
    return std::make_unique<PdbAstBuilderClike>(*ts);
  return nullptr;
}

PdbAstBuilderClike::PdbAstBuilderClike(TypeSystemClike &ts) : m_ts(ts) {
  ts.SetParser(*this);
}

PdbAstBuilderClike::~PdbAstBuilderClike() = default;

SymbolFileNativePDB &PdbAstBuilderClike::GetPdb() {
  return *static_cast<SymbolFileNativePDB *>(
      m_ts.GetSymbolFile()->GetBackingSymbolFile());
}

PdbIndex &PdbAstBuilderClike::GetIndex() { return GetPdb().GetIndex(); }

CompilerDeclContext PdbAstBuilderClike::ToCompilerDeclContext(
    const clike::DeclarationContext *ctx) {
  // The global scope has no valid CompilerDeclContext.
  if (ctx && llvm::isa<clike::GlobalScope>(ctx))
    ctx = nullptr;
  return m_ts.GetCompilerDeclContext(ctx);
}

CompilerType PdbAstBuilderClike::GetOrCreateType(PdbTypeSymId type) {
  if (type.index.isNoneType())
    return {};

  lldb::user_id_t uid = toOpaqueUid(type);
  if (auto it = m_uid_to_type.find(uid); it != m_uid_to_type.end())
    return it->second;

  // A forward declaration maps to the type of its definition.
  PdbTypeSymId best_type = GetBestPossibleDecl(type, GetIndex());
  CompilerType ct = best_type.index != type.index ? GetOrCreateType(best_type)
                                                  : CreateType(type);
  if (ct)
    m_uid_to_type[uid] = ct;
  return ct;
}

clike::RecordType *PdbAstBuilderClike::GetOrCreateRecordType(TypeIndex ti) {
  CompilerType ct = GetOrCreateType(ti);
  if (!ct)
    return nullptr;
  return llvm::dyn_cast<clike::RecordType>(GetClikeType(ct));
}

CompilerType PdbAstBuilderClike::CreateType(PdbTypeSymId type) {
  if (type.index.isSimple())
    return CreateSimpleType(type.index);

  TypeIndex ti = type.index;
  CVType cvt = GetIndex().tpi().getType(ti);
  switch (cvt.kind()) {
  case LF_MODIFIER:
    if (auto record = Deserialize<ModifierRecord>(cvt, ti))
      return CreateModifierType(*record);
    return {};
  case LF_POINTER:
    if (auto record = Deserialize<PointerRecord>(cvt, ti))
      return CreatePointerType(*record);
    return {};
  case LF_ARRAY:
    if (auto record = Deserialize<ArrayRecord>(cvt, ti))
      return CreateArrayType(*record);
    return {};
  case LF_ALIAS:
    if (auto record = Deserialize<AliasRecord>(cvt, ti))
      return CreateAliasType(*record);
    return {};
  case LF_PROCEDURE:
    if (auto record = Deserialize<ProcedureRecord>(cvt, ti))
      return CreateFunctionType(record->ArgumentList, record->ReturnType,
                                record->CallConv);
    return {};
  case LF_MFUNCTION:
    if (auto record = Deserialize<MemberFunctionRecord>(cvt, ti))
      return CreateFunctionType(record->ArgumentList, record->ReturnType,
                                record->CallConv);
    return {};
  default:
    break;
  }

  if (IsTagRecord(cvt)) {
    CVTagRecord tag = CVTagRecord::create(cvt);
    if (tag.kind() == CVTagRecord::Enum)
      return CreateEnumType(type, tag.asEnum());
    return CreateRecordType(type, tag);
  }
  return {};
}

CompilerType PdbAstBuilderClike::CreateSimpleType(TypeIndex ti) {
  clike::Builder builder(m_ts);
  if (ti == TypeIndex::NullptrT())
    return builder.GetBasicType(lldb::eBasicTypeNullPtr);

  if (ti.getSimpleMode() != SimpleTypeMode::Direct) {
    CompilerType direct_type = GetOrCreateType(ti.makeDirect());
    if (!direct_type)
      return {};
    return builder.CreatePointerType(direct_type);
  }

  switch (ti.getSimpleKind()) {
  case SimpleTypeKind::Float16:
    return builder.GetBuiltinType("_Float16", 2, lldb::eEncodingIEEE754,
                                  lldb::eFormatFloat);
  case SimpleTypeKind::Float128:
    return builder.GetBuiltinType("__float128", 16, lldb::eEncodingIEEE754,
                                  lldb::eFormatFloat);
  case SimpleTypeKind::Complex32:
  case SimpleTypeKind::Complex32PartialPrecision:
    return builder.CreateComplexType(
        builder.GetBasicType(lldb::eBasicTypeFloat));
  case SimpleTypeKind::Complex64:
    return builder.CreateComplexType(
        builder.GetBasicType(lldb::eBasicTypeDouble));
  case SimpleTypeKind::Complex80:
    return builder.CreateComplexType(
        builder.GetBasicType(lldb::eBasicTypeLongDouble));
  default:
    return builder.GetBasicType(
        GetCompilerTypeForSimpleKind(ti.getSimpleKind()));
  }
}

CompilerType
PdbAstBuilderClike::CreatePointerType(const PointerRecord &pointer) {
  // Null for pointers to LF_VTSHAPE records, which aren't modeled.
  CompilerType pointee_type = GetOrCreateType(pointer.ReferentType);
  if (!pointee_type)
    return {};

  clike::Builder builder(m_ts);
  if (pointer.isPointerToMember()) {
    CompilerType class_type =
        GetOrCreateType(pointer.getMemberInfo().ContainingType);
    if (!class_type)
      return {};
    // The size depends on the inheritance model of the class.
    return builder.CreateMemberPointerType(pointee_type, class_type,
                                           pointer.getSize());
  }

  CompilerType pointer_type;
  switch (pointer.getMode()) {
  case PointerMode::LValueReference:
    pointer_type = builder.CreateReferenceType(pointee_type, false);
    break;
  case PointerMode::RValueReference:
    pointer_type = builder.CreateReferenceType(pointee_type, true);
    break;
  default:
    pointer_type = builder.CreatePointerType(pointee_type);
    break;
  }

  if (pointer.isConst() || pointer.isVolatile())
    pointer_type = builder.CreateCVQualifiedType(
        pointer_type, pointer.isConst(), pointer.isVolatile());
  return pointer_type;
}

CompilerType
PdbAstBuilderClike::CreateModifierType(const ModifierRecord &modifier) {
  CompilerType unmodified_type = GetOrCreateType(modifier.ModifiedType);
  if (!unmodified_type)
    return {};

  bool is_const =
      (modifier.Modifiers & ModifierOptions::Const) != ModifierOptions::None;
  bool is_volatile =
      (modifier.Modifiers & ModifierOptions::Volatile) != ModifierOptions::None;
  if (!is_const && !is_volatile)
    return unmodified_type;
  return clike::Builder(m_ts).CreateCVQualifiedType(unmodified_type, is_const,
                                                    is_volatile);
}

CompilerType PdbAstBuilderClike::CreateArrayType(const ArrayRecord &array) {
  CompilerType element_type = GetOrCreateType(array.ElementType);
  uint64_t element_size = GetSizeOfType({array.ElementType}, GetIndex().tpi());
  if (!element_type || element_size == 0)
    return {};
  return clike::Builder(m_ts).CreateArrayType(element_type,
                                              array.Size / element_size);
}

CompilerType PdbAstBuilderClike::CreateAliasType(const AliasRecord &alias) {
  auto [scope, uname] = CreateDeclInfoForUndecoratedName(alias.Name);
  CompilerType underlying_type = GetOrCreateType(alias.UnderlyingType);
  if (!underlying_type || !scope)
    return {};
  return clike::Builder(m_ts).CreateTypedefType(*scope, uname, underlying_type);
}

CompilerType PdbAstBuilderClike::CreateEnumType(PdbTypeSymId id,
                                                const EnumRecord &record) {
  auto [scope, uname] = CreateDeclInfoForType(record, id.index);
  if (!scope)
    return {};

  CompilerType underlying_type = GetOrCreateType(GetEnumUnderlyingType(record));
  if (!underlying_type)
    return {};
  std::optional<uint64_t> byte_size =
      GetClikeType(underlying_type)->GetByteSize();
  if (!byte_size)
    return {};

  clike::Builder builder(m_ts);
  std::vector<clike::Enumerator> enumerators;
  if (!record.isForwardRef()) {
    struct Visitor : public TypeVisitorCallbacks {
      Visitor(clike::Builder &builder, unsigned bit_width,
              std::vector<clike::Enumerator> &enumerators)
          : builder(builder), bit_width(bit_width), enumerators(enumerators) {}

      llvm::Error visitKnownMember(CVMemberRecord &cvr,
                                   EnumeratorRecord &enumerator) override {
        // MSVC encodes unsigned 64-bit values as signed (ULONGLONG_MAX as -1),
        // so the value is only meaningful at the width of the enum.
        enumerators.emplace_back(
            builder.GetIdentifier(DropNameScope(enumerator.getName())),
            enumerator.Value.extOrTrunc(bit_width));
        return llvm::Error::success();
      }

      clike::Builder &builder;
      unsigned bit_width;
      std::vector<clike::Enumerator> &enumerators;
    };

    CVType field_list_cvt = GetIndex().tpi().getType(record.FieldList);
    if (auto field_list =
            Deserialize<FieldListRecord>(field_list_cvt, record.FieldList)) {
      Visitor visitor(builder, *byte_size * 8, enumerators);
      if (llvm::Error err = visitMemberRecordStream(field_list->Data, visitor))
        LLDB_LOG_ERROR(GetLog(LLDBLog::Symbols), std::move(err),
                       "Failed to parse the enumerators of {1}: {0}", id.index);
    }
  }

  return builder.CreateEnumType(*scope, uname, byte_size, underlying_type,
                                /*is_scoped=*/false, std::move(enumerators));
}

CompilerType PdbAstBuilderClike::CreateRecordType(PdbTypeSymId id,
                                                  const CVTagRecord &record) {
  auto [scope, uname] = CreateDeclInfoForType(record.asTag(), id.index);
  if (!scope)
    return {};

  bool is_union = record.kind() == CVTagRecord::Union;
  std::optional<uint64_t> byte_size;
  if (!record.asTag().isForwardRef())
    byte_size =
        is_union ? record.asUnion().getSize() : record.asClass().getSize();

  // CodeView doesn't say whether a record is from C or C++, so every record
  // is a C++ class.
  CompilerType ct = clike::Builder(m_ts).CreateRecordType(
      *scope, uname, byte_size, /*is_cpp_class=*/true, is_union,
      /*is_class_keyword=*/record.kind() == CVTagRecord::Class);
  m_record_to_id[llvm::cast<clike::RecordType>(GetClikeType(ct))] = id;
  return ct;
}

CompilerType
PdbAstBuilderClike::CreateFunctionType(TypeIndex args_type_idx,
                                       TypeIndex return_type_idx,
                                       CallingConvention calling_convention) {
  std::optional<clike::CallingConvention> cc =
      TranslateCallingConvention(calling_convention);
  if (!cc)
    return {};

  CVType args_cvt = GetIndex().tpi().getType(args_type_idx);
  auto args = Deserialize<ArgListRecord>(args_cvt, args_type_idx);
  if (!args)
    return {};

  // A C variadic function has a trailing "none" argument.
  llvm::ArrayRef<TypeIndex> arg_indices = args->ArgIndices;
  bool is_variadic = !arg_indices.empty() && arg_indices.back().isNoneType();
  if (is_variadic)
    arg_indices = arg_indices.drop_back();

  std::vector<CompilerType> arg_types;
  arg_types.reserve(arg_indices.size());
  for (TypeIndex arg_index : arg_indices) {
    CompilerType arg_type = GetOrCreateType(arg_index);
    if (!arg_type)
      return {};
    arg_types.push_back(arg_type);
  }

  CompilerType return_type = GetOrCreateType(return_type_idx);
  if (!return_type)
    return {};
  return clike::Builder(m_ts).CreateFunctionType(
      return_type, arg_types, is_variadic, /*use_void_for_empty_params=*/false,
      /*param_names=*/{}, *cc);
}

PdbAstBuilderClike::DeclInfo
PdbAstBuilderClike::CreateDeclInfoForType(const TagRecord &record,
                                          TypeIndex ti) {
  if (!record.hasUniqueName())
    return CreateDeclInfoForUndecoratedName(record.Name);

  llvm::ms_demangle::Demangler demangler;
  std::string_view sv(record.UniqueName.begin(), record.UniqueName.size());
  llvm::ms_demangle::TagTypeNode *ttn = demangler.parseTagUniqueName(sv);
  if (demangler.Error)
    return CreateDeclInfoForUndecoratedName(record.Name);

  llvm::ms_demangle::IdentifierNode *idn =
      ttn->QualifiedName->getUnqualifiedIdentifier();
  std::string uname = idn->toString(llvm::ms_demangle::OF_NoTagSpecifier);

  llvm::ms_demangle::NodeArrayNode *name_components =
      ttn->QualifiedName->Components;
  llvm::ArrayRef<llvm::ms_demangle::Node *> scopes(name_components->Nodes,
                                                   name_components->Count - 1);

  clike::Builder builder(m_ts);
  // A nested type has a parent type in the debug info, which is its scope.
  if (std::optional<TypeIndex> parent_index = GetPdb().GetParentType(ti)) {
    clike::RecordType *parent = GetOrCreateRecordType(*parent_index);
    if (!parent)
      return {nullptr, ""};
    return {parent, uname};
  }

  // Otherwise the scopes are namespaces. If one of them has template
  // parameters, it is a class the debug info doesn't describe as the parent
  // (llvm.org/pr39607). Use the fully qualified name at global scope then, as
  // a namespace of that name would be wrong.
  if (AnyScopesHaveTemplateParams(scopes))
    return {&builder.GetGlobalScope(), std::string(record.Name)};

  // A type declared in a function has a scope like "`int __cdecl f(void)'::`2'"
  // in its unique name, and the qualified name of the function as the scope in
  // its name.
  if (llvm::any_of(scopes, IsFunctionScopeNode)) {
    MSVCUndecoratedNameParser parser(record.Name);
    llvm::ArrayRef<MSVCUndecoratedNameSpecifier> specs = parser.GetSpecifiers();
    if (specs.size() > 1)
      if (const clike::DeclarationContext *function_scope =
              FindFunctionScope(specs.drop_back().back().GetFullName()))
        return {function_scope, uname};
  }

  const clike::Namespace *ns = nullptr;
  for (llvm::ms_demangle::Node *scope : scopes) {
    auto *nii = static_cast<llvm::ms_demangle::NamedIdentifierNode *>(scope);
    ns = &GetOrCreateNamespace(nii->toString(), ns);
  }
  if (!ns)
    return {&builder.GetGlobalScope(), uname};
  return {ns, uname};
}

PdbAstBuilderClike::DeclInfo
PdbAstBuilderClike::CreateDeclInfoForUndecoratedName(llvm::StringRef name) {
  MSVCUndecoratedNameParser parser(name);
  llvm::ArrayRef<MSVCUndecoratedNameSpecifier> specs = parser.GetSpecifiers();

  clike::Builder builder(m_ts);
  llvm::StringRef uname = specs.back().GetBaseName();
  specs = specs.drop_back();
  if (specs.empty())
    return {&builder.GetGlobalScope(), std::string(name)};

  // The scope might be a class.
  llvm::StringRef scope_name = specs.back().GetFullName();
  for (TypeIndex ti :
       llvm::reverse(GetIndex().tpi().findRecordsByName(scope_name)))
    if (clike::RecordType *record = GetOrCreateRecordType(ti))
      return {record, std::string(uname)};

  const clike::Namespace *ns = nullptr;
  for (const MSVCUndecoratedNameSpecifier &spec : specs)
    ns = &GetOrCreateNamespace(spec.GetBaseName(), ns);
  return {ns, std::string(uname)};
}

const clike::Namespace &
PdbAstBuilderClike::GetOrCreateNamespace(llvm::StringRef name,
                                         const clike::Namespace *parent) {
  const clike::Namespace &ns = clike::Builder(m_ts).GetNamespace(
      IsAnonymousNamespaceName(name) ? "" : name, parent, /*is_inline=*/false);
  m_known_namespaces.insert(&ns);
  m_child_namespaces[parent].insert(&ns);
  return ns;
}

const clike::DeclarationContext *
PdbAstBuilderClike::GetDeclContextForFunction(PdbCompilandSymId func_id) {
  CVSymbol sym = GetIndex().ReadSymbolRecord(func_id);
  llvm::StringRef name = getSymbolName(sym);

  // A method is declared in the class of its LF_MFUNCTION type.
  std::optional<PdbTypeSymId> func_type = GetFunctionType(sym);
  if (func_type && name.contains("::")) {
    TypeIndex ti = func_type->index;
    if (func_type->is_ipi) {
      // The LF_FUNC_ID or LF_MFUNC_ID of an S_INLINESITE.
      std::optional<CVType> id_cvt = GetIndex().ipi().tryGetType(ti);
      if (id_cvt && id_cvt->kind() == LF_MFUNC_ID) {
        if (auto record = Deserialize<MemberFuncIdRecord>(*id_cvt, ti))
          if (clike::RecordType *cls = GetOrCreateRecordType(record->ClassType))
            return cls;
      }
    } else if (std::optional<CVType> cvt = GetIndex().tpi().tryGetType(ti);
               cvt && cvt->kind() == LF_MFUNCTION) {
      if (auto record = Deserialize<MemberFunctionRecord>(*cvt, ti))
        if (clike::RecordType *cls = GetOrCreateRecordType(record->ClassType))
          return cls;
    }
  }
  return CreateDeclInfoForUndecoratedName(name).first;
}

const clike::DeclarationContext *
PdbAstBuilderClike::GetFunctionScope(PdbCompilandSymId id) {
  // Blocks are part of the scope of their function.
  PdbIndex &index = GetIndex();
  CVSymbol sym = index.ReadSymbolRecord(id);
  while (sym.kind() == S_BLOCK32) {
    std::optional<PdbCompilandSymId> parent = GetPdb().FindSymbolScope(id);
    if (!parent)
      return nullptr;
    id = *parent;
    sym = index.ReadSymbolRecord(id);
  }

  // The scope is named like the function, including its parameter types.
  std::string name;
  TypeIndex func_type;
  switch (sym.kind()) {
  case S_GPROC32:
  case S_LPROC32:
    name = DropNameScope(getSymbolName(sym)).str();
    if (std::optional<PdbTypeSymId> type = GetFunctionType(sym))
      func_type = type->index;
    break;
  case S_INLINESITE: {
    // The name is in the LF_FUNC_ID or LF_MFUNC_ID of the inlinee.
    std::optional<PdbTypeSymId> func_id = GetFunctionType(sym);
    std::optional<CVType> id_cvt =
        func_id ? index.ipi().tryGetType(func_id->index) : std::nullopt;
    if (!id_cvt)
      return nullptr;
    if (id_cvt->kind() == LF_FUNC_ID) {
      if (auto record = Deserialize<FuncIdRecord>(*id_cvt, func_id->index)) {
        name = record->Name.str();
        func_type = record->FunctionType;
      }
    } else if (id_cvt->kind() == LF_MFUNC_ID) {
      if (auto record =
              Deserialize<MemberFuncIdRecord>(*id_cvt, func_id->index)) {
        name = record->Name.str();
        func_type = record->FunctionType;
      }
    }
    break;
  }
  default:
    return nullptr;
  }

  llvm::raw_string_ostream os(name);
  os << '(';
  CompilerType func_ct = GetOrCreateType(func_type);
  if (auto *func =
          func_ct ? llvm::dyn_cast<clike::FunctionType>(GetClikeType(func_ct))
                  : nullptr) {
    llvm::ListSeparator sep;
    for (uint32_t i = 0, e = func->GetNumParameters(); i != e; ++i)
      os << sep << func->GetParameterAtIndex(i)->GetName();
    if (func->IsVariadic())
      os << sep << "...";
  }
  os << ')';
  return &clike::Builder(m_ts).GetFunctionScope(name,
                                                GetDeclContextForFunction(id));
}

const clike::DeclarationContext *
PdbAstBuilderClike::FindFunctionScope(llvm::StringRef qualified_name) {
  PdbIndex &index = GetIndex();
  if (index.globals().getGlobalsTable().HashRecords.empty())
    return nullptr;
  for (const auto &[offset, sym] :
       index.globals().findRecordsByName(qualified_name, index.symrecords())) {
    if (sym.kind() != S_PROCREF && sym.kind() != S_LPROCREF)
      continue;
    ProcRefSym ref{sym.kind()};
    if (llvm::Error err = SymbolDeserializer::deserializeAs<ProcRefSym>(
            const_cast<CVSymbol &>(sym), ref)) {
      llvm::consumeError(std::move(err));
      continue;
    }
    index.compilands().GetOrCreateCompiland(ref.modi());
    return GetFunctionScope(PdbCompilandSymId{ref.modi(), ref.SymOffset});
  }
  return nullptr;
}

const clike::DeclarationContext *
PdbAstBuilderClike::GetParentScope(PdbSymUid uid) {
  PdbIndex &index = GetIndex();
  switch (uid.kind()) {
  case PdbSymUidKind::CompilandSym: {
    if (std::optional<PdbCompilandSymId> scope =
            GetPdb().FindSymbolScope(uid.asCompilandSym()))
      return GetFunctionScope(*scope);
    return GetDeclContextForFunction(uid.asCompilandSym());
  }
  case PdbSymUidKind::Type: {
    if (std::optional<TypeIndex> parent =
            GetPdb().GetParentType(uid.asTypeSym().index))
      return GetOrCreateRecordType(*parent);
    return nullptr;
  }
  case PdbSymUidKind::GlobalSym: {
    CVSymbol global = index.ReadSymbolRecord(uid.asGlobalSym());
    switch (global.kind()) {
    case S_GDATA32:
    case S_LDATA32:
    case S_CONSTANT:
    case S_UDT:
      return CreateDeclInfoForUndecoratedName(getSymbolName(global)).first;
    case S_PROCREF:
    case S_LPROCREF: {
      ProcRefSym ref{global.kind()};
      if (llvm::Error err =
              SymbolDeserializer::deserializeAs<ProcRefSym>(global, ref)) {
        LLDB_LOG_ERROR(GetLog(LLDBLog::Symbols), std::move(err),
                       "Failed to deserialize {1} as ProcRef: {0}",
                       uid.asGlobalSym());
        return nullptr;
      }
      return GetParentScope(PdbCompilandSymId{ref.modi(), ref.SymOffset});
    }
    default:
      return nullptr;
    }
  }
  default:
    return nullptr;
  }
}

CompilerDecl PdbAstBuilderClike::GetOrCreateDeclForUid(PdbSymUid uid) {
  return {};
}

CompilerDeclContext
PdbAstBuilderClike::GetOrCreateDeclContextForUid(PdbSymUid uid) {
  // A function or a block in it is the scope of the function body. Anything
  // else is in its enclosing namespace.
  if (uid.kind() == PdbSymUidKind::CompilandSym &&
      uid.asCompilandSym().offset != 0) {
    CVSymbol sym = GetIndex().ReadSymbolRecord(uid.asCompilandSym());
    switch (sym.kind()) {
    case S_GPROC32:
    case S_LPROC32:
    case S_BLOCK32:
    case S_INLINESITE:
      return ToCompilerDeclContext(GetFunctionScope(uid.asCompilandSym()));
    default:
      break;
    }
  }
  return GetParentDeclContext(uid);
}

CompilerDeclContext PdbAstBuilderClike::GetParentDeclContext(PdbSymUid uid) {
  return ToCompilerDeclContext(
      clike::GetEnclosingNamespace(GetParentScope(uid)));
}

CompilerType PdbAstBuilderClike::GetOrCreateTypedefType(PdbGlobalSymId id) {
  lldb::user_id_t uid = toOpaqueUid(id);
  if (auto it = m_uid_to_type.find(uid); it != m_uid_to_type.end())
    return it->second;

  CVSymbol sym = GetIndex().ReadSymbolRecord(id);
  if (sym.kind() != S_UDT)
    return {};
  llvm::Expected<UDTSym> udt = SymbolDeserializer::deserializeAs<UDTSym>(sym);
  if (!udt) {
    LLDB_LOG_ERROR(GetLog(LLDBLog::Symbols), udt.takeError(),
                   "Failed to deserialize {1} as UDT: {0}", id);
    return {};
  }

  const clike::DeclarationContext *scope =
      CreateDeclInfoForUndecoratedName(udt->Name).first;
  CompilerType underlying_type = GetOrCreateType(udt->Type);
  if (!underlying_type || !scope)
    return {};

  CompilerType ct = clike::Builder(m_ts).CreateTypedefType(
      *scope, DropNameScope(udt->Name), underlying_type);
  if (ct)
    m_uid_to_type[uid] = ct;
  return ct;
}

namespace {
/// Fills in a record from its LF_FIELDLIST. Member functions are parsed
/// lazily by PdbAstBuilderClike::CompleteMemberFunctions.
class RecordCompleter : public TypeVisitorCallbacks {
public:
  RecordCompleter(TypeSystemClike &ts, clike::RecordType &record,
                  llvm::StringRef pdb_name, PdbIndex &index,
                  llvm::function_ref<CompilerType(TypeIndex)> get_type,
                  llvm::function_ref<bool(clike::RecordType &)> complete_record)
      : m_record(record), m_class(llvm::dyn_cast<clike::ClassType>(&record)),
        m_pdb_name(pdb_name), m_index(index), m_get_type(get_type),
        m_complete_record(complete_record), m_builder(ts) {
    m_layout.record.kind = record.IsUnion() ? PdbRecordLayout::Member::Union
                                            : PdbRecordLayout::Member::Struct;
  }

  llvm::Error visitMemberEnd(CVMemberRecord &cvr) override {
    ++m_member_index;
    return llvm::Error::success();
  }

  llvm::Error visitKnownMember(CVMemberRecord &cvr,
                               BaseClassRecord &base) override {
    AddBase(base.Type, base.getBaseOffset(), /*vbase_location=*/std::nullopt);
    return llvm::Error::success();
  }

  llvm::Error visitKnownMember(CVMemberRecord &cvr,
                               VirtualBaseClassRecord &base) override {
    m_is_dynamic = true;
    // An LF_IVBCLASS is an indirect virtual base, which a direct base
    // describes as LF_VBCLASS.
    if (cvr.Kind == LF_VBCLASS)
      AddBase(base.BaseType, /*byte_offset=*/0,
              clike::MSVBaseLocation{base.VBPtrOffset,
                                     static_cast<uint32_t>(base.VTableIndex)});
    return llvm::Error::success();
  }

  llvm::Error visitKnownMember(CVMemberRecord &cvr,
                               VFPtrRecord &vfptr) override {
    m_is_dynamic = true;
    return llvm::Error::success();
  }

  llvm::Error visitKnownMember(CVMemberRecord &cvr,
                               StaticDataMemberRecord &member) override;

  llvm::Error visitKnownMember(CVMemberRecord &cvr,
                               NestedTypeRecord &nested) override;

  llvm::Error visitKnownMember(CVMemberRecord &cvr,
                               DataMemberRecord &member) override;

  /// Add the collected bases and fields to the record.
  void Finish(bool has_vtable);

private:
  void AddBase(TypeIndex ti, uint64_t byte_offset,
               std::optional<clike::MSVBaseLocation> vbase_location);
  uint64_t AddMember(clike::RecordType &parent,
                     const PdbRecordLayout::Member &member,
                     uint64_t bit_offset);

  struct Base {
    clike::RecordType *type;
    uint64_t byte_offset;
    /// Only set for a virtual base.
    std::optional<clike::MSVBaseLocation> vbase_location;
  };

  clike::RecordType &m_record;
  clike::ClassType *m_class;
  /// The name of the record as the PDB spells it.
  llvm::StringRef m_pdb_name;
  PdbIndex &m_index;
  llvm::function_ref<CompilerType(TypeIndex)> m_get_type;
  llvm::function_ref<bool(clike::RecordType &)> m_complete_record;
  clike::Builder m_builder;
  std::vector<Base> m_bases;
  PdbRecordLayout m_layout;
  std::vector<PdbRecordLayout::MemberUP> m_zero_size_members;
  uint32_t m_member_index = 0;
  bool m_is_dynamic = false;
};
} // namespace

void RecordCompleter::AddBase(
    TypeIndex ti, uint64_t byte_offset,
    std::optional<clike::MSVBaseLocation> vbase_location) {
  CompilerType base_ct = m_get_type(ti);
  auto *base = base_ct
                   ? llvm::dyn_cast<clike::RecordType>(GetClikeType(base_ct))
                   : nullptr;
  if (!base) {
    LLDB_LOG(GetLog(LLDBLog::Symbols), "base ({0}) of {1} is not a record", ti,
             m_record.GetName());
    return;
  }
  m_bases.push_back({base, byte_offset, vbase_location});
}

llvm::Error RecordCompleter::visitKnownMember(CVMemberRecord &cvr,
                                              StaticDataMemberRecord &member) {
  if (!m_class)
    return llvm::Error::success();
  CompilerType member_ct = m_get_type(member.Type);
  if (!member_ct)
    return llvm::Error::success();
  clike::Type &member_type = *GetClikeType(member_ct);

  // The value of a static constant is in an S_CONSTANT with the qualified
  // name, spelled like the PDB spells the class name.
  std::optional<llvm::APSInt> const_value;
  const clike::Type *integer_type = member_type.Desugar();
  if (const clike::Type *enum_integer =
          integer_type->GetEnumerationIntegerType())
    integer_type = enum_integer;
  std::optional<uint64_t> byte_size = integer_type->GetByteSize();
  if (integer_type->IsInteger() && byte_size &&
      !m_index.globals().getGlobalsTable().HashRecords.empty()) {
    std::string qual_name = (m_pdb_name + "::" + member.Name).str();
    for (const auto &[offset, sym] :
         m_index.globals().findRecordsByName(qual_name, m_index.symrecords())) {
      if (sym.kind() != S_CONSTANT)
        continue;
      ConstantSym constant(SymbolRecordKind::ConstantSym);
      llvm::cantFail(SymbolDeserializer::deserializeAs<ConstantSym>(
          const_cast<CVSymbol &>(sym), constant));
      unsigned type_width = *byte_size * 8;
      bool is_signed = integer_type->GetEncoding() == lldb::eEncodingSint;
      unsigned min_width = is_signed ? constant.Value.getSignificantBits()
                                     : constant.Value.getActiveBits();
      if (min_width <= type_width) {
        const_value = constant.Value.extOrTrunc(type_width);
        const_value->setIsSigned(is_signed);
      }
      break;
    }
  }

  m_builder.AddStaticDataMember(*m_class, member.Name, member_type,
                                /*mangled_name=*/"", std::move(const_value));
  return llvm::Error::success();
}

llvm::Error RecordCompleter::visitKnownMember(CVMemberRecord &cvr,
                                              NestedTypeRecord &nested) {
  CompilerType nested_ct = m_get_type(nested.Type);
  if (!nested_ct)
    return llvm::Error::success();
  clike::Type *nested_type = GetClikeType(nested_ct);

  // There is no distinction between nested types and member typedefs. A type
  // declared in this record has this record as its scope; anything else is a
  // typedef.
  if (&nested_type->GetDeclContext() != &m_record ||
      nested_type->GetUnqualifiedName().GetName() != nested.Name) {
    CompilerType typedef_ct =
        m_builder.CreateTypedefType(m_record, nested.Name, nested_ct);
    if (!typedef_ct)
      return llvm::Error::success();
    nested_type = GetClikeType(typedef_ct);
  }
  m_builder.AddNestedType(m_record, m_builder.GetIdentifier(nested.Name),
                          *nested_type);
  return llvm::Error::success();
}

llvm::Error RecordCompleter::visitKnownMember(CVMemberRecord &cvr,
                                              DataMemberRecord &member) {
  uint64_t bit_offset = member.FieldOffset * 8;
  uint32_t bitfield_width = 0;

  TypeIndex ti = member.Type;
  if (!ti.isSimple()) {
    CVType cvt = m_index.tpi().getType(ti);
    if (cvt.kind() == LF_BITFIELD) {
      BitFieldRecord bfr;
      llvm::cantFail(TypeDeserializer::deserializeAs<BitFieldRecord>(cvt, bfr));
      bit_offset += bfr.BitOffset;
      bitfield_width = bfr.BitSize;
      ti = bfr.Type;
    }
  }

  CompilerType member_ct = m_get_type(ti);
  if (!member_ct)
    return llvm::Error::success();
  lldb::AccessType access = TranslateMemberAccess(member.getAccess());
  uint64_t field_size =
      bitfield_width ? bitfield_width : GetSizeOfType(ti, m_index.tpi()) * 8;
  if (field_size == 0) {
    if (GetClikeType(member_ct)->Desugar()->GetArrayElementType())
      m_zero_size_members.push_back(std::make_unique<PdbRecordLayout::Member>(
          member.Name, bit_offset, 0, member_ct, access, 0, m_member_index));
    return llvm::Error::success();
  }
  m_layout.CollectMember(member.Name, bit_offset, field_size, member_ct, access,
                         bitfield_width, m_member_index);
  return llvm::Error::success();
}

uint64_t RecordCompleter::AddMember(clike::RecordType &parent,
                                    const PdbRecordLayout::Member &member,
                                    uint64_t bit_offset) {
  if (member.kind == PdbRecordLayout::Member::Field) {
    clike::Type &type = *GetClikeType(member.type);
    uint32_t bit_in_unit = 0;
    if (member.bitfield_width) {
      // A bitfield is at the offset of its storage unit.
      uint64_t storage_bits = type.GetByteSize().value_or(0) * 8;
      if (storage_bits)
        bit_in_unit = bit_offset % storage_bits;
    }
    m_builder.AddField(parent, m_builder.GetIdentifier(member.name), &type,
                       (bit_offset - bit_in_unit) / 8, member.bitfield_width,
                       bit_in_unit);
    return member.bit_size;
  }

  // An anonymous struct or union rebuilt from the field offsets.
  bool is_struct = member.kind == PdbRecordLayout::Member::Struct;
  CompilerType anon_ct = m_builder.CreateRecordType(
      parent, "", /*byte_size=*/std::nullopt, /*is_cpp_class=*/true,
      /*is_union=*/!is_struct, /*is_class_keyword=*/false,
      /*is_anonymous=*/true);
  auto &anon = *llvm::cast<clike::RecordType>(GetClikeType(anon_ct));
  uint64_t bit_size = 0;
  for (const PdbRecordLayout::MemberUP &field : member.fields) {
    uint64_t field_offset =
        is_struct ? field->bit_offset - member.base_offset : 0;
    uint64_t field_bit_size = AddMember(anon, *field, field_offset);
    bit_size = std::max(bit_size, field_offset + field_bit_size);
  }
  m_builder.SetRecordByteSize(anon, llvm::divideCeil(bit_size, 8));
  m_builder.SetRecordComplete(anon);
  m_builder.AddField(parent, m_builder.GetIdentifier(""), &anon,
                     bit_offset / 8);
  return bit_size;
}

void RecordCompleter::Finish(bool has_vtable) {
  if (m_class) {
    // Virtual bases come after the direct ones, ordered by vbtable index.
    auto vbtable_index = [](const Base &base) {
      return base.vbase_location ? base.vbase_location->vbtable_index : 0;
    };
    llvm::stable_sort(m_bases, [&](const Base &lhs, const Base &rhs) {
      return vbtable_index(lhs) < vbtable_index(rhs);
    });
    for (const Base &base : m_bases) {
      m_builder.AddBaseClass(*m_class, *base.type, base.byte_offset,
                             base.vbase_location.has_value(),
                             /*vbase_offset_offset=*/std::nullopt,
                             base.vbase_location);
      if (!has_vtable && m_complete_record(*base.type) &&
          base.type->IsPolymorphic())
        has_vtable = true;
    }
    if (has_vtable || m_is_dynamic)
      m_builder.SetRecordPolymorphic(*m_class);
  }

  m_layout.ConstructRecord();
  uint64_t end_offset = 0;
  for (const PdbRecordLayout::MemberUP &field : m_layout.record.fields) {
    AddMember(m_record, *field, field->bit_offset);
    end_offset = std::max(end_offset, field->bit_offset + field->bit_size);
  }

  // A zero-length array is usually a flexible array member at the end of the
  // record. Anywhere else it would have to be placed between the members of
  // the reconstructed layout, so leave it out.
  for (const PdbRecordLayout::MemberUP &field : m_zero_size_members) {
    if (field->bit_offset < end_offset)
      continue;
    AddMember(m_record, *field, field->bit_offset);
    end_offset = field->bit_offset;
  }
}

bool PdbAstBuilderClike::CompleteType(CompilerType ct) {
  if (ct.GetTypeSystem().GetSharedPointer().get() != &m_ts)
    return false;
  auto *record =
      llvm::dyn_cast_or_null<clike::RecordType>(Desugar(GetClikeType(ct)));
  if (!record)
    return false;
  return CompleteRecord(*record);
}

bool PdbAstBuilderClike::CompleteRecord(clike::RecordType &record) {
  if (record.IsComplete())
    return true;
  auto it = m_record_to_id.find(&record);
  if (it == m_record_to_id.end())
    return false;
  PdbTypeSymId id = it->second;

  PdbIndex &index = GetIndex();
  CVType cvt = index.tpi().getType(id.index);
  // There is no definition of this record anywhere in the debug info.
  if (IsForwardRefUdt(cvt))
    return false;

  CVType field_list_cvt = index.tpi().getType(GetFieldListIndex(cvt));
  if (field_list_cvt.kind() != LF_FIELDLIST)
    return false;
  auto field_list = Deserialize<FieldListRecord>(field_list_cvt, id.index);
  if (!field_list)
    return false;

  // Mark the record complete up front, so that a member referring back to it
  // doesn't complete it again.
  clike::Builder(m_ts).SetRecordComplete(record);

  CVTagRecord tag = CVTagRecord::create(cvt);
  auto get_type = [&](TypeIndex ti) { return GetOrCreateType(ti); };
  auto complete_record = [&](clike::RecordType &base) {
    return CompleteRecord(base);
  };
  RecordCompleter completer(m_ts, record, tag.name(), index, get_type,
                            complete_record);
  if (llvm::Error err = visitMemberRecordStream(field_list->Data, completer))
    LLDB_LOG_ERROR(GetLog(LLDBLog::Symbols), std::move(err),
                   "Failed to parse the members of {1}: {0}", id.index);
  bool has_vtable = tag.contextKind() == CompilerContextKind::ClassOrStruct &&
                    !tag.asClass().getVTableShape().isNoneType();
  completer.Finish(has_vtable);
  return true;
}

void PdbAstBuilderClike::CompleteMemberFunctions(clike::Type &type) {
  auto *cls = llvm::dyn_cast<clike::ClassType>(&type);
  if (!cls || cls->AreMemberFunctionsParsed())
    return;

  SymbolFileNativePDB &pdb = GetPdb();
  std::lock_guard<std::recursive_mutex> guard(pdb.GetModuleMutex());
  clike::Builder builder(m_ts);
  builder.SetRecordMemberFunctionsParsed(*cls);

  auto it = m_record_to_id.find(cls);
  if (it == m_record_to_id.end())
    return;
  PdbIndex &index = GetIndex();
  CVType cvt = index.tpi().getType(it->second.index);
  if (IsForwardRefUdt(cvt))
    return;
  CVType field_list_cvt = index.tpi().getType(GetFieldListIndex(cvt));
  auto field_list =
      Deserialize<FieldListRecord>(field_list_cvt, it->second.index);
  if (!field_list)
    return;

  // A method with the name of the class is a constructor.
  std::string class_name = CVTagRecord::create(cvt).name().str();
  llvm::StringRef base_name = cls->GetUnqualifiedName().GetName();
  base_name = base_name.take_until([](char c) { return c == '<'; });

  auto add_method = [&](llvm::StringRef name, TypeIndex method_type,
                        MethodOptions options, MemberAttributes attrs) {
    // Like for DWARF, skip implicit special members except destructors, which
    // take part in overriding.
    bool is_artificial = (options & MethodOptions::CompilerGenerated) ==
                         MethodOptions::CompilerGenerated;
    if (is_artificial && !name.starts_with("~"))
      return;
    CompilerType function_type = GetOrCreateType(method_type);
    if (!function_type)
      return;

    std::string asm_label =
        pdb.GetMethodCallLabel(method_type, class_name + "::" + name.str());
    clike::Builder::MemberFunctionInfo info;
    info.name = name;
    info.function_type = function_type;
    info.asm_label = asm_label;
    info.is_virtual = attrs.isVirtual();
    info.is_static = attrs.isStatic();
    if (name.starts_with("~"))
      info.kind = clike::MemberFunctionKind::Destructor;
    else if (name == base_name)
      info.kind = clike::MemberFunctionKind::Constructor;

    // The qualifiers of the method are those of the `this` pointer.
    std::optional<CVType> method_cvt = index.tpi().tryGetType(method_type);
    std::optional<MemberFunctionRecord> mfr;
    if (method_cvt && method_cvt->kind() == LF_MFUNCTION)
      mfr = Deserialize<MemberFunctionRecord>(*method_cvt, method_type);
    std::optional<CVType> this_cvt;
    if (mfr && !mfr->ThisType.isNoneType() && !mfr->ThisType.isSimple())
      this_cvt = index.tpi().tryGetType(mfr->ThisType);
    std::optional<PointerRecord> this_ptr;
    if (this_cvt && this_cvt->kind() == LF_POINTER)
      this_ptr = Deserialize<PointerRecord>(*this_cvt, mfr->ThisType);
    if (this_ptr) {
      if (this_ptr->isLValueReferenceThisPtr())
        info.ref_qualifier = clike::RefQualifier::LValue;
      else if (this_ptr->isRValueReferenceThisPtr())
        info.ref_qualifier = clike::RefQualifier::RValue;
      TypeIndex pointee = this_ptr->ReferentType;
      std::optional<CVType> pointee_cvt =
          pointee.isSimple() ? std::nullopt : index.tpi().tryGetType(pointee);
      if (pointee_cvt && pointee_cvt->kind() == LF_MODIFIER) {
        if (auto modifier =
                Deserialize<ModifierRecord>(*pointee_cvt, pointee)) {
          info.is_const = (modifier->Modifiers & ModifierOptions::Const) !=
                          ModifierOptions::None;
          info.is_volatile =
              (modifier->Modifiers & ModifierOptions::Volatile) !=
              ModifierOptions::None;
        }
      }
    }
    builder.AddMemberFunction(*cls, info);
  };

  struct Visitor : public TypeVisitorCallbacks {
    Visitor(PdbIndex &index, decltype(add_method) &add_method)
        : index(index), add_method(add_method) {}

    llvm::Error visitKnownMember(CVMemberRecord &cvr,
                                 OneMethodRecord &method) override {
      add_method(method.Name, method.Type, method.getOptions(), method.Attrs);
      return llvm::Error::success();
    }

    llvm::Error visitKnownMember(CVMemberRecord &cvr,
                                 OverloadedMethodRecord &overloaded) override {
      TypeIndex list_ti = overloaded.MethodList;
      auto list = Deserialize<MethodOverloadListRecord>(
          index.tpi().getType(list_ti), list_ti);
      if (!list)
        return llvm::Error::success();
      for (const OneMethodRecord &method : list->Methods)
        add_method(overloaded.Name, method.Type, method.getOptions(),
                   method.Attrs);
      return llvm::Error::success();
    }

    PdbIndex &index;
    decltype(add_method) &add_method;
  };

  Visitor visitor(index, add_method);
  if (llvm::Error err = visitMemberRecordStream(field_list->Data, visitor))
    LLDB_LOG_ERROR(GetLog(LLDBLog::Symbols), std::move(err),
                   "Failed to parse the methods of {1}: {0}", it->second.index);
}

CompilerType
PdbAstBuilderClike::GetOwningClassForFunction(Block &function_block) {
  PdbSymUid uid(function_block.GetID());
  if (uid.kind() != PdbSymUidKind::CompilandSym)
    return {};
  std::lock_guard<std::recursive_mutex> guard(GetPdb().GetModuleMutex());
  auto *cls = llvm::dyn_cast_or_null<clike::RecordType>(
      GetDeclContextForFunction(uid.asCompilandSym()));
  if (!cls)
    return {};
  return m_ts.GetCompilerType(cls);
}

CompilerDeclContext
PdbAstBuilderClike::FindNamespaceDecl(CompilerDeclContext parent_ctx,
                                      llvm::StringRef name) {
  // Without a parent, search all known namespaces like the Clang builder.
  const llvm::SetVector<const clike::Namespace *> *namespaces =
      &m_known_namespaces;
  if (parent_ctx.IsValid()) {
    if (parent_ctx.GetTypeSystem() != &m_ts)
      return {};
    auto *parent =
        llvm::dyn_cast<clike::Namespace>(TypeSystemClike::GetDeclarationContext(
            parent_ctx.GetOpaqueDeclContext()));
    auto it =
        parent ? m_child_namespaces.find(parent) : m_child_namespaces.end();
    if (it == m_child_namespaces.end())
      return {};
    namespaces = &it->second;
  }

  for (const clike::Namespace *ns : *namespaces)
    if (ns->GetName().GetName() == name)
      return ToCompilerDeclContext(ns);
  for (const clike::Namespace *ns : *namespaces)
    if (ns->IsAnonymous())
      return FindNamespaceDecl(ToCompilerDeclContext(ns), name);
  return {};
}

std::string PdbAstBuilderClike::GetQualifiedName(llvm::StringRef name) {
  return GetCppQualifiedName(name);
}

void PdbAstBuilderClike::Dump(Stream &stream, llvm::StringRef filter,
                              bool show_color) {
  m_ts.Dump(stream.AsRawOstream(), filter, show_color);
}
