#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <atomic>

#include "l4n_plugin.h"

// ---- Globals ----
static std::atomic<bool>  g_Enabled{ false };
static std::atomic<bool>  g_WorkerStarted{ false };
static std::atomic<bool>  g_Running{ false };
static std::atomic<DWORD> g_DeployCooldownMs{ 500 }; // Default deploy + swing cooldown
static std::atomic<bool>  g_HoldingMelee{ true };    // Tracks whether human selected slot2 (melee)
static HHOOK              g_KeyboardHook = nullptr;
static DWORD              g_HookThreadId = 0;
static char               g_ConfigPath[MAX_PATH] = {};

// 30-tick default timing constants (ms)
static constexpr DWORD SWING_REGISTER_DELAY_MS = 55; // ~3 ticks: lets melee hit connect
static constexpr DWORD SWITCH_GAP_MS = 35;  // ~2 ticks: engine processes weapon switch

// ---- Config Save / Load (FastMeleeL4N.ini next to the DLL) ----
static void InitConfigPath(HMODULE hModule) {
    DWORD len = GetModuleFileNameA(hModule, g_ConfigPath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return;

    char* dot = strrchr(g_ConfigPath, '.');
    if (dot) {
        strcpy_s(dot, MAX_PATH - (dot - g_ConfigPath), ".ini");
    }
}

static void LoadConfig() {
    if (g_ConfigPath[0] == '\0') return;

    int savedEnabled = GetPrivateProfileIntA("Settings", "enabled", 0, g_ConfigPath);
    int savedCooldown = GetPrivateProfileIntA("Settings", "deploy_cooldown_ms", 500, g_ConfigPath);

    if (savedCooldown < 450) savedCooldown = 450;
    if (savedCooldown > 750) savedCooldown = 750;

    g_Enabled.store(savedEnabled != 0);
    g_DeployCooldownMs.store(static_cast<DWORD>(savedCooldown));
}

static void SaveConfig() {
    if (g_ConfigPath[0] == '\0') return;

    WritePrivateProfileStringA(
        "Settings", "enabled",
        g_Enabled.load() ? "1" : "0",
        g_ConfigPath
    );

    char buf[32];
    sprintf_s(buf, "%u", static_cast<unsigned int>(g_DeployCooldownMs.load()));
    WritePrivateProfileStringA("Settings", "deploy_cooldown_ms", buf, g_ConfigPath);
}

// ---- Input Helpers ----
static bool IsL4D2Focused() {
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

static void TapKey(WORD vk) {
    INPUT inputs[2] = {};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = vk;
    inputs[0].ki.wScan = static_cast<WORD>(MapVirtualKeyA(vk, MAPVK_VK_TO_VSC));

    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = vk;
    inputs[1].ki.wScan = inputs[0].ki.wScan;
    inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;

    SendInput(2, inputs, sizeof(INPUT));
}

static void SwitchToAnyOtherSlot() {
    // Empty slots do nothing in L4D2, so tapping 1, 3, 4, 5 guarantees
    // switching to whatever primary weapon or item you're carrying.
    const WORD candidateSlots[] = { '1', '3', '4', '5' };
    for (WORD key : candidateSlots) {
        if (!g_HoldingMelee.load() || !g_Enabled.load()) return; // Instant abort on human switch
        TapKey(key);
        Sleep(8);
    }
}

// ---- Low-Level Keyboard Hook (Separates Human Input from SendInput) ----
static LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
        auto* pKey = reinterpret_cast<KBDLLHOOKSTRUCT*>(lParam);

        // Ignore synthetic keystrokes sent by our own SendInput
        if ((pKey->flags & LLKHF_INJECTED) == 0 && IsL4D2Focused()) {
            switch (pKey->vkCode) {
            case '2':
                g_HoldingMelee.store(true);
                break;
            case '1':
            case '3':
            case '4':
            case '5':
                g_HoldingMelee.store(false);
                break;
            default:
                break;
            }
        }
    }
    return CallNextHookEx(g_KeyboardHook, nCode, wParam, lParam);
}

