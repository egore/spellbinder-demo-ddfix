/*
 * ddfix - in-process DirectDraw/Win32 shim for Spellbinder's game.dll (really an EXE).
 *
 * This code is not a DLL: tools/patch_pe.py appends it to game.dll as an extra
 * section (".ddfix", a code cave at a fixed address) and redirects the EXE's
 * entry point to ddfix_entry(). It then hooks the game's import table (IAT)
 * and, through DirectDrawCreate, the COM vtables of ddraw.dll.
 *
 * What it fixes
 *  1. The game wants an 800x600 exclusive fullscreen mode with a flip chain.
 *     We turn that into: normal cooperative level, a plain primary surface and
 *     a private 800x600 RGB565 3D back buffer. Flip() becomes a stretched Blt
 *     of that back buffer into a borderless window covering one monitor.
 *  2. The window is created on the monitor chosen in ddfix.ini.
 *  3. Mouse: the game believes its window is an 800x600 client area at (0,0).
 *     GetCursorPos/SetCursorPos/ClipCursor/ClientToScreen/ScreenToClient and
 *     WM_MOUSE* lParams are translated between that virtual space and the
 *     real, scaled window.
 *
 * Built freestanding for i386 and linked at a fixed address, so there is no
 * libc, no floating point and no 64-bit division in here.
 */

typedef unsigned int u32;
typedef int i32;
typedef unsigned short u16;
typedef short i16;
typedef unsigned char u8;
typedef u32 HRESULT;
typedef void *PVOID;

#define WINAPI __attribute__((stdcall))
#define SECT_ENTRY __attribute__((section(".text.entry")))

#define GAME_W 800
#define GAME_H 600

/* IAT slots inside game.dll (.rdata is made writable by the patcher). */
#define IAT_GetProcAddress 0x0056f03c
#define IAT_LoadLibraryA 0x0056f040
#define IAT_DirectDrawCreate 0x0056f00c
#define IAT_ScreenToClient 0x0056f1d4
#define IAT_SetCursorPos 0x0056f1e4
#define IAT_ClientToScreen 0x0056f200
#define IAT_RegisterClassA 0x0056f210
#define IAT_CreateWindowExA 0x0056f214
#define IAT_ClipCursor 0x0056f23c
#define IAT_GetCursorPos 0x0056f250

#define ORIGINAL_ENTRY 0x00536380

typedef struct { i32 x, y; } POINT;
typedef struct { i32 l, t, r, b; } RECT;
typedef struct { u32 cb; RECT mon; RECT work; u32 flags; } MONITORINFO;

typedef void *(WINAPI *PFN_GetProcAddress)(void *, const char *);
typedef void *(WINAPI *PFN_LoadLibraryA)(const char *);

static PFN_GetProcAddress pGetProcAddress;
static PFN_LoadLibraryA pLoadLibraryA;

/* kernel32 / user32 helpers, resolved at startup */
static i32 (WINAPI *pVirtualProtect)(void *, u32, u32, u32 *);
static u32 (WINAPI *pGetModuleFileNameA)(void *, char *, u32);
static u32 (WINAPI *pGetPrivateProfileIntA)(const char *, const char *, i32, const char *);
static void *(WINAPI *pCreateFileA)(const char *, u32, u32, void *, u32, u32, void *);
static i32 (WINAPI *pWriteFile)(void *, const void *, u32, u32 *, void *);
static i32 (WINAPI *pQueryPerformanceCounter)(u32 *);
static i32 (WINAPI *pQueryPerformanceFrequency)(u32 *);
static void (WINAPI *pSleep)(u32);
static i32 (WINAPI *pEnumDisplayMonitors)(void *, void *, void *, i32);
static i32 (WINAPI *pGetMonitorInfoA)(void *, MONITORINFO *);
static void *(WINAPI *pGetDC)(void *);
static i32 (WINAPI *pReleaseDC)(void *, void *);
static i32 (WINAPI *pStretchBlt)(void *, i32, i32, i32, i32, void *, i32, i32, i32, i32, u32);
static i32 (WINAPI *pPatBlt)(void *, i32, i32, i32, i32, u32);
static i32 (WINAPI *pSetStretchBltMode)(void *, i32);

