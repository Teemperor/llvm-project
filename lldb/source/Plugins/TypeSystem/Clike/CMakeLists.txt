add_lldb_library(lldbPluginTypeSystemClike PLUGIN
  Builder.cpp
  BuiltinTypes.cpp
  Context.cpp
  DeclarationContext.cpp
  Identifier.cpp
  LanguageOpts.cpp
  Locking.cpp
  RecordType.cpp
  ScratchTypeSystemClike.cpp
  SugarType.cpp
  Type.cpp
  TypeName.cpp
  TypeSystemClike.cpp

  C/ArrayType.cpp
  C/BlockPointerType.cpp
  C/CVQualifiedType.cpp
  C/ComplexType.cpp
  C/ElaboratedType.cpp
  C/EnumType.cpp
  C/FunctionType.cpp
  C/PointerType.cpp
  C/PtrAuthType.cpp
  C/StructType.cpp
  C/TypedefType.cpp
  Cpp/Namespace.cpp

  LINK_COMPONENTS
    Support
  LINK_LIBS
    lldbCore
    lldbSymbol
    lldbTarget
    lldbUtility
  CLANG_LIBS
    clangBasic
)
