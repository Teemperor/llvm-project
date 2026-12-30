// Test that TypeSystemClike reads DW_AT_calling_convention on function types.

// RUN: %clang --target=i386-pc-linux -g -c %s -o %t-32.o
// RUN: %lldb -O "settings set symbols.experimental.enable-typesystem-clike true" %t-32.o \
// RUN:   -o "target variable stdcall_ptr fastcall_ptr thiscall_ptr pascal_ptr" \
// RUN:   -o "target variable vectorcall_ptr regcall_ptr cdecl_ptr" \
// RUN:   -o exit | FileCheck --check-prefixes=CHECK,CHECK-32 %s
// RUN: %clang --target=x86_64-pc-linux -g -c %s -o %t-64.o
// RUN: %lldb -O "settings set symbols.experimental.enable-typesystem-clike true" %t-64.o \
// RUN:   -o "target variable ms_abi_ptr sysv_abi_ptr" \
// RUN:   -o "target variable vectorcall_ptr regcall_ptr cdecl_ptr" \
// RUN:   -o exit | FileCheck --check-prefixes=CHECK,CHECK-64 %s

#ifdef __i386__
int __attribute__((stdcall)) StdcallFn(int i) { return i; }
int __attribute__((fastcall)) FastcallFn(int i) { return i; }
int __attribute__((thiscall)) ThiscallFn(int i) { return i; }
int __attribute__((pascal)) PascalFn(int i) { return i; }
auto stdcall_ptr = &StdcallFn;
auto fastcall_ptr = &FastcallFn;
auto thiscall_ptr = &ThiscallFn;
auto pascal_ptr = &PascalFn;
#else
int __attribute__((ms_abi)) MsAbiFn(int i) { return i; }
int __attribute__((sysv_abi)) SysvAbiFn(int i) { return i; }
auto ms_abi_ptr = &MsAbiFn;
auto sysv_abi_ptr = &SysvAbiFn;
#endif
int __attribute__((vectorcall)) VectorcallFn(int i) { return i; }
int __attribute__((regcall)) RegcallFn(int i) { return i; }
int CdeclFn(int i) { return i; }
auto vectorcall_ptr = &VectorcallFn;
auto regcall_ptr = &RegcallFn;
auto cdecl_ptr = &CdeclFn;

// CHECK-32:      (int (*)(int) __attribute__((stdcall))) stdcall_ptr =
// CHECK-32-NEXT: (int (*)(int) __attribute__((fastcall))) fastcall_ptr =
// CHECK-32-NEXT: (int (*)(int) __attribute__((thiscall))) thiscall_ptr =
// CHECK-32-NEXT: (int (*)(int) __attribute__((pascal))) pascal_ptr =

// CHECK-64:      (int (*)(int) __attribute__((ms_abi))) ms_abi_ptr =
// CHECK-64-NEXT: (int (*)(int)) sysv_abi_ptr =

// CHECK:      (int (*)(int) __attribute__((vectorcall))) vectorcall_ptr =
// CHECK-NEXT: (int (*)(int) __attribute__((regcall))) regcall_ptr =
// CHECK-NEXT: (int (*)(int)) cdecl_ptr =
