#include <windows.h>
#include <xinput.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "../sdk/inc/main.h"
#include "../sdk/inc/types.h"
#include "../sdk/inc/natives.h"

namespace {

using PfnXInputGetState = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);

struct AutoStartConfig {
    bool enabled = true;
    int initialDelayMs = 2500;
    int pulseIntervalMs = 1100;
    int maxWaitSec = 90;
    bool useXInputA = true;
    bool useEnterKey = true;
    bool showNotification = true;
};

HMODULE g_module = nullptr;
std::string g_baseDir;
std::string g_iniPath;
std::string g_logPath;
AutoStartConfig g_cfg{};

std::atomic<bool> g_done{false};
std::atomic<int> g_xinputPhase{0};  // 0 = passthrough, 1 = press A, 2 = release A
std::atomic<DWORD> g_synthPacket{100};

HANDLE g_workerThread = nullptr;
void** g_hookedIatSlot = nullptr;
PfnXInputGetState g_origXInputGetState = nullptr;
std::atomic<bool> g_iatHooked{false};

// ---------------------------------------------------------------------------
// Paths, Logging & INI Config
// ---------------------------------------------------------------------------
void resolvePaths(HMODULE mod) {
    char buf[MAX_PATH]{};
    DWORD n = GetModuleFileNameA(mod, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        g_baseDir = "";
        g_iniPath = "AutoStart.ini";
        g_logPath = "AutoStart.log";
        return;
    }
    std::string p(buf, n);
    size_t slash = p.find_last_of("\\/");
    if (slash == std::string::npos) {
        g_baseDir = "";
        g_iniPath = "AutoStart.ini";
        g_logPath = "AutoStart.log";
    } else {
        g_baseDir = p.substr(0, slash + 1);
        g_iniPath = g_baseDir + "AutoStart.ini";
        g_logPath = g_baseDir + "AutoStart.log";
    }
}

void writeLog(const char* fmt, ...) {
    char msg[512]{};
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    logLine(msg);

    if (!g_logPath.empty()) {
        FILE* f = std::fopen(g_logPath.c_str(), "a");
        if (f) {
            SYSTEMTIME st{};
            GetLocalTime(&st);
            std::fprintf(f, "[%02u:%02u:%02u.%03u] %s\n",
                         st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, msg);
            std::fclose(f);
        }
    }
}

void loadConfig() {
    g_cfg = AutoStartConfig{};
    if (g_iniPath.empty()) return;

    DWORD attr = GetFileAttributesA(g_iniPath.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
        FILE* f = std::fopen(g_iniPath.c_str(), "w");
        if (f) {
            std::fprintf(
                f,
                "; AutoStart.asi — Pula automaticamente a tela de 'Iniciar' ao abrir o GTA VI\n"
                "[autostart]\n"
                "enabled=1\n"
                "initial_delay_ms=2500\n"
                "pulse_interval_ms=1100\n"
                "max_wait_sec=90\n"
                "use_xinput_a=1\n"
                "use_enter_key=1\n"
                "show_notification=1\n");
            std::fclose(f);
        }
        return;
    }

    g_cfg.enabled = GetPrivateProfileIntA("autostart", "enabled", 1, g_iniPath.c_str()) != 0;
    int delay = GetPrivateProfileIntA("autostart", "initial_delay_ms", 2500, g_iniPath.c_str());
    g_cfg.initialDelayMs = (delay < 0) ? 0 : (delay > 30000 ? 30000 : delay);
    int interval = GetPrivateProfileIntA("autostart", "pulse_interval_ms", 1100, g_iniPath.c_str());
    g_cfg.pulseIntervalMs = (interval < 250) ? 250 : (interval > 10000 ? 10000 : interval);
    int maxWait = GetPrivateProfileIntA("autostart", "max_wait_sec", 90, g_iniPath.c_str());
    g_cfg.maxWaitSec = (maxWait < 5) ? 5 : (maxWait > 300 ? 300 : maxWait);
    g_cfg.useXInputA = GetPrivateProfileIntA("autostart", "use_xinput_a", 1, g_iniPath.c_str()) != 0;
    g_cfg.useEnterKey = GetPrivateProfileIntA("autostart", "use_enter_key", 1, g_iniPath.c_str()) != 0;
    g_cfg.showNotification = GetPrivateProfileIntA("autostart", "show_notification", 1, g_iniPath.c_str()) != 0;
}

