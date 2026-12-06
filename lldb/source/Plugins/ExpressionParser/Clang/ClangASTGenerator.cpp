//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClangASTGenerator.h"

#include "Plugins/TypeSystem/Clike/C/ArrayType.h"
#include "Plugins/TypeSystem/Clike/C/CVQualifiedType.h"
#include "Plugins/TypeSystem/Clike/C/ComplexType.h"
#include "Plugins/TypeSystem/Clike/C/ElaboratedType.h"
#include "Plugins/TypeSystem/Clike/C/EnumType.h"
#include "Plugins/TypeSystem/Clike/C/FunctionType.h"
#include "Plugins/TypeSystem/Clike/C/PointerType.h"
#include "Plugins/TypeSystem/Clike/C/TypedefType.h"
#include "Plugins/TypeSystem/Clike/Context.h"
#include "Plugins/TypeSystem/Clike/Cpp/Namespace.h"
#include "Plugins/TypeSystem/Clike/Cpp/ReferenceType.h"
#include "Plugins/TypeSystem/Clike/RecordType.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Core/Module.h"
#include "lldb/Core/ModuleList.h"
#include "lldb/Host/FileSystem.h"
#include "lldb/Symbol/Type.h"
#include "lldb/Symbol/TypeMap.h"
#include "lldb/Target/Target.h"
#include "lldb/Utility/LLDBLog.h"
#include "lldb/Utility/Log.h"

#include "clang/AST/ASTConsumer.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/Expr.h"
#include "clang/Basic/Builtins.h"
#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/DiagnosticOptions.h"
#include "clang/Basic/FileManager.h"
#include "clang/Basic/IdentifierTable.h"
#include "clang/Basic/LangOptions.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Basic/TargetInfo.h"
#include "clang/Basic/TargetOptions.h"
#include "clang/Frontend/ASTConsumers.h"
#include "llvm/ADT/StringSwitch.h"

using namespace lldb_private;
using namespace lldb;
namespace ct = clike;

/// Record the clang type -> clike type mapping, keyed by the opaque QualType so
/// cv-qualified variants stay distinct and sugared types (e.g. `int32_t`) don't
/// claim their canonical type. Also record \p clike_type's owning \p ts.
static void noteReverse(llvm::DenseMap<void *, ct::Type *> &reverse,
                        llvm::DenseMap<ct::Type *, TypeSystemClike *> &owner,
                        TypeSystemClike &ts, clang::QualType qt,
                        ct::Type *clike_type) {
  if (qt.isNull())
    return;
  reverse[qt.getAsOpaquePtr()] = clike_type;
  owner[clike_type] = &ts;
}

/// The name a type is declared under in its clang DeclContext (empty for an
/// unnamed type).
static llvm::StringRef unqualifiedName(ct::Type *t) {
  if (t->IsUnnamed())
    return {};
  return t->GetUnqualifiedName().GetName();
}

// Desugar where TypeSystemClike does, so e.g. a pointer to a typedef of an ObjC
// interface still becomes an ObjCObjectPointerType.
using ct::Desugar;

void ClangASTGenerator::RegisterNamespace(const ct::Namespace *clike_ns,
                                          clang::NamespaceDecl *clang_ns) {
  if (clike_ns)
    m_namespaces[clike_ns] = clang_ns;
}

clang::NamespaceDecl *
ClangASTGenerator::GetRegisteredNamespace(const ct::Namespace *clike_ns) const {
  if (!clike_ns)
    return nullptr;
  auto it = m_namespaces.find(clike_ns);
  return it != m_namespaces.end() ? it->second : nullptr;
}

const ct::Namespace *ClangASTGenerator::GetNamespaceForDecl(
    const clang::NamespaceDecl *clang_ns) const {
  auto it = m_namespace_decls.find(clang_ns);
  return it != m_namespace_decls.end() ? it->second : nullptr;
}

clang::DeclContext *
ClangASTGenerator::GetDeclContextForNamespace(const ct::Namespace *clike_ns) {
  if (!clike_ns)
    return m_ast.getTranslationUnitDecl();

  auto it = m_namespaces.find(clike_ns);
  if (it != m_namespaces.end())
    return clang::Decl::castToDeclContext(it->second);

  // Materialize the enclosing namespace chain, so a namespace-scoped type isn't
  // put in the translation unit where a lookup of `::Foo` would wrongly find
  // it.
  clang::DeclContext *parent =
      GetDeclContextForNamespace(clike_ns->GetParent());
  clang::IdentifierInfo *ident = nullptr;
  if (!clike_ns->IsAnonymous())
    ident = &m_ast.Idents.get(clike_ns->GetName().GetName());

  auto *nsd = clang::NamespaceDecl::Create(
      m_ast, parent, clike_ns->IsInline(), clang::SourceLocation(),
      clang::SourceLocation(), ident, /*PrevDecl=*/nullptr, /*Nested=*/false);
  // Without external visible storage, qualified lookups like `A::operator<`
  // find nothing, as such members are only resolved lazily through the decl
  // map.
  clang::Decl::castToDeclContext(nsd)->setHasExternalVisibleStorage(true);
  parent->addDecl(nsd);
  RegisterNamespace(clike_ns, nsd);
  m_namespace_decls[nsd] = clike_ns;
  return clang::Decl::castToDeclContext(nsd);
}

clang::DeclContext *
ClangASTGenerator::GetDeclContextFor(TypeSystemClike &ts,
                                     const ct::DeclarationContext *clike_ctx) {
  if (!clike_ctx || llvm::isa<ct::GlobalScope>(clike_ctx))
    return m_ast.getTranslationUnitDecl();
  if (const auto *ns = llvm::dyn_cast<ct::Namespace>(clike_ctx))
    return GetDeclContextForNamespace(ns);
  if (const auto *record = llvm::dyn_cast<ct::RecordType>(clike_ctx)) {
    // Generating the record only forward-declares it, so this doesn't complete
    // the record (and can't recurse through a self-referential nested type).
    clang::QualType record_qt =
        GenerateType(ts, const_cast<ct::RecordType *>(record));
    // Only nest the type in a record decl we generated (and thus complete),
    // not e.g. in a record decl of an imported C++ module.
    if (const auto *rt = record_qt.isNull()
                             ? nullptr
                             : record_qt->getAs<clang::RecordType>())
      if (auto *rd = llvm::dyn_cast<clang::CXXRecordDecl>(rt->getDecl());
          rd && m_records.count(rd))
        return rd;
  }
  return m_ast.getTranslationUnitDecl();
}

