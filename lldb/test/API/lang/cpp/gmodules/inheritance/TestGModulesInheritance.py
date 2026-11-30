"""
Test inheritance involving classes from a Clang module with -gmodules.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *


class TestGModulesInheritance(TestBase):
    SHARED_BUILD_TESTCASE = False

    @add_test_categories(["gmodules", "typesystem-clike"])
    def test(self):
        self.build_and_run()

        self.expect_var_path(
            "derived",
            type="Derived",
            children=[
                ValueCheck(
                    name="Base", children=[ValueCheck(name="base_value", value="1")]
                ),
                ValueCheck(name="derived_value", value="2"),
            ],
        )
        self.expect_var_path(
            "diamond",
            type="Diamond",
            children=[
                ValueCheck(
                    name="Left",
                    children=[
                        ValueCheck(name="VirtualBase"),
                        ValueCheck(name="left", value="8"),
                    ],
                ),
                ValueCheck(
                    name="Right",
                    children=[
                        ValueCheck(name="VirtualBase"),
                        ValueCheck(name="right", value="9"),
                    ],
                ),
                ValueCheck(name="diamond", value="10"),
            ],
        )

        shape = (
            self.frame()
            .FindVariable("shape")
            .GetDynamicValue(lldb.eDynamicCanRunTarget)
        )
        self.assertEqual(shape.GetTypeName(), "Square *")
        self.assertEqual(
            shape.Dereference().GetChildMemberWithName("side").GetValueAsSigned(), 3
        )

        self.expect_expr("derived.base_value", result_type="int", result_value="1")
        self.expect_expr("shape->area()", result_type="int", result_value="9")
        self.expect_expr(
            "diamond.vbase_value + diamond.right", result_type="int", result_value="16"
        )
