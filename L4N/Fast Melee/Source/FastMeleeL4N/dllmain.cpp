#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <atomic>

#include "l4n_plugin.h"

// ---- Source Engine minimal structs ----
struct RecvTable;
struct RecvProp {
    const char* m_pVarName;
    int         m_RecvType;
    int         m_Flags;
    int         m_StringBufferSize;
    bool        m_bInsideArray;
    const void* m_pExtraData;
    RecvProp* m_pArrayProp;
    void* m_ArrayLengthProxy;
    void* m_ProxyFn;
    void* m_DataTableProxyFn;
    RecvTable* m_pDataTable;
    int         m_Offset;
    int         m_ElementStride;
    int         m_nElements;
    const char* m_pParentArrayPropName;
};

struct RecvTable {
    RecvProp* m_pProps;
    int         m_nProps;
    void* m_pDecoder;
    const char* m_pNetTableName;
    bool        m_bInitialized;
    bool        m_bInMainList;
};

struct ClientClass {
    void* m_pCreateFn;
    void* m_pCreateEventFn;
    const char* m_pNetworkName;
    RecvTable* m_pRecvTable;
    ClientClass* m_pNext;
    int          m_ClassID;
};

using CreateInterfaceFn = void* (__cdecl*)(const char* name, int* returnCode);

// ---- Globals ----
static HMODULE g_ClientModule = nullptr;
static HMODULE g_EngineModule = nullptr;
static void* g_EntityList = nullptr;
static void* g_Engine = nullptr;
static void* g_Client = nullptr;

static std::atomic<bool>  g_Enabled{ false };
static std::atomic<bool>  g_WorkerStarted{ false };
static std::atomic<bool>  g_Running{ false };
static std::atomic<bool>  g_NetVarsReady{ false };
static std::atomic<DWORD> g_DeployCooldownMs{ 500 };

static char g_ConfigPath[MAX_PATH] = {};
static char g_TargetUseCmd[64] = "NONE";
static bool g_HasMeleeEquipped = false;

// Resolved NetVar offsets
static uintptr_t g_Off_m_hMyWeapons = 0;
static uintptr_t g_Off_m_hActiveWeapon = 0;

// Locked-in timing constants (ms)
static constexpr DWORD SWING_REGISTER_DELAY_MS = 55;
static constexpr DWORD SWITCH_GAP_MS = 35;
static constexpr DWORD MELEE_DEPLOY_GUARD_MS = 450;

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

    WritePrivateProfileStringA("Settings", "enabled", g_Enabled.load() ? "1" : "0", g_ConfigPath);

    char buf[32];
    sprintf_s(buf, "%u", static_cast<unsigned int>(g_DeployCooldownMs.load()));
    WritePrivateProfileStringA("Settings", "deploy_cooldown_ms", buf, g_ConfigPath);
}

// ---- Safe Pointer & NetVar Lookup ----
static bool IsReadablePtr(const void* ptr, size_t size = sizeof(void*)) {
    if (!ptr) return false;
    MEMORY_BASIC_INFORMATION mbi = {};
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    return true;
}

