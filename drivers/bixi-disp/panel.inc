// The panel's own refresh rate. The firmware leaves it at 60 Hz; the list below is what Android sends for 120 Hz (dtbo, timing@2).
// Sent over the DSI controller's command FIFO while the picture refresh is paused.
#define DSI_PA     0x0AE94000u
static volatile UCHAR *gDs;
static ULONG Ds(ULONG o) { return READ_REGISTER_ULONG((volatile ULONG *)(gDs + o)); }
static void DsSet(ULONG o, ULONG v) { WRITE_REGISTER_ULONG((volatile ULONG *)(gDs + o), v); __dsb(_ARM64_BARRIER_SY); }
// Xiaomi MIX Flip 2 (bixi) inner OLED (xiaomi,o8_42_02_0a_prim_dsc_cmd, 1224x2912)
// Exact factory qcom,mdss-dsi-timing-switch-command from live bixi_live.dts:
//   timing@0 = 120 Hz (0x78), timing@1 = 60 Hz (0x3c), identical clockrate 0x4190ab00.
typedef struct { UCHAR len; UCHAR data[8]; } BIXI_DCS_CMD;
static const BIXI_DCS_CMD kBixiHz120[] = {
    { 6, { 0xf0, 0x55, 0xaa, 0x52, 0x08, 0x00 } },
    { 2, { 0x6f, 0xd9 } },
    { 2, { 0xba, 0x00 } },
    { 4, { 0x8c, 0x02, 0x00, 0x11 } },
    { 2, { 0x6f, 0x03 } },
    { 3, { 0x35, 0x00, 0x00 } },
    { 2, { 0x6d, 0x00 } },
};
static const BIXI_DCS_CMD kBixiHz60[] = {
    { 6, { 0xf0, 0x55, 0xaa, 0x52, 0x08, 0x00 } },
    { 2, { 0x6f, 0xd9 } },
    { 2, { 0xba, 0x00 } },
    { 4, { 0x8c, 0x02, 0x00, 0x11 } },
    { 2, { 0x6f, 0x03 } },
    { 3, { 0x35, 0x00, 0x01 } },
    { 2, { 0x6d, 0x01 } },
};