/* original (real) functions that we wrap */
static HRESULT (WINAPI *oDirectDrawCreate)(void *, void **, void *);
static i32 (WINAPI *oGetCursorPos)(POINT *);
static i32 (WINAPI *oSetCursorPos)(i32, i32);
static i32 (WINAPI *oClipCursor)(const RECT *);
static i32 (WINAPI *oClientToScreen)(void *, POINT *);
static i32 (WINAPI *oScreenToClient)(void *, POINT *);
static u16 (WINAPI *oRegisterClassA)(void *);
static void *(WINAPI *oCreateWindowExA)(u32, const char *, const char *, u32, i32, i32, i32, i32,
                                         void *, void *, void *, void *);
static i32 (WINAPI *oWndProc)(void *, u32, u32, u32);

/* original COM methods */
static HRESULT (WINAPI *oDD_QueryInterface)(void *, const void *, void **);
static HRESULT (WINAPI *oDD4_CreateSurface)(void *, u32 *, void **, void *);
static HRESULT (WINAPI *oDD4_RestoreDisplayMode)(void *);
static HRESULT (WINAPI *oDD4_SetCooperativeLevel)(void *, void *, u32);
static HRESULT (WINAPI *oDD4_SetDisplayMode)(void *, u32, u32, u32, u32, u32);
static HRESULT (WINAPI *oSurf4_Flip)(void *, void *, u32);
static HRESULT (WINAPI *oSurf4_GetAttachedSurface)(void *, u32 *, void **);
static HRESULT (WINAPI *oSurf4_GetFlipStatus)(void *, u32);
static HRESULT (WINAPI *oSurf4_GetSurfaceDesc)(void *, u32 *);

/* ---------------------------------------------------------------- config */

static i32 cfgMonitor;    /* 0 primary, 1..n n-th monitor, -1 monitor under cursor */
static i32 cfgFill;       /* 0 keep 4:3 (pillarbox), 1 stretch to whole monitor */
static i32 cfgMaxFps;     /* 0 = unlimited */
static i32 cfgLog;
static i32 cfgClear;
static i32 cfgRestoreMouse;
static i32 cfgPresent;    /* 0 auto, 1 ddraw Blt, 2 GDI StretchBlt */
static i32 gUseGdi;
static i32 cfgZBits;      /* 0 = leave the game's choice, else 16/24/32 */
static char gameDir[260];

static RECT gMon;        /* chosen monitor, desktop coordinates */
static RECT gDst;        /* where the 800x600 picture lands, desktop coordinates */
static void *gHwnd;
static void *gPrimary;
static void *gBackbuf;
static i32 gClearFrames;
static i32 gLastVx = -1, gLastVy = -1, gLastInside;

/* --------------------------------------------------------------- utility */

void *memset(void *d, int c, u32 n)
{
    u8 *p = d;
    while (n--) *p++ = (u8)c;
    return d;
}
void *memcpy(void *d, const void *s, u32 n)
{
    u8 *p = d;
    const u8 *q = s;
    while (n--) *p++ = *q++;
    return d;
}
int memcmp(const void *a, const void *b, u32 n)
{
    const u8 *p = a, *q = b;
    while (n--) {
        if (*p != *q) return *p - *q;
        p++; q++;
    }
    return 0;
}

static u32 slen(const char *s) { u32 n = 0; while (s[n]) n++; return n; }