// ---------------------------------------------------------------------------
// Safe Sleep Helper (aborts promptly once Story Mode starts)
// ---------------------------------------------------------------------------
bool sleepInterruptible(int totalMs) {
    int elapsed = 0;
    while (elapsed < totalMs) {
        if (g_done.load()) return false;
        int step = (totalMs - elapsed > 100) ? 100 : (totalMs - elapsed);
        Sleep(static_cast<DWORD>(step));
        elapsed += step;
    }
    return !g_done.load();
}

// ---------------------------------------------------------------------------
// PE64 IAT Hook on Host Process's XInputGetState
// ---------------------------------------------------------------------------
DWORD WINAPI hookXInputGetState(DWORD dwUserIndex, XINPUT_STATE* pState) {
    PfnXInputGetState orig = g_origXInputGetState;
    DWORD origRc = ERROR_DEVICE_NOT_CONNECTED;
    if (orig) {
        origRc = orig(dwUserIndex, pState);
    }

    if (!pState || g_done.load() || !g_cfg.useXInputA || dwUserIndex != 0) {
        return origRc;
    }

    int phase = g_xinputPhase.load();
    if (phase == 1) {
        if (origRc != ERROR_SUCCESS) {
            std::memset(pState, 0, sizeof(*pState));
        }
        pState->dwPacketNumber = g_synthPacket.load();
        pState->Gamepad.wButtons |= XINPUT_GAMEPAD_A;
        return ERROR_SUCCESS;
    }
    if (phase == 2) {
        if (origRc != ERROR_SUCCESS) {
            std::memset(pState, 0, sizeof(*pState));
            pState->dwPacketNumber = g_synthPacket.load();
            return ERROR_SUCCESS;
        }
        return origRc;
    }
    return origRc;
}

bool iequalsStr(const char* a, const char* b) {
    if (!a || !b) return false;
    return _stricmp(a, b) == 0;
}

bool installXInputIatHook() {
    if (g_iatHooked.load()) return true;

    HMODULE hostMod = GetModuleHandleW(nullptr);
    if (!hostMod) return false;

    auto* base = reinterpret_cast<uint8_t*>(hostMod);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;

    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return false;
    }

    DWORD imgSize = nt->OptionalHeader.SizeOfImage;
    const IMAGE_DATA_DIRECTORY& impDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (impDir.VirtualAddress == 0 || impDir.Size == 0 || impDir.VirtualAddress >= imgSize) {
        return false;
    }

    auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + impDir.VirtualAddress);
    while (desc->Name != 0 && reinterpret_cast<uint8_t*>(desc + 1) <= base + imgSize) {
        if (desc->Name < imgSize) {
            const char* dllName = reinterpret_cast<const char*>(base + desc->Name);
            if (iequalsStr(dllName, "xinput1_4.dll") ||
                iequalsStr(dllName, "xinput9_1_0.dll") ||
                iequalsStr(dllName, "xinput1_3.dll")) {
                DWORD oftRva = desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk;
                DWORD iatRva = desc->FirstThunk;
                if (oftRva > 0 && oftRva < imgSize && iatRva > 0 && iatRva < imgSize) {
                    auto* origThunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + oftRva);
                    auto* iatThunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + iatRva);

                    while (origThunk->u1.AddressOfData != 0 &&
                           reinterpret_cast<uint8_t*>(origThunk + 1) <= base + imgSize &&
                           reinterpret_cast<uint8_t*>(iatThunk + 1) <= base + imgSize) {
                        if (!(origThunk->u1.Ordinal & IMAGE_ORDINAL_FLAG64)) {
                            DWORD nameRva = static_cast<DWORD>(origThunk->u1.AddressOfData);
                            if (nameRva + 2 < imgSize) {
                                auto* ibn = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + nameRva);
                                if (std::strcmp(ibn->Name, "XInputGetState") == 0) {
                                    void** slot = reinterpret_cast<void**>(&iatThunk->u1.Function);
                                    DWORD oldProt = 0;
                                    if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt)) {
                                        g_origXInputGetState = reinterpret_cast<PfnXInputGetState>(*slot);
                                        *slot = reinterpret_cast<void*>(&hookXInputGetState);
                                        DWORD tmp = 0;
                                        VirtualProtect(slot, sizeof(void*), oldProt, &tmp);
                                        g_hookedIatSlot = slot;
                                        g_iatHooked.store(true);
                                        writeLog("AutoStart: IAT hook instalado em %s!XInputGetState", dllName);
                                        return true;
                                    }
                                }
                            }
                        }
                        ++origThunk;
                        ++iatThunk;
                    }
                }
            }
        }
        ++desc;
    }

    writeLog("AutoStart: XInputGetState nao encontrado na IAT do host (usando fallback Enter)");
    return false;
}