void ClangASTGenerator::AddDeclToContext(clang::DeclContext *decl_ctx,
                                         clang::Decl *decl) {
  auto *record = llvm::dyn_cast<clang::CXXRecordDecl>(decl_ctx);
  if (!record) {
    decl_ctx->addDecl(decl);
    return;
  }
  if (!record->hasDefinition()) {
    m_pending_nested_decls[record].push_back(decl);
    return;
  }
  AddNestedDecl(record, decl);
}

void ClangASTGenerator::AddNestedDecl(clang::CXXRecordDecl *record,
                                      clang::Decl *decl) {
  // A generated record has external visible storage (see PopulateRecord), and
  // addDecl would query the external source for the name of \p decl, which
  // resolves nested types via LookupNestedType -- and thus would generate the
  // type \p decl is being generated for a second time (it is not cached yet).
  record->addDeclInternal(decl);
}

clang::QualType ClangASTGenerator::Generate(const CompilerType &clike_type) {
  GenerationGuard guard(*this);
  if (!clike_type)
    return {};
  auto ts = clike_type.GetTypeSystem<TypeSystemClike>();
  if (!ts)
    return {};
  auto *type = static_cast<ct::Type *>(clike_type.GetOpaqueQualType());
  if (!type)
    return {};
  return GenerateType(*ts, type);
}

namespace {
/// A throwaway clang::ASTContext for a target. Mirrors
/// TypeSystemClang::CreateASTContext().
struct ScratchClangAST {
  explicit ScratchClangAST(const llvm::Triple &triple);

  static clang::LangOptions GetLangOptions() {
    clang::LangOptions lang_opts;
    lang_opts.CPlusPlus = true;
    lang_opts.CPlusPlus11 = true;
    return lang_opts;
  }

  clang::LangOptions lang_opts = GetLangOptions();
  clang::IdentifierTable idents{lang_opts, nullptr};
  clang::Builtin::Context builtins;
  clang::SelectorTable selectors;
  clang::FileSystemOptions file_system_options;
  clang::FileManager file_manager{
      file_system_options, FileSystem::Instance().GetVirtualFileSystem()};
  clang::DiagnosticOptions diag_options;
  clang::DiagnosticsEngine diagnostics{clang::DiagnosticIDs::create(),
                                       diag_options};
  clang::SourceManager source_manager{diagnostics, file_manager};
  clang::TargetOptions target_options;
  /// Null if the triple isn't supported.
  std::unique_ptr<clang::TargetInfo> target_info;
  clang::ASTContext ast{lang_opts, source_manager, idents,
                        selectors, builtins,       clang::TU_Complete};
};
} // namespace

ScratchClangAST::ScratchClangAST(const llvm::Triple &triple) {
  // Laying out a record (getASTRecordLayout -> FinishLayout) can emit a
  // diagnostic, and a DiagnosticsEngine with no consumer asserts
  // ("DiagnosticClient not set!") the moment one is reported. This throwaway
  // context does no real diagnostics, so install an ignoring consumer.
  diagnostics.setClient(new clang::IgnoringDiagConsumer(),
                        /*ShouldOwnClient=*/true);
  target_options.Triple = triple.str();
  target_info.reset(
      clang::TargetInfo::CreateTargetInfo(diagnostics, target_options));
  if (target_info)
    ast.InitBuiltinTypes(*target_info);
}

void ClangASTGenerator::DumpRecords(const llvm::Triple &triple,
                                    llvm::ArrayRef<CompilerType> records,
                                    llvm::raw_ostream &output,
                                    llvm::StringRef filter, bool show_color) {
  ScratchClangAST scratch(triple);
  clang::ASTContext &ast = scratch.ast;
  ast.getDiagnostics().getDiagnosticOptions().setShowColors(
      show_color ? clang::ShowColorsKind::On : clang::ShowColorsKind::Off);

  // Generate() only hands out forward declarations and this context has no
  // external source, so complete records explicitly. Only complete those
  // already complete in the clike model; forcing the rest defeats lazy
  // completion.
  ClangASTGenerator generator(ast);
  for (const CompilerType &record : records) {
    clang::QualType qt = generator.Generate(record);
    ct::Type *clike_type =
        TypeSystemClike::GetClikeType(record.GetOpaqueQualType());
    auto *clike_rec = llvm::dyn_cast_or_null<ct::RecordType>(clike_type);
    if (clike_rec && clike_rec->IsComplete())
      generator.EnsureComplete(qt);
  }

  // There is no external source here, so clear the external storage flags or
  // the dumper asserts. Uncompleted forward declarations keep external lexical
  // storage so they print as undeserialized like in TypeSystemClang.
  for (auto &entry : generator.m_records) {
    clang::CXXRecordDecl *decl = entry.second->clang_decl;
    decl->setHasExternalVisibleStorage(false);
    if (entry.second->completed)
      decl->setHasExternalLexicalStorage(false);
  }

  std::unique_ptr<clang::ASTConsumer> consumer = clang::CreateASTDumper(
      output, filter, /*FilterPath=*/"", /*DumpDecls=*/true,
      /*Deserialize=*/false, /*DumpLookups=*/false, /*DumpDeclTypes=*/false,
      clang::ADOF_Default);
  consumer->HandleTranslationUnit(ast);
}