static i32 seq(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static void *gLogFile;

static void logw(const char *s, u32 n)
{
    u32 w;
    if (gLogFile && gLogFile != (void *)-1) pWriteFile(gLogFile, s, n, &w, 0);
}

static void logs(const char *s) { logw(s, slen(s)); }

static void logx(u32 v)
{
    char b[10];
    int i;
    for (i = 0; i < 8; i++) b[i] = "0123456789abcdef"[(v >> (28 - 4 * i)) & 15];
    b[8] = ' ';
    logw(b, 9);
}

static void logline(const char *tag, u32 a, u32 b, u32 c)
{
    if (!cfgLog) return;
    logs(tag);
    logs(" ");
    logx(a); logx(b); logx(c);
    logs("\r\n");
}

static void *getfn(const char *dll, const char *name)
{
    void *m = pLoadLibraryA(dll);
    return m ? pGetProcAddress(m, name) : 0;
}

static void iat_hook(u32 slot, void *fn, void **orig)
{
    void **p = (void **)slot;
    *orig = *p;
    *p = fn;
}

static void vt_hook(void **vt, int idx, void *fn, void **orig)
{
    u32 old;
    if (vt[idx] == fn) return;
    *orig = vt[idx];
    pVirtualProtect(&vt[idx], 4, 0x40, &old);
    vt[idx] = fn;
    pVirtualProtect(&vt[idx], 4, old, &old);
}

/* ------------------------------------------------------- layout / mouse */

static RECT gMonList[16];
static i32 gMonCount, gMonPrimary;

static i32 WINAPI enum_cb(void *hmon, void *hdc, RECT *rc, i32 lp)
{
    MONITORINFO mi;
    (void)hdc; (void)rc; (void)lp;
    mi.cb = sizeof(mi);
    if (gMonCount < 16 && pGetMonitorInfoA(hmon, &mi)) {
        gMonList[gMonCount] = mi.mon;
        if (mi.flags & 1) gMonPrimary = gMonCount;
        gMonCount++;
    }
    return 1;
}

static void compute_layout(void)
{
    i32 idx = 0, mw, mh, dw, dh;
    POINT pt;

    gMonCount = 0;
    gMonPrimary = 0;
    if (pEnumDisplayMonitors) pEnumDisplayMonitors(0, 0, (void *)enum_cb, 0);

    if (gMonCount == 0) {
        gMon.l = 0; gMon.t = 0; gMon.r = GAME_W; gMon.b = GAME_H;
    } else {
        if (cfgMonitor == 0) idx = gMonPrimary;
        else if (cfgMonitor > 0) idx = cfgMonitor <= gMonCount ? cfgMonitor - 1 : gMonPrimary;
        else {
            idx = gMonPrimary;
            if (oGetCursorPos(&pt)) {
                i32 i;
                for (i = 0; i < gMonCount; i++)
                    if (pt.x >= gMonList[i].l && pt.x < gMonList[i].r &&
                        pt.y >= gMonList[i].t && pt.y < gMonList[i].b) { idx = i; break; }
            }
        }
        gMon = gMonList[idx];
    }

    gUseGdi = cfgPresent == 2 || (cfgPresent == 0 && gMonCount > 0 && idx != gMonPrimary);
    mw = gMon.r - gMon.l;
    mh = gMon.b - gMon.t;
    if (cfgFill) {
        dw = mw; dh = mh;
    } else if (mw * GAME_H > mh * GAME_W) {
        dh = mh; dw = mh * GAME_W / GAME_H;
    } else {
        dw = mw; dh = mw * GAME_H / GAME_W;
    }
    gDst.l = gMon.l + (mw - dw) / 2;
    gDst.t = gMon.t + (mh - dh) / 2;
    gDst.r = gDst.l + dw;
    gDst.b = gDst.t + dh;
}

static void real_to_virt(i32 rx, i32 ry, i32 *vx, i32 *vy)
{
    i32 x = (rx - gDst.l) * GAME_W / (gDst.r - gDst.l);
    i32 y = (ry - gDst.t) * GAME_H / (gDst.b - gDst.t);
    if (rx < gDst.l) x = 0;
    if (ry < gDst.t) y = 0;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x > GAME_W - 1) x = GAME_W - 1;
    if (y > GAME_H - 1) y = GAME_H - 1;
    *vx = x; *vy = y;
}

static void virt_to_real(i32 vx, i32 vy, i32 *rx, i32 *ry)
{
    *rx = gDst.l + vx * (gDst.r - gDst.l) / GAME_W;
    *ry = gDst.t + vy * (gDst.b - gDst.t) / GAME_H;
}

static i32 WINAPI hk_GetCursorPos(POINT *p)
{
    POINT r;
    i32 ok = oGetCursorPos(&r);
    if (ok && p) {
        real_to_virt(r.x, r.y, &p->x, &p->y);
        gLastVx = p->x; gLastVy = p->y;
        gLastInside = r.x >= gDst.l && r.x < gDst.r && r.y >= gDst.t && r.y < gDst.b;
    }
    return ok;
}

static i32 WINAPI hk_SetCursorPos(i32 x, i32 y)
{
    i32 rx, ry;
    /* The game does SetCursorPos(ClampToScreen(GetCursorPos())) every frame.
     * Re-applying a quantised position would eat slow mouse movement at >1x
     * scale, so skip it while the real cursor is inside the picture. If it is
     * outside (black bars, other monitor) the warp is what keeps it locked in. */
    if (x == gLastVx && y == gLastVy && gLastInside) return 1;
    gLastInside = 1;
    virt_to_real(x, y, &rx, &ry);
    rx += (gDst.r - gDst.l) / (2 * GAME_W);
    ry += (gDst.b - gDst.t) / (2 * GAME_H);
    gLastVx = x; gLastVy = y;
    return oSetCursorPos(rx, ry);
}