static uintptr_t FindPropInTable(RecvTable* table, const char* propName, uintptr_t baseOffset = 0, int depth = 0) {
    if (!table || depth > 8) return 0;
    if (!IsReadablePtr(table, sizeof(RecvTable))) return 0;
    if (!table->m_pProps || table->m_nProps <= 0 || table->m_nProps > 4096) return 0;
    if (!IsReadablePtr(table->m_pProps, sizeof(RecvProp))) return 0;

    for (int i = 0; i < table->m_nProps; ++i) {
        RecvProp* prop = &table->m_pProps[i];
        if (!IsReadablePtr(prop, sizeof(RecvProp))) break;
        if (!prop->m_pVarName || !IsReadablePtr(prop->m_pVarName, 1)) continue;

        __try {
            if (std::strcmp(prop->m_pVarName, propName) == 0) {
                return baseOffset + static_cast<uintptr_t>(prop->m_Offset);
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            continue;
        }

        if (prop->m_pDataTable && IsReadablePtr(prop->m_pDataTable, sizeof(RecvTable))) {
            uintptr_t sub = FindPropInTable(
                prop->m_pDataTable, propName,
                baseOffset + static_cast<uintptr_t>(prop->m_Offset),
                depth + 1
            );
            if (sub != 0) return sub;
        }
    }
    return 0;
}

static uintptr_t FindNetVarAnyTable(ClientClass* head, const char* propName) {
    int safety = 0;
    for (ClientClass* cls = head; cls && safety < 2048; cls = cls->m_pNext, ++safety) {
        if (!IsReadablePtr(cls, sizeof(ClientClass))) break;
        if (!cls->m_pRecvTable || !IsReadablePtr(cls->m_pRecvTable, sizeof(RecvTable))) continue;

        uintptr_t off = FindPropInTable(cls->m_pRecvTable, propName);
        if (off != 0) return off;
    }
    return 0;
}

// ---- Safe Interface & NetVar Init (L4D2 vtable indices verified!) ----
static bool EnsureInterfacesSafe() {
    if (g_NetVarsReady.load()) return true;

    __try {
        if (!g_EngineModule) g_EngineModule = GetModuleHandleA("engine.dll");
        if (!g_ClientModule) g_ClientModule = GetModuleHandleA("client.dll");
        if (!g_EngineModule || !g_ClientModule) return false;

        auto engineCreate = reinterpret_cast<CreateInterfaceFn>(GetProcAddress(g_EngineModule, "CreateInterface"));
        auto clientCreate = reinterpret_cast<CreateInterfaceFn>(GetProcAddress(g_ClientModule, "CreateInterface"));
        if (!engineCreate || !clientCreate) return false;

        if (!g_Engine)     g_Engine = engineCreate("VEngineClient013", nullptr);
        if (!g_Client)     g_Client = clientCreate("VClient016", nullptr);
        if (!g_EntityList) g_EntityList = clientCreate("VClientEntityList003", nullptr);
        if (!g_Engine || !g_Client || !g_EntityList) return false;

        using GetAllClassesFn = ClientClass * (__thiscall*)(void*);
        auto clientVtable = *reinterpret_cast<void***>(g_Client);
        ClientClass* head = reinterpret_cast<GetAllClassesFn>(clientVtable[7])(g_Client); // L4D2 index 7
        if (!head) return false;

        g_Off_m_hActiveWeapon = FindNetVarAnyTable(head, "m_hActiveWeapon");
        g_Off_m_hMyWeapons = FindNetVarAnyTable(head, "m_hMyWeapons");

        if (g_Off_m_hActiveWeapon != 0 && g_Off_m_hMyWeapons != 0) {
            g_NetVarsReady.store(true);
            return true;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return false;
}

// ---- Engine Command Helper (L4D2 IVEngineClient::ClientCmd at index 7) ----
static void RunClientCmdSafe(const char* cmd) {
    if (!g_Engine || !cmd) return;
    __try {
        using Fn = void(__thiscall*)(void*, const char*);
        auto vtable = *reinterpret_cast<void***>(g_Engine);
        reinterpret_cast<Fn>(vtable[7])(g_Engine, cmd);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// ---- Safe Entity & Inventory Helpers ----
static void* GetEntityFromHandleSafe(uint32_t handle) {
    if (!g_EntityList || handle == 0xFFFFFFFF || handle == 0) return nullptr;
    __try {
        using Fn = void* (__thiscall*)(void*, uint32_t);
        auto vtable = *reinterpret_cast<void***>(g_EntityList);
        return reinterpret_cast<Fn>(vtable[4])(g_EntityList, handle);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

static uintptr_t GetLocalPlayerSafe() {
    if (!g_Engine || !g_EntityList) return 0;
    __try {
        using IsInGameFn = bool(__thiscall*)(void*);
        auto engVtable = *reinterpret_cast<void***>(g_Engine);
        if (!reinterpret_cast<IsInGameFn>(engVtable[26])(g_Engine)) return 0;

        using GetLocalPlayerFn = int(__thiscall*)(void*);
        int localIdx = reinterpret_cast<GetLocalPlayerFn>(engVtable[12])(g_Engine);
        if (localIdx <= 0) return 0;

        using GetClientEntityFn = void* (__thiscall*)(void*, int);
        auto listVtable = *reinterpret_cast<void***>(g_EntityList);
        return reinterpret_cast<uintptr_t>(
            reinterpret_cast<GetClientEntityFn>(listVtable[3])(g_EntityList, localIdx)
            );
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static const char* GetNetworkNameSafe(void* entity) {
    if (!entity) return nullptr;
    __try {
        void* networkable = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(entity) + 0x8);
        auto netVtable = *reinterpret_cast<void***>(networkable);
        if (!netVtable) return nullptr;

        using GetClientClassFn = ClientClass * (__thiscall*)(void*);
        const int indices[] = { 1, 2 }; // L4D2 IClientNetworkable::GetClientClass is index 1
        for (int idx : indices) {
            if (!netVtable[idx]) continue;
            ClientClass* cc = reinterpret_cast<GetClientClassFn>(netVtable[idx])(networkable);
            if (cc && IsReadablePtr(cc, sizeof(ClientClass)) &&
                cc->m_pNetworkName && IsReadablePtr(cc->m_pNetworkName, 1)) {
                return cc->m_pNetworkName;
            }
        }
        return nullptr;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

static const char* MapNetworkNameToUseId(const char* netName) {
    if (!netName) return nullptr;
    if (std::strcmp(netName, "CTerrorMeleeWeapon") == 0) return "weapon_melee";

    // Primary weapons
    if (std::strcmp(netName, "CSMG_Silenced") == 0)       return "weapon_smg_silenced";
    if (std::strcmp(netName, "CSMG_MP5") == 0)            return "weapon_smg_mp5";
    if (std::strcmp(netName, "CSMG") == 0)                return "weapon_smg";
    if (std::strcmp(netName, "CAssaultRifle") == 0)       return "weapon_rifle";
    if (std::strcmp(netName, "CRifle_AK47") == 0)         return "weapon_rifle_ak47";
    if (std::strcmp(netName, "CRifle_Desert") == 0)       return "weapon_rifle_desert";
    if (std::strcmp(netName, "CRifle_SG552") == 0)        return "weapon_rifle_sg552";
    if (std::strcmp(netName, "CPumpShotgun") == 0)        return "weapon_pumpshotgun";
    if (std::strcmp(netName, "CShotgun_Chrome") == 0)     return "weapon_shotgun_chrome";
    if (std::strcmp(netName, "CAutoShotgun") == 0)        return "weapon_autoshotgun";
    if (std::strcmp(netName, "CShotgun_SPAS") == 0)       return "weapon_shotgun_spas";
    if (std::strcmp(netName, "CHuntingRifle") == 0)       return "weapon_hunting_rifle";
    if (std::strcmp(netName, "CSniperRifle") == 0)        return "weapon_sniper_military";
    if (std::strcmp(netName, "CSniper_AWP") == 0)         return "weapon_sniper_awp";
    if (std::strcmp(netName, "CSniper_Scout") == 0)       return "weapon_sniper_scout";
    if (std::strcmp(netName, "CGrenadeLauncher") == 0)    return "weapon_grenade_launcher";
    if (std::strcmp(netName, "CRifle_M60") == 0)          return "weapon_rifle_m60";

    // Throwables
    if (std::strcmp(netName, "CMolotov") == 0)            return "weapon_molotov";
    if (std::strcmp(netName, "CPipeBomb") == 0)           return "weapon_pipe_bomb";
    if (std::strcmp(netName, "CVomitJar") == 0)           return "weapon_vomitjar";

    // Meds / Items
    if (std::strcmp(netName, "CFirstAidKit") == 0)        return "weapon_first_aid_kit";
    if (std::strcmp(netName, "CItem_Defibrillator") == 0) return "weapon_defibrillator";
    if (std::strcmp(netName, "CPainPills") == 0)          return "weapon_pain_pills";
    if (std::strcmp(netName, "CItem_Adrenaline") == 0)    return "weapon_adrenaline";
    if (std::strcmp(netName, "CItemUpgradePackExplosive") == 0)  return "weapon_upgradepack_explosive";
    if (std::strcmp(netName, "CItemUpgradePackIncendiary") == 0) return "weapon_upgradepack_incendiary";

    return nullptr;
}

static void UpdateInventoryCache() {
    g_HasMeleeEquipped = false;
    strcpy_s(g_TargetUseCmd, "NONE");

    if (!g_NetVarsReady.load()) return;

    __try {
        uintptr_t localPlayer = GetLocalPlayerSafe();
        if (!localPlayer) return;

        uint32_t activeHandle = *reinterpret_cast<uint32_t*>(localPlayer + g_Off_m_hActiveWeapon);
        void* activeEnt = GetEntityFromHandleSafe(activeHandle);
        if (activeEnt) {
            const char* activeNet = GetNetworkNameSafe(activeEnt);
            if (activeNet && std::strcmp(activeNet, "CTerrorMeleeWeapon") == 0) {
                g_HasMeleeEquipped = true;
            }
        }

        // Full scan of m_hMyWeapons (0..47) so newly picked-up items work immediately
        // without needing to equip/unequip them first!
        for (int idx = 0; idx < 48; ++idx) {
            uint32_t handle = *reinterpret_cast<uint32_t*>(
                localPlayer + g_Off_m_hMyWeapons + (idx * sizeof(uint32_t))
                );
            if (handle == 0 || handle == 0xFFFFFFFF || handle == activeHandle) continue;

            void* ent = GetEntityFromHandleSafe(handle);
            if (!ent) continue;

            const char* netName = GetNetworkNameSafe(ent);
            const char* useId = MapNetworkNameToUseId(netName);
            if (useId && std::strcmp(useId, "weapon_melee") != 0) {
                strncpy_s(g_TargetUseCmd, useId, _TRUNCATE);
                break;
            }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        g_HasMeleeEquipped = false;
        strcpy_s(g_TargetUseCmd, "NONE");
    }
}

static bool IsL4D2Focused() {
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

// ---- Worker Thread (Lowest Priority, Auto-Initializes In-Game!) ----
static DWORD WINAPI FastMeleeWorker(LPVOID /*param*/) {
    DWORD lastInitAttempt = 0;
    bool  wasMeleeEquipped = false;
    DWORD meleeEquipTick = 0;

    __try {
        while (g_Running.load()) {
            if (IsL4D2Focused() && g_Enabled.load()) {
                // Auto-init safely once every 2 seconds until NV is ready
                if (!g_NetVarsReady.load()) {
                    DWORD now = GetTickCount();
                    if (now - lastInitAttempt >= 2000) {
                        lastInitAttempt = now;
                        EnsureInterfacesSafe();
                    }
                    Sleep(50);
                    continue;
                }

                UpdateInventoryCache();

                DWORD now = GetTickCount();
                // Track when the player just pulled out their melee
                if (g_HasMeleeEquipped && !wasMeleeEquipped) {
                    meleeEquipTick = now;
                }
                wasMeleeEquipped = g_HasMeleeEquipped;

                bool deployFinished = (now - meleeEquipTick) >= MELEE_DEPLOY_GUARD_MS;
                bool isAttacking = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
                bool hasTarget = (std::strcmp(g_TargetUseCmd, "NONE") != 0);

                if (g_HasMeleeEquipped && deployFinished && hasTarget && isAttacking) {
                    Sleep(SWING_REGISTER_DELAY_MS);
                    if (!g_Enabled.load() || !g_Running.load()) continue;

                    UpdateInventoryCache();
                    if (!g_HasMeleeEquipped || std::strcmp(g_TargetUseCmd, "NONE") == 0) continue;

                    char useOther[128];
                    sprintf_s(useOther, "use %s", g_TargetUseCmd);
                    RunClientCmdSafe(useOther);

                    Sleep(SWITCH_GAP_MS);
                    RunClientCmdSafe("use weapon_melee");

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
        HANDLE hThread = CreateThread(nullptr, 0, FastMeleeWorker, nullptr, 0, nullptr);
        if (hThread) {
            SetThreadPriority(hThread, THREAD_PRIORITY_LOWEST);
            CloseHandle(hThread);
        }
    }
}

// ---- Forward Declarations & Clean Live HUD Menu ----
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

static const char* __cdecl ToggleFastMeleeCallback(void* /*user_data*/) {
    bool next = !g_Enabled.load();
    g_Enabled.store(next);
    SaveConfig();
    if (next) EnsureWorkerStarted();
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
    const char* GetVersion() override { return "2.3"; }

    void OnModuleLoaded(const char* module_name, std::uintptr_t handle) override {
        if (std::strcmp(module_name, "engine") == 0) g_EngineModule = reinterpret_cast<HMODULE>(handle);
        else if (std::strcmp(module_name, "client") == 0) g_ClientModule = reinterpret_cast<HMODULE>(handle);
    }

    void OnGameLaunch() override {
        LoadConfig();
        if (g_Enabled.load()) EnsureWorkerStarted();
    }

    const char* RequestHudMenu(bool request_title) override {
        if (request_title) return "Fast Melee";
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
    }
    return TRUE;
}
