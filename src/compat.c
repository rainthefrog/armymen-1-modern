/* compat.c - remove the game's old Windows compatibility settings, after asking (2026-12-14).
 *
 * What is there: the GOG installer registers shim databases (goggame_win7.sdb / goggame_win8.sdb: EmulateSlowCPU,
 * ForceSimpleWindow, IgnoreAltTab, SingleProcAffinity, on Windows 8+ ForceDirectDrawEmulation) that Windows applies
 * to every program NAMED Armymen.exe (HKLM ...\AppCompatFlags\Custom\Armymen.exe = "{guid}.sdb" values,
 * ...\InstalledSDB\{guid}); the Properties > Compatibility tab and Windows' Program Compatibility Assistant add layers
 * per exe PATH (...\AppCompatFlags\Layers, HKCU and HKLM).
 *
 * User 2026-12-14 (replaces the copy ArmyMenModern.exe + shortcut rewriting of the same day, and the earlier "change
 * nothing in Windows"): "clear the settings instead of all the workarounds - so just prompt and say if you want to go
 * back to original, you need to reinstall". So:
 *   settings found that can be removed -> ask: Yes = remove them (HKCU directly; the HKLM ones and the shim databases
 *     through ONE administrator prompt: cmd /c sdbinst -u -g {guid} & reg delete ...), then start the game again
 *     (shims are applied when a process starts) and exit; No = [compat] offer_fix=0, never asked again.
 *   the restarted game (env ARMYMEN_MOD_COMPAT) never asks; it logs what was done and what is still active.
 * Also (same day, user: "it stays in the smaller resolution"): without a manifest Windows applies DWM8And16BitMitigation
 * to the legacy exe by itself at every start, so the mod writes Armymen.exe.manifest (supportedOS Win7-11, DPI) next
 * to the exe and sets the exe's write time (shim cache) - WITHOUT asking (see compat_defer); the assistant record
 * alone does not trigger the question.
 * Undo = reinstall the game (GOG's installer registers the databases again; delete the .manifest).
 * Only detected, never removable here: __COMPAT_LAYER set by whoever started the game, Ac*.dll loaded for another
 * reason (Windows' own database) - logged.
 *
 * How: DllMain runs compat_defer() first. When the question is due it hooks the exe's entry point and DllMain does
 * nothing else; the question is asked there (no loader lock held), and only after it does the rest of the mod start
 * (ddraw.c mod_start) - still before the game's first instruction, so a restart leaves no log, recording or patch.
 * Test aids: [debug] compat_force=1 (ask even with nothing removable), [debug] compat_answer=1 yes / 2 no (no dialog).
 */
#include "common.h"
#include <shellapi.h>
#include <stdio.h>
#include <wchar.h>

#define TITLE      L"Army Men Modern"
#define ENV_NOTE   "ARMYMEN_MOD_COMPAT"
#define KEY_BASE   L"Software\\Microsoft\\Windows NT\\CurrentVersion\\AppCompatFlags"
#define KEY_LAYERS KEY_BASE L"\\Layers"
#define KEY_PCA    KEY_BASE L"\\Compatibility Assistant\\Store"
#define MAX_SDB    8

enum { ASK_NONE, ASK_FIX, ASK_RESTART };
static int g_ask;
static int g_active;                    /* a layer / Ac*.dll is active in this process */
static int g_mstate = 1;                /* write_manifest: 1 written or not needed, 0 needs the administrator step, -1 failed */
static wchar_t g_exe[MAX_PATH];
static char g_found[200];               /* what is active (log) */
static char g_note[400];                /* logged once the log is open */
uintptr_t g_compat_entry;               /* the exe's entry point (asm stub below) */
static BYTE g_entry_bytes[5];

/* what can be removed */
static wchar_t g_sdb[MAX_SDB][40];      /* GOG shim database GUIDs "{...}" */
static int g_nsdb;
static int g_hklm_layers;               /* bit 0: 64-bit view, bit 1: 32-bit view */
static int g_hkcu_layers, g_hkcu_pca;