static i32 WINAPI hk_ClipCursor(const RECT *r)
{
    RECT rr;
    if (!r) return oClipCursor(0);
    virt_to_real(r->l, r->t, &rr.l, &rr.t);
    virt_to_real(r->r, r->b, &rr.r, &rr.b);
    return oClipCursor(&rr);
}

/* The game's window is virtually at (0,0) so client == screen. */
static i32 WINAPI hk_ClientToScreen(void *h, POINT *p)
{
    if (h == gHwnd && gHwnd) return 1;
    return oClientToScreen(h, p);
}
static i32 WINAPI hk_ScreenToClient(void *h, POINT *p)
{
    if (h == gHwnd && gHwnd) return 1;
    return oScreenToClient(h, p);
}

/*
 * On WM_KILLFOCUS/WM_SETFOCUS the game calls SpellbinderMouse::InitCursorPosition(1),
 * which switches from in-game mouse steering to "OS cursor" mode until the mouse
 * toggle key is pressed. Remember the mode before focus is lost and put it back.
 */
#define MOUSE_OBJ 0x0064a0d8
#define MOUSE_HIDE_FLAG (*(volatile i32 *)(MOUSE_OBJ + 0x14))
typedef void(__attribute__((thiscall)) * PFN_InitCursorPosition)(void *, i32);
#define GAME_InitCursorPosition ((PFN_InitCursorPosition)0x00432640)
static i32 gRestoreMouse;

static i32 WINAPI wnd_proc(void *h, u32 msg, u32 wp, u32 lp)
{
    if (msg == 0x8 && cfgRestoreMouse && MOUSE_HIDE_FLAG == 0) gRestoreMouse = 1;
    if (msg == 0x7 && gRestoreMouse) {
        i32 r = oWndProc(h, msg, wp, lp);
        gRestoreMouse = 0;
        if (MOUSE_HIDE_FLAG == 1) GAME_InitCursorPosition((void *)MOUSE_OBJ, 0);
        return r;
    }
    if (msg >= 0x200 && msg <= 0x209) {
        i32 vx, vy;
        real_to_virt((i16)(lp & 0xffff) + gMon.l, (i16)(lp >> 16) + gMon.t, &vx, &vy);
        lp = (u32)(vx & 0xffff) | ((u32)vy << 16);
    }
    return oWndProc(h, msg, wp, lp);
}

static u16 WINAPI hk_RegisterClassA(u32 *wc)
{
    u32 copy[10];
    const char *name = (const char *)wc[9];
    if (name && seq(name, "Raze")) {
        memcpy(copy, wc, sizeof(copy));
        oWndProc = (void *)copy[1];
        copy[1] = (u32)wnd_proc;
        return oRegisterClassA(copy);
    }
    return oRegisterClassA(wc);
}

static void *WINAPI hk_CreateWindowExA(u32 ex, const char *cls, const char *title, u32 style,
                                       i32 x, i32 y, i32 w, i32 h, void *parent, void *menu,
                                       void *inst, void *param)
{
    void *hw;
    i32 mine = (u32)cls > 0xffff && seq(cls, "Raze");
    if (mine) {
        x = gMon.l; y = gMon.t;
        w = gMon.r - gMon.l; h = gMon.b - gMon.t;
    }
    hw = oCreateWindowExA(ex, cls, title, style, x, y, w, h, parent, menu, inst, param);
    if (mine) gHwnd = hw;
    logline("CreateWindowExA", (u32)hw, w, h);
    return hw;
}

/* ------------------------------------------------------------- frame cap */

static u32 gLastTick, gInterval, gFreq32;

static void throttle(void)
{
    u32 now;
    if (!cfgMaxFps) return;
    if (!gInterval) {
        u32 f[2];
        pQueryPerformanceFrequency(f);
        gFreq32 = f[0];
        gInterval = gFreq32 / (u32)cfgMaxFps;
    }
    for (;;) {
        u32 c[2], elapsed;
        pQueryPerformanceCounter(c);
        now = c[0];
        elapsed = now - gLastTick;
        if (elapsed >= gInterval || elapsed > gFreq32) break;
        pSleep(1);
    }
    gLastTick = now;
}

/* ------------------------------------------------------------ COM hooks */

#define DD_OK 0
#define DDSCL_NORMAL_MT 0x408
#define DDBLT_WAIT 0x01000000
#define DDBLT_COLORFILL 0x400

typedef struct { void **vtbl; } COM;

static i32 gSurfHooked, gDD4Hooked;
static HRESULT (WINAPI *oDD4_QueryInterface)(void *, const void *, void **);