static BOOLEAN DsWait(ULONG reg, ULONG mask, ULONG want, ULONG ms)      // PASSIVE_LEVEL
{
    LONGLONG end = Now() + (LONGLONG)ms * 10000;
    for (;;) {
        if ((Ds(reg) & mask) == want) return TRUE;
        if (Now() > end) return FALSE;
        KeStallExecutionProcessor(5);
    }
}
static BOOLEAN DcsN(const UCHAR *b, ULONG n)                    // DCS long write (1..16 bytes) via DSI TPG FIFO
{
    ULONG dma, dma1, trig, en;
    BOOLEAN ok;
    if (!n || n > 16 || !(Ds(0x04) & 1) || Ds(0x15C) || !DsWait(0x08, 6, 0, 20)) return FALSE;
    dma = Ds(0x3C); dma1 = Ds(0x390); trig = Ds(0x4C); en = Ds(0x110) & 0xA222AA02;
    DsSet(0x110, en | 1);
    DsSet(0x15C, 0x30006);
    DsSet(0x17C, 0xC0390000u | n);
    for (ULONG off = 0; off < n; off += 4) {
        ULONG w = 0xFFFFFFFFu;
        for (ULONG k = 0; k < 4 && off + k < n; k++)
            w = (w & ~(0xFFu << (k * 8))) | ((ULONG)b[off + k] << (k * 8));
        DsSet(0x17C, w);
    }
    DsSet(0x3C, (dma & ~0xC0000000) | 0x14000000);
    DsSet(0x390, dma1 & ~2u);
    DsSet(0x4C, 8);
    DsSet(0x90, 1);
    ok = DsWait(0x110, 1, 1, 50);
    DsSet(0x110, en | 1);
    DsSet(0x15C, 0);
    DsSet(0x1EC, 1); KeStallExecutionProcessor(1); DsSet(0x1EC, 0);
    DsSet(0x3C, dma); DsSet(0x390, dma1); DsSet(0x4C, trig);
    return ok;
}
static BOOLEAN BixiDcsList(const BIXI_DCS_CMD *l, ULONG n)
{
    for (ULONG i = 0; i < n; i++) {
        if (!DcsN(l[i].data, l[i].len)) {
            Log("bixi panel cmd %u (len %u op %02x) failed: status %08x intr %08x",
                i, l[i].len, l[i].data[0], Ds(0x08), Ds(0x110));
            return FALSE;
        }
        KeStallExecutionProcessor(20);
    }
    return TRUE;
}
static ULONG Beats(void)                                        // refreshes in 100 ms
{
    LARGE_INTEGER t;
    ULONG f = Md(R_FRAMES);
    t.QuadPart = -1000000;
    KeDelayExecutionThread(KernelMode, FALSE, &t);
    return Md(R_FRAMES) - f;
}
// Switch Xiaomi MIX Flip 2 inner OLED to 120 Hz using factory bixi_live.dts timing@0
// with live Beats() measurement and automatic rollback to 60 Hz if verification fails.
static BOOLEAN PanelTo120(void)
{
    PHYSICAL_ADDRESS a;
    ULONG tear = Md(R_TEAR), b0, b1, newTear = tear;
    BOOLEAN ok = FALSE;
    a.QuadPart = DSI_PA;
    if (!gDs && (gDs = MmMapIoSpaceEx(a, 0x1000, PAGE_READWRITE | PAGE_NOCACHE)) == NULL) return FALSE;
    b0 = Beats();
    Log("bixi panel boot state: tear=%08x autoref=%08x beats100ms=%u", tear, Md(R_AUTOREF), b0);
    if (b0 >= 10) {
        gHz = 120;
        Log("bixi panel already running at 120 Hz (%u beats/100ms)", b0);
        return TRUE;
    }
    MdSet(R_AUTOREF, 1);
    if (DsWait(0x08, 6, 0, 60)) {
        ok = BixiDcsList(kBixiHz120, ARRAYSIZE(kBixiHz120));
        if (ok && (tear & 0xFFFF) >= 0x40) {
            newTear = (tear & 0xFFFF0000) | ((tear & 0xFFFF) >> 1);
            MdSet(R_TEAR, newTear);
        }
    } else {
        Log("bixi panel busy before 120Hz switch: %08x", Ds(0x08));
    }
    MdSet(R_AUTOREF, 0x80000001);
    b1 = ok ? Beats() : 0;
    Log("bixi panel 120Hz switch: cmds=%s tear %08x->%08x beats %u->%u",
        ok ? "ok" : "FAIL", tear, newTear, b0, b1);
    if (b1 >= 10) {
        gHz = 120;
        return TRUE;
    }
    // Automatic safe rollback to 60 Hz
    MdSet(R_AUTOREF, 1);
    DsWait(0x08, 6, 0, 60);
    BixiDcsList(kBixiHz60, ARRAYSIZE(kBixiHz60));
    MdSet(R_TEAR, tear);
    MdSet(R_AUTOREF, 0x80000001);
    Log("bixi panel rolled back to 60Hz: beats=%u", Beats());
    return FALSE;
}
static KEVENT gPanEvt;                                          // one at a time: refresh rate, brightness
static BOOLEAN PanelRate1(ULONG hz)
{
    UNREFERENCED_PARAMETER(hz);
    return TRUE;
}
static BOOLEAN PanelSleep(BOOLEAN in);
static BOOLEAN PanelRate(ULONG hz)
{
    BOOLEAN ok;
    KeWaitForSingleObject(&gPanEvt, Executive, KernelMode, FALSE, NULL);
    if (gPanSlept) PanelSleep(FALSE);
    ok = PanelRate1(hz);
    KeSetEvent(&gPanEvt, 0, FALSE);
    return ok;
}

