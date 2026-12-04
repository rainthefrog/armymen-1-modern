/* ============================================================================================
 * netmenu.c - no long pauses in the multiplayer (DirectPlay) menus
 *
 * 2026-12-03 (user: "noticeable pauses when going through network menus"; log: Multi-Player click -> next screen
 * 11.3 s). The connection dialog's init (0x44f300, MFC OnInitDialog) does, on the game thread:
 *   0x44f369  call 0x4262b0  create DirectPlay (thiscall, 1 arg, ret 4): CoCreateInstance(CLSID_DirectPlay
 *             *0x4a1ae0, IID_IDirectPlay3A *0x4a1af0) -> net object +0x294 - loads dplayx.dll and its providers
 *   0x44f3b0  call 0x4265e0  EnumConnections (thiscall, 4 args, ret 0x10): vtable +0x8c(app guid = *(net +0x23c),
 *             callback 0x450c10, context = the dialog, flags 0) - the callback copies the GUID and the connection
 *             data (game allocator) and adds the name to the list box, so a cached list can be replayed into it.
 *   (0x44f557, another dialog: create again.)
 * The session list (0x44ff30 area) calls EnumSessions 0x426560 (thiscall, 4 args: timeout, callback 0x450d10,
 * context, flags; ret 0x10): 0x45005b flags 0 (synchronous: waits for the provider's search), 0x45009c and the 10 s
 * timer 0x4502a2 flags 0x10 (DPENUMSESSIONS_ASYNC).
 *
 * Changed here:
 *   - PREWARM ([network] prewarm=1): once the menus run, a background thread creates a DirectPlay object, runs the
 *     same EnumConnections (same app guid, flags 0), keeps the list, pins dplayx.dll (+ the provider DLLs it loaded)
 *     and releases the object. Only when DirectPlay is installed (HKLM\SOFTWARE\Microsoft\DirectPlay\Service
 *     Providers) - loading dplayx.dll on a system without it brings up the Windows "install DirectPlay" prompt
 *     (the reason for the startup patch in re-facts).
 *   - The dialog's EnumConnections call replays that list into the game's callback (same arguments the provider
 *     would pass). Different guid / flags or no list -> the game's own call. Still being built -> waits for it.
 *   - Every create / EnumConnections / EnumSessions call is timed in the log ("net: ...") so any pause left shows.
 * Kept: the dialogs, the callbacks, everything the game does with the connection.
 * ============================================================================================ */
#include "common.h"

#define NET_OBJ            (*(BYTE **)0x4b4188)       /* the game's network object (thiscall ecx of the wrappers) */
#define NET_APP_GUID(n)    (*(GUID **)((n) + 0x23c))
#define CLSID_DPLAY_PTR    ((const GUID *)0x4a1ae0)   /* the game's own GUIDs */
#define IID_DPLAY3A_PTR    ((const GUID *)0x4a1af0)
#define VT_RELEASE         0x08
#define VT_ENUMCONNECTIONS 0x8c
#define CALL_CREATE_1      0x44f369
#define CALL_CREATE_2      0x44f557
#define CALL_ENUMCONN      0x44f3b0
#define CALL_ENUMSESS_1    0x45005b
#define CALL_ENUMSESS_2    0x45009c
#define CALL_ENUMSESS_3    0x4502a2
#define FN_CREATE          0x4262b0
#define FN_ENUMCONN        0x4265e0
#define FN_ENUMSESS        0x426560

typedef struct { DWORD size, flags; char *short_name, *long_name; } DpName;   /* DPNAME (ANSI) */
typedef BOOL (WINAPI *EnumConnCb)(const GUID *sp, void *conn, DWORD conn_size, const DpName *name, DWORD flags, void *ctx);
typedef HRESULT (WINAPI *EnumConnFn)(void *self, const GUID *app, EnumConnCb cb, void *ctx, DWORD flags);
typedef ULONG (WINAPI *ReleaseFn)(void *self);

typedef HRESULT (__fastcall *CreateFn)(BYTE *net, void *edx, int conn);
typedef HRESULT (__fastcall *EnumFn)(BYTE *net, void *edx, int a, int b, int c, int d);

/* ---------------------------------------------------------------- the cached connection list */
#define MAX_CONN 16
typedef struct { GUID sp; void *data; DWORD size; char *short_name, *long_name; DWORD flags; } Conn;
static Conn g_conn[MAX_CONN];
static int g_nconn;
static GUID g_app;                   /* the app guid the list was made for */
static volatile LONG g_state;        /* 0 not started, 1 running, 2 ready, 3 failed / skipped */
static HANDLE g_done;

