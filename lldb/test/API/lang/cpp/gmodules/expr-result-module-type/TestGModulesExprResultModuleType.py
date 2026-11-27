"""
Test reaching a record from a Clang module (-gmodules) through an expression
result whose type exists in no debug info. `&l.po` has type `Outer **`, which
the expression evaluator builds in the target's scratch type system, so the
queries that dereference it start there and walk into the types of the module
that describes Outer and Inner -- a separate lldb Module that is not one of the
target's images.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *
from lldbsuite.test import lldbutil


class TestGModulesExprResultModuleType(TestBase):
    @add_test_categories(["gmodules", "typesystem-clike"])
    def test(self):
        self.build()
        lldbutil.run_to_source_breakpoint(
            self, "// break here", lldb.SBFileSpec("main.cpp")
        )

        outer_ptr_ptr = self.frame().EvaluateExpression("&l.po")
        self.assertSuccess(outer_ptr_ptr.GetError())
        self.assertEqual(outer_ptr_ptr.GetTypeName(), "Outer **")

        outer = outer_ptr_ptr.Dereference().Dereference()
        self.assertSuccess(outer.GetError())
        self.assertEqual(outer.GetTypeName(), "Outer")
        self.assertEqual(outer.GetChildMemberWithName("k").GetValueAsSigned(), 7)

        inner = outer.GetChildMemberWithName("pi").Dereference()
        self.assertSuccess(inner.GetError())
        self.assertEqual(inner.GetTypeName(), "Inner")
        self.assertTrue(inner.GetType().IsTypeComplete())
        self.assertEqual(inner.GetChildMemberWithName("q").GetValueAsSigned(), 42)
