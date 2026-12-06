import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *
from lldbsuite.test import lldbutil


class TestCase(TestBase):
    @no_debug_info_test
    @add_test_categories(["typesystem-clike"])
    def test(self):
        self.expect_expr(
            "int i; __typeof__(i) j = 1; j", result_type="typeof (i)", result_value="1"
        )
        self.expect_expr(
            "int i; typeof(i) j = 1; j", result_type="typeof (i)", result_value="1"
        )
        self.expect_expr(
            "int i; decltype(i) j = 1; j", result_type="decltype(i)", result_value="1"
        )
        self.expect_expr("int *i = 0; auto *j = i; j", result_type="int *")
        self.expect_expr("const auto j = 1; j", result_type="const int")
