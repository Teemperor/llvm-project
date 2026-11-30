"""
Test Objective-C interfaces from a Clang module with -gmodules.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *


class TestGModulesInterface(TestBase):
    SHARED_BUILD_TESTCASE = False

    @add_test_categories(["gmodules", "typesystem-clike"])
    def test(self):
        self.build_and_run()

        self.expect_var_path(
            "*square",
            type="Square",
            children=[
                ValueCheck(
                    name="Shape",
                    children=[
                        ValueCheck(name="NSObject"),
                        ValueCheck(name="_sides", value="4"),
                        ValueCheck(name="_name", summary='@"square"'),
                    ],
                ),
                ValueCheck(name="_length", value="3"),
            ],
        )
        self.expect_var_path(
            "*elsewhere",
            type="ImplementedElsewhere",
            children=[
                ValueCheck(name="NSObject"),
                ValueCheck(name="_value", value="11"),
            ],
        )

        shape = (
            self.frame()
            .FindVariable("shape")
            .GetDynamicValue(lldb.eDynamicCanRunTarget)
        )
        self.assertEqual(shape.GetTypeName(), "Square *")

        self.expect_expr("[shape perimeter]", result_type="int", result_value="12")
        self.expect_expr("square.length", result_type="int", result_value="3")
        self.expect_expr("square->_sides", result_type="int", result_value="4")
        self.expect_expr("elsewhere.value", result_type="int", result_value="11")
        self.expect_expr("square.name", result_summary='@"square"')
