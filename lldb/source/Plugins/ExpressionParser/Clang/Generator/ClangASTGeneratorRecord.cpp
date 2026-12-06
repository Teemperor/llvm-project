//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClangASTGenerator.h"

#include "ClangASTGeneratorInternal.h"
#include "Plugins/TypeSystem/Clike/RecordType.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Core/Module.h"
#include "lldb/Core/ModuleList.h"
#include "lldb/Symbol/Type.h"
#include "lldb/Symbol/TypeMap.h"
#include "lldb/Target/Target.h"
#include "lldb/Utility/LLDBLog.h"
#include "lldb/Utility/Log.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/Expr.h"

using namespace lldb_private;
namespace ct = clike;

clang::QualType
ClangASTGenerator::GenerateRecordType(TypeSystemClike &ts, ct::RecordType &rec,
                                      clang::DeclContext *decl_ctx) {
  clang::ASTContext &ast = m_ast;
  clang::QualType result;
  // Records are created as forward declarations and completed on demand (see
  // PopulateRecord). This mirrors lazy DWARF parsing and keeps cycles finite.
  clang::TagTypeKind kind =
      rec.IsUnion() ? clang::TagTypeKind::Union
                    : (rec.IsClassKeyword() ? clang::TagTypeKind::Class
                                            : clang::TagTypeKind::Struct);
  llvm::StringRef name = unqualifiedName(rec);
  // Unnamed records get no full name so they are never unified by name.
  std::string full_name = rec.IsUnnamed() ? std::string() : rec.GetName();
  // Unify named records by qualified name, see m_records_by_name.
  if (!full_name.empty()) {
    auto by_name = m_records_by_name.find(full_name);
    if (by_name != m_records_by_name.end()) {
      result = clang::QualType::getFromOpaquePtr(by_name->second);
      m_generated[&rec] = result.getAsOpaquePtr();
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
  info->clike_record = &rec;
  info->clang_decl = decl;
  m_records[decl] = std::move(info);
  if (!full_name.empty())
    m_records_by_name[full_name] = result.getAsOpaquePtr();
  m_generated[&rec] = result.getAsOpaquePtr();
  noteReverse(m_reverse, m_type_owner, ts, result, rec);
  return result;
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
  clang::QualType field_qt = GenerateType(ts, field.GetType().Get());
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

/// Make \p member reachable on \p decl through the anonymous member \p anon
/// followed by \p member_chain.
static void AddIndirectField(clang::ASTContext &ast, clang::CXXRecordDecl *decl,
                             clang::FieldDecl *anon, clang::ValueDecl *member,
                             llvm::ArrayRef<clang::NamedDecl *> member_chain) {
  const size_t chain_size = member_chain.size() + 1;
  auto **chain = new (ast) clang::NamedDecl *[chain_size];
  chain[0] = anon;
  llvm::copy(member_chain, chain + 1);
  auto *ifd = clang::IndirectFieldDecl::Create(
      ast, decl, clang::SourceLocation(),
      member->getDeclName().getAsIdentifierInfo(), member->getType(),
      {chain, chain_size});
  ifd->setAccess(clang::AS_public);
  ifd->setImplicit();
  decl->addDecl(ifd);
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
      // Skip unnamed nested fields (e.g. a nested anonymous member or
      // padding); a nested anonymous member's own members are promoted via
      // its IndirectFieldDecls.
      if (auto *nf = llvm::dyn_cast<clang::FieldDecl>(d);
          nf && nf->getDeclName()) {
        clang::NamedDecl *link = nf;
        AddIndirectField(ast, decl, anon, nf, link);
      } else if (auto *nifd = llvm::dyn_cast<clang::IndirectFieldDecl>(d)) {
        AddIndirectField(ast, decl, anon, nifd, nifd->chain());
      }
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
