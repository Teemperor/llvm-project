"""
Test inspecting variables of C++-specific type kinds of TypeSystemClike.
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
    def test_namespaces(self):
        for name, type_name, display_name in [
            ("g_s", "ns::S", "ns::S"),
            ("g_int", "ns::Int", "ns::Int"),
            ("g_t", "ns::in::T", "ns::T"),
            ("g_anon", "(anonymous namespace)::Anon", "Anon"),
        ]:
            t = self.get_global_type(name)
            self.assertEqual(t.GetName(), type_name)
            self.assertEqual(t.GetDisplayTypeName(), display_name)

        t = self.target().FindFirstType("ns::S")
        self.assertTrue(t.IsValid())
        self.assertEqual(t.GetName(), "ns::S")

    @add_test_categories(["typesystem-clike"])
    def test_member_pointers(self):
        for name, type_name in [
            ("g_data_member_ptr", "int ns::S::*"),
            ("g_ptr_member_ptr", "const char *ns::S::*"),
            ("g_method_ptr", "int (ns::S::*)(int, char)"),
        ]:
            t = self.get_global_type(name)
            self.assertEqual(t.GetName(), type_name)
            self.assertEqual(t.GetDisplayTypeName(), type_name)