static const REGSAM VIEWS[2] = { KEY_WOW64_64KEY, KEY_WOW64_32KEY };

/* ---- what is active ---- */
static int reg_value(HKEY root, const wchar_t *key, const wchar_t *value, REGSAM view)
{
    HKEY k;
    if (RegOpenKeyExW(root, key, 0, KEY_READ | view, &k) != ERROR_SUCCESS) return 0;
    int r = RegQueryValueExW(k, value, NULL, NULL, NULL, NULL) == ERROR_SUCCESS;
    RegCloseKey(k);
    return r;
}
static void found(const char *what) { size_t n = strlen(g_found); snprintf(g_found + n, sizeof g_found - n, "%s%s", n ? ", " : "", what); }

/* GOG: HKLM ...\Custom\<exe name> holds one "{guid}.sdb" value per installed database */
static void find_sdbs(void)
{
    const wchar_t *base = wcsrchr(g_exe, L'\\') + 1;
    wchar_t key[300];
    swprintf(key, 300, KEY_BASE L"\\Custom\\%ls", base);
    for (int v = 0; v < 2; v++) {
        HKEY k;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, key, 0, KEY_READ | VIEWS[v], &k) != ERROR_SUCCESS) continue;
        wchar_t name[80];
        for (DWORD i = 0;; i++) {
            DWORD n = 80;
            if (RegEnumValueW(k, i, name, &n, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
            wchar_t *dot = wcsrchr(name, L'.');
            if (name[0] != L'{' || !dot || _wcsicmp(dot, L".sdb") || dot - name >= 40) continue;
            *dot = 0;
            int dup = 0;
            for (int j = 0; j < g_nsdb; j++) dup |= !_wcsicmp(g_sdb[j], name);
            if (!dup && g_nsdb < MAX_SDB) wcscpy(g_sdb[g_nsdb++], name);
        }
        RegCloseKey(k);
    }
}

/* the external manifest (src/Armymen.exe.manifest without its comment): without one Windows treats the game as a
 * legacy program and applies DWM8And16BitMitigation (reduced colour mode, the resolution switch) by itself at every
 * start - removing the registry settings is not enough (2026-12-14, user's Windows: "it stays in the smaller
 * resolution"; the 1280 test folder, which has the manifest, never switched). */
