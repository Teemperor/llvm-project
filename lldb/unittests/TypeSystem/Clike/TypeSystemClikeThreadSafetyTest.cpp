//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/Builder.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "gtest/gtest.h"

#include "llvm/Support/Error.h"
#include <atomic>
#include <thread>
#include <vector>

using namespace lldb_private;
using namespace lldb_private::clike;

namespace {
struct TypeSystemClikeThreadSafetyTest : public testing::Test {
  std::shared_ptr<TypeSystemClike> ts = std::make_shared<TypeSystemClike>(
      "test", llvm::cantFail(clike::LanguageOpts::Create(
                  llvm::Triple("x86_64-pc-linux-gnu"))));
  Builder builder{*ts};

  CompilerType GetInt() {
    return builder.GetBuiltinType("int", 4, lldb::eEncodingSint,
                                  lldb::eFormatDecimal);
  }
};
} // namespace

// Queries that take the write lock (GetBasicTypeFromAST) run concurrently
// with queries that take the read lock. A query that re-enters its own lock
// hangs this test.
TEST_F(TypeSystemClikeThreadSafetyTest, ConcurrentBuiltinQueries) {
  lldb::opaque_compiler_type_t int_type = GetInt().GetOpaqueQualType();

  constexpr int kNumThreads = 4;
  constexpr int kIterations = 500;

  std::atomic<bool> failed{false};
  std::vector<std::thread> threads;

  for (int i = 0; i < kNumThreads; ++i) {
    threads.emplace_back([&] {
      for (int j = 0; j < kIterations; ++j)
        if (!ts->GetBasicTypeFromAST(lldb::eBasicTypeUnsignedLong))
          failed = true;
    });
    threads.emplace_back([&] {
      for (int j = 0; j < kIterations; ++j) {
        bool is_signed = false;
        if (!ts->IsIntegerType(int_type, is_signed) || !is_signed)
          failed = true;
        if (ts->GetTypeName(int_type, /*BaseOnly=*/false) != "int")
          failed = true;
        if (!ts->GetBuiltinTypeForEncodingAndBitSize(lldb::eEncodingSint, 32))
          failed = true;
      }
    });
  }

  for (std::thread &t : threads)
    t.join();

  EXPECT_FALSE(failed);
}
