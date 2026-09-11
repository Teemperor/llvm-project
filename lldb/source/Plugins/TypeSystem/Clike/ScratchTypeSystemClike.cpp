//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ScratchTypeSystemClike.h"
#include "lldb/Core/Module.h"
#include "lldb/Core/ModuleList.h"

#include "Plugins/ExpressionParser/Clang/ClangFunctionCaller.h"
#include "Plugins/ExpressionParser/Clang/ClangPersistentVariables.h"
#include "Plugins/ExpressionParser/Clang/ClangUserExpression.h"
#include "Plugins/ExpressionParser/Clang/ClangUtilityFunction.h"

#include "lldb/Target/Process.h"
#include "lldb/Target/Target.h"

using namespace lldb_private;
using namespace lldb;

char ScratchTypeSystemClike::ID;

ScratchTypeSystemClike::ScratchTypeSystemClike(Target &target,
                                               clike::LanguageOpts opts)
    : TypeSystemClike(std::string("scratch TypeSystemClike for ") +
                          target.GetArchitecture().GetArchitectureName(),
                      std::move(opts)),
      m_target_wp(target.shared_from_this()) {
  // See TypeSystemClike::GetScratchInstances: module instances have to be able
  // to find us before they take any lock.
  RegisterScratchInstance(this);
}

ScratchTypeSystemClike::~ScratchTypeSystemClike() {
  UnregisterScratchInstance(this);
}

llvm::Expected<lldb::TypeSystemSP>
ScratchTypeSystemClike::Create(Target &target, llvm::Triple triple) {
  llvm::Expected<clike::LanguageOpts> opts =
      clike::LanguageOpts::Create(std::move(triple));
  if (!opts)
    return opts.takeError();
  return std::make_shared<ScratchTypeSystemClike>(target, std::move(*opts));
}

void ScratchTypeSystemClike::AppendLockOrder(
    llvm::SmallVectorImpl<TypeSystemClike *> &out) const {
  TypeSystemClike::AppendLockOrder(out);
  lldb::TargetSP target_sp = m_target_wp.lock();
  if (!target_sp)
    return;
  // Copy the pointers out under the image list's own lock and release it before
  // returning: GetLockOrder's caller is about to take TypeSystemClike locks,
  // and holding the module list across that would introduce a second lock order
  // to reason about.
  std::vector<Module *> images;
  llvm::SmallVector<TypeSystemClike *, 4> image_type_systems;
  for (const lldb::ModuleSP &module_sp : target_sp->GetImages().Modules())
    if (module_sp) {
      images.push_back(module_sp.get());
      AppendClikeTypeSystemsOf(*module_sp, image_type_systems);
    }
  // A module type can lead on into the Clang modules (`-gmodules` .pcm files)
  // its debug info imports, which are separate lldb Modules that are not in the
  // image list -- e.g. dereferencing a pointer field of a module record in an
  // expression result. Fold in each image's imports as well; an image records
  // them when it first computes its own lock order, which bumps the epoch and
  // so makes us recompute.
  for (TypeSystemClike *ts : image_type_systems) {
    out.push_back(ts);
    AppendImportedTypeSystemsOf(*ts, out);
  }
  // Module instances fold this set into their own, so if the images changed
  // their cached sets are stale too (see IsLockOrderStale).
  if (images != m_lock_order_images) {
    m_lock_order_images = std::move(images);
    BumpLockOrderEpoch();
  }
}

bool ScratchTypeSystemClike::IsLockOrderStale() const {
  lldb::TargetSP target_sp = m_target_wp.lock();
  if (!target_sp)
    return !m_lock_order_images.empty();
  // A pointer comparison per image under the image list's lock -- far cheaper
  // than AppendLockOrder's walk over every image's type systems.
  size_t i = 0;
  for (const lldb::ModuleSP &module_sp : target_sp->GetImages().Modules()) {
    if (!module_sp)
      continue;
    if (i >= m_lock_order_images.size() ||
        m_lock_order_images[i] != module_sp.get())
      return true;
    ++i;
  }
  return i != m_lock_order_images.size();
}

UserExpression *ScratchTypeSystemClike::GetUserExpression(
    llvm::StringRef expr, llvm::StringRef prefix, SourceLanguage language,
    Expression::ResultType desired_type,
    const EvaluateExpressionOptions &options, ValueObject *ctx_obj) {
  TargetSP target = m_target_wp.lock();
  if (!target)
    return nullptr;
  return new ClangUserExpression(*target, expr, prefix, language, desired_type,
                                 options, ctx_obj);
}

FunctionCaller *ScratchTypeSystemClike::GetFunctionCaller(
    const CompilerType &return_type, const Address &function_address,
    const ValueList &arg_value_list, const char *name) {
  TargetSP target = m_target_wp.lock();
  if (!target)
    return nullptr;
  Process *process = target->GetProcessSP().get();
  if (!process)
    return nullptr;
  return new ClangFunctionCaller(*process, return_type, function_address,
                                 arg_value_list, name);
}

std::unique_ptr<UtilityFunction>
ScratchTypeSystemClike::CreateUtilityFunction(std::string text,
                                              std::string name) {
  TargetSP target = m_target_wp.lock();
  if (!target)
    return {};
  return std::make_unique<ClangUtilityFunction>(
      *target, std::move(text), std::move(name),
      target->GetDebugUtilityExpression());
}

PersistentExpressionState *
ScratchTypeSystemClike::GetPersistentExpressionState() {
  if (!m_persistent_variables) {
    TargetSP target = m_target_wp.lock();
    if (!target)
      return nullptr;
    m_persistent_variables =
        std::make_unique<ClangPersistentVariables>(target->shared_from_this());
  }
  return m_persistent_variables.get();
}