static const char MANIFEST[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\r\n"
    "<!-- Written by Army Men Modern (ddraw.dll): Windows 7-11 program, handles display scaling itself, so Windows\r\n"
    "     applies no legacy fixes such as reduced colour mode. -->\r\n"
    "<assembly xmlns=\"urn:schemas-microsoft-com:asm.v1\" manifestVersion=\"1.0\">\r\n"
    "  <assemblyIdentity type=\"win32\" name=\"ArmyMen.Game\" version=\"1.0.0.0\" processorArchitecture=\"x86\"/>\r\n"
    "  <compatibility xmlns=\"urn:schemas-microsoft-com:compatibility.v1\">\r\n"
    "    <application>\r\n"
    "      <supportedOS Id=\"{8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a}\"/>\r\n"
    "      <supportedOS Id=\"{1f676c76-80e1-4239-95bb-83d0f6d0da78}\"/>\r\n"
    "      <supportedOS Id=\"{4a2f28e3-53b9-4441-ba9c-d69d4a4a6e38}\"/>\r\n"
    "      <supportedOS Id=\"{35138b9a-5d96-4fbd-8e2d-a2440225f93a}\"/>\r\n"
    "    </application>\r\n"
    "  </compatibility>\r\n"
    "  <application xmlns=\"urn:schemas-microsoft-com:asm.v3\">\r\n"
    "    <windowsSettings>\r\n"
    "      <dpiAware xmlns=\"http://schemas.microsoft.com/SMI/2005/WindowsSettings\">true/pm</dpiAware>\r\n"
    "      <dpiAwareness xmlns=\"http://schemas.microsoft.com/SMI/2016/WindowsSettings\">PerMonitorV2</dpiAwareness>\r\n"
    "    </windowsSettings>\r\n"
    "  </application>\r\n"
    "</assembly>\r\n";
static wchar_t g_manifest[MAX_PATH], g_manifest_tmp[MAX_PATH];
static int g_need_manifest;

static int has_manifest(void)
{
    if (FindResourceW(NULL, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(24))) return 1;   /* embedded (RT_MANIFEST) */
    return GetFileAttributesW(g_manifest) != INVALID_FILE_ATTRIBUTES;
}

/* returns 1 if anything removable was found; g_found lists everything active */
static int settings_scan(void)
{
    g_found[0] = 0; g_nsdb = 0; g_hklm_layers = g_hkcu_layers = g_hkcu_pca = 0;
    char env[256] = "";
    if (GetEnvironmentVariableA("__COMPAT_LAYER", env, sizeof env) && env[0]) {
        char m[300]; snprintf(m, sizeof m, "__COMPAT_LAYER=%s", env); found(m);
    }
    static const char *shims[] = { "AcLayers.dll", "AcGenral.dll", "AcXtrnal.dll", "AcSpecfc.dll" };
    for (int i = 0; i < 4; i++) if (GetModuleHandleA(shims[i])) { found("compatibility fixes loaded"); break; }
    find_sdbs();
    if (g_nsdb) { char m[60]; snprintf(m, sizeof m, "GOG shim database(s): %d", g_nsdb); found(m); }
    for (int v = 0; v < 2; v++) {
        if (reg_value(HKEY_LOCAL_MACHINE, KEY_LAYERS, g_exe, VIEWS[v])) g_hklm_layers |= 1 << v;
        if (reg_value(HKEY_CURRENT_USER, KEY_LAYERS, g_exe, VIEWS[v])) g_hkcu_layers |= 1 << v;
        if (reg_value(HKEY_CURRENT_USER, KEY_PCA, g_exe, VIEWS[v])) g_hkcu_pca |= 1 << v;
    }
    if (g_hklm_layers) found("Compatibility tab, all users");
    if (g_hkcu_layers) found("Compatibility tab");
    if (g_hkcu_pca) found("Program Compatibility Assistant record");
    swprintf(g_manifest, MAX_PATH, L"%ls.manifest", g_exe);
    g_need_manifest = !has_manifest();
    if (g_need_manifest) found("no manifest");
    g_active = env[0] != 0;
    for (int i = 0; i < 4; i++) g_active |= GetModuleHandleA(shims[i]) != NULL;
    /* settings only the removal can clear (the assistant record alone is none: Windows writes it again at every start
     * of a legacy program; the manifest is written without asking) */
    return g_nsdb || g_hklm_layers || g_hkcu_layers;
}

/* ---- DllMain: is a question due? ---- */
__asm__(".globl _compat_entry_stub\n"
        "_compat_entry_stub:\n"
        "    pushal\n"
        "    call _compat_entry_c\n"
        "    popal\n"
        "    jmp *_g_compat_entry\n");
void compat_entry_stub(void);

static int write_manifest(void);

/* User 2026-12-14 ("yes" to: write the manifest without asking, ask only for what needs removing):
 *   manifest missing          -> written here, no question (a file in the game folder, not a Windows setting); if a
 *                                layer / Ac*.dll is active the game restarts once at the entry point, so Windows
 *                                starts it without them (no question).
 *   Compatibility-tab values or GOG shim databases ([compat] offer_fix=1) -> the question (also when the manifest
 *                                needs the administrator step).
 * The restarted game (env ARMYMEN_MOD_COMPAT) does none of this. */
int compat_defer(void)
{
    if (!GetModuleFileNameW(NULL, g_exe, MAX_PATH) || !wcsrchr(g_exe, L'\\')) return 0;
    if (GetEnvironmentVariableA(ENV_NOTE, NULL, 0)) return 0;              /* the restart: compat_log */
    int removable = settings_scan();
    if (g_need_manifest) g_mstate = write_manifest();                       /* CreateFile is fine under the loader lock */
    int offer = GetPrivateProfileIntA("compat", "offer_fix", 1, mod_ini_path());
    if (offer && (removable || GetPrivateProfileIntA("debug", "compat_force", 0, mod_ini_path()) ||
                  (g_mstate == 0 && g_active)))
        g_ask = ASK_FIX;
    else if (g_need_manifest && g_mstate > 0 && g_active) g_ask = ASK_RESTART;
    else {
        if (g_manifest_tmp[0]) { DeleteFileW(g_manifest_tmp); g_manifest_tmp[0] = 0; }
        if (g_need_manifest)
            snprintf(g_note, sizeof g_note, "compat: Armymen.exe.manifest %s", g_mstate > 0 ? "written" :
                     g_mstate == 0 ? "NOT written (the folder needs administrator rights)" : "NOT written (error)");
        return 0;
    }

    BYTE *base = (BYTE *)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    g_compat_entry = (uintptr_t)base + nt->OptionalHeader.AddressOfEntryPoint;
    BYTE jmp[5] = { 0xe9 };
    int32_t rel = (int32_t)((uintptr_t)compat_entry_stub - (g_compat_entry + 5));
    memcpy(jmp + 1, &rel, 4);
    DWORD old;
    if (!VirtualProtect((void *)g_compat_entry, 5, PAGE_EXECUTE_READWRITE, &old)) { g_ask = 0; return 0; }
    memcpy(g_entry_bytes, (void *)g_compat_entry, 5);
    memcpy((void *)g_compat_entry, jmp, 5);
    VirtualProtect((void *)g_compat_entry, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), (void *)g_compat_entry, 5);
    return 1;
}