// ---- Dedicated Low-Level Keyboard Hook Thread (Zero Input Lag!) ----
static DWORD WINAPI KeyboardHookThread(LPVOID /*param*/) {
    g_KeyboardHook = SetWindowsHookExA(
        WH_KEYBOARD_LL,
        LowLevelKeyboardProc,
        GetModuleHandleA(nullptr),
        0
    );

    MSG msg;
    // Blocking GetMessageA pumps hook events instantaneously with 0% CPU usage
    while (g_Running.load() && GetMessageA(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    if (g_KeyboardHook) {
        UnhookWindowsHookEx(g_KeyboardHook);
        g_KeyboardHook = nullptr;
    }
    return 0;
}

// ---- Worker Thread (Lowest Priority, Safe to Sleep!) ----
static DWORD WINAPI FastMeleeWorker(LPVOID /*param*/) {
    __try {
        while (g_Running.load()) {
            if (IsL4D2Focused() && g_Enabled.load() && g_HoldingMelee.load()) {
                bool isAttacking = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;

                if (isAttacking) {
                    // 1. Wait for swing hit to connect (~3 ticks on 30-tick)
                    Sleep(SWING_REGISTER_DELAY_MS);
                    if (!g_Enabled.load() || !g_Running.load() || !g_HoldingMelee.load()) continue;

                    // 2. Tap 1, 3, 4, 5 to cancel into any occupied slot
                    SwitchToAnyOtherSlot();
                    if (!g_HoldingMelee.load()) continue;

                    // 3. Give engine ~2 ticks to process the weapon switch
                    Sleep(SWITCH_GAP_MS);
                    if (!g_HoldingMelee.load()) continue;

                    // 4. Switch back to melee (slot2)
                    TapKey('2');

                    // 5. Wait for melee to finish deploying before next held-click cycle
                    Sleep(g_DeployCooldownMs.load());
                }
            }
            Sleep(5);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        g_Enabled.store(false);
    }
    return 0;
}

static void EnsureWorkerStarted() {
    bool expected = false;
    if (g_WorkerStarted.compare_exchange_strong(expected, true)) {
        g_Running.store(true);

        // 1. Dedicated instant-response keyboard hook thread
        HANDLE hHookThread = CreateThread(nullptr, 0, KeyboardHookThread, nullptr, 0, &g_HookThreadId);
        if (hHookThread) {
            SetThreadPriority(hHookThread, THREAD_PRIORITY_ABOVE_NORMAL);
            CloseHandle(hHookThread);
        }

        // 2. Lowest-priority fast-melee timing thread
        HANDLE hWorker = CreateThread(nullptr, 0, FastMeleeWorker, nullptr, 0, nullptr);
        if (hWorker) {
            SetThreadPriority(hWorker, THREAD_PRIORITY_LOWEST);
            CloseHandle(hWorker);
        }
    }
}

// ---- Forward Declarations & Live HUD Menu Builder ----
static const char* __cdecl ToggleFastMeleeCallback(void* user_data);
static const char* __cdecl CycleCooldownCallback(void* user_data);

static const char* BuildHudMenu() {
    static char menuBuf[512];
    uintptr_t toggleCb = reinterpret_cast<uintptr_t>(&ToggleFastMeleeCallback);
    uintptr_t cdCb = reinterpret_cast<uintptr_t>(&CycleCooldownCallback);

    wsprintfA(
        menuBuf,
        "\"Fast Melee\" {\n"
        "    \"_refresh\" \"1\"\n"
        "    \"Auto Fast Melee (%s)\" {\n"
        "        \"callback\" \"0x%X\"\n"
        "    }\n"
        "    \"Deploy Cooldown: %ums\" {\n"
        "        \"callback\" \"0x%X\"\n"
        "    }\n"
        "}",
        g_Enabled.load() ? "ON" : "OFF",
        static_cast<unsigned int>(toggleCb),
        static_cast<unsigned int>(g_DeployCooldownMs.load()),
        static_cast<unsigned int>(cdCb)
    );
    return menuBuf;
}

// ---- L4N HUD Menu Callbacks ----
static const char* __cdecl ToggleFastMeleeCallback(void* /*user_data*/) {
    bool next = !g_Enabled.load();
    g_Enabled.store(next);
    SaveConfig();

    if (next) {
        EnsureWorkerStarted();
    }
    return BuildHudMenu();
}

static const char* __cdecl CycleCooldownCallback(void* /*user_data*/) {
    DWORD cur = g_DeployCooldownMs.load();
    DWORD next = cur + 50;
    if (next > 750) next = 450;
    g_DeployCooldownMs.store(next);
    SaveConfig();

    return BuildHudMenu();
}

class FastMeleePlugin : public IL4NPlugin {
public:
    const char* GetName() override { return "Fast Melee"; }
    const char* GetVersion() override { return "1.9"; }

    void OnModuleLoaded(const char* /*module_name*/, std::uintptr_t /*handle*/) override {}

    void OnGameLaunch() override {
        LoadConfig();
        if (g_Enabled.load()) {
            EnsureWorkerStarted();
        }
    }

    const char* RequestHudMenu(bool request_title) override {
        if (request_title) {
            return "Fast Melee";
        }
        return BuildHudMenu();
    }
};

extern "C" __declspec(dllexport) IL4NPlugin* GetL4NPluginInstance() {
    static FastMeleePlugin instance;
    return &instance;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID /*reserved*/) {
    if (reason == DLL_PROCESS_ATTACH) {
        InitConfigPath(hModule);
    }
    else if (reason == DLL_PROCESS_DETACH) {
        g_Running.store(false);
        if (g_HookThreadId != 0) {
            PostThreadMessageA(g_HookThreadId, WM_QUIT, 0, 0);
        }
    }
    return TRUE;
}
