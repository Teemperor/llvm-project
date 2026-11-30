"""
Test records from one Clang module that use types from another, with
-gmodules.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *


class TestGModulesCrossModule(TestBase):
    SHARED_BUILD_TESTCASE = False

    @add_test_categories(["gmodules", "typesystem-clike"])
    def test(self):
        self.build_and_run()

        self.expect_var_path(
            "a",
            type="A",
            children=[
                ValueCheck(name="b", children=[ValueCheck(name="x", value="1")]),
                ValueCheck(name="pb"),
                ValueCheck(name="e", value="BTwo"),
                ValueCheck(
                    name="alias",
                    type="BAlias",
                    children=[ValueCheck(name="x", value="2")],
                ),
            ],
        )
        self.expect_var_path(
            "*a.pb", type="B", children=[ValueCheck(name="x", value="9")]
        )
        self.expect_var_path(
            "other", type="B", children=[ValueCheck(name="x", value="9")]
        )

        self.expect_expr("a.e", result_type="BEnum", result_value="BTwo")
        self.expect_expr("a.alias.x + a.pb->x", result_type="int", result_value="11")

        b_type = self.target().FindFirstType("A").GetFieldAtIndex(0).GetType()
        self.assertTrue(b_type.IsTypeComplete())
        self.assertEqual(b_type.GetByteSize(), 4)