void removeXInputIatHook() {
    if (!g_iatHooked.load() || !g_hookedIatSlot || !g_origXInputGetState) return;
    DWORD oldProt = 0;
    if (VirtualProtect(g_hookedIatSlot, sizeof(void*), PAGE_READWRITE, &oldProt)) {
        *g_hookedIatSlot = reinterpret_cast<void*>(g_origXInputGetState);
        DWORD tmp = 0;
        VirtualProtect(g_hookedIatSlot, sizeof(void*), oldProt, &tmp);
    }
    g_iatHooked.store(false);
}

// ---------------------------------------------------------------------------
// Game Window Lookup & Enter Key Pulse
// ---------------------------------------------------------------------------
struct WindowSearch {
    DWORD pid = 0;
    HWND best = nullptr;
    long long bestArea = 0;
    int bestW = 0;
    int bestH = 0;
};

BOOL CALLBACK enumWindowsCb(HWND hwnd, LPARAM lp) {
    auto* ws = reinterpret_cast<WindowSearch*>(lp);
    DWORD winPid = 0;
    GetWindowThreadProcessId(hwnd, &winPid);
    if (winPid != ws->pid) return TRUE;
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;

    wchar_t cls[64]{};
    GetClassNameW(hwnd, cls, 64);
    if (std::wcsstr(cls, L"ConsoleWindowClass") != nullptr) return TRUE;

    RECT rc{};
    if (!GetClientRect(hwnd, &rc)) return TRUE;
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    if (w < 640 || h < 360) return TRUE;

    long long area = static_cast<long long>(w) * static_cast<long long>(h);
    if (area > ws->bestArea) {
        ws->bestArea = area;
        ws->best = hwnd;
        ws->bestW = w;
        ws->bestH = h;
    }
    return TRUE;
}

HWND findGameWindow(int* outW = nullptr, int* outH = nullptr) {
    WindowSearch ws{};
    ws.pid = GetCurrentProcessId();
    EnumWindows(enumWindowsCb, reinterpret_cast<LPARAM>(&ws));
    if (outW) *outW = ws.bestW;
    if (outH) *outH = ws.bestH;
    return ws.best;
}

void sendEnterPulse(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    constexpr UINT kScanEnter = 0x1C;
    LPARAM lpDown = 1 | (static_cast<LPARAM>(kScanEnter) << 16);
    LPARAM lpUp = 1 | (static_cast<LPARAM>(kScanEnter) << 16) | (1LL << 30) | (1LL << 31);

    PostMessageW(hwnd, WM_KEYDOWN, VK_RETURN, lpDown);

    bool fg = (GetForegroundWindow() == hwnd);
    if (fg) {
        INPUT inp{};
        inp.type = INPUT_KEYBOARD;
        inp.ki.wVk = VK_RETURN;
        inp.ki.wScan = kScanEnter;
        inp.ki.dwFlags = KEYEVENTF_SCANCODE;
        SendInput(1, &inp, sizeof(inp));
    }

    Sleep(65);

    if (fg) {
        INPUT inp{};
        inp.type = INPUT_KEYBOARD;
        inp.ki.wVk = VK_RETURN;
        inp.ki.wScan = kScanEnter;
        inp.ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP;
        SendInput(1, &inp, sizeof(inp));
    }
    PostMessageW(hwnd, WM_KEYUP, VK_RETURN, lpUp);
}

