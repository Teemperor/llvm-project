add_lldb_unittest(TypeSystemClikeUnitTests
  BuiltinTypesTest.cpp
  ByteSizedTypeTest.cpp
  ContextTest.cpp
  IdentifierTest.cpp
  LanguageOptsTest.cpp
  NamedTypeTest.cpp
  ScopedTypeTest.cpp
  TypeNameTest.cpp
  TypeSystemClikeBasicQueriesTest.cpp
  TypeSystemClikeBuiltinTest.cpp
  TypeSystemClikeNameTest.cpp
  TypeSystemClikeTest.cpp
  TypeSystemClikeThreadSafetyTest.cpp
  TypeTest.cpp

  C/TypedefTypeTest.cpp

  LINK_LIBS
    lldbCore
    lldbHost
    lldbSymbol
    lldbTarget
    lldbUtility
    lldbUtilityHelpers
    lldbPluginTypeSystemClike
    LLVMTestingSupport
  )