clang::QualType ClangASTGenerator::GenerateBuiltin(ct::Type *clike_type) {
  clang::ASTContext &ast = m_ast;
  std::string name = clike_type->GetName();

  // Match well-known spellings first so that same-sized types (e.g. `long` vs
  // `long long`) map to the right Clang builtin.
  clang::QualType by_name =
      llvm::StringSwitch<clang::QualType>(name)
          .Case("void", ast.VoidTy)
          .Case("bool", ast.BoolTy)
          .Case("char", ast.CharTy)
          .Case("signed char", ast.SignedCharTy)
          .Case("unsigned char", ast.UnsignedCharTy)
          .Case("wchar_t", ast.WCharTy)
          .Case("char8_t", ast.Char8Ty)
          .Case("char16_t", ast.Char16Ty)
          .Case("char32_t", ast.Char32Ty)
          .Case("short", ast.ShortTy)
          .Case("short int", ast.ShortTy)
          .Case("unsigned short", ast.UnsignedShortTy)
          .Case("short unsigned int", ast.UnsignedShortTy)
          .Case("int", ast.IntTy)
          .Case("unsigned int", ast.UnsignedIntTy)
          .Case("unsigned", ast.UnsignedIntTy)
          .Case("long", ast.LongTy)
          .Case("long int", ast.LongTy)
          .Case("unsigned long", ast.UnsignedLongTy)
          .Case("long unsigned int", ast.UnsignedLongTy)
          .Case("long long", ast.LongLongTy)
          .Case("long long int", ast.LongLongTy)
          .Case("unsigned long long", ast.UnsignedLongLongTy)
          .Case("long long unsigned int", ast.UnsignedLongLongTy)
          .Case("float", ast.FloatTy)
          .Case("double", ast.DoubleTy)
          .Case("long double", ast.LongDoubleTy)
          .Case("__int128", ast.Int128Ty)
          .Case("unsigned __int128", ast.UnsignedInt128Ty)
          .Default(clang::QualType());
  if (!by_name.isNull())
    return by_name;

  // Fall back to the encoding + byte size.
  uint64_t bytes = clike_type->GetByteSize().value_or(0);
  switch (clike_type->GetEncoding()) {
  case eEncodingSint:
    if (bytes == 1)
      return ast.SignedCharTy;
    if (bytes == 2)
      return ast.ShortTy;
    if (bytes == 4)
      return ast.IntTy;
    if (bytes == 8)
      return ast.LongLongTy;
    break;
  case eEncodingUint:
    if (bytes == 1)
      return ast.UnsignedCharTy;
    if (bytes == 2)
      return ast.UnsignedShortTy;
    if (bytes == 4)
      return ast.UnsignedIntTy;
    if (bytes == 8)
      return ast.UnsignedLongLongTy;
    break;
  case eEncodingIEEE754:
    if (bytes == 4)
      return ast.FloatTy;
    if (bytes == 8)
      return ast.DoubleTy;
    if (bytes == 16)
      return ast.LongDoubleTy;
    break;
  default:
    break;
  }
  return {};
}

clang::QualType ClangASTGenerator::GenerateType(TypeSystemClike &ts,
                                                ct::Type *clike_type) {
  if (!clike_type)
    return {};

  // Return the cached translation if we already generated this type.
  auto cached = m_generated.find(clike_type);
  if (cached != m_generated.end())
    return clang::QualType::getFromOpaquePtr(cached->second);

  Log *log = GetLog(LLDBLog::Expressions);
  clang::QualType result;

  // Place named types in the NamespaceDecl or CXXRecordDecl matching their
  // clike declaration context, so they mangle correctly and qualified lookups
  // resolve. They are declared under their unqualified name.
  clang::DeclContext *decl_ctx =
      GetDeclContextFor(ts, &clike_type->GetDeclContext());

  // A record registers the type it generates itself.
  if (auto *rec = llvm::dyn_cast<ct::RecordType>(clike_type))
    return GenerateRecordType(ts, rec, decl_ctx);

  if (auto *ptr = llvm::dyn_cast<ct::PointerType>(clike_type)) {
    result = GeneratePointerType(ts, ptr);
  } else if (auto *ref = llvm::dyn_cast<ct::ReferenceType>(clike_type)) {
    result = GenerateReferenceType(ts, ref);
  } else if (auto *arr = llvm::dyn_cast<ct::ArrayType>(clike_type)) {
    result = GenerateArrayType(ts, arr);
  } else if (auto *td = llvm::dyn_cast<ct::TypedefType>(clike_type)) {
    result = GenerateTypedefType(ts, td, decl_ctx);
  } else if (auto *cv = llvm::dyn_cast<ct::CVQualifiedType>(clike_type)) {
    result = GenerateCVQualifiedType(ts, cv);
  } else if (auto *elab = llvm::dyn_cast<ct::ElaboratedType>(clike_type)) {
    // ElaboratedType is display sugar that is transparent to codegen.
    result = GenerateType(ts, elab->GetUnderlyingType());
  } else if (auto *en = llvm::dyn_cast<ct::EnumType>(clike_type)) {
    result = GenerateEnumType(ts, en, decl_ctx);
  } else if (auto *fn = llvm::dyn_cast<ct::FunctionType>(clike_type)) {
    result = GenerateFunctionType(ts, fn);
  } else if (auto *cx = llvm::dyn_cast<ct::ComplexType>(clike_type)) {
    result = GenerateComplexType(ts, cx);
  } else {
    result = GenerateBuiltin(clike_type);
  }

  if (result.isNull()) {
    LLDB_LOG(log, "ClangASTGenerator: failed to translate clike type '{0}'",
             clike_type->GetName());
    return {};
  }

  m_generated[clike_type] = result.getAsOpaquePtr();
  noteReverse(m_reverse, m_type_owner, ts, result, clike_type);
  return result;
}

