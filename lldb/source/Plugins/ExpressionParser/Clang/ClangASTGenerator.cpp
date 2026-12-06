//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClangASTGenerator.h"

#include "Plugins/ExpressionParser/Clang/ClangModulesDeclVendor.h"
#include "Plugins/ExpressionParser/Clang/ClangPersistentVariables.h"
#include "Plugins/ExpressionParser/Clang/ClangTypeConverter.h"
#include "Plugins/ExpressionParser/Clang/CppModuleHandler.h"
#include "Plugins/LanguageRuntime/ObjC/ObjCLanguageRuntime.h"
#include "Plugins/TypeSystem/Clike/C/ArrayType.h"
#include "Plugins/TypeSystem/Clike/C/BlockPointerType.h"
#include "Plugins/TypeSystem/Clike/C/CVQualifiedType.h"
#include "Plugins/TypeSystem/Clike/C/ComplexType.h"
#include "Plugins/TypeSystem/Clike/C/ElaboratedType.h"
#include "Plugins/TypeSystem/Clike/C/EnumType.h"
#include "Plugins/TypeSystem/Clike/C/FunctionType.h"
#include "Plugins/TypeSystem/Clike/C/PointerType.h"
#include "Plugins/TypeSystem/Clike/C/PtrAuthType.h"
#include "Plugins/TypeSystem/Clike/C/TypedefType.h"
#include "Plugins/TypeSystem/Clike/Context.h"
#include "Plugins/TypeSystem/Clike/Cpp/ClassType.h"
#include "Plugins/TypeSystem/Clike/Cpp/Namespace.h"
#include "Plugins/TypeSystem/Clike/Cpp/ReferenceType.h"
#include "Plugins/TypeSystem/Clike/ObjC/Interface.h"
#include "Plugins/TypeSystem/Clike/RecordType.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Core/Module.h"
#include "lldb/Core/ModuleList.h"
#include "lldb/Host/FileSystem.h"
#include "lldb/Symbol/CompilerDecl.h"
#include "lldb/Symbol/Type.h"
#include "lldb/Symbol/TypeMap.h"
#include "lldb/Target/Target.h"
#include "lldb/Utility/LLDBLog.h"
#include "lldb/Utility/Log.h"

#include "clang/AST/ASTConsumer.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/CXXInheritance.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclObjC.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/DeclarationName.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/RecordLayout.h"
#include "clang/AST/VTableBuilder.h"
#include "clang/Basic/Builtins.h"
#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/DiagnosticOptions.h"
#include "clang/Basic/FileManager.h"
#include "clang/Basic/IdentifierTable.h"
#include "clang/Basic/LangOptions.h"
#include "clang/Basic/OperatorKinds.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Basic/Specifiers.h"
#include "clang/Basic/TargetInfo.h"
#include "clang/Basic/TargetOptions.h"
#include "clang/Frontend/ASTConsumers.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/StringSwitch.h"

#include <algorithm>

using namespace lldb_private;
using namespace lldb;
namespace ct = clike;

/// Map the spelling after `operator` (e.g. `==`) to its
/// clang::OverloadedOperatorKind, or OO_None if \p spelling is not an
/// overloadable operator token (e.g. a conversion operator).
static clang::OverloadedOperatorKind
GetOverloadedOperatorKind(llvm::StringRef spelling) {
  return llvm::StringSwitch<clang::OverloadedOperatorKind>(spelling)
      .Case("new", clang::OO_New)
      .Case("delete", clang::OO_Delete)
      .Case("new[]", clang::OO_Array_New)
      .Case("delete[]", clang::OO_Array_Delete)
      .Case("+", clang::OO_Plus)
      .Case("-", clang::OO_Minus)
      .Case("*", clang::OO_Star)
      .Case("/", clang::OO_Slash)
      .Case("%", clang::OO_Percent)
      .Case("^", clang::OO_Caret)
      .Case("&", clang::OO_Amp)
      .Case("|", clang::OO_Pipe)
      .Case("~", clang::OO_Tilde)
      .Case("!", clang::OO_Exclaim)
      .Case("=", clang::OO_Equal)
      .Case("<", clang::OO_Less)
      .Case(">", clang::OO_Greater)
      .Case("+=", clang::OO_PlusEqual)
      .Case("-=", clang::OO_MinusEqual)
      .Case("*=", clang::OO_StarEqual)
      .Case("/=", clang::OO_SlashEqual)
      .Case("%=", clang::OO_PercentEqual)
      .Case("^=", clang::OO_CaretEqual)
      .Case("&=", clang::OO_AmpEqual)
      .Case("|=", clang::OO_PipeEqual)
      .Case("<<", clang::OO_LessLess)
      .Case(">>", clang::OO_GreaterGreater)
      .Case("<<=", clang::OO_LessLessEqual)
      .Case(">>=", clang::OO_GreaterGreaterEqual)
      .Case("==", clang::OO_EqualEqual)
      .Case("!=", clang::OO_ExclaimEqual)
      .Case("<=", clang::OO_LessEqual)
      .Case(">=", clang::OO_GreaterEqual)
      .Case("<=>", clang::OO_Spaceship)
      .Case("&&", clang::OO_AmpAmp)
      .Case("||", clang::OO_PipePipe)
      .Case("++", clang::OO_PlusPlus)
      .Case("--", clang::OO_MinusMinus)
      .Case(",", clang::OO_Comma)
      .Case("->*", clang::OO_ArrowStar)
      .Case("->", clang::OO_Arrow)
      .Case("()", clang::OO_Call)
      .Case("[]", clang::OO_Subscript)
      .Case("co_await", clang::OO_Coawait)
      .Default(clang::OO_None);
}

/// Checks whether \p m1 is an overload of \p m2 (as opposed to an override).
/// Two virtual methods that merely share a name but differ in signature are
/// overloads and need distinct vtable slots; an override shares its base
/// method's slot. Mirrors TypeSystemClang::isOverload.
static bool IsOverload(clang::CXXMethodDecl *m1, clang::CXXMethodDecl *m2) {
  // FIXME: This should detect covariant return types, but currently doesn't
  // (matching TypeSystemClang).
  clang::ASTContext &context = m1->getASTContext();
  const auto *m1Type = llvm::cast<clang::FunctionProtoType>(
      context.getCanonicalType(m1->getType()));
  const auto *m2Type = llvm::cast<clang::FunctionProtoType>(
      context.getCanonicalType(m2->getType()));

  auto compareArgTypes = [&context](const clang::QualType &m1p,
                                    const clang::QualType &m2p) {
    return context.hasSameType(m1p.getUnqualifiedType(),
                               m2p.getUnqualifiedType());
  };

  return (m1->getNumParams() != m2->getNumParams()) ||
         !std::equal(m1Type->param_type_begin(), m1Type->param_type_end(),
                     m2Type->param_type_begin(), compareArgTypes);
}

/// If \p decl is virtual, record the base methods it overrides. IRGen needs
/// this to reuse the base method's vtable slot; without it virtual calls go
/// through the wrong slot. Mirrors TypeSystemClang::addOverridesForMethod.
static void AddOverridesForMethod(clang::CXXMethodDecl *decl) {
  if (!decl->isVirtual())
    return;

  clang::CXXBasePaths paths;
  llvm::SmallVector<clang::NamedDecl *, 4> decls;

  auto find_overridden_methods =
      [&decls, decl](const clang::CXXBaseSpecifier *specifier,
                     clang::CXXBasePath &path) {
        if (auto *base_record = specifier->getType()->getAsCXXRecordDecl()) {
          // lookupInBases also visits bases without a definition, and querying
          // their members asserts. Bases a method overrides were already
          // completed by PopulateRecord, so this only skips unrelated bases.
          if (!base_record->hasDefinition())
            return false;

          clang::DeclarationName name = decl->getDeclName();

          // A destructor overrides the base destructor iff the base one is
          // virtual (destructors don't match by name/signature otherwise).
          if (name.getNameKind() == clang::DeclarationName::CXXDestructorName) {
            if (auto *baseDtorDecl = base_record->getDestructor()) {
              if (baseDtorDecl->isVirtual()) {
                decls.push_back(baseDtorDecl);
                return true;
              }
              return false;
            }
          }

          // Otherwise, search for the name in the base class.
          for (path.Decls = base_record->lookup(name).begin();
               path.Decls != path.Decls.end(); ++path.Decls) {
            if (auto *method_decl =
                    llvm::dyn_cast<clang::CXXMethodDecl>(*path.Decls))
              if (method_decl->isVirtual() && !IsOverload(decl, method_decl)) {
                decls.push_back(method_decl);
                return true;
              }
          }
        }
        return false;
      };

  if (decl->getParent()->lookupInBases(find_overridden_methods, paths))
    for (auto *overridden_decl : decls)
      decl->addOverriddenMethod(
          llvm::cast<clang::CXXMethodDecl>(overridden_decl));
}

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

/// The name a named type is declared under in its clang DeclContext.
static llvm::StringRef unqualifiedName(ct::Type *t) {
  llvm::StringRef n = t->GetUnqualifiedName().GetName();
  return n.empty() ? t->GetName().GetName() : n;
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

  // Reuse a namespace an imported C++ module already created in `parent` (e.g.
  // `std`). A second NamespaceDecl with the same name makes unqualified
  // references ambiguous.
  if (ident) {
    if (clang::NamespaceDecl *existing =
            CppModuleHandler::FindImportedNamespace(
                parent, clike_ns->GetName().GetName())) {
      clang::Decl::castToDeclContext(existing)->setHasExternalVisibleStorage(
          true);
      RegisterNamespace(clike_ns, existing);
      m_namespace_decls[existing] = clike_ns;
      return clang::Decl::castToDeclContext(existing);
    }
  }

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
  // This is the type directly requested by the expression parser, so build a
  // full template specialization decl for it if it is a template-id (needed for
  // template-id name lookup). Everything reached transitively from here stays
  // lazy (build_template_spec defaults to false).
  return GenerateType(*ts, type, /*build_template_spec=*/true);
}