// ---- brightness: pure MIPI DCS 0x51 (14-bit on bixi: bl-max-level=0x3fff, fac-bl-max=0x32ac=12972)
static ULONG gBlCap = 12972;                                    // bixi factory normal max (0x32ac)
static ULONG gBlLog, gBright = 100, gDbv;                       // what Windows asked for, in %; what the panel was told
static volatile LONG gPanDim;                                   // gPanOff: the panel is off; gPanDim: it is on again, but still at brightness 0
static BOOLEAN PanQuiet(void)                                   // pictures pause, so that the line to the panel is free
{
    LONGLONG end = Now() + 1000000;
    gHold = 1; KeMemoryBarrier();
    while (gFlying && Now() < end) { TimerWake(); KeStallExecutionProcessor(50); }
    return !gFlying && DsWait(0x08, 6, 0, 60);
}
static volatile UCHAR *gDcc;                                    // display clock controller, page 0x0AF08000
static LONG gClkIdle; static ULONG gMdpCfg;
static ULONG Dc(ULONG o) { return READ_REGISTER_ULONG((volatile ULONG *)(gDcc + o)); }
static void DcSet(ULONG o, ULONG v) { WRITE_REGISTER_ULONG((volatile ULONG *)(gDcc + o), v); __dsb(_ARM64_BARRIER_SY); (void)Dc(o); }
static BOOLEAN MdpClock(ULONG cfg)
{
    DcSet(0x154, cfg); DcSet(0x150, Dc(0x150) | 1);
    for (ULONG i = 0; i < 500; i++) { if (!(Dc(0x150) & 1)) return TRUE; KeStallExecutionProcessor(2); }
    return FALSE;
}
static BOOLEAN DispClocks(BOOLEAN idle)                         // PASSIVE_LEVEL
{
    static const USHORT line[4] = { 0x004, 0x034, 0x038, 0x044 };       // pixel, byte, byte interface, escape
    PHYSICAL_ADDRESS a;
    BOOLEAN ok = TRUE;
    ULONG i, n;
    if (!!gClkIdle == !!idle) return TRUE;
    a.QuadPart = 0x0AF08000;
    if (!gDcc && (gDcc = MmMapIoSpaceEx(a, 0x1000, PAGE_READWRITE | PAGE_NOCACHE)) == NULL) return FALSE;
    if (idle) {
        if (gFlying || !DsWait(0x08, 6, 0, 60)) return FALSE;
        gMdpCfg = Dc(0x154);
        if (((gMdpCfg >> 8) & 7) != 1 || (Dc(0x010) & 0x80000001) != 1) { Log("display clock not as expected: %08x", gMdpCfg); return FALSE; }
        for (i = 0; i < 4; i++) DcSet(line[i], Dc(line[i]) & ~1u);
        ok = MdpClock(gMdpCfg & ~0x71Fu);
        gClkIdle = 1;
    } else {
        ok = MdpClock(gMdpCfg);
        for (i = 4; i-- > 0;) {
            DcSet(line[i], Dc(line[i]) | 1);
            for (n = 0; n < 500 && (Dc(line[i]) >> 31); n++) KeStallExecutionProcessor(2);
            if (n == 500) ok = FALSE;
        }
        gClkIdle = 0;
        KeStallExecutionProcessor(50);
    }
    Log("display clocks %s: %s (%08x)", idle ? "idle" : "back", ok ? "ok" : "FAILED", Dc(0x154));
    return ok;
}
static BOOLEAN PanelSleep(BOOLEAN in)                           // PASSIVE_LEVEL
{
    static const UCHAR sleep = 0x10, wake = 0x11;
    LARGE_INTEGER w;
    BOOLEAN ok = FALSE;
    if (!in) DispClocks(FALSE);
    for (ULONG i = 0; i < 3 && !ok; i++) {
        if (PanQuiet()) ok = DcsN(in ? &sleep : &wake, 1);
        if (in && ok) gPanSlept = 1;
        if (!in && ok) {
            w.QuadPart = -1200000; KeDelayExecutionThread(KernelMode, FALSE, &w);
            if (gHz == 120) BixiDcsList(kBixiHz120, ARRAYSIZE(kBixiHz120));
            gPanSlept = 0; gBeat = 0; gBeatAt = Now() + 10000;
        }
        KeMemoryBarrier(); gHold = 0; TimerWake();
    }
    if (!in) gPanSlept = 0;
    if (in && ok && RegGet(L"DispIdle", 0)) { w.QuadPart = -200000; KeDelayExecutionThread(KernelMode, FALSE, &w); DispClocks(TRUE); }
    Log("panel sleep %s: %s", in ? "in" : "out", ok ? "ok" : "FAILED");
    return ok;
}
static BOOLEAN PanelPower(BOOLEAN on)                           // PASSIVE_LEVEL
{
    static const UCHAR dark[3] = { 0x51, 0, 0 }, off = 0x28, show = 0x29;
    BOOLEAN ok = FALSE;
    if (!gScrUp || !gDs || !gKick) return FALSE;
    KeWaitForSingleObject(&gPanEvt, Executive, KernelMode, FALSE, NULL);
    if (on == !gPanOff) { KeSetEvent(&gPanEvt, 0, FALSE); return TRUE; }
    if (on && gPanSlept) PanelSleep(FALSE);
    for (ULONG i = 0; i < 3 && !ok; i++) {
        if (PanQuiet()) ok = DcsN(dark, 3) && DcsN(on ? &show : &off, 1);
        KeMemoryBarrier(); gHold = 0; TimerWake();
    }
    if (on) { gPanDim = 1; gPanOff = 0; } else if (ok) {
        gPanOff = 1;
        if (RegGet(L"PanSleep", 1)) { LARGE_INTEGER w; w.QuadPart = -200000; KeDelayExecutionThread(KernelMode, FALSE, &w); PanelSleep(TRUE); }
    }
    KeSetEvent(&gPanEvt, 0, FALSE);
    Log("panel %s: %s", on ? "on" : "off", ok ? "ok" : "FAILED");
    return ok;
}
static BOOLEAN PanelBright(ULONG pct)                           // PASSIVE_LEVEL
{
    ULONG top = min(max(RegGet(L"BlMax", 12972), 64), 16383);
    ULONG v = 12 + (ULONG)((ULONGLONG)(top - 12) * pct * pct * (100 + 2 * pct) / 3000000);
    UCHAR b[3];
    LONGLONG end;
    BOOLEAN ok = FALSE;
    KeWaitForSingleObject(&gPanEvt, Executive, KernelMode, FALSE, NULL);
    v = min(v, gBlCap);
    if (gPanOff) { KeSetEvent(&gPanEvt, 0, FALSE); return TRUE; }     // gBright is sent when it comes on
    b[0] = 0x51; b[1] = (UCHAR)(v >> 8); b[2] = (UCHAR)v;
    if (gScrUp && gDs && gKick) {
        end = Now() + 1000000;
        gHold = 1; KeMemoryBarrier();
        while (gFlying && Now() < end) { TimerWake(); KeStallExecutionProcessor(50); }
        if (!gFlying && DsWait(0x08, 6, 0, 60)) ok = DcsN(b, 3);
        KeMemoryBarrier(); gHold = 0; TimerWake();
    }
    KeSetEvent(&gPanEvt, 0, FALSE);
    if (ok) { gDbv = v; gPanDim = 0; }
    if (!ok || gBlCap > 12000 || !(++gBlLog % 16)) Log("brightness %u %%: panel %u (most %u) %s", pct, v, gBlCap, ok ? "ok" : "NOT set");
    return ok;
}
static void PanelWake(void) { if (gPanOff) { PanelPower(TRUE); PanelBright(gBright); } }
// Every 2 s: a hot battery takes away the top of the range, in steps too small to notice. The slider in Windows stays where it is.
static ULONG BlLimit(ULONG t)                                   // battery in 0.1 C -> bixi 14-bit panel value
{
    if (t < 600) return 16383;                                  // emergency only, together with the graphics chip's
    if (t < 630) return 16383 - (t - 600) * 330;                // 63 C: ~6483
    return 6483;
}
static void BlHeat(void)
{
    ULONG t = 0, to, top, was = gBlCap;
    RTL_QUERY_REGISTRY_TABLE q[2] = { 0 };
    q[0].Flags = RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_TYPECHECK;
    q[0].Name = L"BattC10"; q[0].EntryContext = &t;
    q[0].DefaultType = (REG_DWORD << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_NONE;
    if (!NT_SUCCESS(RtlQueryRegistryValues(RTL_REGISTRY_SERVICES, L"nxtemp", q, NULL, NULL)) || t > 1000) t = 0;
    t = RegGet(L"BlHeatTest", t);                               // testing only
    to = BlLimit(t);
    top = gBlCap > to ? max(to, gBlCap - gBlCap / 25) : min(to, gBlCap + gBlCap / 50 + 1);
    gBlCap = top;
    if (gPanOff && !RegGet(L"PanSleep", 1) == !!gPanSlept) {     // changed while the screen is off (nxbatt's A/B test)
        KeWaitForSingleObject(&gPanEvt, Executive, KernelMode, FALSE, NULL);
        if (gPanOff) PanelSleep(!gPanSlept);
        KeSetEvent(&gPanEvt, 0, FALSE);
    }
    if (gPanSlept && !RegGet(L"DispIdle", 0) == !!gClkIdle) {
        KeWaitForSingleObject(&gPanEvt, Executive, KernelMode, FALSE, NULL);
        if (gPanSlept) DispClocks(!gClkIdle);
        KeSetEvent(&gPanEvt, 0, FALSE);
    }
    if (gPanDim) PanelBright(gBright);                          // came on without a picture: never leave it dark
    if ((t = RegGet(L"PanelTest", 0)) != 0) {                   // testing: off for so many seconds
        LARGE_INTEGER w;
        RegSet(L"PanelTest", 0); w.QuadPart = -10000000LL * min(t, 10);
        LONG was0 = gPanOff;
        PanelPower(FALSE); KeDelayExecutionThread(KernelMode, FALSE, &w); PanelPower(TRUE); PanelBright(gBright);
        if (was0) PanelPower(FALSE);                            // Windows has the screen off
    }
    if (gDbv && gDbv > top) PanelBright(gBright);               // too bright now
    else if (gDbv && gDbv == was && top > was) PanelBright(gBright);    // was held back, may have a little more
}
static VOID BlRef(PVOID c) { UNREFERENCED_PARAMETER(c); }
static NTSTATUS APIENTRY BlLevels(PVOID c, ULONG n, PUCHAR cnt, PUCHAR l)
{
    UNREFERENCED_PARAMETER(c);
    *cnt = 101;
    if (n < 101) return STATUS_BUFFER_TOO_SMALL;
    for (UCHAR i = 0; i <= 100; i++) l[i] = i;
    return STATUS_SUCCESS;
}
static NTSTATUS APIENTRY BlSet(PVOID c, UCHAR pct)
{
    UNREFERENCED_PARAMETER(c);
    if (pct > 100) return STATUS_INVALID_PARAMETER;
    gBright = pct;
    return PanelBright(pct) ? STATUS_SUCCESS : STATUS_DEVICE_BUSY;
}
static NTSTATUS APIENTRY BlGet(PVOID c, PUCHAR pct) { UNREFERENCED_PARAMETER(c); *pct = (UCHAR)gBright; return STATUS_SUCCESS; }
static NTSTATUS Brightness(const PVOID c, PQUERY_INTERFACE q)
{
    DXGK_BRIGHTNESS_INTERFACE *i = (DXGK_BRIGHTNESS_INTERFACE *)q->Interface;
    if (!gKick || !gDs || q->Version != DXGK_BRIGHTNESS_INTERFACE_VERSION_1 || q->Size < sizeof(*i)) return STATUS_NOT_SUPPORTED;
    i->Size = sizeof(*i); i->Version = DXGK_BRIGHTNESS_INTERFACE_VERSION_1; i->Context = (PVOID)c;
    i->InterfaceReference = BlRef; i->InterfaceDereference = BlRef;
    i->GetPossibleBrightness = BlLevels; i->SetBrightness = BlSet; i->GetBrightness = BlGet;
    return STATUS_SUCCESS;
}
