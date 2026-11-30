"""
Test structs from a Clang module with -gmodules.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *


class TestGModulesStruct(TestBase):
    SHARED_BUILD_TESTCASE = False

    @add_test_categories(["gmodules", "typesystem-clike"])
    def test(self):
        self.build_and_run()

        # Only reachable through the debug info of the module.
        self.expect_var_path(
            "*local.outer->inner",
            type="Inner",
            children=[ValueCheck(name="q", value="42")],
        )
        self.expect_var_path("local.outer->k", value="7")

        pair = [ValueCheck(name="x"), ValueCheck(name="y")]
        self.expect_var_path(
            "rect",
            type="Area",
            children=[
                ValueCheck(
                    name="origin",
                    children=[ValueCheck(value="3"), ValueCheck(value="4")],
                ),
                ValueCheck(
                    name="size", children=[ValueCheck(value="5"), ValueCheck(value="6")]
                ),
            ],
        )
        self.expect_var_path("points[1]", type="Pair", children=pair)
        self.expect_var_path("points[1].y", value="10")
        self.expect_var_path("const_point", type="const Pair", children=pair)
        self.expect_var_path("first.next->value", value="2")
        self.expect_var_path("first.next->next", value="0x0000000000000000")
        self.expect_var_path("g_point.y", value="2")

        self.expect_expr(
            "rect.size.y + points[1].x", result_type="int", result_value="15"
        )
        self.expect_expr("sizeof(struct Area)", result_value="16")
        self.expect_expr("first.next->value", result_type="int", result_value="2")
        self.expect_expr(
            "*local.outer->inner",
            result_type="Inner",
            result_children=[ValueCheck(name="q", value="42")],
        )

        outer = (
            self.frame().EvaluateExpression("&local.outer").Dereference().Dereference()
        )
        self.assertSuccess(outer.GetError())
        inner = outer.GetChildMemberWithName("inner").Dereference()
        self.assertTrue(inner.GetType().IsTypeComplete())
        self.assertEqual(inner.GetChildMemberWithName("q").GetValueAsSigned(), 42)

        pair_type = self.target().FindFirstType("Pair")
        self.assertTrue(pair_type.IsTypeComplete())
        self.assertEqual(pair_type.GetByteSize(), 8)
        self.assertEqual(pair_type.GetNumberOfFields(), 2)
