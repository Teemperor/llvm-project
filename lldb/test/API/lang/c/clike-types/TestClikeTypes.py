"""
Test inspecting variables of the different type kinds of TypeSystemClike.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *
from lldbsuite.test import lldbutil


class TestCase(TestBase):
    NO_DEBUG_INFO_TESTCASE = True

    def get_global_type(self, name):
        self.build()
        target = self.createTestTarget()
        var = target.FindFirstGlobalVariable(name)
        self.assertTrue(var.IsValid(), name)
        return var.GetType()

    @add_test_categories(["typesystem-clike"])
    def test_cv_qualifiers(self):
        for name, type_name in [
            ("g_const", "const int"),
            ("g_volatile", "volatile int"),
            ("g_const_volatile", "const volatile int"),
        ]:
            t = self.get_global_type(name)
            self.assertEqual(t.GetName(), type_name)
            self.assertEqual(t.GetUnqualifiedType().GetName(), "int")
            self.assertEqual(t.GetByteSize(), 4)

    @skipUnlessDarwin
    @add_test_categories(["typesystem-clike"])
    def test_block_pointer(self):
        t = self.get_global_type("g_block")
        self.assertEqual(t.GetName(), "int (^)(int)")
        self.assertEqual(t.GetTypeClass(), lldb.eTypeClassBlockPointer)
        self.assertEqual(t.GetByteSize(), self.target().GetAddressByteSize())

    @add_test_categories(["typesystem-clike"])
    def test_complex(self):
        for name, type_name, size in [
            ("g_complex_float", "_Complex float", 8),
            ("g_complex_double", "_Complex double", 16),
        ]:
            t = self.get_global_type(name)
            self.assertEqual(t.GetName(), type_name)
            self.assertEqual(t.GetTypeClass(), lldb.eTypeClassComplexFloat)
            self.assertEqual(t.GetByteSize(), size)
