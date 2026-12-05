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
  // Module instances fold in our set while holding their Module's lock, and a
  // thread can hold the image list while waiting for that Module (e.g. in
  // ModuleList::FindTypes). So never block on the image list here and use the
  // last snapshot if it is contended. The list lock is also released before
  // returning: GetLockOrder's caller is about to take TypeSystemClike locks.
  const ModuleList &image_list = target_sp->GetImages();
  std::vector<lldb::ModuleSP> images;
  std::unique_lock<std::recursive_mutex> images_lock(image_list.GetMutex(),
                                                     std::try_to_lock);
  if (images_lock.owns_lock()) {
    for (const lldb::ModuleSP &module_sp : image_list.ModulesNoLocking())
      if (module_sp)
        images.push_back(module_sp);
    images_lock.unlock();
  } else {
    for (const lldb::ModuleWP &module_wp : m_lock_order_images)
      if (lldb::ModuleSP module_sp = module_wp.lock())
        images.push_back(module_sp);
  }
  llvm::SmallVector<TypeSystemClike *, 4> image_type_systems;
  for (const lldb::ModuleSP &module_sp : images)
    AppendClikeTypeSystemsOf(*module_sp, image_type_systems);
  // Module types can lead into the `-gmodules` Clang modules they import, which
  // aren't in the image list, so add those too. An image records its imports
  // when it first computes its lock order, bumping the epoch.
  for (TypeSystemClike *ts : image_type_systems) {
    out.push_back(ts);
    AppendImportedTypeSystemsOf(*ts, out);
  }
  // Module instances fold this set into their own, so if the images changed
  // their cached sets are stale too (see IsLockOrderStale).
  if (!IsSnapshotOf(images)) {
    m_lock_order_images.assign(images.begin(), images.end());
    BumpLockOrderEpoch();
  }
}

bool ScratchTypeSystemClike::IsSnapshotOf(
    llvm::ArrayRef<lldb::ModuleSP> images) const {
  if (images.size() != m_lock_order_images.size())
    return false;
  for (size_t i = 0; i < images.size(); ++i)
    if (m_lock_order_images[i].lock() != images[i])
      return false;
  return true;
}

bool ScratchTypeSystemClike::IsLockOrderStale() const {
  lldb::TargetSP target_sp = m_target_wp.lock();
  if (!target_sp)
    return !m_lock_order_images.empty();
  // Like AppendLockOrder, don't block on the image list. A contended list
  // keeps the cached set until the next call.
  const ModuleList &image_list = target_sp->GetImages();
  std::unique_lock<std::recursive_mutex> images_lock(image_list.GetMutex(),
                                                     std::try_to_lock);
  if (!images_lock.owns_lock())
    return false;
  // A pointer comparison per image -- far cheaper than AppendLockOrder's walk
  // over every image's type systems.
  size_t i = 0;
  for (const lldb::ModuleSP &module_sp : image_list.ModulesNoLocking()) {
    if (!module_sp)
      continue;
    if (i >= m_lock_order_images.size() ||
        m_lock_order_images[i].lock() != module_sp)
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
