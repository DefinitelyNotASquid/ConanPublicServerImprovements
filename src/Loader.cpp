#include "Common.h"
void StartImprovements(HMODULE module); // Core.cpp
#include <mmsystem.h>

// DllMain only records our handle. Initialization starts on the first forwarded call.
static HMODULE self;
static INIT_ONCE systemOnce = INIT_ONCE_STATIC_INIT;
static INIT_ONCE coreOnce = INIT_ONCE_STATIC_INIT;
static HMODULE systemWinmm;
static decltype(&timeGetTime) realTimeGetTime;
static decltype(&timeBeginPeriod) realTimeBeginPeriod;
static decltype(&timeEndPeriod) realTimeEndPeriod;

static BOOL CALLBACK ResolveSystem(PINIT_ONCE, PVOID, PVOID *) {
    wchar_t path[32768]{};
    auto n = GetSystemDirectoryW(path, ARRAYSIZE(path));
    if (!n || n >= ARRAYSIZE(path) - 11)
        return FALSE;
    wcscat_s(path, L"\\winmm.dll");
    auto module = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module)
        return FALSE;
    systemWinmm = module;
    realTimeGetTime = reinterpret_cast<decltype(realTimeGetTime)>(GetProcAddress(module, "timeGetTime"));
    realTimeBeginPeriod = reinterpret_cast<decltype(realTimeBeginPeriod)>(GetProcAddress(module, "timeBeginPeriod"));
    realTimeEndPeriod = reinterpret_cast<decltype(realTimeEndPeriod)>(GetProcAddress(module, "timeEndPeriod"));
    // Keep the genuine system DLL loaded for the lifetime of this proxy.
    return realTimeGetTime && realTimeBeginPeriod && realTimeEndPeriod;
}
static BOOL CALLBACK QueueCore(PINIT_ONCE, PVOID, PVOID *) {
    // No wait: safe even if the caller is another module's initialization routine.
    StartImprovements(self);
    return TRUE;
}
static void EnsureReady() {
    if (!InitOnceExecuteOnce(&systemOnce, ResolveSystem, nullptr, nullptr))
        RaiseFailFastException(nullptr, nullptr, 0); // Cannot emulate a missing Windows timer.
    InitOnceExecuteOnce(&coreOnce, QueueCore, nullptr, nullptr);
}
extern "C" DWORD WINAPI ProxyTimeGetTime() {
    EnsureReady();
    return realTimeGetTime();
}
extern "C" MMRESULT WINAPI ProxyTimeBeginPeriod(UINT period) {
    EnsureReady();
    return realTimeBeginPeriod(period);
}
extern "C" MMRESULT WINAPI ProxyTimeEndPeriod(UINT period) {
    EnsureReady();
    return realTimeEndPeriod(period);
}
#define FORWARD(name, signature, arguments)                                                                            \
    extern "C" MMRESULT WINAPI Proxy_##name signature {                                                                \
        EnsureReady();                                                                                                 \
        static auto fn = reinterpret_cast<decltype(&name)>(GetProcAddress(systemWinmm, #name));                        \
        if (!fn)                                                                                                       \
            RaiseFailFastException(nullptr, nullptr, 0);                                                               \
        return fn arguments;                                                                                           \
    }
FORWARD(waveOutGetDevCapsW, (UINT_PTR a, LPWAVEOUTCAPSW b, UINT c), (a, b, c))
FORWARD(mixerSetControlDetails, (HMIXEROBJ a, LPMIXERCONTROLDETAILS b, DWORD c), (a, b, c))
FORWARD(mixerGetControlDetailsA, (HMIXEROBJ a, LPMIXERCONTROLDETAILS b, DWORD c), (a, b, c))
FORWARD(mixerGetLineControlsA, (HMIXEROBJ a, LPMIXERLINECONTROLSA b, DWORD c), (a, b, c))
FORWARD(mixerGetID, (HMIXEROBJ a, LPUINT b, DWORD c), (a, b, c))
FORWARD(mixerGetLineInfoA, (HMIXEROBJ a, LPMIXERLINEA b, DWORD c), (a, b, c))
FORWARD(mixerClose, (HMIXER a), (a))
FORWARD(mixerOpen, (LPHMIXER a, UINT b, DWORD_PTR c, DWORD_PTR d, DWORD e), (a, b, c, d, e))
FORWARD(mixerGetDevCapsA, (UINT_PTR a, LPMIXERCAPSA b, UINT c), (a, b, c))
FORWARD(waveInMessage, (HWAVEIN a, UINT b, DWORD_PTR c, DWORD_PTR d), (a, b, c, d))
FORWARD(waveInClose, (HWAVEIN a), (a))
FORWARD(waveInOpen, (LPHWAVEIN a, UINT b, LPCWAVEFORMATEX c, DWORD_PTR d, DWORD_PTR e, DWORD f), (a, b, c, d, e, f))
FORWARD(waveOutMessage, (HWAVEOUT a, UINT b, DWORD_PTR c, DWORD_PTR d), (a, b, c, d))
FORWARD(waveOutClose, (HWAVEOUT a), (a))
FORWARD(waveOutOpen, (LPHWAVEOUT a, UINT b, LPCWAVEFORMATEX c, DWORD_PTR d, DWORD_PTR e, DWORD f), (a, b, c, d, e, f))
FORWARD(timeKillEvent, (UINT a), (a))
FORWARD(timeSetEvent, (UINT a, UINT b, LPTIMECALLBACK c, DWORD_PTR d, UINT e), (a, b, c, d, e))
#undef FORWARD
BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH)
        self = module;
    return TRUE;
}
