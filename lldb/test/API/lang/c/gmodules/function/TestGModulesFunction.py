"""
Test functions and function types using records from a Clang module with
-gmodules.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *


class TestGModulesFunction(TestBase):
    SHARED_BUILD_TESTCASE = False

    @add_test_categories(["gmodules", "typesystem-clike"])
    def test(self):
        self.build_and_run()

        self.expect_var_path(
            "pair", type="Pair", children=[ValueCheck(value="1"), ValueCheck(value="2")]
        )
        self.expect_var_path("callbacks.sum", type="PairFn")

        make_type = (
            self.frame()
            .FindVariable("callbacks")
            .GetChildMemberWithName("make")
            .GetType()
        )
        self.assertEqual(
            make_type.GetPointeeType().GetFunctionReturnType().GetName(), "Pair"
        )

        self.expect_expr("sum_pair(pair)", result_type="int", result_value="3")
        self.expect_expr(
            "make_pair(3, 4)",
            result_type="Pair",
            result_children=[ValueCheck(value="3"), ValueCheck(value="4")],
        )
        self.expect_expr("callbacks.sum(pair)", result_type="int", result_value="3")
        self.expect_expr("callbacks.make(5, 6).y", result_type="int", result_value="6")