/*
 * wine's windowed ddraw front buffer is tied to the primary monitor's output,
 * so Blt()s into a window on another monitor never show up. Go through GDI.
 */
static i32 gGdiFrames;

static HRESULT present_gdi(void)
{
    void *src = 0;
    COM *b = gBackbuf;
    HRESULT (WINAPI *getdc)(void *, void **) = (void *)b->vtbl[17];
    HRESULT (WINAPI *relDC)(void *, void *) = (void *)b->vtbl[26];
    HRESULT hr = getdc(gBackbuf, &src);
    if (hr == DD_OK) {
        void *dc = pGetDC(gHwnd);
        if (dc) {
            if (gGdiFrames++ % 120 == 0) pPatBlt(dc, 0, 0, gMon.r - gMon.l, gMon.b - gMon.t, 0x42);
            pSetStretchBltMode(dc, 3); /* COLORONCOLOR */
            pStretchBlt(dc, gDst.l - gMon.l, gDst.t - gMon.t, gDst.r - gDst.l, gDst.b - gDst.t,
                        src, 0, 0, GAME_W, GAME_H, 0x00CC0020);
            pReleaseDC(gHwnd, dc);
        }
        relDC(gBackbuf, src);
    } else {
        logline("GDI GetDC failed", hr, 0, 0);
    }
    return DD_OK;
}

static HRESULT WINAPI hk_Surf4_Flip(void *that, void *target, u32 flags)
{
    if (that == gPrimary && gBackbuf) {
        HRESULT hr;
        COM *p = that;
        HRESULT (WINAPI *blt)(void *, RECT *, void *, RECT *, u32, void *) =
            (void *)p->vtbl[5];
        throttle();
        if (gUseGdi) return present_gdi();
        if (gClearFrames-- > 0) {
            u32 fx[25];
            memset(fx, 0, sizeof(fx));
            RECT all;
            fx[0] = 100;
            fx[20] = (u32)cfgClear;
            /* wine's primary uses coordinates relative to its monitor */
            all.l = 0; all.t = 0; all.r = gMon.r - gMon.l; all.b = gMon.b - gMon.t;
            blt(that, &all, 0, 0, DDBLT_WAIT | DDBLT_COLORFILL, fx);
        }
        {
            RECT d;
            d.l = gDst.l - gMon.l; d.t = gDst.t - gMon.t;
            d.r = gDst.r - gMon.l; d.b = gDst.b - gMon.t;
            hr = blt(that, &d, gBackbuf, 0, DDBLT_WAIT, 0);
        }
        if (hr != DD_OK) logline("Flip blt hr", hr, 0, 0);
        return DD_OK;
    }
    return oSurf4_Flip(that, target, flags);
}

static HRESULT WINAPI hk_Surf4_GetAttachedSurface(void *that, u32 *caps, void **out)
{
    if (that == gPrimary && gBackbuf && caps && (caps[0] & 4) && out) {
        COM *b = gBackbuf;
        ((u32(WINAPI *)(void *))b->vtbl[1])(gBackbuf);
        *out = gBackbuf;
        return DD_OK;
    }
    return oSurf4_GetAttachedSurface(that, caps, out);
}

static HRESULT WINAPI hk_Surf4_GetFlipStatus(void *that, u32 flags)
{
    if (that == gPrimary) return DD_OK;
    return oSurf4_GetFlipStatus(that, flags);
}

/* Make the primary look like a real 800x600x16 flip chain front buffer. */
static HRESULT WINAPI hk_Surf4_GetSurfaceDesc(void *that, u32 *d)
{
    HRESULT hr = oSurf4_GetSurfaceDesc(that, d);
    if (hr == DD_OK && that == gPrimary && d && d[0] == 124) {
        d[1] |= 0x2 | 0x4 | 0x8 | 0x20 | 0x1000;
        d[2] = GAME_H; d[3] = GAME_W; d[4] = GAME_W * 2; d[5] = 1;
        d[18] = 32; d[19] = 0x40; d[20] = 0; d[21] = 16;
        d[22] = 0xf800; d[23] = 0x07e0; d[24] = 0x001f; d[25] = 0;
        d[26] |= 0x8 | 0x10 | 0x2000;
    }
    return hr;
}

