import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *
from lldbsuite.test import lldbutil


class TestCase(TestBase):
    def test(self):
        """
        Tests class template specializations that differ only in a
        pointer-to-member non-type template argument and that are used as
        base classes through a typedef.
        """
        self.build()
        self.dbg.CreateTarget(self.getBuildArtifact("a.out"))

        self.expect_expr("h.l1.data_.x", result_value="1")
        self.expect_expr("h.l2.data_.x", result_value="2")
        self.expect("target variable h", substrs=["x = 1", "x = 2"])