/* ---- removing ---- */
static void del_value(HKEY root, const wchar_t *key, int views)
{
    for (int v = 0; v < 2; v++) {
        HKEY k;
        if (!(views & (1 << v)) || RegOpenKeyExW(root, key, 0, KEY_SET_VALUE | VIEWS[v], &k) != ERROR_SUCCESS) continue;
        RegDeleteValueW(k, g_exe);
        RegCloseKey(k);
    }
}

/* the manifest next to the exe; then the exe's write time is set to now - Windows keeps its decision about which
 * fixes an exe gets (the shim cache) until the exe changes. 1 = written here; 0 = the folder needs administrator
 * rights: written to a temp file (g_manifest_tmp) for remove_elevated to copy; -1 = failed. */
static int write_manifest(void)
{
    HANDLE h = CreateFileW(g_manifest, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD e = h == INVALID_HANDLE_VALUE ? GetLastError() : 0, n;
    if (h == INVALID_HANDLE_VALUE && e == ERROR_FILE_EXISTS) return 1;
    if (h != INVALID_HANDLE_VALUE) {
        BOOL ok = WriteFile(h, MANIFEST, sizeof MANIFEST - 1, &n, NULL) && n == sizeof MANIFEST - 1;
        CloseHandle(h);
        if (!ok) { DeleteFileW(g_manifest); return -1; }
        HANDLE x = CreateFileW(g_exe, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                               OPEN_EXISTING, 0, NULL);
        if (x != INVALID_HANDLE_VALUE) {
            FILETIME now; GetSystemTimeAsFileTime(&now);
            SetFileTime(x, NULL, NULL, &now);
            CloseHandle(x);
        }
        return 1;
    }
    if (e != ERROR_ACCESS_DENIED) return -1;
    wchar_t dir[MAX_PATH];
    if (!GetTempPathW(MAX_PATH, dir) || !GetTempFileNameW(dir, L"amm", 0, g_manifest_tmp)) return -1;
    h = CreateFileW(g_manifest_tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) { g_manifest_tmp[0] = 0; return -1; }
    WriteFile(h, MANIFEST, sizeof MANIFEST - 1, &n, NULL);
    CloseHandle(h);
    return 0;
}

/* the HKLM parts need administrator rights: one cmd.exe, started elevated (Windows asks), waited for.
 * 0 = nothing needed, 1 = ran, -1 = declined / failed (error in *err) */
static int remove_elevated(DWORD *err)
{
    static wchar_t cmd[4096];
    size_t n = 0;
    cmd[0] = 0;
    for (int i = 0; i < g_nsdb; i++)
        n += swprintf(cmd + n, 4096 - n, L"%lssdbinst.exe -q -u -g %ls", n ? L" & " : L"", g_sdb[i]);
    for (int v = 0; v < 2; v++)
        if (g_hklm_layers & (1 << v))
            n += swprintf(cmd + n, 4096 - n, L"%lsreg.exe delete \"HKLM\\%ls\" /v \"%ls\" /f /reg:%d", n ? L" & " : L"",
                          KEY_LAYERS, g_exe, v ? 32 : 64);
    if (g_manifest_tmp[0]) {                                        /* write_manifest: the game folder needs rights */
        wchar_t dir[MAX_PATH];
        wcscpy(dir, g_exe); *wcsrchr(dir, L'\\') = 0;
        n += swprintf(cmd + n, 4096 - n, L"%lscopy /y \"%ls\" \"%ls\" & cd /d \"%ls\" & copy /b \"%ls\" +,,",
                      n ? L" & " : L"", g_manifest_tmp, g_manifest, dir, wcsrchr(g_exe, L'\\') + 1);   /* + the exe's time */
    }
    if (!n) return 0;
    static wchar_t params[4200];
    swprintf(params, 4200, L"/c \"%ls\"", cmd);
    /* System32\cmd.exe by full path: the elevated process is started by Windows' own (64-bit) service, which takes the
     * path as written - so on 64-bit Windows this is the 64-bit cmd.exe, and its sdbinst / reg the system's own.
     * NOT Sysnative (2026-12-14, user's Windows: "C:\WINDOWS\Sysnative\cmd.exe - the specified path does not exist":
     * that alias exists only for 32-bit programs). No shell error boxes: a failure is logged. */
    wchar_t shell[MAX_PATH], win[MAX_PATH];
    if (!GetSystemWindowsDirectoryW(win, MAX_PATH)) wcscpy(win, L"C:\\Windows");
    swprintf(shell, MAX_PATH, L"%ls\\System32\\cmd.exe", win);
    SHELLEXECUTEINFOW se = { .cbSize = sizeof se, .fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI,
                             .lpVerb = L"runas", .lpFile = shell, .lpParameters = params, .nShow = SW_HIDE };
    if (!ShellExecuteExW(&se)) { *err = GetLastError(); return -1; }
    if (se.hProcess) { WaitForSingleObject(se.hProcess, 60000); CloseHandle(se.hProcess); }
    return 1;
}

static int restart(void)
{
    const wchar_t *args = GetCommandLineW();                        /* the same arguments, after the program name */
    if (*args == L'"') { args = wcschr(args + 1, L'"'); args = args ? args + 1 : L""; }
    else while (*args && *args != L' ' && *args != L'\t') args++;
    static wchar_t cmd[MAX_PATH * 2 + 1024];
    swprintf(cmd, sizeof cmd / sizeof cmd[0], L"\"%ls\"%ls", g_exe, args);
    STARTUPINFOW si = { .cb = sizeof si };
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(g_exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) return 0;
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return 1;
}

static int ask(const wchar_t *text, UINT flags)
{
    int a = GetPrivateProfileIntA("debug", "compat_answer", 0, mod_ini_path());
    if (a == 1) return IDYES;
    if (a == 2) return IDNO;
    return MessageBoxW(NULL, text, TITLE, flags | MB_TOPMOST | MB_SETFOREGROUND);
}

/* start the game again with note for its log; returns only if that failed. __COMPAT_LAYER (e.g.
 * DWM8And16BitMitigation) is in this process's environment and would switch the layer on again in the new one. */
static void relaunch(const char *note)
{
    SetEnvironmentVariableA(ENV_NOTE, note);                        /* the restarted game logs it (this one has no log) */
    char layer[256] = "";
    GetEnvironmentVariableA("__COMPAT_LAYER", layer, sizeof layer);
    SetEnvironmentVariableA("__COMPAT_LAYER", NULL);
    if (restart()) ExitProcess(0);
    if (layer[0]) SetEnvironmentVariableA("__COMPAT_LAYER", layer);
    SetEnvironmentVariableA(ENV_NOTE, NULL);
}

static const char *manifest_word(void)
{
    return !g_need_manifest ? "was there" : g_mstate > 0 ? "written" : g_mstate == 0 ? "written (administrator)" : "FAILED";
}

void compat_entry_c(void)
{
    DWORD old;                                                      /* the entry point back as it was */
    if (VirtualProtect((void *)g_compat_entry, 5, PAGE_EXECUTE_READWRITE, &old)) {
        memcpy((void *)g_compat_entry, g_entry_bytes, 5);
        VirtualProtect((void *)g_compat_entry, 5, old, &old);
        FlushInstructionCache(GetCurrentProcess(), (void *)g_compat_entry, 5);
    }
    char note[400];
    if (g_ask == ASK_RESTART) {                                     /* manifest just written, no question */
        snprintf(note, sizeof note, "compat: Armymen.exe.manifest written (was: %s); restarted so Windows starts the "
                 "game without the legacy fixes", g_found);
        relaunch(note);
        snprintf(g_note, sizeof g_note, "compat: Armymen.exe.manifest written; restart FAILED (%lu) - it applies from the "
                 "next start", GetLastError());
        mod_start();
        return;
    }
    int a = ask(L"Windows runs Army Men with old compatibility settings. They can change your screen resolution, "
                L"keep the game on one CPU core and block Alt+Tab.\n\n"
                L"Remove them? Windows may ask for administrator rights, then the game starts again.\n\n"
                L"To get the original settings back, reinstall the game.",
                MB_YESNO | MB_ICONQUESTION);
    if (a != IDYES) {
        if (g_manifest_tmp[0]) DeleteFileW(g_manifest_tmp);
        WritePrivateProfileStringA("compat", "offer_fix", "0", mod_ini_path());
        snprintf(g_note, sizeof g_note, "compat: settings found (%s); removal declined, not asked again (manifest %s)",
                 g_found, g_mstate > 0 ? manifest_word() : "not written");
    } else {
        del_value(HKEY_CURRENT_USER, KEY_LAYERS, g_hkcu_layers);
        del_value(HKEY_CURRENT_USER, KEY_PCA, g_hkcu_pca);
        DWORD err = 0;
        int r = remove_elevated(&err);
        if (g_manifest_tmp[0]) DeleteFileW(g_manifest_tmp);
        if (r < 0)
            snprintf(g_note, sizeof g_note, "compat: settings found (%s); administrator step NOT run (error %lu%s) - "
                     "asked again next start", g_found, err, err == ERROR_CANCELLED ? ", declined" : "");
        else {
            snprintf(note, sizeof note, "compat: removed (was: %s; %d shim database(s), all-users tab %d, tab %d, "
                     "assistant %d, manifest %s); restarted", g_found, g_nsdb, g_hklm_layers, g_hkcu_layers, g_hkcu_pca,
                     manifest_word());
            relaunch(note);
            snprintf(g_note, sizeof g_note, "compat: removed, restart FAILED (%lu) - settings already loaded stay "
                     "until the next start", GetLastError());
        }
    }
    mod_start();                                                    /* ddraw.c: the rest of the mod, as from DllMain */
}

/* called from mod_start once the log is open */
void compat_log(void)
{
    char from[400];
    if (g_note[0]) mlog("%s", g_note);
    else if (GetEnvironmentVariableA(ENV_NOTE, from, sizeof from)) {
        mlog("%s", from);
        SetEnvironmentVariableA(ENV_NOTE, NULL);                    /* not into the updater's restart */
        if (g_exe[0] && settings_scan()) mlog("compat: still there after removing: %s", g_found);
        else if (g_found[0]) mlog("compat: still active, not removable here: %s", g_found);
        else mlog("compat: none left");
    }
}