clang::QualType
ClangASTGenerator::GenerateRecordType(TypeSystemClike &ts, ct::RecordType *rec,
                                      clang::DeclContext *decl_ctx) {
  clang::ASTContext &ast = m_ast;
  clang::QualType result;
  // Records are created as forward declarations and completed on demand (see
  // PopulateRecord). This mirrors lazy DWARF parsing and keeps cycles finite.
  clang::TagTypeKind kind =
      rec->IsUnion() ? clang::TagTypeKind::Union
                     : (rec->IsClassKeyword() ? clang::TagTypeKind::Class
                                              : clang::TagTypeKind::Struct);
  llvm::StringRef name = unqualifiedName(rec);
  // Unnamed records get no full name so they are never unified by name.
  std::string full_name = rec->IsUnnamed() ? std::string() : rec->GetName();
  // Unify named records by qualified name, see m_records_by_name.
  if (!full_name.empty()) {
    auto by_name = m_records_by_name.find(full_name);
    if (by_name != m_records_by_name.end()) {
      result = clang::QualType::getFromOpaquePtr(by_name->second);
      m_generated[rec] = result.getAsOpaquePtr();
      // Do not overwrite m_reverse: leave it pointing at the clike type the
      // decl was first generated for (its RecordInfo drives completion).
      return result;
    }
  }

  auto *decl =
      clang::CXXRecordDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  decl->setTagKind(kind);
  decl->setDeclContext(decl_ctx);
  if (!name.empty())
    decl->setDeclName(&ast.Idents.get(name));
  decl->setAccess(clang::AS_public);
  AddDeclToContext(decl_ctx, decl);
  // Ask Clang to call back into us (CompleteType) before it needs the
  // definition.
  decl->setHasExternalLexicalStorage(true);
  decl->setHasExternalVisibleStorage(true);

  result = ast.getCanonicalTagType(decl);
  auto info = std::make_unique<RecordInfo>();
  info->ts = &ts;
  info->clike_record = rec;
  info->clang_decl = decl;
  m_records[decl] = std::move(info);
  if (!full_name.empty())
    m_records_by_name[full_name] = result.getAsOpaquePtr();
  m_generated[rec] = result.getAsOpaquePtr();
  noteReverse(m_reverse, m_type_owner, ts, result, rec);
  return result;
}

clang::QualType ClangASTGenerator::GeneratePointerType(TypeSystemClike &ts,
                                                       ct::PointerType *ptr) {
  clang::ASTContext &ast = m_ast;
  // A pointee stays a lazy forward declaration: don't force-complete it just
  // to form the pointer type. A `void *` pointee is the `void` builtin, which
  // maps to ast.VoidTy like any other.
  clang::QualType pointee = GenerateType(ts, ptr->GetPointeeType());
  if (pointee.isNull())
    return {};
  return ast.getPointerType(pointee);
}

clang::QualType
ClangASTGenerator::GenerateReferenceType(TypeSystemClike &ts,
                                         ct::ReferenceType *ref) {
  clang::ASTContext &ast = m_ast;
  clang::QualType pointee = GenerateType(ts, ref->GetPointeeType());
  if (pointee.isNull())
    return {};
  return ref->IsRValueReference() ? ast.getRValueReferenceType(pointee)
                                  : ast.getLValueReferenceType(pointee);
}

clang::QualType ClangASTGenerator::GenerateArrayType(TypeSystemClike &ts,
                                                     ct::ArrayType *arr) {
  clang::ASTContext &ast = m_ast;
  clang::QualType elem = GenerateType(ts, arr->GetElementType());
  if (elem.isNull())
    return {};
  std::optional<uint64_t> n = arr->GetNumElements();
  if (arr->IsVector() && n) {
    // A GCC/Clang vector type (e.g. ext_vector_type) must be reproduced as
    // a clang vector type, not a plain array, so vector-format
    // reinterpretation (e.g. `expr -f int16_t[] -- v`) sees the right
    // number of elements.
    return ast.getExtVectorType(elem, *n);
  }
  if (n)
    return ast.getConstantArrayType(elem, llvm::APInt(64, *n), nullptr,
                                    clang::ArraySizeModifier::Normal, 0);
  return ast.getIncompleteArrayType(elem, clang::ArraySizeModifier::Normal, 0);
}

clang::QualType
ClangASTGenerator::GenerateTypedefType(TypeSystemClike &ts, ct::TypedefType *td,
                                       clang::DeclContext *decl_ctx) {
  clang::ASTContext &ast = m_ast;
  clang::QualType underlying = GenerateType(ts, td->GetUnderlyingType());
  if (underlying.isNull())
    return {};
  llvm::StringRef name = unqualifiedName(td);
  auto *decl = clang::TypedefDecl::Create(
      ast, decl_ctx, clang::SourceLocation(), clang::SourceLocation(),
      &ast.Idents.get(name), ast.getTrivialTypeSourceInfo(underlying));
  decl->setAccess(clang::AS_public);
  AddDeclToContext(decl_ctx, decl);
  return ast.getTypedefType(clang::ElaboratedTypeKeyword::None,
                            /*Qualifier=*/std::nullopt, decl);
}

clang::QualType
ClangASTGenerator::GenerateCVQualifiedType(TypeSystemClike &ts,
                                           ct::CVQualifiedType *cv) {
  clang::QualType underlying = GenerateType(ts, cv->GetUnderlyingType());
  if (underlying.isNull())
    return {};
  if (cv->IsConst())
    underlying.addConst();
  if (cv->IsVolatile())
    underlying.addVolatile();
  return underlying;
}