static void patch_surface4(void *surf)
{
    void **vt = ((COM *)surf)->vtbl;
    if (gSurfHooked) return;
    gSurfHooked = 1;
    vt_hook(vt, 22, hk_Surf4_GetSurfaceDesc, (void **)&oSurf4_GetSurfaceDesc);
    vt_hook(vt, 11, hk_Surf4_Flip, (void **)&oSurf4_Flip);
    vt_hook(vt, 12, hk_Surf4_GetAttachedSurface, (void **)&oSurf4_GetAttachedSurface);
    vt_hook(vt, 18, hk_Surf4_GetFlipStatus, (void **)&oSurf4_GetFlipStatus);
}

static void fix_desc(u32 *d);

static HRESULT WINAPI hk_DD4_CreateSurface(void *that, u32 *d, void **out, void *outer)
{
    HRESULT hr;

    if (d && d[0] == 124 && (d[1] & 1)) {
        u32 caps = d[26];
        logline("DD4 CreateSurface", d[1], caps, d[2] << 16 | d[3]);

        if ((caps & 0x200) && (caps & 0x18)) {
            /* primary flip chain -> plain primary + private back buffer */
            u32 pd[31], bd[31];
            void *P = 0, *B = 0;

            memset(pd, 0, sizeof(pd));
            pd[0] = 124; pd[1] = 1; pd[26] = 0x200;
            hr = oDD4_CreateSurface(that, pd, &P, outer);
            if (hr != DD_OK) return hr;
            patch_surface4(P);

            memset(bd, 0, sizeof(bd));
            bd[0] = 124;
            bd[1] = 0x1 | 0x2 | 0x4 | 0x1000;
            bd[2] = GAME_H; bd[3] = GAME_W;
            bd[18] = 32; bd[19] = 0x40; bd[21] = 16;
            bd[22] = 0xf800; bd[23] = 0x07e0; bd[24] = 0x001f;
            bd[26] = 0x40 | 0x2000 | 0x4000; /* OFFSCREENPLAIN | 3DDEVICE | VIDEOMEMORY */
            hr = oDD4_CreateSurface(that, bd, &B, 0);
            if (hr != DD_OK) {
                bd[26] = 0x40 | 0x2000; /* let the driver pick the memory type */
                hr = oDD4_CreateSurface(that, bd, &B, 0);
            }
            logline("emulated flip chain", (u32)P, (u32)B, hr);
            if (hr != DD_OK) {
                ((u32(WINAPI *)(void *))((COM *)P)->vtbl[2])(P);
                return hr;
            }
            if (gBackbuf) ((u32(WINAPI *)(void *))((COM *)gBackbuf)->vtbl[2])(gBackbuf);
            gPrimary = P;
            gBackbuf = B;
            gClearFrames = 4;
            *out = P;
            return DD_OK;
        }

        if ((caps & 0x20000) && cfgZBits && (d[1] & 0x1000)) {
            /* depth buffer: optionally force a different depth */
            if (d[19] & 0x400) {
                d[19 + 0] = 0x400;
                d[21] = cfgZBits;
                d[22] = 0;
                d[23] = cfgZBits == 16 ? 0xffff : cfgZBits == 24 ? 0xffffff : 0xffffffff;
                d[24] = 0;
                logline("zbuffer forced", cfgZBits, 0, 0);
            }
        }
    }

    fix_desc(d);
    hr = oDD4_CreateSurface(that, d, out, outer);
    if (hr == DD_OK && out && *out) patch_surface4(*out);
    return hr;
}

/*
 * The game was written for a 16-bit RGB565 display mode and pokes raw pixels
 * into surfaces it creates without a pixel format (they would normally
 * inherit the display mode). We never change the real display mode, so give
 * those surfaces the 565 format explicitly.
 */
static void fix_desc(u32 *d)
{
    u32 caps;
    if (!d || (d[0] != 108 && d[0] != 124)) return;
    if (!(d[1] & 1) || (d[1] & 0x1000)) return;
    caps = d[26];
    if (caps & (0x200 | 0x20000 | 0x1000 | 0x80 | 0x400 | 0x2)) return;
    if (!(d[1] & 2) || !(d[1] & 4)) return;
    d[1] |= 0x1000;
    d[18] = 32; d[19] = 0x40; d[20] = 0; d[21] = 16;
    d[22] = 0xf800; d[23] = 0x07e0; d[24] = 0x001f; d[25] = 0;
    logline("565 injected", caps, d[2], d[3]);
}

static HRESULT (WINAPI *oDD1_CreateSurface)(void *, u32 *, void **, void *);
static HRESULT (WINAPI *oDD2_CreateSurface)(void *, u32 *, void **, void *);

