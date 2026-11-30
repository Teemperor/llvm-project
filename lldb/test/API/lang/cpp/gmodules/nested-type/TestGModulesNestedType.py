"""
Test types nested in a class from a Clang module with -gmodules.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *


class TestGModulesNestedType(TestBase):
    SHARED_BUILD_TESTCASE = False

    @add_test_categories(["gmodules", "typesystem-clike"])
    def test(self):
        self.build_and_run()

        self.expect_var_path(
            "outer",
            type="Outer",
            children=[
                ValueCheck(
                    name="inner",
                    type="Outer::Inner",
                    children=[ValueCheck(name="value", value="1")],
                ),
                ValueCheck(name="kind", type="Outer::Kind", value="KindB"),
                ValueCheck(name="count", type="Outer::Count", value="3"),
            ],
        )
        self.expect_var_path(
            "inner", type="Outer::Inner", children=[ValueCheck(name="value", value="4")]
        )
        self.expect_var_path("kind", type="Outer::Kind", value="KindA")
        self.expect_var_path("count", type="Outer::Count", value="5")

        self.expect_expr(
            "outer.inner.value + inner.value", result_type="int", result_value="5"
        )
        self.expect_expr("sizeof(Outer::Inner)", result_value="4")
        self.expect_expr(
            "(Outer::Count)7", result_type="Outer::Count", result_value="7"
        )