clang::QualType
ClangASTGenerator::GenerateEnumType(TypeSystemClike &ts, ct::EnumType *en,
                                    clang::DeclContext *decl_ctx) {
  clang::ASTContext &ast = m_ast;
  // An enum always has an integer type backing it (`int` when the debug
  // info recorded none -- see Builder::CreateEnumType).
  clang::QualType integer = GenerateType(ts, en->GetUnderlyingType());
  if (integer.isNull())
    integer = ast.IntTy;

  auto *decl = clang::EnumDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  decl->setDeclContext(decl_ctx);
  llvm::StringRef name = unqualifiedName(en);
  if (!name.empty())
    decl->setDeclName(&ast.Idents.get(name));
  decl->setScoped(en->IsScoped());
  decl->setScopedUsingClassTag(en->IsScoped());
  decl->setFixed(false);
  decl->setAccess(clang::AS_public);
  AddDeclToContext(decl_ctx, decl);
  decl->startDefinition();
  decl->setIntegerType(integer);

  // In C++, an enumerator's type is the enclosing enumeration type (not the
  // underlying integer type). This is what makes `+E::e` apply the enum's
  // integral promotion (via EnumDecl::getPromotionType) rather than leaving
  // the value at the underlying type. Mirror TypeSystemClang here.
  clang::QualType enum_qt = ast.getCanonicalTagType(decl);

  const bool is_signed = en->IsSigned();
  unsigned width = ast.getIntWidth(integer);
  for (const ct::Enumerator &e : en->GetEnumerators()) {
    llvm::APSInt value =
        llvm::APSInt(e.GetValue(), !is_signed).extOrTrunc(width);
    auto *ecd =
        clang::EnumConstantDecl::CreateDeserialized(ast, clang::GlobalDeclID());
    ecd->setDeclContext(decl);
    ecd->setDeclName(&ast.Idents.get(e.GetName().GetName()));
    ecd->setType(enum_qt);
    ecd->setInitVal(ast, value);
    ecd->setAccess(clang::AS_public);
    decl->addDecl(ecd);
  }

  unsigned num_negative = 0, num_positive = 0;
  ast.computeEnumBits(decl->enumerators(), num_negative, num_positive);
  clang::QualType best_type, best_promotion;
  ast.computeBestEnumTypes(/*IsPacked=*/false, num_negative, num_positive,
                           best_type, best_promotion);
  decl->completeDefinition(integer, best_promotion, num_positive, num_negative);
  return ast.getCanonicalTagType(decl);
}

clang::QualType ClangASTGenerator::GenerateFunctionType(TypeSystemClike &ts,
                                                        ct::FunctionType *fn) {
  clang::ASTContext &ast = m_ast;
  clang::QualType ret = GenerateType(ts, fn->GetReturnType());
  if (ret.isNull())
    return {};
  llvm::SmallVector<clang::QualType, 4> params;
  for (uint32_t i = 0; i < fn->GetNumParameters(); ++i) {
    clang::QualType p = GenerateType(ts, fn->GetParameterAtIndex(i));
    if (p.isNull())
      return {};
    params.push_back(p);
  }
  clang::FunctionProtoType::ExtProtoInfo epi;
  epi.Variadic = fn->IsVariadic();
  return ast.getFunctionType(ret, params, epi);
}

clang::QualType ClangASTGenerator::GenerateComplexType(TypeSystemClike &ts,
                                                       ct::ComplexType *cx) {
  clang::QualType elem = GenerateType(ts, cx->GetElementType());
  if (elem.isNull())
    return {};
  return m_ast.getComplexType(elem);
}

bool ClangASTGenerator::RedirectToCrossModuleDefinition(TypeSystemClike *&ts,
                                                        ct::RecordType *&rec) {
  if (!m_target)
    return false;
  // Only records with a name can be looked up in another module; an unnamed /
  // expression-local record can't have a matching definition elsewhere.
  if (rec->IsUnnamed())
    return false;
  std::string name = rec->GetName();

  Log *log = GetLog(LLDBLog::Expressions);

  // Search every module of the target for a type with this fully-qualified
  // name. The complete definition may live in a different module than the one
  // this (forward-declared) record was parsed from (e.g. a type declared in a
  // shared library but defined in the main executable).
  TypeResults results;
  TypeQuery query(name, TypeQueryOptions::e_exact_match);
  m_target->GetImages().FindTypes(nullptr, query, results);

  for (const lldb::TypeSP &type_sp : results.GetTypeMap().Types()) {
    if (!type_sp)
      continue;
    CompilerType candidate = type_sp->GetFullCompilerType();
    auto candidate_ts = candidate.GetTypeSystem<TypeSystemClike>();
    if (!candidate_ts)
      continue;
    ct::Type *cand =
        TypeSystemClike::GetClikeType(candidate.GetOpaqueQualType());
    auto *cand_rec = llvm::dyn_cast_or_null<ct::RecordType>(cand);
    if (!cand_rec || cand_rec == rec)
      continue;
    // Ask this candidate's own module to complete it; if it succeeds we have a
    // usable, fully-defined record to read the layout from.
    candidate.GetCompleteType();
    if (!cand_rec->IsComplete())
      continue;
    LLDB_LOG(log,
             "ClangASTGenerator: completing forward-declared record '{0}' "
             "from a cross-module definition",
             name);
    // Remember the complete definition (carrying its own module's TypeSystem)
    // so a result type that maps back to the incomplete record can be sized
    // from it (see ClangTypeConverter::ConvertViaReverseMap).
    m_cross_module_complete[rec] = candidate;
    ts = candidate_ts.get();
    rec = cand_rec;
    return true;
  }
  return false;
}

/// State carried from one member of a record to the next while PopulateRecord
/// adds them.
struct ClangASTGenerator::RecordLayoutState {
  // DWARF omits unnamed padding bitfields, but Clang's lowering needs bitfield
  // runs to be contiguous. Fill a resulting gap with an unnamed bitfield, only
  // when a bitfield starts mid-byte right after another, as anything else
  // starts a new access unit.
  bool prev_is_bitfield = false;
  uint64_t prev_bitfield_end = 0; // Bit offset just past the previous bitfield.
};

static uint64_t GetFieldBitOffset(const ct::Field &field) {
  uint64_t offset = field.GetByteOffset() * 8;
  if (field.IsBitfield())
    offset += field.GetBitfieldBitOffset();
  return offset;
}