static HRESULT WINAPI hk_DD1_CreateSurface(void *that, u32 *d, void **out, void *outer)
{
    fix_desc(d);
    return oDD1_CreateSurface(that, d, out, outer);
}

static HRESULT WINAPI hk_DD2_CreateSurface(void *that, u32 *d, void **out, void *outer)
{
    fix_desc(d);
    return oDD2_CreateSurface(that, d, out, outer);
}

static HRESULT WINAPI hk_DD4_SetCooperativeLevel(void *that, void *hwnd, u32 flags)
{
    logline("SetCooperativeLevel", (u32)hwnd, flags, 0);
    if (hwnd) gHwnd = hwnd;
    return oDD4_SetCooperativeLevel(that, hwnd, DDSCL_NORMAL_MT);
}

static HRESULT WINAPI hk_DD4_SetDisplayMode(void *that, u32 w, u32 h, u32 bpp, u32 rr, u32 fl)
{
    logline("SetDisplayMode (ignored)", w, h, bpp);
    return DD_OK;
}

static HRESULT WINAPI hk_DD4_RestoreDisplayMode(void *that)
{
    return DD_OK;
}

static HRESULT WINAPI hk_DD4_QueryInterface(void *that, const void *riid, void **out);

static void patch_dd4(void *dd4)
{
    void **vt = ((COM *)dd4)->vtbl;
    if (gDD4Hooked) return;
    gDD4Hooked = 1;
    vt_hook(vt, 0, hk_DD4_QueryInterface, (void **)&oDD4_QueryInterface);
    vt_hook(vt, 6, hk_DD4_CreateSurface, (void **)&oDD4_CreateSurface);
    vt_hook(vt, 19, hk_DD4_RestoreDisplayMode, (void **)&oDD4_RestoreDisplayMode);
    vt_hook(vt, 20, hk_DD4_SetCooperativeLevel, (void **)&oDD4_SetCooperativeLevel);
    vt_hook(vt, 21, hk_DD4_SetDisplayMode, (void **)&oDD4_SetDisplayMode);
}

static const u8 IID_IDirectDraw4[16] = {0x9a, 0x50, 0x59, 0x9c, 0xbd, 0x39, 0xd1, 0x11,
                                        0x8c, 0x4a, 0x00, 0xc0, 0x4f, 0xd9, 0x30, 0xc5};

static const u8 IID_IDirectDraw2[16] = {0xe0, 0xf3, 0xa6, 0xb3, 0x43, 0x2b, 0xcf, 0x11,
                                        0xa2, 0xde, 0x00, 0xaa, 0x00, 0xb9, 0x33, 0x56};

static HRESULT WINAPI hk_DD_QueryInterface(void *that, const void *riid, void **out)
{
    HRESULT hr = oDD_QueryInterface(that, riid, out);
    if (hr == DD_OK && out && *out) {
        if (!memcmp(riid, IID_IDirectDraw4, 16)) {
            patch_dd4(*out);
        } else if (!memcmp(riid, IID_IDirectDraw2, 16)) {
            vt_hook(((COM *)*out)->vtbl, 6, hk_DD2_CreateSurface, (void **)&oDD2_CreateSurface);
        }
    }
    return hr;
}

/* The game also queries IDirectDraw2 through its IDirectDraw4 pointer. */
static HRESULT WINAPI hk_DD4_QueryInterface(void *that, const void *riid, void **out)
{
    HRESULT hr = oDD4_QueryInterface(that, riid, out);
    if (hr == DD_OK && out && *out) {
        if (!memcmp(riid, IID_IDirectDraw2, 16))
            vt_hook(((COM *)*out)->vtbl, 6, hk_DD2_CreateSurface, (void **)&oDD2_CreateSurface);
    }
    return hr;
}

static HRESULT WINAPI hk_DirectDrawCreate(void *guid, void **out, void *outer)
{
    HRESULT hr = oDirectDrawCreate(guid, out, outer);
    logline("DirectDrawCreate", hr, out ? (u32)*out : 0, 0);
    if (hr == DD_OK && out && *out) {
        static i32 done;
        if (!done) {
            done = 1;
            vt_hook(((COM *)*out)->vtbl, 0, hk_DD_QueryInterface, (void **)&oDD_QueryInterface);
            vt_hook(((COM *)*out)->vtbl, 6, hk_DD1_CreateSurface, (void **)&oDD1_CreateSurface);
        }
    }
    return hr;
}

/* ----------------------------------------------------------------- init */

