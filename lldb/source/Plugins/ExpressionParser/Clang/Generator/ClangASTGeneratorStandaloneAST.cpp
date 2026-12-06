//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClangASTGenerator.h"

#include "Plugins/TypeSystem/Clike/RecordType.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Host/FileSystem.h"

#include "clang/AST/ASTConsumer.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/VTableBuilder.h"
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

using namespace lldb_private;
namespace ct = clike;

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

std::optional<uint64_t>
ClangASTGenerator::ComputeVBaseOffsetOffset(const llvm::Triple &triple,
                                            const CompilerType &derived,
                                            const CompilerType &vbase) {
  ScratchClangAST scratch(triple);
  if (!scratch.target_info)
    return std::nullopt;
  clang::ASTContext &ast = scratch.ast;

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
  // keyed on the clike record), so this does not create a second decl.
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
