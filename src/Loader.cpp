#include "Common.h"
#include <cstring>
void StartImprovements(HMODULE module); // Core.cpp

// This file stands in for Windows' winmm.dll, so it exports everything the real one does: any program or DLL in
// the server process that needs a missing function would stop the server from starting.
// DllMain only records our handle. Initialization starts on the first forwarded call.
static HMODULE self;
static INIT_ONCE systemOnce = INIT_ONCE_STATIC_INIT;
static INIT_ONCE coreOnce = INIT_ONCE_STATIC_INIT;
static HMODULE systemWinmm;

static const char *const exportNames[] = {
#define WINMM_EXPORT(index, name) #name,
#include "WinmmExports.inc"
#undef WINMM_EXPORT
};
// Real function addresses, filled in on each function's first call. Read by the stubs below.
extern "C" {
__attribute__((used)) void *volatile winmmFunctions[ARRAYSIZE(exportNames)];
}

static BOOL CALLBACK ResolveSystem(PINIT_ONCE, PVOID, PVOID *) {
    wchar_t path[32768]{};
    auto n = GetSystemDirectoryW(path, ARRAYSIZE(path));
    if (!n || n >= ARRAYSIZE(path) - 11)
        return FALSE;
    wcscat_s(path, L"\\winmm.dll");
    // Keep the genuine system DLL loaded for the lifetime of this proxy.
    systemWinmm = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return systemWinmm != nullptr;
}
static BOOL CALLBACK QueueCore(PINIT_ONCE, PVOID, PVOID *) {
    // No wait: safe even if the caller is another module's initialization routine.
    StartImprovements(self);
    return TRUE;
}
extern "C" __attribute__((used)) void *ResolveWinmmFunction(unsigned index) {
    auto lastError = GetLastError();
    if (!InitOnceExecuteOnce(&systemOnce, ResolveSystem, nullptr, nullptr))
        RaiseFailFastException(nullptr, nullptr, 0); // Cannot emulate a missing Windows timer.
    InitOnceExecuteOnce(&coreOnce, QueueCore, nullptr, nullptr);
    auto name = exportNames[index];
    auto function = reinterpret_cast<void *>(
        GetProcAddress(systemWinmm, strcmp(name, "Ordinal2") ? name : MAKEINTRESOURCEA(2)));
    if (!function)
        RaiseFailFastException(nullptr, nullptr, 0); // This Windows version doesn't have the function.
    winmmFunctions[index] = function;
    SetLastError(lastError);
    return function;
}

// Each stub jumps to the real function with the caller's registers and stack untouched, so no signatures are
// needed. The first call goes through ForwardFirstCall, which saves the argument registers while it looks it up.
asm(R"(
    .text
    .def ForwardFirstCall; .scl 3; .type 32; .endef
    .p2align 4
    .seh_proc ForwardFirstCall
ForwardFirstCall:
    subq $0x88, %rsp
    .seh_stackalloc 0x88
    .seh_endprologue
    movaps %xmm0, 0x20(%rsp)
    movaps %xmm1, 0x30(%rsp)
    movaps %xmm2, 0x40(%rsp)
    movaps %xmm3, 0x50(%rsp)
    movq %rcx, 0x60(%rsp)
    movq %rdx, 0x68(%rsp)
    movq %r8, 0x70(%rsp)
    movq %r9, 0x78(%rsp)
    movl %eax, %ecx
    callq ResolveWinmmFunction
    movaps 0x20(%rsp), %xmm0
    movaps 0x30(%rsp), %xmm1
    movaps 0x40(%rsp), %xmm2
    movaps 0x50(%rsp), %xmm3
    movq 0x60(%rsp), %rcx
    movq 0x68(%rsp), %rdx
    movq 0x70(%rsp), %r8
    movq 0x78(%rsp), %r9
    addq $0x88, %rsp
    rex64 jmpq *%rax
    .seh_endproc
)");
#define WINMM_EXPORT(index, name)                                                                                      \
    asm(".text\n.globl Proxy_" #name "\n.def Proxy_" #name "; .scl 2; .type 32; .endef\n.p2align 4\n"                  \
        "Proxy_" #name ":\n"                                                                                           \
        "movq winmmFunctions+8*" #index "(%rip), %rax\n"                                                               \
        "testq %rax, %rax\n"                                                                                           \
        "je 1f\n"                                                                                                      \
        "rex64 jmpq *%rax\n"                                                                                           \
        "1: movl $" #index ", %eax\n"                                                                                  \
        "jmp ForwardFirstCall\n");
#include "WinmmExports.inc"
#undef WINMM_EXPORT

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH)
        self = module;
    return TRUE;
}