static void load_config(void)
{
    char ini[300];
    u32 n = pGetModuleFileNameA(0, gameDir, sizeof(gameDir));
    u32 i;
    while (n && gameDir[n - 1] != '\\' && gameDir[n - 1] != '/') n--;
    gameDir[n] = 0;
    memcpy(ini, gameDir, n);
    memcpy(ini + n, "ddfix.ini", 10);
    cfgMonitor = (i32)pGetPrivateProfileIntA("ddfix", "Monitor", 0, ini);
    cfgFill = (i32)pGetPrivateProfileIntA("ddfix", "Fill", 0, ini);
    cfgMaxFps = (i32)pGetPrivateProfileIntA("ddfix", "MaxFps", 60, ini);
    cfgLog = (i32)pGetPrivateProfileIntA("ddfix", "Log", 0, ini);
    cfgZBits = (i32)pGetPrivateProfileIntA("ddfix", "ZBufferBits", 0, ini);
    cfgClear = (i32)pGetPrivateProfileIntA("ddfix", "ClearColor", 0, ini);
    cfgPresent = (i32)pGetPrivateProfileIntA("ddfix", "Present", 0, ini);
    cfgRestoreMouse = (i32)pGetPrivateProfileIntA("ddfix", "RestoreMouse", 1, ini);
    if (cfgLog) {
        char lp[300];
        memcpy(lp, gameDir, n);
        memcpy(lp + n, "ddfix.log", 10);
        gLogFile = pCreateFileA(lp, 0x40000000, 1, 0, 2, 0x80, 0);
    }
    (void)i;
}

void ddfix_init(void)
{
    pGetProcAddress = *(PFN_GetProcAddress *)IAT_GetProcAddress;
    pLoadLibraryA = *(PFN_LoadLibraryA *)IAT_LoadLibraryA;

    pVirtualProtect = getfn("kernel32.dll", "VirtualProtect");
    pGetModuleFileNameA = getfn("kernel32.dll", "GetModuleFileNameA");
    pGetPrivateProfileIntA = getfn("kernel32.dll", "GetPrivateProfileIntA");
    pCreateFileA = getfn("kernel32.dll", "CreateFileA");
    pWriteFile = getfn("kernel32.dll", "WriteFile");
    pQueryPerformanceCounter = getfn("kernel32.dll", "QueryPerformanceCounter");
    pQueryPerformanceFrequency = getfn("kernel32.dll", "QueryPerformanceFrequency");
    pSleep = getfn("kernel32.dll", "Sleep");
    pEnumDisplayMonitors = getfn("user32.dll", "EnumDisplayMonitors");
    pGetMonitorInfoA = getfn("user32.dll", "GetMonitorInfoA");
    pGetDC = getfn("user32.dll", "GetDC");
    pReleaseDC = getfn("user32.dll", "ReleaseDC");
    pStretchBlt = getfn("gdi32.dll", "StretchBlt");
    pPatBlt = getfn("gdi32.dll", "PatBlt");
    pSetStretchBltMode = getfn("gdi32.dll", "SetStretchBltMode");

    load_config();

    oGetCursorPos = *(void **)IAT_GetCursorPos;
    compute_layout();
    logline("monitor", gMon.l, gMon.t, gMon.r);
    logline("dst", gDst.l, gDst.t, gDst.r);

    iat_hook(IAT_DirectDrawCreate, hk_DirectDrawCreate, (void **)&oDirectDrawCreate);
    iat_hook(IAT_GetCursorPos, hk_GetCursorPos, (void **)&oGetCursorPos);
    iat_hook(IAT_SetCursorPos, hk_SetCursorPos, (void **)&oSetCursorPos);
    iat_hook(IAT_ClipCursor, hk_ClipCursor, (void **)&oClipCursor);
    iat_hook(IAT_ClientToScreen, hk_ClientToScreen, (void **)&oClientToScreen);
    iat_hook(IAT_ScreenToClient, hk_ScreenToClient, (void **)&oScreenToClient);
    iat_hook(IAT_RegisterClassA, hk_RegisterClassA, (void **)&oRegisterClassA);
    iat_hook(IAT_CreateWindowExA, hk_CreateWindowExA, (void **)&oCreateWindowExA);
}

SECT_ENTRY __attribute__((naked)) void ddfix_entry(void)
{
    __asm__ volatile("pushal\n\t"
                     "call ddfix_init\n\t"
                     "popal\n\t"
                     "pushl $" "0x00536380" "\n\t"
                     "ret\n\t");
}