static char *dup_str(const char *s)
{
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *d = malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

static BOOL WINAPI keep_conn(const GUID *sp, void *conn, DWORD size, const DpName *name, DWORD flags, void *ctx)
{
    if (g_nconn >= MAX_CONN) return FALSE;
    Conn *c = &g_conn[g_nconn];
    c->sp = *sp; c->flags = flags; c->size = size;
    c->data = malloc(size ? size : 1);
    if (!c->data) return FALSE;
    memcpy(c->data, conn, size);
    c->short_name = name ? dup_str(name->short_name) : NULL;
    c->long_name = name ? dup_str(name->long_name) : NULL;
    g_nconn++;
    return TRUE;
}

static int dplay_installed(void)
{
    HKEY k;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\DirectPlay\\Service Providers", 0, KEY_READ, &k) != ERROR_SUCCESS)
        return 0;
    RegCloseKey(k);
    return 1;
}

static DWORD WINAPI prewarm_thread(void *arg)
{
    DWORD t0 = GetTickCount();
    int ok = 0;
    /* the app guid lives in the game's network object; it is set up with the app - wait a little if not yet */
    for (int i = 0; i < 100 && !(NET_OBJ && !IsBadReadPtr(NET_OBJ, 0x300) && NET_APP_GUID(NET_OBJ)
                                 && !IsBadReadPtr(NET_APP_GUID(NET_OBJ), sizeof(GUID))); i++) Sleep(100);
    if (!NET_OBJ || IsBadReadPtr(NET_OBJ, 0x300) || !NET_APP_GUID(NET_OBJ) || IsBadReadPtr(NET_APP_GUID(NET_OBJ), sizeof(GUID))) {
        mlog("net: prewarm skipped (no network object / app guid)");
        goto out;
    }
    g_app = *NET_APP_GUID(NET_OBJ);
    if (FAILED(CoInitialize(NULL))) { mlog("net: prewarm: CoInitialize failed"); goto out; }
    void *dp = NULL;
    HRESULT hr = CoCreateInstance(CLSID_DPLAY_PTR, NULL, CLSCTX_INPROC_SERVER, IID_DPLAY3A_PTR, &dp);
    DWORD t1 = GetTickCount();
    if (SUCCEEDED(hr) && dp) {
        void **vt = *(void ***)dp;
        hr = ((EnumConnFn)vt[VT_ENUMCONNECTIONS / 4])(dp, &g_app, keep_conn, NULL, 0);
        DWORD t2 = GetTickCount();
        static const char *const PIN[] = { "dplayx.dll", "dpwsockx.dll", "dpmodemx.dll", "dpserial.dll", "dpnet.dll" };
        for (int i = 0; i < (int)(sizeof PIN / sizeof *PIN); i++) if (GetModuleHandleA(PIN[i])) LoadLibraryA(PIN[i]);
        ((ReleaseFn)vt[VT_RELEASE / 4])(dp);
        ok = SUCCEEDED(hr);
        mlog("net: prewarm: DirectPlay created in %lu ms, EnumConnections %lu ms (hr %08lx, %d connections)",
             t1 - t0, t2 - t1, (unsigned long)hr, g_nconn);
        for (int i = 0; i < g_nconn; i++) mlog("net:   connection %d \"%s\" (%lu bytes)", i, g_conn[i].short_name ? g_conn[i].short_name : "?", g_conn[i].size);
    } else mlog("net: prewarm: CoCreateInstance(DirectPlay) failed %08lx after %lu ms", (unsigned long)hr, t1 - t0);
    CoUninitialize();
out:
    InterlockedExchange(&g_state, ok ? 2 : 3);
    SetEvent(g_done);
    return 0;
}

/* dd_present (ddraw.c): start the prewarm once the game's menus run */
void netmenu_frame(void)
{
    static DWORD first;
    if (g_state || !g_cfg.net_prewarm) return;
    if (!first) { first = GetTickCount() | 1; return; }
    if (GetTickCount() - first < 1500) return;           /* past the startup work */
    if (!dplay_installed()) { mlog("net: DirectPlay not installed - no prewarm (would bring up the install prompt)"); g_state = 3; return; }
    g_done = CreateEventA(NULL, TRUE, FALSE, NULL);
    g_state = 1;
    HANDLE h = CreateThread(NULL, 0, prewarm_thread, NULL, 0, NULL);
    if (h) CloseHandle(h); else { g_state = 3; SetEvent(g_done); }
}

/* ---------------------------------------------------------------- the game's calls */
static HRESULT __fastcall net_create(BYTE *net, void *edx, int conn)
{
    DWORD t = GetTickCount();
    HRESULT hr = ((CreateFn)FN_CREATE)(net, edx, conn);
    mlog("net: create DirectPlay %lu ms (hr %08lx)", GetTickCount() - t, (unsigned long)hr);
    return hr;
}

static HRESULT __fastcall net_enum_connections(BYTE *net, void *edx, int a, int cb, int ctx, int flags)
{
    DWORD t = GetTickCount();
    if (g_state == 1 && g_done) {
        DWORD w = WaitForSingleObject(g_done, 20000);
        mlog("net: waited %lu ms for the prewarmed connection list (%s)", GetTickCount() - t, w == WAIT_OBJECT_0 ? "ready" : "timed out");
    }
    GUID *app = net && !IsBadReadPtr(net, 0x300) ? NET_APP_GUID(net) : NULL;
    if (g_state == 2 && flags == 0 && app && !IsBadReadPtr(app, sizeof(GUID)) && IsEqualGUID(app, &g_app) && *(void **)(net + 0x294)) {
        int n = 0;
        for (int i = 0; i < g_nconn; i++) {
            Conn *c = &g_conn[i];
            DpName nm = { sizeof nm, 0, c->short_name, c->long_name };
            n++;
            if (!((EnumConnCb)cb)(&c->sp, c->data, c->size, &nm, c->flags, (void *)ctx)) break;
        }
        mlog("net: EnumConnections from the prewarmed list: %d connections, %lu ms", n, GetTickCount() - t);
        return 0;   /* DP_OK */
    }
    HRESULT hr = ((EnumFn)FN_ENUMCONN)(net, edx, a, cb, ctx, flags);
    mlog("net: EnumConnections (game's own call) %lu ms (hr %08lx)", GetTickCount() - t, (unsigned long)hr);
    return hr;
}

static HRESULT __fastcall net_enum_sessions(BYTE *net, void *edx, int timeout, int cb, int ctx, int flags)
{
    DWORD t = GetTickCount();
    HRESULT hr = ((EnumFn)FN_ENUMSESS)(net, edx, timeout, cb, ctx, flags);
    DWORD ms = GetTickCount() - t;
    if (ms >= 50 || !(flags & 0x10) || g_cfg.log >= 2)
        mlog("net: EnumSessions (flags %x) %lu ms (hr %08lx)", flags, ms, (unsigned long)hr);
    return hr;
}

/* ---------------------------------------------------------------- the first join search (2026-12-03)
 * The session list's first EnumSessions (0x45005b) is synchronous with the provider's default wait (timeout 0: 5.1 s
 * in Wine) - a pause on every Join. [network] search_ms (default 1500) caps it; hosts that answer later still appear
 * with the game's async refresh every 10 s. (A join-by-IP box was tried here and removed the same day - user:
 * DirectPlay's own Join box asks for the IP.) */
static HRESULT __fastcall net_enum_sessions_first(BYTE *net, void *edx, int timeout, int cb, int ctx, int flags)
{
    if (timeout == 0 && !(flags & 0x10) && g_cfg.net_search_ms > 0) timeout = g_cfg.net_search_ms;
    return net_enum_sessions(net, edx, timeout, cb, ctx, flags);
}


void netmenu_install(void)
{
    hook_call("net: create DirectPlay, connection dialog (0x44f369) -> netmenu.c (timed)", CALL_CREATE_1, FN_CREATE, (void *)net_create);
    hook_call("net: create DirectPlay (0x44f557) -> netmenu.c (timed)", CALL_CREATE_2, FN_CREATE, (void *)net_create);
    hook_call("net: EnumConnections, connection dialog (0x44f3b0) -> netmenu.c (prewarmed list)", CALL_ENUMCONN, FN_ENUMCONN, (void *)net_enum_connections);
    hook_call("net: EnumSessions, session list (0x45005b) -> netmenu.c (shorter first search, timed)", CALL_ENUMSESS_1, FN_ENUMSESS, (void *)net_enum_sessions_first);
    hook_call("net: EnumSessions, session list (0x45009c) -> netmenu.c (timed)", CALL_ENUMSESS_2, FN_ENUMSESS, (void *)net_enum_sessions);
    hook_call("net: EnumSessions, refresh timer (0x4502a2) -> netmenu.c (timed)", CALL_ENUMSESS_3, FN_ENUMSESS, (void *)net_enum_sessions);
}