/// The bit-width expression of a bitfield that is \p bit_size bits wide.
static clang::Expr *CreateBitWidthExpr(clang::ASTContext &ast,
                                       uint64_t bit_size) {
  llvm::APInt width(ast.getIntWidth(ast.IntTy), bit_size);
  clang::Expr *literal = clang::IntegerLiteral::Create(ast, width, ast.IntTy,
                                                       clang::SourceLocation());
  return clang::ConstantExpr::Create(ast, literal,
                                     clang::APValue(llvm::APSInt(width)));
}

void ClangASTGenerator::AddPaddingBitfield(RecordInfo &info,
                                           uint64_t bit_offset,
                                           uint64_t bit_size) {
  clang::ASTContext &ast = m_ast;
  auto *pad = clang::FieldDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  pad->setDeclContext(info.clang_decl);
  pad->setType(ast.IntTy);
  pad->setBitWidth(CreateBitWidthExpr(ast, bit_size));
  pad->setAccess(clang::AS_public);
  info.clang_decl->addDecl(pad);
  info.field_bit_offsets[pad] = bit_offset;
}

clang::FieldDecl *ClangASTGenerator::AddField(TypeSystemClike &ts,
                                              RecordInfo &info,
                                              const ct::Field &field,
                                              RecordLayoutState &layout) {
  clang::ASTContext &ast = m_ast;
  clang::QualType field_qt = GenerateType(ts, &field.GetType().Get());
  if (field_qt.isNull())
    return nullptr;
  // A field held by value (directly or as an array element) is embedded in
  // this record, so it must be complete before we finalize the definition.
  EnsureComplete(field_qt);

  const uint64_t this_offset = GetFieldBitOffset(field);

  // Fill the gap left by an omitted padding bitfield between two bitfields in
  // the same storage unit (see RecordLayoutState).
  if (field.IsBitfield() && layout.prev_is_bitfield && (this_offset % 8) != 0 &&
      this_offset > layout.prev_bitfield_end)
    AddPaddingBitfield(info, layout.prev_bitfield_end,
                       this_offset - layout.prev_bitfield_end);

  clang::Expr *bit_width = nullptr;
  if (field.IsBitfield())
    bit_width = CreateBitWidthExpr(ast, field.GetBitfieldBitSize());

  clang::CXXRecordDecl *decl = info.clang_decl;
  auto *fd = clang::FieldDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  fd->setDeclContext(decl);
  if (!field.GetName().GetName().empty())
    fd->setDeclName(&ast.Idents.get(field.GetName().GetName()));
  fd->setType(field_qt);
  if (bit_width)
    fd->setBitWidth(bit_width);
  fd->setAccess(clang::AS_public);
  decl->addDecl(fd);
  info.field_bit_offsets[fd] = this_offset;

  layout.prev_is_bitfield = field.IsBitfield();
  if (field.IsBitfield())
    layout.prev_bitfield_end = this_offset + field.GetBitfieldBitSize();
  return fd;
}

/// C11 anonymous struct/union member promotion: make the members of each
/// anonymous member in \p anon_fields reachable on \p decl via
/// IndirectFieldDecls. Nested anonymous members already have
/// IndirectFieldDecls, so extending those chains handles multiple levels.
static void
PromoteAnonymousMembers(clang::ASTContext &ast, clang::CXXRecordDecl *decl,
                        llvm::ArrayRef<clang::FieldDecl *> anon_fields) {
  for (clang::FieldDecl *anon : anon_fields) {
    const auto *rt = anon->getType()->getAs<clang::RecordType>();
    if (!rt)
      continue;
    clang::RecordDecl *nested = rt->getDecl()->getDefinition();
    if (!nested)
      continue;
    for (clang::Decl *d : nested->decls()) {
      llvm::SmallVector<clang::NamedDecl *, 4> chain;
      chain.push_back(anon);
      clang::DeclarationName member_name;
      clang::QualType member_ty;
      if (auto *nf = llvm::dyn_cast<clang::FieldDecl>(d)) {
        // Skip unnamed nested fields (e.g. a nested anonymous member or
        // padding); a nested anonymous member's own members are promoted via
        // its IndirectFieldDecls, handled below.
        if (!nf->getDeclName())
          continue;
        chain.push_back(nf);
        member_name = nf->getDeclName();
        member_ty = nf->getType();
      } else if (auto *nifd = llvm::dyn_cast<clang::IndirectFieldDecl>(d)) {
        for (clang::NamedDecl *link : nifd->chain())
          chain.push_back(link);
        member_name = nifd->getDeclName();
        member_ty = nifd->getType();
      } else {
        continue;
      }
      auto **chain_arr = new (ast) clang::NamedDecl *[chain.size()];
      for (size_t i = 0; i < chain.size(); ++i)
        chain_arr[i] = chain[i];
      auto *ifd = clang::IndirectFieldDecl::Create(
          ast, decl, clang::SourceLocation(), member_name.getAsIdentifierInfo(),
          member_ty, {chain_arr, chain.size()});
      ifd->setAccess(clang::AS_public);
      ifd->setImplicit();
      decl->addDecl(ifd);
    }
  }
}

