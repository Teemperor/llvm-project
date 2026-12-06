from lldbsuite.test import lldbinline
from lldbsuite.test import decorators

lldbinline.MakeInlineTest(
    __file__,
    globals(),
    [
        decorators.add_test_categories(["typesystem-clike"]),
        decorators.skipIf(archs=["i386", "i686"]),
    ],
)