// ---------------------------------------------------------------------------
// Worker Thread (Pulses A / Enter until Story Mode begins)
// ---------------------------------------------------------------------------
DWORD WINAPI autoStartWorker(LPVOID) {
    writeLog("AutoStart: worker iniciado (delay=%dms, interval=%dms, max=%ds)",
             g_cfg.initialDelayMs, g_cfg.pulseIntervalMs, g_cfg.maxWaitSec);

    if (g_cfg.useXInputA) {
        installXInputIatHook();
    }

    HWND gameHwnd = nullptr;
    int gw = 0, gh = 0;
    ULONGLONG startMs = GetTickCount64();
    ULONGLONG maxWaitMs = static_cast<ULONGLONG>(g_cfg.maxWaitSec) * 1000ULL;

    while (!g_done.load()) {
        gameHwnd = findGameWindow(&gw, &gh);
        if (gameHwnd) break;
        if (GetTickCount64() - startMs >= maxWaitMs) {
            writeLog("AutoStart: timeout aguardando janela do jogo (%ds)", g_cfg.maxWaitSec);
            return 0;
        }
        if (!sleepInterruptible(150)) return 0;
    }

    if (g_done.load()) return 0;
    writeLog("AutoStart: janela do jogo detectada (%dx%d), aguardando tela inicial...", gw, gh);

    if (!sleepInterruptible(g_cfg.initialDelayMs)) {
        g_xinputPhase.store(0);
        return 0;
    }

    int pulseCount = 0;
    while (!g_done.load()) {
        if (GetTickCount64() - startMs >= maxWaitMs) {
            writeLog("AutoStart: encerrado por tempo limite (%ds, %d pulsos enviados)",
                     g_cfg.maxWaitSec, pulseCount);
            break;
        }

        if (GetForegroundWindow() == gameHwnd && (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0) {
            g_done.store(true);
            writeLog("AutoStart: cancelado manualmente pelo usuario (ESC)");
            break;
        }

        ++pulseCount;

        if (g_cfg.useXInputA && g_iatHooked.load()) {
            g_synthPacket.fetch_add(1);
            g_xinputPhase.store(1);
            if (!sleepInterruptible(120)) break;

            g_synthPacket.fetch_add(1);
            g_xinputPhase.store(2);
            if (!sleepInterruptible(180)) break;

            g_xinputPhase.store(0);
        }

        if (!sleepInterruptible(220)) break;

        if (g_cfg.useEnterKey && !g_done.load()) {
            if (!IsWindow(gameHwnd)) gameHwnd = findGameWindow(&gw, &gh);
            sendEnterPulse(gameHwnd);
        }

        if (pulseCount == 1 || (pulseCount % 5 == 0)) {
            writeLog("AutoStart: pulso de confirmacao #%d enviado (A + Enter)", pulseCount);
        }

        if (!sleepInterruptible(g_cfg.pulseIntervalMs)) break;
    }

    g_xinputPhase.store(0);
    return 0;
}

// ---------------------------------------------------------------------------
// ViceHook Script Fiber (Detects Player In-Game and Halts Pulses)
// ---------------------------------------------------------------------------
void scriptMain() {
    while (!g_done.load()) {
        Ped me = PLAYER::PLAYER_PED_ID();
        if ((me.valid() && ENTITY::DOES_ENTITY_EXIST(me)) || PLAYER::IS_PLAYER_PLAYING(0)) {
            g_done.store(true);
            g_xinputPhase.store(0);
            writeLog("AutoStart: jogador entrou no mapa; auto-confirmacao encerrada.");
            if (g_cfg.showNotification) {
                showNotification("AutoStart: Jogo iniciado automaticamente!");
            }
            break;
        }
        WAIT(100);
    }

    while (true) {
        WAIT(1000);
    }
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE hMod, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = hMod;
        DisableThreadLibraryCalls(hMod);
        resolvePaths(hMod);
        loadConfig();
        if (!g_logPath.empty()) {
            FILE* f = std::fopen(g_logPath.c_str(), "w");
            if (f) std::fclose(f);
        }
        scriptRegister(hMod, scriptMain);
        if (g_cfg.enabled) {
            g_workerThread = CreateThread(nullptr, 0, autoStartWorker, nullptr, 0, nullptr);
        } else {
            g_done.store(true);
            writeLog("AutoStart: desabilitado via AutoStart.ini (enabled=0)");
        }
    } else if (reason == DLL_PROCESS_DETACH) {
        g_done.store(true);
        g_xinputPhase.store(0);
        if (g_workerThread) {
            WaitForSingleObject(g_workerThread, 1000);
            CloseHandle(g_workerThread);
            g_workerThread = nullptr;
        }
        removeXInputIatHook();
        scriptUnregister(hMod);
    }
    return TRUE;
}
