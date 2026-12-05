"""
Test evaluating expressions against TypeSystemClike.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *
from lldbsuite.test import lldbutil


class TestCase(TestBase):
    NO_DEBUG_INFO_TESTCASE = True

    @add_test_categories(["typesystem-clike"])
    def test_integer_arithmetic(self):
        self.build_and_run()
        self.expect_expr("1 + 1", result_type="int", result_value="2")

    @add_test_categories(["typesystem-clike"])
    def test_floating_point_arithmetic(self):
        self.build_and_run()
        self.expect_expr("1.5 * 2", result_type="double", result_value="3")

    @add_test_categories(["typesystem-clike"])
    def test_char_literal(self):
        self.build_and_run()
        self.expect_expr("'a'", result_type="char", result_value="'a'")

    @add_test_categories(["typesystem-clike"])
    def test_bool_literal(self):
        self.build_and_run()
        self.expect_expr("true", result_type="bool", result_value="true")

    @add_test_categories(["typesystem-clike"])
    def test_sizeof(self):
        self.build_and_run()
        # TypeSystemClang displays the type as the `__size_t` sugar.
        self.expect_expr("sizeof(int)", result_value="4")

    @add_test_categories(["typesystem-clike"])
    def test_typedef(self):
        self.build_and_run()
        self.expect_expr("local_myint", result_type="myint", result_value="7")
        self.expect_expr("(myint)3", result_type="myint", result_value="3")
        self.expect_expr("sizeof(myint)", result_value="4")

    @add_test_categories(["typesystem-clike"])
    def test_enum(self):
        self.build_and_run()
        self.expect_expr("local_color", result_type="Color", result_value="Green")
        self.expect_expr(
            "local_color == Green", result_type="bool", result_value="true"
        )
        self.expect_expr("(enum Color)6", result_value="Blue")
        self.expect_expr("sizeof(enum Color)", result_value="4")

    @add_test_categories(["typesystem-clike"])
    def test_dump_ast(self):
        self.build_and_run()
        self.expect("frame variable local_point", substrs=["x = 1", "y = 2"])
        self.expect(
            "target modules dump ast --filter Point a.out",
            substrs=["struct Point definition", "x 'int'", "y 'int'"],
        )