void ClangASTGenerator::DumpRecords(TypeSystemClike &ts,
                                    const llvm::Triple &triple,
                                    llvm::ArrayRef<CompilerType> records,
                                    llvm::raw_ostream &output,
                                    llvm::StringRef filter, bool show_color) {
  // Build a throwaway clang::ASTContext for the module's target. Mirrors
  // TypeSystemClang::CreateASTContext(); everything here is owned locally and
  // torn down when this function returns.
  clang::LangOptions lang_opts;
  lang_opts.CPlusPlus = true;
  lang_opts.CPlusPlus11 = true;

  clang::IdentifierTable idents(lang_opts, nullptr);
  clang::Builtin::Context builtins;
  clang::SelectorTable selectors;

  clang::FileSystemOptions file_system_options;
  clang::FileManager file_manager(
      file_system_options, FileSystem::Instance().GetVirtualFileSystem());

  auto diag_options = std::make_shared<clang::DiagnosticOptions>();
  clang::DiagnosticsEngine diagnostics(clang::DiagnosticIDs::create(),
                                       *diag_options);
  // Laying out a record (getASTRecordLayout -> FinishLayout) can emit a
  // diagnostic, and a DiagnosticsEngine with no consumer asserts
  // ("DiagnosticClient not set!") the moment one is reported. This throwaway
  // context does no real diagnostics, so install an ignoring consumer.
  diagnostics.setClient(new clang::IgnoringDiagConsumer(),
                        /*ShouldOwnClient=*/true);
  clang::SourceManager source_manager(diagnostics, file_manager);

  clang::ASTContext ast(lang_opts, source_manager, idents, selectors, builtins,
                        clang::TranslationUnitKind::TU_Complete);
  ast.getDiagnostics().getDiagnosticOptions().setShowColors(
      show_color ? clang::ShowColorsKind::On : clang::ShowColorsKind::Off);

  auto target_options = std::make_shared<clang::TargetOptions>();
  target_options->Triple = triple.str();
  if (clang::TargetInfo *target_info = clang::TargetInfo::CreateTargetInfo(
          ast.getDiagnostics(), *target_options))
    ast.InitBuiltinTypes(*target_info);

  // Generate() only hands out forward declarations and this context has no
  // external source, so complete records explicitly. Only complete those
  // already complete in the clike model; forcing the rest defeats lazy
  // completion, which the lazy-loading test checks.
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
  // storage so they print as undeserialized like in TypeSystemClang, which the
  // lazy-loading test relies on.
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

std::optional<uint64_t> ClangASTGenerator::ComputeVBaseOffsetOffset(
    TypeSystemClike &ts, const llvm::Triple &triple,
    const CompilerType &derived, const CompilerType &vbase) {
  // Build a throwaway clang::ASTContext for the target, exactly as DumpRecords
  // does. Everything here is owned locally and torn down on return.
  clang::LangOptions lang_opts;
  lang_opts.CPlusPlus = true;
  lang_opts.CPlusPlus11 = true;

  clang::IdentifierTable idents(lang_opts, nullptr);
  clang::Builtin::Context builtins;
  clang::SelectorTable selectors;

  clang::FileSystemOptions file_system_options;
  clang::FileManager file_manager(
      file_system_options, FileSystem::Instance().GetVirtualFileSystem());

  auto diag_options = std::make_shared<clang::DiagnosticOptions>();
  clang::DiagnosticsEngine diagnostics(clang::DiagnosticIDs::create(),
                                       *diag_options);
  // Laying out a record (getASTRecordLayout -> FinishLayout) can emit a
  // diagnostic, and a DiagnosticsEngine with no consumer asserts
  // ("DiagnosticClient not set!") the moment one is reported. This throwaway
  // context does no real diagnostics, so install an ignoring consumer.
  diagnostics.setClient(new clang::IgnoringDiagConsumer(),
                        /*ShouldOwnClient=*/true);
  clang::SourceManager source_manager(diagnostics, file_manager);

  clang::ASTContext ast(lang_opts, source_manager, idents, selectors, builtins,
                        clang::TranslationUnitKind::TU_Complete);

  auto target_options = std::make_shared<clang::TargetOptions>();
  target_options->Triple = triple.str();
  clang::TargetInfo *target_info = clang::TargetInfo::CreateTargetInfo(
      ast.getDiagnostics(), *target_options);
  if (!target_info)
    return std::nullopt;
  ast.InitBuiltinTypes(*target_info);

  // EnsureComplete also completes the bases. LayoutRecord omits virtual bases
  // from its offsets, so clang lays them out itself, giving the vtable layout
  // we query.
  ClangASTGenerator generator(ast);
  clang::QualType derived_qt = generator.Generate(derived);
  if (derived_qt.isNull())
    return std::nullopt;
  generator.EnsureComplete(derived_qt);

  // The vbase decl must live in the same context; generating it just returns
  // the record already created while completing the derived record (identity is
  // keyed on the cpp record), so this does not create a second decl.
  clang::QualType vbase_qt = generator.Generate(vbase);
  if (vbase_qt.isNull())
    return std::nullopt;

  const auto *derived_decl = derived_qt->getAsCXXRecordDecl();
  const auto *vbase_decl = vbase_qt->getAsCXXRecordDecl();
  if (!derived_decl || !vbase_decl || !derived_decl->isCompleteDefinition())
    return std::nullopt;
  // A vtable-relative vbase offset only exists when the derived type has a
  // vtable. A class with a virtual base is a "dynamic class" (it needs a vtable
  // to store the vbase offset) even if it declares no virtual member functions,
  // so query isDynamicClass() rather than isPolymorphic().
  if (!derived_decl->isDynamicClass())
    return std::nullopt;

  clang::VTableContextBase *vtable_ctx = ast.getVTableContext();
  if (!vtable_ctx || vtable_ctx->isMicrosoft())
    return std::nullopt;
  auto &itanium = static_cast<clang::ItaniumVTableContext &>(*vtable_ctx);

  clang::CharUnits ooo =
      itanium.getVirtualBaseOffsetOffset(derived_decl, vbase_decl);
  // getVirtualBaseOffsetOffset returns a negative offset from the vtable
  // pointer; TypeSystemClike's ReadVirtualBaseOffset subtracts a positive
  // value.
  int64_t q = ooo.getQuantity();
  if (q >= 0)
    return std::nullopt;
  return static_cast<uint64_t>(-q);
}

clang::QualType ClangASTGenerator::GenerateBuiltin(ct::Type *clike_type) {
  clang::ASTContext &ast = m_ast;
  llvm::StringRef name = clike_type->GetName().GetName();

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

// The set of std templates for which pulling the module definition (with its
// inline member-function bodies) is both useful and safe. Mirrors
// CxxModuleHandler's m_supported_templates.
static bool IsSupportedStdModuleTemplate(llvm::StringRef base_name) {
  static constexpr llvm::StringLiteral kSupported[] = {
      // containers
      "array", "deque", "forward_list", "list", "queue", "stack", "vector",
      // pointers
      "shared_ptr", "unique_ptr", "weak_ptr",
      // iterator
      "move_iterator", "__wrap_iter",
      // utility
      "allocator", "pair", "default_delete"};
  for (llvm::StringRef s : kSupported)
    if (base_name == s)
      return true;
  return false;
}

clang::CXXRecordDecl *ClangASTGenerator::TryGetStdModuleSpecialization(
    TypeSystemClike &ts, ct::RecordType *rec, llvm::StringRef qualified_name,
    llvm::StringRef base_name) {
  clang::ASTContext &ast = m_ast;

  // Only meaningful when a C++ module was loaded for this parse (the parser
  // turned on Modules and installed the module's ASTReader as the priority
  // external source -- see SetupImportStdModuleLangOpts / createASTReader).
  if (!ast.getLangOpts().Modules)
    return nullptr;

  // Only std templates we explicitly support, and only names actually in the
  // std namespace (`std::unique_ptr<...>` / `std::__1::unique_ptr<...>`).
  if (!IsSupportedStdModuleTemplate(base_name))
    return nullptr;
  if (!qualified_name.starts_with("std::"))
    return nullptr;

  // Use a real lookup rather than noload_lookup so the module's ASTReader can
  // deserialize `std`. This doesn't reenter our external source as the
  // ASTReader is the priority source (see
  // CppModuleHandler::FindImportedNamespace).
  clang::TranslationUnitDecl *tu = ast.getTranslationUnitDecl();
  clang::NamespaceDecl *std_ns = nullptr;
  {
    clang::IdentifierInfo &ii = ast.Idents.get("std");
    for (clang::NamedDecl *d : tu->lookup(clang::DeclarationName(&ii))) {
      if (auto *ns = llvm::dyn_cast<clang::NamespaceDecl>(d)) {
        std_ns = ns;
        break;
      }
    }
  }
  if (!std_ns)
    return nullptr;

  // Look the bare template name up inside std (its primary context so an inline
  // namespace like std::__1 is transparently searched).
  clang::ClassTemplateDecl *class_template = nullptr;
  {
    clang::IdentifierInfo &ii = ast.Idents.get(base_name);
    clang::DeclContext *std_ctx = std_ns->getPrimaryContext();
    for (clang::NamedDecl *d : std_ctx->lookup(clang::DeclarationName(&ii))) {
      if (auto *ctd = llvm::dyn_cast<clang::ClassTemplateDecl>(d)) {
        class_template = ctd;
        break;
      }
    }
  }
  if (!class_template)
    return nullptr;

  // Translate the modeled cpp template arguments into clang TemplateArguments,
  // reusing the same conversions as BuildClassTemplateSpecializationDecl. Any
  // argument kind we can't model makes us bail (the caller then synthesizes a
  // debug-info record).
  llvm::SmallVector<clang::TemplateArgument, 4> args;
  for (uint32_t i = 0; i < rec->GetNumTemplateArguments(); ++i) {
    const ct::TemplateArgument *arg = rec->GetTemplateArgumentAtIndex(i);
    if (!arg)
      return nullptr;
    if (arg->kind == lldb::eTemplateArgumentKindType) {
      if (!arg->type)
        return nullptr;
      clang::QualType arg_qt =
          GenerateType(ts, &arg->type->Get(), /*build_template_spec=*/true);
      if (arg_qt.isNull())
        return nullptr;
      args.push_back(clang::TemplateArgument(ast.getCanonicalType(arg_qt)));
    } else if (arg->kind == lldb::eTemplateArgumentKindIntegral) {
      if (!arg->type)
        return nullptr;
      clang::QualType arg_qt = GenerateType(ts, &arg->type->Get());
      if (arg_qt.isNull() || !arg_qt->isIntegralOrEnumerationType())
        return nullptr;
      const bool is_signed =
          arg->type->Get().GetEncoding() == lldb::eEncodingSint;
      unsigned width = ast.getIntWidth(arg_qt);
      llvm::APSInt value(llvm::APInt(width, arg->integral_value, is_signed),
                         !is_signed);
      args.push_back(clang::TemplateArgument(ast, value, arg_qt));
    } else {
      return nullptr;
    }
  }

  // Reuse an existing specialization if the module already has one matching our
  // arguments; otherwise create it against the module's class template so it
  // instantiates from the module's (source-backed) pattern. Mirrors
  // CxxModuleHandler::tryInstantiateStdTemplate.
  llvm::FoldingSetInsertToken insert_pos;
  clang::ClassTemplateSpecializationDecl *result =
      class_template->findSpecialization(args, insert_pos);
  if (result)
    return result;

  result = clang::ClassTemplateSpecializationDecl::Create(
      ast, class_template->getTemplatedDecl()->getTagKind(),
      class_template->getDeclContext(),
      class_template->getTemplatedDecl()->getLocation(),
      class_template->getLocation(), class_template, args,
      /*StrictPackMatch=*/false,
      /*PrevDecl=*/nullptr);
  class_template->AddSpecialization(result, insert_pos);
  if (class_template->isOutOfLine())
    result->setLexicalDeclContext(class_template->getLexicalDeclContext());
  return result;
}

clang::CXXRecordDecl *ClangASTGenerator::BuildClassTemplateSpecializationDecl(
    TypeSystemClike &ts, ct::RecordType *rec, clang::TagTypeKind kind,
    clang::DeclContext *decl_ctx, llvm::StringRef base_name) {
  clang::ASTContext &ast = m_ast;
  if (base_name.empty())
    return nullptr;

  // Build template arguments and parameters from the clike template arguments,
  // like TypeSystemClang's CreateTemplateParameterList. Unsupported argument
  // kinds (e.g. template template arguments) make the caller fall back to a
  // plain record.
  llvm::SmallVector<clang::TemplateArgument, 4> args;
  llvm::SmallVector<clang::NamedDecl *, 4> param_decls;
  clang::DeclContext *tu = ast.getTranslationUnitDecl();
  const unsigned depth = 0;
  for (uint32_t i = 0; i < rec->GetNumTemplateArguments(); ++i) {
    const ct::TemplateArgument *arg = rec->GetTemplateArgumentAtIndex(i);
    if (!arg)
      return nullptr;
    if (arg->kind == lldb::eTemplateArgumentKindType) {
      // Generate type arguments lazily; force-completing them would cascade
      // through the whole template-argument graph.
      if (!arg->type)
        return nullptr;
      clang::QualType arg_qt =
          GenerateType(ts, &arg->type->Get(), /*build_template_spec=*/false);
      if (arg_qt.isNull())
        return nullptr;
      args.push_back(clang::TemplateArgument(arg_qt));
      param_decls.push_back(clang::TemplateTypeParmDecl::Create(
          ast, tu, clang::SourceLocation(), clang::SourceLocation(), depth, i,
          /*Id=*/nullptr, /*Typename=*/false, /*ParameterPack=*/false));
    } else if (arg->kind == lldb::eTemplateArgumentKindIntegral) {
      if (!arg->type)
        return nullptr;
      clang::QualType arg_qt = GenerateType(ts, &arg->type->Get());
      if (arg_qt.isNull() || !arg_qt->isIntegralOrEnumerationType())
        return nullptr;
      const bool is_signed =
          arg->type->Get().GetEncoding() == lldb::eEncodingSint;
      unsigned width = ast.getIntWidth(arg_qt);
      llvm::APSInt value(llvm::APInt(width, arg->integral_value, is_signed),
                         !is_signed);
      args.push_back(clang::TemplateArgument(ast, value, arg_qt));
      param_decls.push_back(clang::NonTypeTemplateParmDecl::Create(
          ast, tu, clang::SourceLocation(), clang::SourceLocation(), depth, i,
          /*Id=*/nullptr, arg_qt, /*ParameterPack=*/false,
          ast.getTrivialTypeSourceInfo(arg_qt)));
    } else {
      return nullptr;
    }
  }

  clang::IdentifierInfo &ii = ast.Idents.get(base_name);
  clang::DeclarationName decl_name(&ii);

  clang::TemplateParameterList *param_list =
      clang::TemplateParameterList::Create(
          ast, clang::SourceLocation(), clang::SourceLocation(), param_decls,
          clang::SourceLocation(), /*RequiresClause=*/nullptr);

  // The bare template's pattern record (a forward declaration; a class template
  // has "specializations" but the pattern itself is never defined here).
  auto *pattern =
      clang::CXXRecordDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  pattern->setTagKind(kind);
  pattern->setDeclContext(decl_ctx);
  pattern->setDeclName(decl_name);
  for (clang::NamedDecl *param : param_decls)
    param->setDeclContext(pattern);

  auto *class_template =
      clang::ClassTemplateDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  class_template->setDeclContext(decl_ctx);
  class_template->setDeclName(decl_name);
  class_template->setTemplateParameters(param_list);
  class_template->init(pattern);
  pattern->setDescribedClassTemplate(class_template);
  class_template->setAccess(clang::AS_public);
  AddDeclToContext(decl_ctx, class_template);

  auto *spec = clang::ClassTemplateSpecializationDecl::CreateDeserialized(
      ast, clang::GlobalDeclID());
  spec->setTagKind(kind);
  spec->setDeclContext(decl_ctx);
  spec->setInstantiationOf(class_template);
  spec->setTemplateArgs(clang::TemplateArgumentList::CreateCopy(ast, args));
  llvm::FoldingSetInsertToken insert_pos;
  if (!class_template->findSpecialization(args, insert_pos))
    class_template->AddSpecialization(spec, insert_pos);
  spec->setDeclName(decl_name);
  spec->setStrictPackMatch(false);
  spec->setSpecializationKind(clang::TSK_ExplicitSpecialization);
  spec->setAccess(clang::AS_public);
  AddDeclToContext(decl_ctx, spec);

  // Completed lazily like every other generated record (see PopulateRecord).
  spec->setHasExternalLexicalStorage(true);
  spec->setHasExternalVisibleStorage(true);
  return spec;
}

clang::QualType ClangASTGenerator::GenerateType(TypeSystemClike &ts,
                                                ct::Type *clike_type,
                                                bool build_template_spec) {
  if (!clike_type)
    return {};

  // Return the cached translation if we already generated this type. This also
  // breaks cycles (e.g. a record that transitively points back to itself).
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

  // Objective-C interfaces and records register the type they generate
  // themselves.
  if (auto *iface = llvm::dyn_cast<ct::ObjCInterfaceType>(clike_type))
    return GenerateObjCInterfaceType(ts, iface, decl_ctx);
  if (auto *rec = llvm::dyn_cast<ct::RecordType>(clike_type))
    return GenerateRecordType(ts, rec, decl_ctx, build_template_spec);

  if (auto *ptr = llvm::dyn_cast<ct::PointerType>(clike_type)) {
    result = GeneratePointerType(ts, ptr);
  } else if (auto *ref = llvm::dyn_cast<ct::ReferenceType>(clike_type)) {
    result = GenerateReferenceType(ts, ref);
  } else if (auto *arr = llvm::dyn_cast<ct::ArrayType>(clike_type)) {
    result = GenerateArrayType(ts, arr);
  } else if (auto *td = llvm::dyn_cast<ct::TypedefType>(clike_type)) {
    // DWARF describes `id` as a typedef of `objc_object *`, but clang's ObjC
    // semantics (implicit conversions, message sends) only apply to the builtin
    // `id`. `Class` and `SEL` stay typedefs, as mapping them breaks
    // reverse-mapping the `_cmd`/`self` locals.
    if (m_ast.getLangOpts().ObjC && unqualifiedName(td) == "id")
      return m_ast.getObjCIdType();
    result = GenerateTypedefType(ts, td, decl_ctx);
  } else if (auto *cv = llvm::dyn_cast<ct::CVQualifiedType>(clike_type)) {
    result = GenerateCVQualifiedType(ts, cv);
  } else if (auto *pa = llvm::dyn_cast<ct::PtrAuthType>(clike_type)) {
    result = GeneratePtrAuthType(ts, pa);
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
    LLDB_LOG(log, "ClangASTGenerator: failed to translate cpp type '{0}'",
             clike_type->GetName().GetName());
    return {};
  }

  m_generated[clike_type] = result.getAsOpaquePtr();
  noteReverse(m_reverse, m_type_owner, ts, result, clike_type);
  return result;
}

clang::QualType
ClangASTGenerator::GenerateObjCInterfaceType(TypeSystemClike &ts,
                                             ct::ObjCInterfaceType *iface,
                                             clang::DeclContext *decl_ctx) {
  clang::ASTContext &ast = m_ast;
  // ObjC classes become ObjCInterfaceDecls so their ivars get the ObjC runtime
  // layout (see PopulateObjCInterface). They start as forward declarations that
  // CompleteObjCInterface completes.
  llvm::StringRef name = unqualifiedName(iface);
  // Unify by name, see m_objc_interfaces_by_name.
  if (!name.empty()) {
    auto by_name = m_objc_interfaces_by_name.find(name);
    if (by_name != m_objc_interfaces_by_name.end()) {
      clang::QualType result = ast.getObjCInterfaceType(by_name->second);
      m_generated[iface] = result.getAsOpaquePtr();
      // Leave m_reverse pointing at the cpp type the decl was first generated
      // for (its ObjCInterfaceInfo drives completion), like the record path.
      return result;
    }
  }
  auto *decl =
      clang::ObjCInterfaceDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  decl->setDeclContext(decl_ctx);
  if (!name.empty())
    decl->setDeclName(&ast.Idents.get(name));
  AddDeclToContext(decl_ctx, decl);
  // Ask clang to call back into us (CompleteType(ObjCInterfaceDecl*)) before
  // it needs the definition.
  decl->setHasExternalLexicalStorage(true);
  decl->setHasExternalVisibleStorage(true);

  clang::QualType result = ast.getObjCInterfaceType(decl);
  auto info = std::make_unique<ObjCInterfaceInfo>();
  info->ts = &ts;
  info->clike_iface = iface;
  info->clang_decl = decl;
  m_objc_interfaces[decl] = std::move(info);
  if (!name.empty())
    m_objc_interfaces_by_name[name] = decl;
  m_generated[iface] = result.getAsOpaquePtr();
  noteReverse(m_reverse, m_type_owner, ts, result, iface);
  return result;
}

clang::QualType
ClangASTGenerator::GenerateRecordType(TypeSystemClike &ts, ct::RecordType *rec,
                                      clang::DeclContext *decl_ctx,
                                      bool build_template_spec) {
  clang::ASTContext &ast = m_ast;
  clang::QualType result;
  // Records are created as forward declarations and completed on demand (see
  // PopulateRecord). This mirrors lazy DWARF parsing and keeps cycles finite.
  clang::TagTypeKind kind =
      rec->IsUnion() ? clang::TagTypeKind::Union
                     : (rec->IsClassKeyword() ? clang::TagTypeKind::Class
                                              : clang::TagTypeKind::Struct);
  // A class-template instantiation becomes a ClassTemplateSpecializationDecl so
  // template-ids like `TestObj<int>` resolve. That requires completing the
  // record, so only try if its own name component is a template-id. The
  // qualified name keeps the `<...>` even with -gsimple-template-names.
  llvm::StringRef name = unqualifiedName(rec);
  llvm::StringRef full_name = rec->GetName().GetName();
  llvm::StringRef last_component = full_name;
  if (size_t scope = full_name.rfind("::"); scope != llvm::StringRef::npos)
    last_component = full_name.substr(scope + 2);
  if (build_template_spec &&
      (name.contains('<') || last_component.contains('<'))) {
    ts.GetCompilerType(rec).GetCompleteType();
    if (rec->IsTemplateInstantiation()) {
      llvm::StringRef base_name = name.substr(0, name.find('<'));
      // Prefer the std module's specialization, which has the inline member
      // function bodies.
      if (clang::CXXRecordDecl *mod_spec =
              TryGetStdModuleSpecialization(ts, rec, full_name, base_name)) {
        result = ast.getCanonicalTagType(mod_spec);
        // Do NOT register a RecordInfo/completion callback for a module decl:
        // its definition comes from the module's ASTReader, not our
        // PopulateRecord. Still record the cpp<->clang mapping so repeat
        // lookups and MapClangTypeToClike round-trip.
        m_generated[rec] = result.getAsOpaquePtr();
        m_reverse[result.getAsOpaquePtr()] = rec;
        m_type_owner[rec] = &ts;
        if (!full_name.empty())
          m_records_by_name[full_name] = result.getAsOpaquePtr();
        return result;
      }
      if (clang::CXXRecordDecl *spec = BuildClassTemplateSpecializationDecl(
              ts, rec, kind, decl_ctx, base_name)) {
        result = ast.getCanonicalTagType(spec);
        auto info = std::make_unique<RecordInfo>();
        info->ts = &ts;
        info->clike_record = rec;
        info->clang_decl = spec;
        m_records[spec] = std::move(info);
        m_generated[rec] = result.getAsOpaquePtr();
        m_reverse[result.getAsOpaquePtr()] = rec;
        m_type_owner[rec] = &ts;
        return result;
      }
    }
  }
  // Unify named records by qualified name, see m_records_by_name.
  if (!full_name.empty()) {
    auto by_name = m_records_by_name.find(full_name);
    if (by_name != m_records_by_name.end()) {
      result = clang::QualType::getFromOpaquePtr(by_name->second);
      m_generated[rec] = result.getAsOpaquePtr();
      // Do not overwrite m_reverse: leave it pointing at the cpp type the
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
  // A pointee stays a lazy forward declaration: don't force-complete it
  // (and don't build a template specialization decl for it) just to form
  // the pointer type. See GenerateType's build_template_spec doc. A `void *`
  // pointee is the `void` builtin, which maps to ast.VoidTy like any other.
  clang::QualType pointee =
      GenerateType(ts, ptr->GetPointeeType(), /*build_template_spec=*/false);
  if (pointee.isNull())
    return {};
  // Pointers to ObjC classes must be ObjCObjectPointerTypes so member access
  // and messaging go through the ObjC path. Desugar so this works through
  // typedefs.
  if (llvm::isa<ct::ObjCInterfaceType>(ptr->GetPointeeType()->Desugar()) &&
      pointee->isObjCObjectType())
    return ast.getObjCObjectPointerType(pointee);
  // An Apple "blocks" pointer (`int (^)(int)`) wraps a function type but
  // must be a real clang BlockPointerType so it stays callable and prints
  // with `^` rather than `*`.
  if (llvm::isa<ct::BlockPointerType>(ptr))
    return ast.getBlockPointerType(pointee);
  return ast.getPointerType(pointee);
}

clang::QualType
ClangASTGenerator::GenerateReferenceType(TypeSystemClike &ts,
                                         ct::ReferenceType *ref) {
  clang::ASTContext &ast = m_ast;
  // Like a pointer pointee, a reference's referent stays a lazy forward
  // declaration (completed on demand if actually dereferenced).
  clang::QualType pointee =
      GenerateType(ts, ref->GetPointeeType(), /*build_template_spec=*/false);
  if (pointee.isNull())
    return {};
  return ref->IsRValue() ? ast.getRValueReferenceType(pointee)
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

clang::QualType ClangASTGenerator::GeneratePtrAuthType(TypeSystemClike &ts,
                                                       ct::PtrAuthType *pa) {
  // Re-attach a PointerAuthQualifier (SignAndAuth, as for a source `__ptrauth`)
  // so codegen authenticates the pointer before use. Otherwise the type
  // collapses to an integer and e.g. calling a signed function pointer fails.
  clang::QualType underlying = GenerateType(ts, pa->GetUnderlyingType());
  if (underlying.isNull() || underlying.getPointerAuth())
    return underlying;
  clang::PointerAuthQualifier qual = clang::PointerAuthQualifier::Create(
      pa->GetKey(), pa->IsAddressDiscriminated(), pa->GetExtraDiscriminator(),
      clang::PointerAuthenticationMode::SignAndAuth,
      /*IsIsaPointer=*/false, /*AuthenticatesNullValues=*/false);
  return m_ast.getPointerAuthType(underlying, qual);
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
    ret = ast.VoidTy;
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
  if (!m_target || !rec)
    return false;
  // Only records with a name can be looked up in another module; an unnamed /
  // expression-local record can't have a matching definition elsewhere.
  llvm::StringRef name = rec->GetName().GetName();
  if (name.empty())
    return false;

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
    // from it (see MapClangTypeToClike).
    m_cross_module_complete[rec] = candidate;
    ts = candidate_ts.get();
    rec = cand_rec;
    return true;
  }
  return false;
}

bool ClangASTGenerator::RedirectObjCInterfaceToRuntimeDefinition(
    TypeSystemClike *&ts, ct::ObjCInterfaceType *&iface) {
  if (!m_target || !iface)
    return false;
  lldb::ProcessSP process_sp = m_target->GetProcessSP();
  if (!process_sp)
    return false;
  ObjCLanguageRuntime *runtime = ObjCLanguageRuntime::Get(*process_sp);
  if (!runtime)
    return false;

  // Query TypeSystemClike directly instead of
  // ObjCLanguageRuntime::GetRuntimeType, which relies on DeclVendor::FindDecls
  // that ClikeObjCDeclVendor never answers. The crude runtime types are fine
  // for a throwaway expression AST.
  auto scratch_or = m_target->GetScratchTypeSystemForLanguage(
      lldb::eLanguageTypeObjC_plus_plus);
  if (!scratch_or) {
    llvm::consumeError(scratch_or.takeError());
    return false;
  }
  auto *scratch = llvm::dyn_cast_or_null<TypeSystemClike>(scratch_or->get());
  if (!scratch)
    return false;
  ConstString class_name(iface->GetName().GetName());
  if (!class_name)
    return false;
  CompilerType runtime_ct =
      scratch->CreateRuntimeObjCInterface(class_name, *process_sp, *runtime);
  if (!runtime_ct)
    return false;
  auto *runtime_iface = llvm::dyn_cast_or_null<ct::ObjCInterfaceType>(
      TypeSystemClike::GetClikeType(runtime_ct.GetOpaqueQualType()));
  if (!runtime_iface || runtime_iface == iface)
    return false;
  // Only redirect if the runtime has more ivars (e.g. from an extension in
  // another image) or more methods (e.g. NSString's, implemented without debug
  // info); otherwise prefer the better-typed debug info. Complete the lazy
  // method list first so the comparison is fair.
  ts->CompleteMemberFunctions(iface);
  if (runtime_iface->GetNumFields() <= iface->GetNumFields() &&
      runtime_iface->GetNumObjCMethods() <= iface->GetNumObjCMethods())
    return false;

  LLDB_LOG(GetLog(LLDBLog::Expressions),
           "ClangASTGenerator: completing Objective-C interface '{0}' from "
           "the ObjC runtime (ivars/methods hidden from this module's debug "
           "info)",
           iface->GetName().GetName());
  ts = scratch;
  iface = runtime_iface;
  return true;
}

clike::ObjCInterfaceType *
ClangASTGenerator::GetModuleObjCInterface(llvm::StringRef class_name,
                                          TypeSystemClike *&ts) {
  if (!m_target || class_name.empty())
    return nullptr;

  // Only consult the module vendor if one already exists (some `@import`
  // brought a module in this session); never lazily create it here.
  auto *persistent = llvm::dyn_cast_or_null<ClangPersistentVariables>(
      m_target->GetPersistentExpressionStateForLanguage(lldb::eLanguageTypeC));
  if (!persistent)
    return nullptr;
  std::shared_ptr<ClangModulesDeclVendor> vendor =
      persistent->GetExistingClangModulesDeclVendor();
  if (!vendor)
    return nullptr;

  std::vector<CompilerDecl> found;
  if (!vendor->FindDecls(ConstString(class_name), /*append=*/false,
                         /*max_matches=*/UINT32_MAX, found))
    return nullptr;

  const clang::ObjCInterfaceDecl *iface_decl = nullptr;
  clang::ASTContext *vendor_ast = nullptr;
  for (const CompilerDecl &cd : found) {
    if (auto *d = llvm::dyn_cast_or_null<clang::ObjCInterfaceDecl>(
            static_cast<clang::Decl *>(cd.GetOpaqueDecl()))) {
      iface_decl = d;
      vendor_ast = &d->getASTContext();
      break;
    }
  }
  if (!iface_decl || !iface_decl->getDefinition())
    return nullptr;

  auto scratch_or = m_target->GetScratchTypeSystemForLanguage(
      lldb::eLanguageTypeObjC_plus_plus);
  if (!scratch_or) {
    llvm::consumeError(scratch_or.takeError());
    return nullptr;
  }
  auto *scratch = llvm::dyn_cast_or_null<TypeSystemClike>(scratch_or->get());
  if (!scratch)
    return nullptr;

  // Translate the module's clang interface (methods with typedef'd signatures,
  // ivars, superclass) into a cpp interface owned by the scratch
  // TypeSystemClike.
  ClangTypeConverter converter(*this, *scratch, vendor_ast);
  CompilerType iface_ct =
      converter.ConvertObjCInterface(iface_decl, /*complete=*/true);
  auto *iface = llvm::dyn_cast_or_null<ct::ObjCInterfaceType>(
      TypeSystemClike::GetClikeType(iface_ct.GetOpaqueQualType()));
  if (!iface)
    return nullptr;
  ts = scratch;
  return iface;
}

static bool IsEmptyFieldForLayout(const clang::FieldDecl *fd);

/// Whether a field of type \p qt gets no storage in record lowering. Duplicates
/// CodeGen's private isEmptyRecordForLayout. Such fields are excluded from the
/// overlap checks, as an empty member may share another member's offset.
static bool IsEmptyRecordForLayout(clang::QualType qt) {
  const clang::RecordDecl *rd = qt->getAsRecordDecl();
  if (!rd)
    return false;
  rd = rd->getDefinition();
  if (!rd)
    return false;

  if (const auto *cxx = llvm::dyn_cast<clang::CXXRecordDecl>(rd)) {
    if (cxx->isDynamicClass())
      return false;
    for (const clang::CXXBaseSpecifier &base : cxx->bases())
      if (!IsEmptyRecordForLayout(base.getType()))
        return false;
  }
  for (const clang::FieldDecl *fd : rd->fields())
    if (!IsEmptyFieldForLayout(fd))
      return false;
  return true;
}

static bool IsEmptyFieldForLayout(const clang::FieldDecl *fd) {
  if (fd->isZeroLengthBitField())
    return true;
  if (fd->isUnnamedBitField())
    return false;
  return IsEmptyRecordForLayout(fd->getType());
}

/// The size in bits of \p qt as a potentially-overlapping
/// (`[[no_unique_address]]`) subobject: the larger of its dsize and nvsize.
/// Returns 0 for non-class types.
static uint64_t PotentiallyOverlappingSizeInBits(clang::ASTContext &ast,
                                                 clang::QualType qt) {
  const clang::CXXRecordDecl *rd = qt->getAsCXXRecordDecl();
  if (!rd || !rd->isCompleteDefinition())
    return 0;
  const clang::ASTRecordLayout &layout = ast.getASTRecordLayout(rd);
  return ast.toBits(std::max(layout.getNonVirtualSize(), layout.getDataSize()));
}

/// The bits of storage Clang gives a field of type \p qt. This must be Clang's
/// size, not the DWARF size, as a clang decl is shared by same-named types
/// across modules, which can differ in inconsistent debug info. Falls back to
/// the LLDB size while \p qt is incomplete or still being populated.
static uint64_t FieldStorageSizeInBits(clang::ASTContext &ast,
                                       clang::QualType qt,
                                       ct::Type *clike_type) {
  if (!qt->isIncompleteType() && !qt->isDependentType())
    return ast.toBits(ast.getTypeSizeInChars(qt));
  return clike_type ? clike_type->GetByteSize().value_or(0) * 8 : 0;
}

/// State carried from one member of a record to the next while PopulateRecord
/// adds them.
struct ClangASTGenerator::RecordLayoutState {
  // Overlap bookkeeping: Clang's record lowering asserts that member storage
  // doesn't overlap and fits in the record. A member starting in the previous
  // one's tail padding implies `[[no_unique_address]]` (not in DWARF), so the
  // previous field is made potentially-overlapping; members or bases too big
  // for their slot (bad ODR-uniquing) are dropped. Unions are exempt.
  // `storage_tail` is the bit offset past the last member's storage.
  bool is_union = false;
  uint64_t record_size_bits = 0;
  uint64_t storage_tail = 0;
  clang::FieldDecl *last_storage_field = nullptr;
  uint64_t last_storage_offset = 0;

  // DWARF omits unnamed padding bitfields, but Clang's lowering needs bitfield
  // runs to be contiguous. Fill a resulting gap with an unnamed bitfield, only
  // when a bitfield starts mid-byte right after another, as anything else
  // starts a new access unit.
  bool prev_is_bitfield = false;
  uint64_t prev_bitfield_end = 0; // Bit offset just past the previous bitfield.
};

namespace {
struct BaseEntry {
  const ct::BaseClass *base;
  clang::QualType qt;
  clang::CXXRecordDecl *rd;
  uint64_t offset_bits;
  /// Bits of storage Clang gives the subobject; 0 when it gives it none (an
  /// empty base, or a base we must not ask for a layout).
  uint64_t size_bits;
  bool dropped;
};
} // namespace

/// Walk the bases in \p entries that get storage in offset order and drop any
/// whose subobject overlaps a previous one or runs past the end of the
/// \p record_size_bits bit large record \p rec.
static void DropOverlappingBases(llvm::MutableArrayRef<BaseEntry> entries,
                                 const ct::RecordType &rec,
                                 uint64_t record_size_bits,
                                 uint64_t &storage_tail) {
  llvm::SmallVector<unsigned, 4> order;
  for (unsigned i = 0; i < entries.size(); ++i)
    if (entries[i].size_bits)
      order.push_back(i);
  llvm::stable_sort(order, [&entries](unsigned a, unsigned b) {
    return entries[a].offset_bits < entries[b].offset_bits;
  });
  for (unsigned i : order) {
    BaseEntry &e = entries[i];
    if (e.offset_bits < storage_tail ||
        (record_size_bits && e.offset_bits + e.size_bits > record_size_bits)) {
      LLDB_LOG(GetLog(LLDBLog::Expressions),
               "ClangASTGenerator: dropping base class '{0}' of '{1}': its "
               "subobject ({2} bits at bit {3}) does not fit after bit {4} in "
               "the {5}-bit record",
               e.base->GetType().Get().GetName().GetName(),
               rec.GetName().GetName(), e.size_bits, e.offset_bits,
               storage_tail, record_size_bits);
      e.dropped = true;
      continue;
    }
    storage_tail = e.offset_bits + e.size_bits;
  }
}

/// Add the base classes of the record \p info describes. A base subobject is
/// embedded by value, so Clang requires its full definition when finalizing
/// this record; complete each base before wiring it up.
void ClangASTGenerator::AddBaseClasses(TypeSystemClike &ts, RecordInfo &info,
                                       RecordLayoutState &layout) {
  clang::ASTContext &ast = m_ast;
  ct::RecordType *rec = info.layout_record;
  clang::CXXRecordDecl *decl = info.clang_decl;

  // Generate all base types before deciding which can be laid out, as the
  // overlap check must run in offset order, which can differ from declaration
  // order (Itanium places the primary base first).
  llvm::SmallVector<BaseEntry, 4> entries;
  for (uint32_t i = 0; i < rec->GetNumBaseClasses(); ++i) {
    const ct::BaseClass *base = rec->GetBaseClassAtIndex(i);
    // A base only needs completing for layout (EnsureComplete below), not a
    // template specialization decl -- build it lazily.
    clang::QualType base_qt = GenerateType(ts, &base->GetType().Get(),
                                           /*build_template_spec=*/false);
    if (base_qt.isNull())
      continue;
    EnsureComplete(base_qt);
    clang::CXXRecordDecl *base_rd = base_qt->getAsCXXRecordDecl();
    // The storage Clang gives this base (CGRecordLowering::accumulateBases):
    // its nvsize, or none if empty. Virtual bases are laid out by Clang itself.
    // Records still being populated (even this one, if it claims to derive from
    // itself) must not be laid out, as that would cache a half-built layout.
    uint64_t size_bits = 0;
    if (!base->IsVirtual() && base_rd && base_rd != decl &&
        base_rd->isCompleteDefinition() && !IsEmptyRecordForLayout(base_qt))
      size_bits =
          ast.toBits(ast.getASTRecordLayout(base_rd).getNonVirtualSize());
    entries.push_back({base, base_qt, base_rd, base->GetByteOffset() * 8,
                       size_bits, /*dropped=*/false});
  }

  DropOverlappingBases(entries, *rec, layout.record_size_bits,
                       layout.storage_tail);

  std::vector<clang::CXXBaseSpecifier *> bases;
  for (const BaseEntry &e : entries) {
    if (e.dropped)
      continue;
    bases.push_back(new (ast) clang::CXXBaseSpecifier(
        clang::SourceRange(), /*is_virtual=*/e.base->IsVirtual(),
        /*base_of_class=*/true, clang::AS_public,
        ast.getTrivialTypeSourceInfo(e.qt), clang::SourceLocation()));
    if (!e.base->IsVirtual() && e.rd)
      info.base_byte_offsets[e.rd] = e.base->GetByteOffset();
  }
  if (!bases.empty())
    decl->setBases(bases.data(), bases.size());
}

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

/// Make room in \p layout for the field \p field at bit \p offset, whose own
/// storage is \p storage_bits bits (0 for a bitfield). Returns false if the
/// field cannot be laid out and has to be dropped. Otherwise \p storage_bits
/// and \p mark_no_unique_address describe how the field fits.
bool ClangASTGenerator::FitFieldStorage(
    RecordInfo &info, const ct::Field &field, clang::QualType field_qt,
    uint64_t offset, RecordLayoutState &layout, uint64_t &storage_bits,
    bool &mark_no_unique_address) {
  clang::ASTContext &ast = m_ast;
  const ct::RecordType *rec = info.layout_record;
  if (offset < layout.storage_tail) {
    // A member starting inside the previous one means the previous member was
    // `[[no_unique_address]]`, which DWARF can't express, so mark it as such
    // and Clang only gives it its dsize/nvsize. This also applies to a bitfield
    // in that tail padding.
    bool resolved = false;
    if (layout.last_storage_field &&
        !layout.last_storage_field->hasAttr<clang::NoUniqueAddressAttr>()) {
      uint64_t shrunk = PotentiallyOverlappingSizeInBits(
          ast, layout.last_storage_field->getType());
      if (shrunk && layout.last_storage_offset + shrunk <= offset) {
        layout.last_storage_field->addAttr(
            clang::NoUniqueAddressAttr::CreateImplicit(ast));
        layout.storage_tail = layout.last_storage_offset + shrunk;
        resolved = true;
      }
    }
    if (!resolved) {
      LLDB_LOG(GetLog(LLDBLog::Expressions),
               "ClangASTGenerator: dropping member '{0}' of '{1}': its "
               "storage starts at bit {2}, inside the preceding member "
               "(which ends at bit {3})",
               field.GetName().GetName(), rec->GetName().GetName(), offset,
               layout.storage_tail);
      return false;
    }
  }
  // A member whose storage runs past the end of the record is either a
  // potentially-overlapping subobject or inconsistent debug info. Bitfields are
  // exempt, as Clang clips their access units itself.
  const uint64_t record_size_bits = layout.record_size_bits;
  if (storage_bits && record_size_bits &&
      offset + storage_bits > record_size_bits) {
    uint64_t shrunk = PotentiallyOverlappingSizeInBits(ast, field_qt);
    if (shrunk && offset + shrunk <= record_size_bits) {
      storage_bits = shrunk;
      mark_no_unique_address = true;
    } else {
      LLDB_LOG(GetLog(LLDBLog::Expressions),
               "ClangASTGenerator: dropping member '{0}' of '{1}': its "
               "storage ({2} bits at bit {3}) does not fit in the {4}-bit "
               "record",
               field.GetName().GetName(), rec->GetName().GetName(),
               storage_bits, offset, record_size_bits);
      return false;
    }
  }
  return true;
}

clang::FieldDecl *ClangASTGenerator::AddField(TypeSystemClike &ts,
                                              RecordInfo &info,
                                              const ct::Field &field,
                                              RecordLayoutState &layout) {
  clang::ASTContext &ast = m_ast;
  // A by-value field is completed for layout (EnsureComplete below) but does
  // not need a template specialization decl of its own here; build it lazily
  // so a template-typed field doesn't drag its whole specialization graph in.
  clang::QualType field_qt = GenerateType(ts, &field.GetType().Get(),
                                          /*build_template_spec=*/false);
  if (field_qt.isNull())
    return nullptr;
  // A field held by value (directly or as an array element) is embedded in
  // this record, so it must be complete before we finalize the definition.
  EnsureComplete(field_qt);

  const uint64_t this_offset = GetFieldBitOffset(field);

  // Keep the layout self-consistent (see RecordLayoutState). `storage_bits` is
  // the storage Clang gives this field on its own; bitfields have none, as the
  // size of their access unit is up to Clang.
  uint64_t storage_bits = 0;
  if (!field.IsBitfield() && !IsEmptyRecordForLayout(field_qt))
    storage_bits =
        FieldStorageSizeInBits(ast, field_qt, &field.GetType().Get());
  bool mark_no_unique_address = false;

  // Bitfields still take part in the overlap check, as the access unit of their
  // run starts at the byte holding its first bit. Comparing the bit offset is
  // enough: `storage_tail` is byte-aligned unless the previous member is a
  // bitfield in the same byte, in which case both share the access unit.
  if (!layout.is_union && (storage_bits || field.IsBitfield()) &&
      !FitFieldStorage(info, field, field_qt, this_offset, layout, storage_bits,
                       mark_no_unique_address))
    return nullptr;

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
  if (mark_no_unique_address)
    fd->addAttr(clang::NoUniqueAddressAttr::CreateImplicit(ast));
  decl->addDecl(fd);
  info.field_bit_offsets[fd] = this_offset;

  if (!layout.is_union) {
    if (storage_bits) {
      layout.last_storage_field = fd;
      layout.last_storage_offset = this_offset;
      layout.storage_tail = this_offset + storage_bits;
    } else if (field.IsBitfield()) {
      // A bitfield shares its access unit with its neighbours, so it is not a
      // candidate for the `[[no_unique_address]]` rewrite; just don't let a
      // following member be judged against a stale tail.
      layout.storage_tail = std::max(layout.storage_tail,
                                     this_offset + field.GetBitfieldBitSize());
      layout.last_storage_field = nullptr;
    }
  }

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

void ClangASTGenerator::AddStaticDataMember(TypeSystemClike &ts,
                                            clang::CXXRecordDecl *decl,
                                            const ct::StaticDataMember &sm) {
  clang::ASTContext &ast = m_ast;
  clang::QualType member_qt = GenerateType(ts, &sm.type.Get());
  if (member_qt.isNull())
    return;

  auto *vd = clang::VarDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  vd->setDeclContext(decl);
  if (!sm.name.GetName().empty())
    vd->setDeclName(&ast.Idents.get(sm.name.GetName()));
  vd->setType(member_qt);
  vd->setStorageClass(clang::SC_Static);
  vd->setAccess(clang::AS_public);
  if (!sm.mangled_name.GetName().empty())
    vd->addAttr(
        clang::AsmLabelAttr::CreateImplicit(ast, sm.mangled_name.GetName()));

  // For a constant integral member, attach an initializer so `Record::c`
  // folds to a compile-time constant (usable without a running target).
  if (sm.HasConstValue() && member_qt->isIntegralOrEnumerationType()) {
    clang::QualType init_qt = member_qt;
    if (const auto *et = init_qt->getAs<clang::EnumType>())
      init_qt = et->getDecl()->getDefinitionOrSelf()->getIntegerType();
    unsigned width = ast.getIntWidth(init_qt);
    bool is_signed = init_qt->isSignedIntegerOrEnumerationType();
    llvm::APInt value(width, *sm.const_value, is_signed);
    if (init_qt->isSpecificBuiltinType(clang::BuiltinType::Bool))
      vd->setInit(clang::CXXBoolLiteralExpr::Create(
          ast, !value.isZero(), init_qt.getUnqualifiedType(),
          clang::SourceLocation()));
    else
      vd->setInit(clang::IntegerLiteral::Create(
          ast, value, init_qt.getUnqualifiedType(), clang::SourceLocation()));
    vd->setConstexpr(true);
  }

  decl->addDecl(vd);
}

/// Apply \p mf's cv- and ref-qualifiers, which the clike FunctionType lacks, to
/// \p method_qt. Otherwise qualifier-based overloads collapse into ambiguous
/// identical methods and non-const methods can be called on const objects.
static clang::QualType GetQualifiedMethodType(clang::ASTContext &ast,
                                              clang::QualType method_qt,
                                              const ct::MemberFunction &mf) {
  bool has_ref_qualifier = mf.ref_qualifier != ct::RefQualifier::None;
  if (mf.is_static || !(mf.is_const || mf.is_volatile || has_ref_qualifier))
    return method_qt;
  const auto *proto = method_qt->getAs<clang::FunctionProtoType>();
  if (!proto)
    return method_qt;
  clang::FunctionProtoType::ExtProtoInfo epi = proto->getExtProtoInfo();
  if (mf.is_const || mf.is_volatile) {
    clang::Qualifiers quals = epi.TypeQuals;
    if (mf.is_const)
      quals.addConst();
    if (mf.is_volatile)
      quals.addVolatile();
    epi.TypeQuals = quals;
  }
  switch (mf.ref_qualifier) {
  case ct::RefQualifier::None:
    break;
  case ct::RefQualifier::LValue:
    epi.RefQualifier = clang::RQ_LValue;
    break;
  case ct::RefQualifier::RValue:
    epi.RefQualifier = clang::RQ_RValue;
    break;
  }
  return ast.getFunctionType(proto->getReturnType(), proto->getParamTypes(),
                             epi);
}

/// The operator the method named \p name declares, or OO_None if it is not an
/// operator. Sets \p is_conversion if it is a conversion operator instead.
static clang::OverloadedOperatorKind ParseOperatorName(llvm::StringRef name,
                                                       bool &is_conversion) {
  is_conversion = false;
  llvm::StringRef rest = name;
  if (!rest.consume_front("operator"))
    return clang::OO_None;
  // clang spells single-token operators without a space
  // (`operator==`), but `new`/`delete` and conversion operators with
  // one (`operator new`, `operator int`).
  llvm::StringRef token = rest.ltrim();
  bool had_space = rest.size() != token.size();
  clang::OverloadedOperatorKind oo = GetOverloadedOperatorKind(token);
  // In DWARF, an explicitly instantiated templated operator has its template
  // arguments right after the token (`operator*<int *, 0>`), so strip them and
  // retry.
  if (oo == clang::OO_None) {
    if (size_t lt = token.find('<'); lt != llvm::StringRef::npos && lt != 0)
      oo = GetOverloadedOperatorKind(token.substr(0, lt));
  }
  // A word-spelled operator (`operator new`, `operator co_await`) is
  // only an operator when spelled with a space; without one it is an
  // ordinary method whose name happens to start with "operator" (e.g.
  // `operatornew`).
  bool token_is_word = !token.empty() && llvm::isAlpha(token.front());
  if (oo != clang::OO_None && token_is_word && !had_space)
    oo = clang::OO_None;
  // A conversion operator: the name after `operator` is a type spelling
  // (`int`, `long`, ...) rather than an operator token.
  if (oo == clang::OO_None && had_space && !token.empty())
    is_conversion = true;
  return oo;
}

/// Create the unattached declaration of the member function \p mf of \p decl.
/// Constructors and destructors need their special declaration names, or clang
/// won't treat e.g. `Foo(2)` as a constructor call.
static clang::CXXMethodDecl *CreateMethodDecl(clang::ASTContext &ast,
                                              clang::CXXRecordDecl *decl,
                                              const ct::MemberFunction &mf,
                                              clang::QualType method_qt) {
  switch (mf.kind) {
  case ct::MemberFunctionKind::Constructor: {
    auto *ctor = clang::CXXConstructorDecl::CreateDeserialized(
        ast, clang::GlobalDeclID(), /*NumCtorInitializers=*/0);
    ctor->setDeclName(ast.DeclarationNames.getCXXConstructorName(
        ast.getCanonicalType(ast.getCanonicalTagType(decl))));
    ctor->setNumCtorInitializers(0);
    ctor->setExplicitSpecifier(clang::ExplicitSpecifier(
        nullptr, clang::ExplicitSpecKind::ResolvedFalse));
    return ctor;
  }
  case ct::MemberFunctionKind::Destructor: {
    auto *dtor = clang::CXXDestructorDecl::CreateDeserialized(
        ast, clang::GlobalDeclID());
    dtor->setDeclName(ast.DeclarationNames.getCXXDestructorName(
        ast.getCanonicalType(ast.getCanonicalTagType(decl))));
    return dtor;
  }
  case ct::MemberFunctionKind::Method: {
    // Operators and conversion operators need their special declaration names
    // (and conversions a CXXConversionDecl) so operator syntax and casts
    // resolve to them. Names merely starting with "operator" (e.g.
    // `operatorint`) stay identifiers.
    bool is_conversion;
    clang::OverloadedOperatorKind oo =
        ParseOperatorName(mf.name.GetName(), is_conversion);

    if (is_conversion) {
      auto *conv = clang::CXXConversionDecl::CreateDeserialized(
          ast, clang::GlobalDeclID());
      const auto *proto = method_qt->getAs<clang::FunctionProtoType>();
      clang::QualType conv_ty =
          proto ? proto->getReturnType() : clang::QualType();
      conv->setDeclName(ast.DeclarationNames.getCXXConversionFunctionName(
          ast.getCanonicalType(conv_ty)));
      conv->setExplicitSpecifier(clang::ExplicitSpecifier(
          nullptr, clang::ExplicitSpecKind::ResolvedFalse));
      return conv;
    }
    auto *method =
        clang::CXXMethodDecl::CreateDeserialized(ast, clang::GlobalDeclID());
    if (oo != clang::OO_None)
      method->setDeclName(ast.DeclarationNames.getCXXOperatorName(oo));
    else
      method->setDeclName(&ast.Idents.get(mf.name.GetName()));
    return method;
  }
  }
  llvm_unreachable("unknown member function kind");
}

void ClangASTGenerator::AddMemberFunction(TypeSystemClike &ts,
                                          clang::CXXRecordDecl *decl,
                                          const ct::MemberFunction &mf) {
  clang::ASTContext &ast = m_ast;
  clang::QualType method_qt = GenerateType(ts, &mf.type.Get());
  if (method_qt.isNull())
    return;
  method_qt = GetQualifiedMethodType(ast, method_qt, mf);
  clang::CXXMethodDecl *method = CreateMethodDecl(ast, decl, mf, method_qt);
  method->setDeclContext(decl);
  method->setType(method_qt);
  method->setStorageClass(mf.is_static ? clang::SC_Static : clang::SC_None);
  method->setConstexprKind(clang::ConstexprSpecKind::Unspecified);
  method->setAccess(clang::AS_public);
  method->setVirtualAsWritten(mf.is_virtual);
  // A covariant return type makes clang build a thunk that queries the returned
  // class's layout when laying out the vtable, so complete that record now.
  if (mf.is_virtual) {
    if (const auto *proto = method_qt->getAs<clang::FunctionProtoType>()) {
      clang::QualType ret = proto->getReturnType();
      if (ret->isPointerType() || ret->isReferenceType())
        ret = ret->getPointeeType();
      EnsureComplete(ret);
    }
  }
  if (!mf.asm_label.GetName().empty())
    method->addAttr(
        clang::AsmLabelAttr::CreateImplicit(ast, mf.asm_label.GetName()));
  BuildParams(
      method, method_qt,
      llvm::dyn_cast_or_null<ct::FunctionType>(Desugar(&mf.type.Get())));
  decl->addDecl(method);
}

/// Reproduce the record's argument-passing ABI from DW_AT_calling_convention,
/// or calls passing or returning e.g. a non-trivially-copyable struct by value
/// are miscompiled. Mirrors DWARFASTParserClang's setArgPassingRestrictions.
static void SetArgPassingKind(clang::CXXRecordDecl &cxx,
                              ct::RecordType::ArgPassingKind kind) {
  switch (kind) {
  case ct::RecordType::ArgPassingKind::PassByValue:
    cxx.setHasTrivialSpecialMemberForCall();
    break;
  case ct::RecordType::ArgPassingKind::CannotPassInRegs:
    cxx.setArgPassingRestrictions(
        clang::RecordArgPassingKind::CannotPassInRegs);
    break;
  case ct::RecordType::ArgPassingKind::Unspecified:
    break;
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

  TypeSystemClike &ts_ref = *info.ts;
  TypeSystemClike *ts = &ts_ref;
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

  // Record which cpp record the layout is actually derived from, so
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
  layout.is_union = record_decl->isUnion();
  layout.record_size_bits = rec->GetByteSize().value_or(0) * 8;

  // Base classes (C++ classes only).
  if (rec->GetNumBaseClasses())
    AddBaseClasses(*ts, info, layout);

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

  // Member functions. Declaring them (with the asm label the JIT resolves)
  // lets an expression call `obj.method()` / `this->method()`. They are parsed
  // lazily -- separately from the record's fields/bases -- so make sure they've
  // been filled in now that we're building the clang decl.
  ts->CompleteMemberFunctions(rec);
  for (uint32_t i = 0; i < rec->GetNumMemberFunctions(); ++i)
    AddMemberFunction(*ts, decl, *rec->GetMemberFunctionAtIndex(i));

  // Static data members become static VarDecls in the record. Constant integral
  // members get an initializer so they fold; others are resolved at runtime by
  // their mangled name or asm label.
  for (uint32_t i = 0; i < rec->GetNumStaticDataMembers(); ++i)
    AddStaticDataMember(*ts, decl, *rec->GetStaticDataMemberAtIndex(i));

  if (!decl->isCompleteDefinition())
    decl->completeDefinition();

  if (auto *cxx = llvm::dyn_cast<clang::CXXRecordDecl>(decl))
    SetArgPassingKind(*cxx, rec->GetArgPassingKind());

  // The members were added directly, so clear external lexical storage;
  // iterating them would otherwise consult an external source, which e.g.
  // `target modules dump ast` doesn't have.
  decl->setHasLoadedFieldsFromExternalStorage(true);
  decl->setHasExternalLexicalStorage(false);
  // Keep external visible storage if the record has nested types, so lookups
  // like `Record::Nested` reach LookupNestedType.
  decl->setHasExternalVisibleStorage(rec->GetNumNestedTypes() != 0);

  // Wire up virtual-method overrides now that the class (and its bases) are
  // complete. Clang derives the vtable layout from these override links; an
  // overriding method must share its base method's slot, otherwise a virtual
  // call dispatches through a wrong/out-of-range slot and crashes.
  for (clang::CXXMethodDecl *method : decl->methods())
    AddOverridesForMethod(method);

  if (auto *cxx = llvm::dyn_cast<clang::CXXRecordDecl>(decl))
    MarkImplicitCopyOpsDeletedByUserMove(cxx);
}

void ClangASTGenerator::MarkImplicitCopyOpsDeletedByUserMove(
    clang::CXXRecordDecl *decl) {
  // Sema would decide this when the class body closes, but there is no Sema
  // here. Fully replicating Sema::ShouldDeleteSpecialMember needs overload
  // resolution, so only handle the syntactic move rule and leave other cases
  // for Sema to compute lazily.
  if (decl->needsImplicitCopyConstructor() &&
      decl->needsOverloadResolutionForCopyConstructor() &&
      decl->hasUserDeclaredMoveOperation())
    decl->setImplicitCopyConstructorIsDeleted();
  if (decl->needsImplicitCopyAssignment() &&
      decl->needsOverloadResolutionForCopyAssignment() &&
      decl->hasUserDeclaredMoveOperation())
    decl->setImplicitCopyAssignmentIsDeleted();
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

clang::FunctionDecl *ClangASTGenerator::GenerateFunction(
    llvm::StringRef name, const CompilerType &function_clike_type,
    llvm::StringRef asm_label, bool is_extern_c) {
  GenerationGuard guard(*this);
  clang::QualType function_qt = Generate(function_clike_type);
  if (function_qt.isNull() || !function_qt->getAs<clang::FunctionProtoType>())
    return nullptr;
  clang::ASTContext &ast = m_ast;
  auto *clike_fn = llvm::dyn_cast_or_null<ct::FunctionType>(Desugar(
      TypeSystemClike::GetClikeType(function_clike_type.GetOpaqueQualType())));
  return BuildFunction(clang::DeclarationName(&ast.Idents.get(name)),
                       function_qt, asm_label, is_extern_c, clike_fn);
}

clang::FunctionDecl *
ClangASTGenerator::GenerateFunction(clang::DeclarationName name,
                                    const CompilerType &function_clike_type,
                                    llvm::StringRef asm_label) {
  GenerationGuard guard(*this);
  clang::QualType function_qt = Generate(function_clike_type);
  if (function_qt.isNull() || !function_qt->getAs<clang::FunctionProtoType>())
    return nullptr;
  auto *clike_fn = llvm::dyn_cast_or_null<ct::FunctionType>(Desugar(
      TypeSystemClike::GetClikeType(function_clike_type.GetOpaqueQualType())));
  return BuildFunction(name, function_qt, asm_label, /*is_extern_c=*/false,
                       clike_fn);
}

clang::FunctionDecl *
ClangASTGenerator::GenerateGenericFunction(llvm::StringRef name) {
  // Held while we synthesize (and add) the decl: adding a named decl to the
  // external-visible TU makes clang look that same name up again, which without
  // this guard would re-enter LookupSymbolFunction -> GenerateGenericFunction
  // and recurse forever (IsGeneratingDecls() gates that re-entrant lookup off).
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

clang::DeclContext *ClangASTGenerator::GetOrCreateExternCContext() {
  clang::ASTContext &ast = m_ast;
  if (!m_extern_c_decl) {
    m_extern_c_decl = clang::LinkageSpecDecl::Create(
        ast, ast.getTranslationUnitDecl(), clang::SourceLocation(),
        clang::SourceLocation(), clang::LinkageSpecLanguageIDs::C,
        /*HasBraces=*/true);
    ast.getTranslationUnitDecl()->addDecl(m_extern_c_decl);
  }
  return m_extern_c_decl;
}

clang::FunctionDecl *
ClangASTGenerator::BuildFunction(clang::DeclarationName name,
                                 clang::QualType function_qt,
                                 llvm::StringRef asm_label, bool is_extern_c,
                                 const clike::FunctionType *clike_fn) {
  clang::ASTContext &ast = m_ast;
  clang::DeclContext *dc =
      is_extern_c ? GetOrCreateExternCContext() : ast.getTranslationUnitDecl();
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
        info_it->second->clike_record &&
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

void ClangASTGenerator::PopulateObjCInterface(
    clang::ObjCInterfaceDecl *iface_decl) {
  auto it = m_objc_interfaces.find(iface_decl);
  if (it == m_objc_interfaces.end())
    return;
  ObjCInterfaceInfo &info = *it->second;
  if (info.completed)
    return;
  info.completed = true;

  TypeSystemClike *ts = info.ts;
  ct::ObjCInterfaceType *iface = info.clike_iface;
  clang::ASTContext &ast = m_ast;

  // Make sure the interface's ivars/superclass are parsed from debug info.
  CompilerType clike_ct = ts->GetCompilerType(iface);
  clike_ct.GetCompleteType();

  // Keep the debug-info interface from before any runtime redirect, as its
  // methods have real typedef'd signatures that runtime type encodings lose.
  ct::ObjCInterfaceType *debug_iface = iface;
  TypeSystemClike *debug_ts = ts;
  debug_ts->CompleteMemberFunctions(debug_iface);

  // Ivars only visible in another image's debug info (e.g. from a class
  // extension in a shared library) aren't found by DWARF searches, but the ObjC
  // runtime knows the full ivar layout.
  if (RedirectObjCInterfaceToRuntimeDefinition(ts, iface))
    info.clike_iface = iface;

  // Turn the forward declaration into a definition. Clang lays out the ivars
  // itself using the Objective-C runtime ABI (non-fragile), so -- unlike C++
  // records -- we do not supply field offsets via layoutRecordType.
  iface_decl->startDefinition();

  // Superclass (modeled as the interface's single base class).
  if (const ct::BaseClass *super = iface->GetBaseClassAtIndex(0)) {
    clang::QualType super_qt = GenerateType(*ts, &super->GetType().Get());
    if (!super_qt.isNull() && super_qt->isObjCObjectType()) {
      if (auto *super_obj = super_qt->getAs<clang::ObjCObjectType>()) {
        if (clang::ObjCInterfaceDecl *super_decl = super_obj->getInterface()) {
          CompleteObjCInterface(super_decl);
          iface_decl->setSuperClass(ast.getTrivialTypeSourceInfo(super_qt));
        }
      }
    }
  }

  // Ivars, added as ObjCIvarDecls (not FieldDecls).
  for (uint32_t i = 0; i < iface->GetNumFields(); ++i) {
    const ct::Field *field = iface->GetFieldAtIndex(i);
    clang::QualType ivar_qt = GenerateType(*ts, &field->GetType().Get());
    if (ivar_qt.isNull())
      continue;
    EnsureComplete(ivar_qt);

    clang::Expr *bit_width = nullptr;
    if (field->IsBitfield()) {
      llvm::APInt width(ast.getIntWidth(ast.IntTy),
                        field->GetBitfieldBitSize());
      clang::Expr *literal = clang::IntegerLiteral::Create(
          ast, width, ast.IntTy, clang::SourceLocation());
      bit_width = clang::ConstantExpr::Create(
          ast, literal, clang::APValue(llvm::APSInt(width)));
    }

    clang::IdentifierInfo *ident = nullptr;
    if (!field->GetName().GetName().empty())
      ident = &ast.Idents.get(field->GetName().GetName());

    auto *ivar =
        clang::ObjCIvarDecl::CreateDeserialized(ast, clang::GlobalDeclID());
    ivar->setDeclContext(iface_decl);
    ivar->setDeclName(ident);
    ivar->setType(ivar_qt);
    ivar->setAccessControl(clang::ObjCIvarDecl::Public);
    if (bit_width)
      ivar->setBitWidth(bit_width);
    iface_decl->addDecl(ivar);
  }

  // Add methods as ObjCMethodDecls so message sends type-check. Signatures are
  // merged by full name, preferring imported Clang modules, then debug info
  // (both keep typedefs), then the runtime, whose encodings lose typedefs but
  // which knows all methods.
  llvm::StringSet<> seen_methods;
  TypeSystemClike *module_ts = nullptr;
  if (ct::ObjCInterfaceType *module_iface =
          GetModuleObjCInterface(iface->GetName().GetName(), module_ts)) {
    for (uint32_t i = 0; i < module_iface->GetNumObjCMethods(); ++i) {
      const ct::ObjCMethod *method = module_iface->GetObjCMethodAtIndex(i);
      if (seen_methods.insert(method->name.GetName()).second)
        AddObjCMethod(iface_decl, *module_ts, *method);
    }
  }
  if (debug_iface != iface) {
    for (uint32_t i = 0; i < debug_iface->GetNumObjCMethods(); ++i) {
      const ct::ObjCMethod *method = debug_iface->GetObjCMethodAtIndex(i);
      if (seen_methods.insert(method->name.GetName()).second)
        AddObjCMethod(iface_decl, *debug_ts, *method);
    }
  }
  ts->CompleteMemberFunctions(iface);
  for (uint32_t i = 0; i < iface->GetNumObjCMethods(); ++i) {
    const ct::ObjCMethod *method = iface->GetObjCMethodAtIndex(i);
    if (seen_methods.insert(method->name.GetName()).second)
      AddObjCMethod(iface_decl, *ts, *method);
  }

  // The members were added directly, so no external source is needed to
  // enumerate them.
  iface_decl->setHasExternalLexicalStorage(false);
  iface_decl->setHasExternalVisibleStorage(false);
}

void ClangASTGenerator::AddObjCMethod(clang::ObjCInterfaceDecl *iface_decl,
                                      TypeSystemClike &ts,
                                      const ct::ObjCMethod &method) {
  clang::ASTContext &ast = m_ast;
  llvm::StringRef full_name = method.name.GetName();

  // The full name is `[+-][Class selector-part(s)]`; the selector starts after
  // the first space.
  size_t space = full_name.find(' ');
  if (space == llvm::StringRef::npos)
    return;
  llvm::StringRef selector_str = full_name.substr(space + 1);
  selector_str.consume_back("]");

  // Split the selector into its identifier pieces, counting how many take an
  // argument (`sel:`). A unary selector (`length`) has zero args.
  llvm::SmallVector<const clang::IdentifierInfo *, 8> selector_idents;
  unsigned num_selectors_with_args = 0;
  llvm::StringRef rest = selector_str;
  while (!rest.empty()) {
    size_t colon = rest.find(':');
    if (colon == llvm::StringRef::npos) {
      selector_idents.push_back(&ast.Idents.get(rest));
      break;
    }
    ++num_selectors_with_args;
    selector_idents.push_back(&ast.Idents.get(rest.substr(0, colon)));
    rest = rest.substr(colon + 1);
  }
  if (selector_idents.empty())
    return;

  clang::Selector sel = ast.Selectors.getSelector(
      num_selectors_with_args ? selector_idents.size() : 0,
      selector_idents.data());

  // Build the (self/_cmd-stripped) function prototype for the return type and
  // parameter types.
  clang::QualType fn_qt = GenerateType(ts, &method.type.Get());
  const auto *proto =
      fn_qt.isNull() ? nullptr : fn_qt->getAs<clang::FunctionProtoType>();
  if (!proto)
    return;
  if (proto->getNumParams() != num_selectors_with_args)
    return; // Corrupt debug info; give up on this method.

  const bool is_instance = !method.is_class_method;

  // A related-result-type method returns `instancetype`, so a class-method send
  // (`[NSURL URLWithString:...]`) types as the receiver class pointer rather
  // than a bare `id` (whose dereference is unsized). The cpp method carries an
  // `id` placeholder return; substitute `instancetype` and mark the decl.
  clang::QualType return_type = method.returns_instancetype
                                    ? ast.getObjCInstanceType()
                                    : proto->getReturnType();

  auto *method_decl =
      clang::ObjCMethodDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  method_decl->setDeclName(sel);
  method_decl->setReturnType(return_type);
  method_decl->setDeclContext(iface_decl);
  method_decl->setInstanceMethod(is_instance);
  method_decl->setVariadic(method.is_variadic);
  method_decl->setPropertyAccessor(false);
  method_decl->setSynthesizedAccessorStub(false);
  method_decl->setImplicit(true);
  method_decl->setDefined(false);
  method_decl->setDeclImplementation(clang::ObjCImplementationControl::None);
  method_decl->setRelatedResultType(method.returns_instancetype);

  const unsigned num_args = proto->getNumParams();
  if (num_args > 0) {
    llvm::SmallVector<clang::ParmVarDecl *, 8> params;
    for (unsigned p = 0; p < num_args; ++p)
      params.push_back(clang::ParmVarDecl::Create(
          ast, method_decl, clang::SourceLocation(), clang::SourceLocation(),
          /*Id=*/nullptr, proto->getParamType(p), /*TInfo=*/nullptr,
          clang::SC_None, /*DefArg=*/nullptr));
    method_decl->setMethodParams(ast, params, {});
  }

  if (method.is_direct) {
    // Mark direct methods `objc_direct` so codegen calls them directly, as they
    // aren't registered with the runtime and objc_msgSend would fail. Without
    // Sema, create the implicit self/_cmd parameters that direct-call codegen
    // reads.
    method_decl->addAttr(
        clang::ObjCDirectAttr::CreateImplicit(ast, clang::SourceLocation()));
    method_decl->createImplicitParams(ast, iface_decl);
  }

  iface_decl->addDecl(method_decl);
}

bool ClangASTGenerator::CompleteObjCInterface(
    clang::ObjCInterfaceDecl *iface_decl) {
  GenerationGuard guard(*this);
  if (!iface_decl)
    return false;
  if (m_objc_interfaces.find(iface_decl) == m_objc_interfaces.end())
    return false;
  PopulateObjCInterface(iface_decl);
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
  // those directly (a parallel walk of the cpp fields would miss the synthetic
  // ones and misalign the rest).
  for (const clang::FieldDecl *fd : record_decl->fields()) {
    auto offset_it = info.field_bit_offsets.find(fd);
    if (offset_it != info.field_bit_offsets.end())
      field_offsets[fd] = offset_it->second;
  }

  // Base offsets in bytes of the non-virtual bases PopulateRecord actually
  // added. Virtual bases have no constant offset and are laid out by Clang,
  // like in DWARFASTParserClang.
  if (const auto *cxx = llvm::dyn_cast<clang::CXXRecordDecl>(record_decl)) {
    for (const clang::CXXBaseSpecifier &base : cxx->bases()) {
      auto *base_rd = base.getType()->getAsCXXRecordDecl();
      if (!base_rd)
        continue;
      auto base_it = info.base_byte_offsets.find(base_rd);
      if (base_it != info.base_byte_offsets.end())
        base_offsets[base_rd] = clang::CharUnits::fromQuantity(base_it->second);
    }
  }
  (void)vbase_offsets;
  return true;
}