void ClangASTGenerator::PopulateRecord(clang::RecordDecl *record_decl) {
  auto it = m_records.find(record_decl);
  if (it == m_records.end())
    return;
  RecordInfo &info = *it->second;
  if (info.completed)
    return;
  info.completed = true;

  TypeSystemClike *ts = info.ts;
  ct::RecordType *rec = info.clike_record;
  clang::CXXRecordDecl *decl = info.clang_decl;

  // Make sure the record's members are parsed from debug info before we read
  // them out.
  CompilerType clike_ct = ts->GetCompilerType(rec);
  clike_ct.GetCompleteType();

  // The record may only be forward-declared in this module. Clang needs its
  // definition here, so take it from another module if possible; the clang decl
  // and reverse mapping stay as they are.
  if (!rec->IsComplete())
    RedirectToCrossModuleDefinition(ts, rec);

  // No definition exists anywhere. Leave the decl incomplete so e.g. `fwd->i`
  // is diagnosed as access into an incomplete type rather than a missing
  // member, and stop Clang from asking us to complete it.
  if (!rec->IsComplete()) {
    decl->setHasExternalLexicalStorage(false);
    decl->setHasExternalVisibleStorage(false);
    return;
  }

  // Record which clike record the layout is actually derived from, so
  // LayoutRecord reports a size/base offsets consistent with the fields added
  // below (they may come from a cross-module definition).
  info.layout_record = rec;

  decl->startDefinition();

  // Add the nested types that were generated before the record had a
  // definition (see AddDeclToContext), unless LookupNestedType has moved them
  // to another record since.
  if (auto pending = m_pending_nested_decls.find(decl);
      pending != m_pending_nested_decls.end()) {
    llvm::SmallVector<clang::Decl *, 1> nested = std::move(pending->second);
    m_pending_nested_decls.erase(pending);
    for (clang::Decl *nested_decl : nested)
      if (nested_decl->getLexicalDeclContext() == decl &&
          !decl->containsDecl(nested_decl))
        AddNestedDecl(decl, nested_decl);
  }

  RecordLayoutState layout;

  // Unnamed struct/union members, collected so their members can be promoted
  // (C11 anonymous struct/union) after the field loop.
  llvm::SmallVector<clang::FieldDecl *, 4> anon_fields;

  for (uint32_t i = 0; i < rec->GetNumFields(); ++i) {
    const ct::Field *field = rec->GetFieldAtIndex(i);
    clang::FieldDecl *fd = AddField(*ts, info, *field, layout);
    // A field with no name whose type is a struct/union is a C11 anonymous
    // struct/union member; remember it so we can promote its members below.
    if (fd && field->GetName().GetName().empty() &&
        fd->getType()->isRecordType())
      anon_fields.push_back(fd);
  }

  PromoteAnonymousMembers(m_ast, decl, anon_fields);

  decl->completeDefinition();

  // The members were added directly, so clear external lexical storage;
  // iterating them would otherwise consult an external source, which e.g.
  // `target modules dump ast` doesn't have.
  decl->setHasLoadedFieldsFromExternalStorage(true);
  decl->setHasExternalLexicalStorage(false);
  // Keep external visible storage if the record has nested types, so lookups
  // like `Record::Nested` reach LookupNestedType.
  decl->setHasExternalVisibleStorage(rec->GetNumNestedTypes() != 0);
}

void ClangASTGenerator::BuildParams(clang::FunctionDecl *func,
                                    clang::QualType function_qt,
                                    const clike::FunctionType *clike_fn) {
  const auto *proto = function_qt->getAs<clang::FunctionProtoType>();
  if (!proto)
    return;
  llvm::SmallVector<clang::ParmVarDecl *, 4> params;
  for (unsigned i = 0; i < proto->getNumParams(); ++i) {
    auto *param =
        clang::ParmVarDecl::CreateDeserialized(m_ast, clang::GlobalDeclID());
    param->setDeclContext(func);
    param->setType(proto->getParamType(i));
    param->setStorageClass(clang::SC_None);
    // Carry the parameter's declared name (if any) so clang diagnostics can
    // refer to it by name.
    if (clike_fn) {
      llvm::StringRef pname = clike_fn->GetParameterNameAtIndex(i);
      if (!pname.empty())
        param->setDeclName(&m_ast.Idents.get(pname));
    }
    params.push_back(param);
  }
  func->setParams(params);
}

clang::FunctionDecl *
ClangASTGenerator::GenerateFunction(llvm::StringRef name,
                                    const CompilerType &function_clike_type,
                                    llvm::StringRef asm_label) {
  GenerationGuard guard(*this);
  clang::QualType function_qt = Generate(function_clike_type);
  if (function_qt.isNull() || !function_qt->getAs<clang::FunctionProtoType>())
    return nullptr;
  clang::ASTContext &ast = m_ast;
  auto *clike_fn = llvm::dyn_cast_or_null<ct::FunctionType>(Desugar(
      TypeSystemClike::GetClikeType(function_clike_type.GetOpaqueQualType())));
  return BuildFunction(clang::DeclarationName(&ast.Idents.get(name)),
                       function_qt, asm_label, clike_fn);
}

clang::FunctionDecl *
ClangASTGenerator::GenerateGenericFunction(llvm::StringRef name) {
  // Held while we synthesize (and add) the decl: adding a named decl to the
  // external-visible TU makes clang look that same name up again, which would
  // recurse forever without IsGenerating() set.
  GenerationGuard guard(*this);
  clang::ASTContext &ast = m_ast;
  // A variadic function returning `__unknown_anytype`, mirroring
  // NameSearchContext::AddGenericFunDecl for symbol-only callees. The
  // expression must cast the result to a concrete type; the JIT binds the
  // callee to the symbol's materialized address (no asm label).
  clang::FunctionProtoType::ExtProtoInfo epi;
  epi.Variadic = true;
  clang::QualType func_qt = ast.getFunctionType(
      ast.UnknownAnyTy, llvm::ArrayRef<clang::QualType>(), epi);
  return BuildFunction(clang::DeclarationName(&ast.Idents.get(name)), func_qt,
                       /*asm_label=*/{});
}

clang::FunctionDecl *ClangASTGenerator::BuildFunction(
    clang::DeclarationName name, clang::QualType function_qt,
    llvm::StringRef asm_label, const clike::FunctionType *clike_fn) {
  clang::ASTContext &ast = m_ast;
  clang::DeclContext *dc = ast.getTranslationUnitDecl();
  auto *fd =
      clang::FunctionDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  fd->setDeclContext(dc);
  fd->setDeclName(name);
  fd->setType(function_qt);
  fd->setStorageClass(clang::SC_Extern);
  fd->setConstexprKind(clang::ConstexprSpecKind::Unspecified);
  if (!asm_label.empty())
    fd->addAttr(clang::AsmLabelAttr::CreateImplicit(ast, asm_label));
  BuildParams(fd, function_qt, clike_fn);
  dc->addDecl(fd);
  return fd;
}

void ClangASTGenerator::EnsureComplete(clang::QualType qt) {
  if (qt.isNull())
    return;
  // Peel array element types (embedded by value); pointers/references stop the
  // recursion because they only need a forward declaration.
  const clang::Type *type = qt.getCanonicalType().getTypePtr();
  while (const clang::ArrayType *at =
             m_ast.getAsArrayType(clang::QualType(type, 0)))
    type = at->getElementType().getCanonicalType().getTypePtr();
  if (auto *rd = type->getAsCXXRecordDecl()) {
    CompleteRecord(rd);
    // Records embedded by value must be complete for clang's layout, so give
    // one with no definition anywhere (e.g. due to -flimit-debug-info) an empty
    // one, like SetDeclIsForcefullyCompleted. A complete clike record means we
    // re-entered while populating it, so leave it alone.
    auto info_it = m_records.find(rd);
    if (info_it != m_records.end() && !rd->isCompleteDefinition() &&
        !info_it->second->clike_record->IsComplete()) {
      auto *mrd = const_cast<clang::CXXRecordDecl *>(rd);
      mrd->startDefinition();
      mrd->completeDefinition();
      mrd->setHasExternalLexicalStorage(false);
      mrd->setHasExternalVisibleStorage(false);
    }
  }
}

bool ClangASTGenerator::CompleteRecord(clang::TagDecl *tag_decl) {
  GenerationGuard guard(*this);
  auto *record_decl = llvm::dyn_cast<clang::RecordDecl>(tag_decl);
  if (!record_decl)
    return false;
  if (m_records.find(record_decl) == m_records.end())
    return false;
  PopulateRecord(record_decl);
  return true;
}

clang::NamedDecl *
ClangASTGenerator::LookupNestedType(const clang::RecordDecl *record_decl,
                                    llvm::StringRef name) {
  GenerationGuard guard(*this);
  auto it = m_records.find(record_decl);
  if (it == m_records.end())
    return nullptr;
  RecordInfo &info = *it->second;

  // Reuse a nested type we already resolved and parented into this record.
  if (auto cached = info.nested_types.find(name);
      cached != info.nested_types.end())
    return cached->second;

  ct::RecordType *rec = info.clike_record;
  TypeSystemClike &ts = *info.ts;
  // Make sure the record's members (including nested types) have been parsed
  // from debug info.
  ts.GetCompilerType(rec).GetCompleteType();

  ct::Type *nested = rec->GetNestedTypeWithName(name);
  if (!nested)
    return nullptr;

  // The nested decl is normally already in this record, but not if it was
  // generated via a same-named record (see m_records_by_name), so re-parent it.
  // Generation only creates a forward declaration, so this can't recurse.
  clang::QualType nested_qt = GenerateType(ts, nested);
  if (nested_qt.isNull())
    return nullptr;
  clang::NamedDecl *nested_decl = nullptr;
  // Check for a typedef first, as getAs<TagType>() sees through a typedef
  // aliasing a record and the lookup must return the TypedefDecl.
  if (const auto *tdt = nested_qt->getAs<clang::TypedefType>())
    nested_decl = tdt->getDecl();
  else if (const auto *tt = nested_qt->getAs<clang::TagType>())
    nested_decl = tt->getDecl();
  if (!nested_decl)
    return nullptr;

  auto *decl = const_cast<clang::CXXRecordDecl *>(info.clang_decl);
  if (!decl->containsDecl(nested_decl)) {
    if (auto *old_ctx = nested_decl->getLexicalDeclContext();
        old_ctx && old_ctx->containsDecl(nested_decl))
      old_ctx->removeDecl(nested_decl);
    nested_decl->setDeclContext(decl);
    nested_decl->setLexicalDeclContext(decl);
    nested_decl->setAccess(clang::AS_public);
    decl->addDecl(nested_decl);
  }
  info.nested_types[name] = nested_decl;
  return nested_decl;
}

bool ClangASTGenerator::LayoutRecord(
    const clang::RecordDecl *record_decl, uint64_t &size, uint64_t &alignment,
    llvm::DenseMap<const clang::FieldDecl *, uint64_t> &field_offsets,
    llvm::DenseMap<const clang::CXXRecordDecl *, clang::CharUnits>
        &base_offsets,
    llvm::DenseMap<const clang::CXXRecordDecl *, clang::CharUnits>
        &vbase_offsets) {
  GenerationGuard guard(*this);
  auto it = m_records.find(record_decl);
  if (it == m_records.end())
    return false;
  RecordInfo &info = *it->second;
  ct::RecordType *rec = info.clike_record;

  // Make sure the record is populated so we can iterate its clang fields.
  PopulateRecord(const_cast<clang::RecordDecl *>(record_decl));

  // PopulateRecord may have read the layout from a cross-module complete
  // definition rather than info.clike_record (which can be a forward
  // declaration in its own module); use that same record for the size/base
  // offsets.
  if (info.layout_record)
    rec = info.layout_record;

  uint64_t byte_size = rec->GetByteSize().value_or(0);
  size = byte_size * 8;

  // RecordType::GetAlignmentInBits prefers DW_AT_alignment, else derives one
  // consistent with the size as Clang requires. Records without a size are
  // byte-aligned.
  alignment = rec->GetAlignmentInBits().value_or(8);

  // Field offsets (in bits). PopulateRecord recorded the offset of every field
  // decl it added -- including the synthetic unnamed bitfields -- so report
  // those directly (a parallel walk of the clike fields would miss the
  // synthetic ones and misalign the rest).
  for (const clang::FieldDecl *fd : record_decl->fields()) {
    auto offset_it = info.field_bit_offsets.find(fd);
    if (offset_it != info.field_bit_offsets.end())
      field_offsets[fd] = offset_it->second;
  }

  (void)base_offsets;
  (void)vbase_offsets;
  return true;
}
