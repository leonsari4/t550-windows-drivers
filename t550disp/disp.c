/*
 * t550disp - display driver for the SM-T550 (display-only WDDM driver)
 *
 * Takes over the picture that the UEFI firmware has set up (768x1024, 32 bit) and
 * reports it to Windows as a built-in screen. Windows only auto-rotates built-in
 * screens, so this is what makes the rotation sensor useful. All four rotations are
 * done here while the picture is copied to the screen.
 *
 * The order of the calls follows Microsoft's display driver documentation and its
 * KMDOD sample. The ACPI device (T5500006) comes from our firmware; without it this
 * driver does not load and Windows keeps its basic display driver.
 *
 * WORK IN PROGRESS: this is the first stage of the GPU driver. The processor still copies the
 * picture, as Microsoft's basic driver does; the graphics chip joins in later versions. The
 * pictures are tear-free where flip.c can swap two buffers: every new picture is put together in
 * ordinary memory (Shadow), copied to the buffer that is not shown and swapped in at the next
 * refresh of the panel.
 *
 * Way back (T550_DISP_REG): every start is marked in the registry until it is known to be good.
 * A start is good after one minute, or when Windows shuts down properly (the T550 service). If the
 * mark of an earlier start is still there, first the GPU mode stays off (WantFull), and if that did
 * not help this driver does not start at all: Windows then shows the picture with its basic driver.
 */
#include "disp.h"

DRIVER_INITIALIZE DriverEntry;

/* ---------- registry: the way back, and what the app shows ---------- */

/* the installer reads the same number in user mode (0x7FFE02C4) */
C_ASSERT(FIELD_OFFSET(KUSER_SHARED_DATA, BootId) == 0x2C4);

HANDLE RegOpen(PCWSTR Path, ULONG Options)
{
    UNICODE_STRING n;
    OBJECT_ATTRIBUTES a;
    HANDLE h = NULL;

    RtlInitUnicodeString(&n, Path);
    InitializeObjectAttributes(&a, &n, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    return NT_SUCCESS(ZwCreateKey(&h, KEY_READ | KEY_WRITE, &a, 0, NULL, Options, NULL)) ? h : NULL;
}

ULONG RegGet(HANDLE Key, PCWSTR Name)
{
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    KEY_VALUE_PARTIAL_INFORMATION *v = (KEY_VALUE_PARTIAL_INFORMATION *)buf;
    UNICODE_STRING n;
    ULONG len = 0, r = 0;

    RtlInitUnicodeString(&n, Name);
    if (Key && NT_SUCCESS(ZwQueryValueKey(Key, &n, KeyValuePartialInformation, v, sizeof(buf), &len)) &&
        v->Type == REG_DWORD && v->DataLength == sizeof(ULONG))
        RtlCopyMemory(&r, v->Data, sizeof(r));
    return r;
}

VOID RegPut(HANDLE Key, PCWSTR Name, ULONG Value)
{
    UNICODE_STRING n;

    RtlInitUnicodeString(&n, Name);
    if (Key)
        (VOID)ZwSetValueKey(Key, &n, 0, REG_DWORD, &Value, sizeof(Value));
}

BOOLEAN g_Full;

/* FALSE = do not start: Windows' basic display driver has to show the picture */
static BOOLEAN GuardStart(SCREEN *s)
{
    const ULONG boot = SharedUserData->BootId;
    HANDLE k = RegOpen(REG_BASE, REG_OPTION_NON_VOLATILE);
    ULONG armed;

    if (!k)
        return FALSE;                   /* without the way back it does not start either */
    armed = RegGet(k, L"ArmedBoot");
    if (armed != 0 && armed != boot && RegGet(k, L"Blocked") == T550_DISP_BLK_NO) {
        RegPut(k, L"Blocked", T550_DISP_BLK_GUARD);
        RegPut(k, L"Confirmed", 0);
    }
    if (RegGet(k, L"Blocked") != T550_DISP_BLK_NO) {
        (VOID)ZwFlushKey(k);
        ZwClose(k);
        return FALSE;
    }
    if (g_Full) {                       /* a start that ends within a minute only ends this mode (WantFull); nobody is asked */
        RegPut(k, L"ArmedBoot", boot);
        (VOID)ZwFlushKey(k);
        s->Armed = TRUE;
    /*
     * Right after the installation the change is live, and Windows may start the driver more than once: the real test is
     * the next start of Windows. A mark from here would make that one look like the start after a failure.
     */
    } else if (RegGet(k, L"InstallBoot") != boot) {
        RegPut(k, L"ArmedBoot", boot);
        (VOID)ZwFlushKey(k);
        s->Armed = TRUE;
    }
    ZwClose(k);
    return TRUE;
}

VOID GuardGood(SCREEN *s)
{
    HANDLE k;

    s->Armed = FALSE;
    k = RegOpen(REG_BASE, REG_OPTION_NON_VOLATILE);
    if (k) {
        RegPut(k, L"ArmedBoot", 0);
        ZwClose(k);
    }
}

VOID LiveReport(SCREEN *s, NTSTATUS Status)
{
    HANDLE k = RegOpen(REG_LIVE, REG_OPTION_VOLATILE);
    LARGE_INTEGER f;

    if (!k)
        return;
    (VOID)KeQueryPerformanceCounter(&f);
    RegPut(k, L"Boot", SharedUserData->BootId);
    RegPut(k, L"Status", (ULONG)Status);
    RegPut(k, L"Running", s->Started);
    RegPut(k, L"Width", s->Info.Width);
    RegPut(k, L"Height", s->Info.Height);
    RegPut(k, L"Pitch", s->Info.Pitch);
    RegPut(k, L"Format", (ULONG)s->Info.ColorFormat);
    RegPut(k, L"Address", s->Info.PhysicAddress.LowPart);
    RegPut(k, L"Rotation", (ULONG)s->Rotation);
    RegPut(k, L"Presents", s->Presents);
    RegPut(k, L"CopyMs", (ULONG)(s->CopyTicks * 1000 / f.QuadPart));
    RegPut(k, L"CopyKPixels", (ULONG)(s->CopyPixels / 1000));
    RegPut(k, L"LongestUs", s->LongestUs);
    RegPut(k, L"FlipOn", s->Flip.On);
    RegPut(k, L"FlipWhy", s->Flip.Why);
    RegPut(k, L"RefreshUs", s->Flip.RefreshUs);
    RegPut(k, L"Flips", s->Flip.Flips);
    RegPut(k, L"WaitMs", (ULONG)(s->Flip.WaitUs / 1000));
    RegPut(k, L"LongestWaitUs", s->Flip.LongestWaitUs);
    {
        WCHAR name[] = L"Reg00";
        ULONG i;

        for (i = 0; i < FLIP_NREG; i++) {
            name[3] = (WCHAR)(L'0' + i / 10);
            name[4] = (WCHAR)(L'0' + i % 10);
            RegPut(k, name, s->Flip.Reg[i]);
        }
    }
    ZwClose(k);
}

/* what programs like dxdiag are told about the graphics chip (the name of the device comes from the .inf file) */
static VOID NameChip(HANDLE K)
{
    static const struct {
        PCWSTR Name, Text;
    } info[] = {
        {L"HardwareInformation.AdapterString", L"Qualcomm Adreno 306 T550"},
        {L"HardwareInformation.ChipType", L"Adreno 306"},
        {L"HardwareInformation.DacType", L"Internal"},
        {L"HardwareInformation.BiosString", L"None"},
    };
    UNICODE_STRING n;
    ULONG i;

    for (i = 0; i < ARRAYSIZE(info); i++) {
        RtlInitUnicodeString(&n, info[i].Name);
        (VOID)ZwSetValueKey(K, &n, 0, REG_SZ, (PVOID)info[i].Text, (ULONG)(wcslen(info[i].Text) + 1) * sizeof(WCHAR));
    }
}

/*
 * Windows refuses a full driver without UserModeDriverName (the Direct3D part, t550um.dll in System32); normal PC
 * programs (x86) get t550um32.dll in SysWOW64. For the display-only mode the entries go again, so that nothing looks for
 * these files.
 */
VOID NameUserDriver(SCREEN *s, BOOLEAN Full)
{
    static const WCHAR name[] = L"t550um.dll\0", name32[] = L"t550um32.dll\0";        /* lists of strings: two zeros at the end */
    UNICODE_STRING n, n32;
    HANDLE k;

    if (!NT_SUCCESS(IoOpenDeviceRegistryKey(s->Pdo, PLUGPLAY_REGKEY_DRIVER, KEY_READ | KEY_WRITE, &k)))
        return;
    NameChip(k);
    RtlInitUnicodeString(&n, L"UserModeDriverName");
    RtlInitUnicodeString(&n32, L"UserModeDriverNameWow");
    if (Full) {
        (VOID)ZwSetValueKey(k, &n, 0, REG_MULTI_SZ, (PVOID)name, sizeof(name));
        (VOID)ZwSetValueKey(k, &n32, 0, REG_MULTI_SZ, (PVOID)name32, sizeof(name32));
    } else {
        (VOID)ZwDeleteValueKey(k, &n);
        (VOID)ZwDeleteValueKey(k, &n32);
    }
    ZwClose(k);
}

/* ---------- picture memory ---------- */

VOID LockScreen(SCREEN *s)
{
    KeEnterCriticalRegion();
    (VOID)KeWaitForSingleObject(&s->Lock, Executive, KernelMode, FALSE, NULL);
}

VOID UnlockScreen(SCREEN *s)
{
    (VOID)KeSetEvent(&s->Lock, IO_NO_INCREMENT, FALSE);
    KeLeaveCriticalRegion();
}

/* the functions up to CopyRect32: with the lock held */
static VOID UnmapScreen(SCREEN *s)
{
    s->Active = FALSE;
    FlipStop(&s->Flip);
    if (s->Shadow) {
        ExFreePoolWithTag(s->Shadow, T550_TAG);
        s->Shadow = NULL;
    }
    if (s->Fb) {
        MmUnmapIoSpace(s->Fb, s->FbSize);
        s->Fb = NULL;
    }
}

static NTSTATUS MapScreen(SCREEN *s)
{
    HANDLE k;
    ULONG off;

    if (s->Fb)
        return STATUS_SUCCESS;
    s->FbSize = (SIZE_T)s->Info.Pitch * s->Info.Height;
    s->Fb = MmMapIoSpaceEx(s->Info.PhysicAddress, s->FbSize, PAGE_READWRITE | PAGE_WRITECOMBINE);
    if (!s->Fb)
        return STATUS_INSUFFICIENT_RESOURCES;
    k = RegOpen(REG_BASE, REG_OPTION_NON_VOLATILE);
    off = RegGet(k, L"NoFlip") != 0;
    if (k)
        ZwClose(k);
#pragma warning(suppress: 4996)
    s->Shadow = off || s->Render ? NULL : ExAllocatePoolWithTag(NonPagedPoolNx, s->FbSize, T550_TAG);
    if (s->Shadow || (!off && RenderHasChip(s))) {      /* the chip copies into the hidden buffer itself */
        FlipStart(&s->Flip, s->Fb, (ULONGLONG)s->Info.PhysicAddress.QuadPart, s->Info.Width, s->Info.Height,
                  s->Info.Pitch);
    } else {
        RtlZeroMemory(&s->Flip, sizeof(s->Flip));
        s->Flip.Why = off ? FLIP_USER : FLIP_MAP;
    }
    if (!s->Flip.On && s->Shadow) {
        ExFreePoolWithTag(s->Shadow, T550_TAG);
        s->Shadow = NULL;
    }
    s->Stale.N = 0;
    return STATUS_SUCCESS;
}

/* the picture memory that is on the screen */
static UCHAR *Shown(SCREEN *s)
{
    return s->Flip.On ? s->Flip.Buf[s->Flip.Front] : s->Fb;
}

static VOID Black(SCREEN *s)
{
    if (!s->Fb)
        return;
    if (s->Flip.On) {
        if (s->Shadow)
            RtlZeroMemory(s->Shadow, s->FbSize);
        RtlZeroMemory(s->Flip.Buf[1], s->FbSize);
    }
    RtlZeroMemory(s->Fb, s->FbSize);
    s->Stale.N = 0;
    FlipLeave(&s->Flip, TRUE);          /* Windows' own picture may be gone as soon as this returns */
}

static VOID AddPart(SCREEN *s, PARTS *p, const RECT *r)
{
    if (p->N < MAX_RECTS) {
        p->R[p->N++] = *r;
    } else {
        p->N = 1;
        p->R[0].left = p->R[0].top = 0;
        p->R[0].right = (LONG)s->Info.Width;
        p->R[0].bottom = (LONG)s->Info.Height;
    }
}

static VOID FromShadow(SCREEN *s, UCHAR *To, const PARTS *p)
{
    ULONG i;
    LONG y;

    for (i = 0; i < p->N; i++) {
        const RECT *r = &p->R[i];

        for (y = r->top; y < r->bottom; y++) {
            SIZE_T at = (SIZE_T)y * s->Info.Pitch + (SIZE_T)r->left * 4;

            RtlCopyMemory(To + at, s->Shadow + at, (SIZE_T)(r->right - r->left) * 4);
        }
    }
}

/* Shadow holds the new picture, New = what changed in it */
static VOID ShowShadow(SCREEN *s, const PARTS *New)
{
    PARTS all;

    if (New->N == 0)
        return;
    if (!FlipWait(&s->Flip)) {          /* the display unit did not follow: go on with one buffer */
        all.N = MAX_RECTS;
        AddPart(s, &all, &New->R[0]);   /* = the whole screen */
        FromShadow(s, s->Fb, &all);
        return;
    }
    FromShadow(s, s->Flip.Buf[s->Flip.Front ^ 1], &s->Stale);
    FromShadow(s, s->Flip.Buf[s->Flip.Front ^ 1], New);
    FlipShow(&s->Flip);
    s->Stale = *New;
}

/* before sleep or hibernation: after it the firmware shows buffer 0 */
static VOID ShowFirst(SCREEN *s)
{
    PARTS all;

    if (s->Flip.On && s->Flip.Direct != 0) {    /* the picture stays in Windows' memory: dark until it is shown again */
        Black(s);
        if (s->Flip.Front != 0) {
            FlipShow(&s->Flip);
            (VOID)FlipWait(&s->Flip);
        }
        return;
    }
    if (!s->Flip.On || s->Flip.Front == 0)
        return;
    if (!s->Shadow) {                   /* the full mode: the picture is only in the buffer that is shown */
        if (FlipWait(&s->Flip)) {
            RtlCopyMemory(s->Flip.Buf[0], s->Flip.Buf[1], s->FbSize);
            FlipShow(&s->Flip);
            (VOID)FlipWait(&s->Flip);
        }
        return;
    }
    all.N = 1;
    all.R[0].left = all.R[0].top = 0;
    all.R[0].right = (LONG)s->Info.Width;
    all.R[0].bottom = (LONG)s->Info.Height;
    ShowShadow(s, &all);
    if (s->Flip.On)
        (VOID)FlipWait(&s->Flip);
}

/* end of the picture memory part */
static BOOLEAN Sideways(D3DKMDT_VIDPN_PRESENT_PATH_ROTATION r)
{
    return r == D3DKMDT_VPPR_ROTATE90 || r == D3DKMDT_VPPR_ROTATE270;
}

/*
 * Copy one rectangle of the Windows desktop to the screen (both 32 bit).
 * W, H = screen size. A desktop pixel (x, y) lands on the screen at
 *   identity (x, y)   90: (y, H-1-x)   180: (W-1-x, H-1-y)   270: (W-1-y, x)
 * The screen is always written in rising address order, in short runs, because
 * write-combined memory is slow with scattered writes. 90/270 go in 16x16 tiles so
 * that each loaded cache line of the desktop is used completely.
 */
static VOID CopyRect32(SCREEN *s, UCHAR *to, const UCHAR *src, LONG pitch, const RECT *in,
                       D3DKMDT_VIDPN_PRESENT_PATH_ROTATION rot, PARTS *Parts)     /* Parts: gets the screen part, or NULL */
{
    const LONG W = (LONG)s->Info.Width, H = (LONG)s->Info.Height, dp = (LONG)s->Info.Pitch;
    const LONG sw = Sideways(rot) ? H : W, sh = Sideways(rot) ? W : H;
    RECT r = *in, d;
    LONG x, y, tx, ty, ex, ey;

    if (r.left < 0) r.left = 0;
    if (r.top < 0) r.top = 0;
    if (r.right > sw) r.right = sw;
    if (r.bottom > sh) r.bottom = sh;
    if (r.left >= r.right || r.top >= r.bottom)
        return;
    s->CopyPixels += (ULONGLONG)(r.right - r.left) * (ULONG)(r.bottom - r.top);

    switch (rot) {
    case D3DKMDT_VPPR_ROTATE90:
        d.left = r.top;        d.right = r.bottom;
        d.top = H - r.right;   d.bottom = H - r.left;
        break;
    case D3DKMDT_VPPR_ROTATE180:
        d.left = W - r.right;  d.right = W - r.left;
        d.top = H - r.bottom;  d.bottom = H - r.top;
        break;
    case D3DKMDT_VPPR_ROTATE270:
        d.left = W - r.bottom; d.right = W - r.top;
        d.top = r.left;        d.bottom = r.right;
        break;
    default:
        if (Parts)
            AddPart(s, Parts, &r);
        for (y = r.top; y < r.bottom; y++)
            RtlCopyMemory(to + (SIZE_T)y * dp + (SIZE_T)r.left * 4,
                          src + (LONG_PTR)y * pitch + (LONG_PTR)r.left * 4, (SIZE_T)(r.right - r.left) * 4);
        return;
    }

    if (Parts)
        AddPart(s, Parts, &d);
    if (rot == D3DKMDT_VPPR_ROTATE180) {
        for (y = d.top; y < d.bottom; y++) {
            volatile ULONG *o = (volatile ULONG *)(to + (SIZE_T)y * dp) + d.left;
            const ULONG *i = (const ULONG *)(src + (LONG_PTR)(H - 1 - y) * pitch) + (W - 1 - d.left);
            for (x = d.left; x < d.right; x++)
                *o++ = *i--;
        }
        return;
    }

    for (ty = d.top; ty < d.bottom; ty = ey) {
        ey = min((ty | 15) + 1, d.bottom);
        for (tx = d.left; tx < d.right; tx = ex) {
            ex = min((tx | 15) + 1, d.right);
            for (y = ty; y < ey; y++) {
                volatile ULONG *o = (volatile ULONG *)(to + (SIZE_T)y * dp) + tx;
                if (rot == D3DKMDT_VPPR_ROTATE90) {
                    const UCHAR *i = src + (LONG_PTR)tx * pitch + (LONG_PTR)(H - 1 - y) * 4;
                    for (x = tx; x < ex; x++, i += pitch)
                        *o++ = *(const ULONG *)i;
                } else {
                    const UCHAR *i = src + (LONG_PTR)(W - 1 - tx) * pitch + (LONG_PTR)y * 4;
                    for (x = tx; x < ex; x++, i -= pitch)
                        *o++ = *(const ULONG *)i;
                }
            }
        }
    }
}

VOID ScreenCopy(SCREEN *s, UCHAR *To, const UCHAR *From, ULONG Pitch, D3DKMDT_VIDPN_PRESENT_PATH_ROTATION Rotation)
{
    RECT all;

    all.left = all.top = 0;
    all.right = (LONG)(Sideways(Rotation) ? s->Info.Height : s->Info.Width);
    all.bottom = (LONG)(Sideways(Rotation) ? s->Info.Width : s->Info.Height);
    CopyRect32(s, To, From, (LONG)Pitch, &all, Rotation, NULL);
}

/* ---------- plug and play, power ---------- */

static NTSTATUS DispAddDevice(const PDEVICE_OBJECT Pdo, PVOID *Context)
{
    SCREEN *s;

    if (!Pdo || !Context)
        return STATUS_INVALID_PARAMETER;
#pragma warning(suppress: 4996)
    s = ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(*s), T550_TAG);
    if (!s)
        return STATUS_NO_MEMORY;
    RtlZeroMemory(s, sizeof(*s));
    s->Pdo = Pdo;
    KeInitializeEvent(&s->Lock, SynchronizationEvent, TRUE);
    s->MonitorPower = PowerDeviceD0;
    s->Rotation = D3DKMDT_VPPR_IDENTITY;
    *Context = s;
    return STATUS_SUCCESS;
}

NTSTATUS DispRemoveDevice(const PVOID Context)
{
    SCREEN *s = Context;

    if (s) {
        LockScreen(s);
        UnmapScreen(s);
        UnlockScreen(s);
        ExFreePoolWithTag(s, T550_TAG);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS TakeScreen(SCREEN *s)
{
    /* fails if this device does not own the picture from the firmware: then Windows keeps its basic driver */
    NTSTATUS st = s->Dxgk.DxgkCbAcquirePostDisplayOwnership(s->Dxgk.DeviceHandle, &s->Info);

    if (!NT_SUCCESS(st))
        return st;
    if (!s->Info.Width || !s->Info.Height || s->Info.Pitch < s->Info.Width * 4 || !s->Info.PhysicAddress.QuadPart)
        return STATUS_UNSUCCESSFUL;
    if (s->Info.ColorFormat != D3DDDIFMT_X8R8G8B8 && s->Info.ColorFormat != D3DDDIFMT_A8R8G8B8)
        return STATUS_GRAPHICS_DRIVER_MISMATCH;
    return STATUS_SUCCESS;
}

NTSTATUS DispStartDevice(const PVOID Context, PDXGK_START_INFO StartInfo, PDXGKRNL_INTERFACE Dxgk,
                                PULONG Views, PULONG Children)
{
    SCREEN *s = Context;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(StartInfo);
    RtlCopyMemory(&s->Dxgk, Dxgk, min(sizeof(s->Dxgk), Dxgk->Size));
    RtlZeroMemory(&s->Info, sizeof(s->Info));
    s->Started = FALSE;
    /* before the picture is taken from Windows, so that its basic driver can go on with it */
    st = GuardStart(s) ? TakeScreen(s) : STATUS_DEVICE_NOT_READY;
    if (!NT_SUCCESS(st)) {
        LiveReport(s, st);
        return st;
    }
    s->MonitorPower = PowerDeviceD0;
    s->Rotation = D3DKMDT_VPPR_IDENTITY;
    s->Visible = FALSE;
    s->Presents = s->LongestUs = 0;
    s->CopyTicks = s->CopyPixels = 0;
    s->StartTime = KeQueryInterruptTime();
    s->NextReport = 0;
    s->Started = TRUE;
    NameUserDriver(s, FALSE);           /* RStartDevice in render.c sets it again */
    LiveReport(s, st);
    *Views = VIEWS;
    *Children = CHILDREN;
    return STATUS_SUCCESS;
}

NTSTATUS DispStopDevice(const PVOID Context)
{
    SCREEN *s = Context;

    LockScreen(s);
    UnmapScreen(s);
    UnlockScreen(s);
    s->Started = FALSE;
    LiveReport(s, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

NTSTATUS DispStopAndRelease(PVOID Context, D3DDDI_VIDEO_PRESENT_TARGET_ID Target,
                                   PDXGK_DISPLAY_INFORMATION Info)
{
    SCREEN *s = Context;

    UNREFERENCED_PARAMETER(Target);
    /* the next driver (normally Windows' basic one) continues on the same picture memory */
    LockScreen(s);
    if (NT_SUCCESS(MapScreen(s)))
        Black(s);
    UnlockScreen(s);
    *Info = s->Info;
    return DispStopDevice(Context);
}

static VOID DispResetDevice(const PVOID Context) { UNREFERENCED_PARAMETER(Context); }
static VOID DispUnload(VOID) { }

static NTSTATUS DispDispatchIo(const PVOID Context, ULONG Source, PVIDEO_REQUEST_PACKET Packet)
{
    UNREFERENCED_PARAMETER(Context); UNREFERENCED_PARAMETER(Source); UNREFERENCED_PARAMETER(Packet);
    return STATUS_NOT_IMPLEMENTED;
}

static BOOLEAN DispInterrupt(const PVOID Context, ULONG Message)
{
    UNREFERENCED_PARAMETER(Context); UNREFERENCED_PARAMETER(Message);
    return FALSE;
}

static VOID DispDpc(const PVOID Context)
{
    SCREEN *s = Context;

    if (s->Started)
        s->Dxgk.DxgkCbNotifyDpc(s->Dxgk.DeviceHandle);
}

static NTSTATUS DispSetPower(const PVOID Context, ULONG Uid, DEVICE_POWER_STATE State, POWER_ACTION Action)
{
    SCREEN *s = Context;

    UNREFERENCED_PARAMETER(Action);
    if (Uid != DISPLAY_ADAPTER_HW_ID) {
        s->MonitorPower = State;        /* the backlight itself is switched by t550keys */
    } else if (State == PowerDeviceD0) {
        s->Visible = FALSE;             /* Windows makes it visible again and sends the whole picture */
    } else {
        LockScreen(s);
        ShowFirst(s);
        UnlockScreen(s);
    }
    return STATUS_SUCCESS;
}

/* ---------- the screen as a child device ---------- */

static NTSTATUS DispQueryChildRelations(const PVOID Context, PDXGK_CHILD_DESCRIPTOR Rel, ULONG Size)
{
    UNREFERENCED_PARAMETER(Context);
    /* the last entry of the array has to stay zero */
    if (Size < 2 * sizeof(*Rel))
        return STATUS_BUFFER_TOO_SMALL;
    Rel[0].ChildDeviceType = TypeVideoOutput;
    Rel[0].ChildCapabilities.HpdAwareness = HpdAwarenessAlwaysConnected;
    Rel[0].ChildCapabilities.Type.VideoOutput.InterfaceTechnology = D3DKMDT_VOT_INTERNAL;
    Rel[0].ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness = D3DKMDT_MOA_NONE;
    Rel[0].ChildCapabilities.Type.VideoOutput.SupportsSdtvModes = FALSE;
    Rel[0].AcpiUid = 0x80000400;        /* _ADR of LCD0 in the firmware's ACPI table */
    Rel[0].ChildUid = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS DispQueryChildStatus(const PVOID Context, PDXGK_CHILD_STATUS Status, BOOLEAN NonDestructive)
{
    SCREEN *s = Context;

    UNREFERENCED_PARAMETER(NonDestructive);
    if (Status->Type != StatusConnection)
        return STATUS_NOT_SUPPORTED;
    Status->HotPlug.Connected = s->Started;
    return STATUS_SUCCESS;
}

static NTSTATUS DispQueryDescriptor(const PVOID Context, ULONG Uid, PDXGK_DEVICE_DESCRIPTOR Desc)
{
    UNREFERENCED_PARAMETER(Context); UNREFERENCED_PARAMETER(Uid); UNREFERENCED_PARAMETER(Desc);
    return STATUS_GRAPHICS_CHILD_DESCRIPTOR_NOT_SUPPORTED;      /* the panel has no EDID */
}

/* ---------- what the driver can do ---------- */

static NTSTATUS APIENTRY DispQueryAdapterInfo(const HANDLE Adapter, const DXGKARG_QUERYADAPTERINFO *Q)
{
    DXGK_DRIVERCAPS *c;

    UNREFERENCED_PARAMETER(Adapter);
    if (Q->Type != DXGKQAITYPE_DRIVERCAPS)
        return STATUS_NOT_SUPPORTED;
    if (Q->OutputDataSize < sizeof(*c))
        return STATUS_BUFFER_TOO_SMALL;
    c = Q->pOutputData;
    RtlZeroMemory(c, sizeof(*c));
    c->WDDMVersion = DXGKDDI_WDDMv1_2;
    c->HighestAcceptableAddress.QuadPart = -1;
    c->SupportNonVGA = TRUE;
    c->SupportSmoothRotation = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY DispQueryHwCaps(const HANDLE Adapter, DXGKARG_QUERYVIDPNHWCAPABILITY *Q)
{
    UNREFERENCED_PARAMETER(Adapter);
    RtlZeroMemory(&Q->VidPnHWCaps, sizeof(Q->VidPnHWCaps));
    Q->VidPnHWCaps.DriverRotation = 1;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY DispSetPointerPosition(const HANDLE Adapter, const DXGKARG_SETPOINTERPOSITION *P)
{
    UNREFERENCED_PARAMETER(Adapter);
    return P->Flags.Visible ? STATUS_UNSUCCESSFUL : STATUS_SUCCESS;     /* Windows draws the pointer */
}

static NTSTATUS APIENTRY DispSetPointerShape(const HANDLE Adapter, const DXGKARG_SETPOINTERSHAPE *P)
{
    UNREFERENCED_PARAMETER(Adapter); UNREFERENCED_PARAMETER(P);
    return STATUS_NOT_IMPLEMENTED;
}

/* ---------- display modes: exactly one, the panel's own ---------- */

static VOID FillSignal(const SCREEN *s, D3DKMDT_VIDEO_SIGNAL_INFO *v)
{
    v->VideoStandard = D3DKMDT_VSS_OTHER;
    v->TotalSize.cx = s->Info.Width;
    v->TotalSize.cy = s->Info.Height;
    v->ActiveSize = v->TotalSize;
    v->VSyncFreq.Numerator = v->VSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    v->HSyncFreq.Numerator = v->HSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    v->PixelRate = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    v->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
    if (s->Render) {                    /* the full mode has to name real numbers */
        v->VSyncFreq.Numerator = 60;
        v->VSyncFreq.Denominator = 1;
        v->HSyncFreq.Numerator = 60 * s->Info.Height;
        v->HSyncFreq.Denominator = 1;
        v->PixelRate = (SIZE_T)60 * s->Info.Height * s->Info.Width;
    }
}

static NTSTATUS APIENTRY DispRecommendMonitorModes(const HANDLE Adapter, const DXGKARG_RECOMMENDMONITORMODES *const A)
{
    SCREEN *s = Adapter;
    D3DKMDT_MONITOR_SOURCE_MODE *m = NULL;
    NTSTATUS st = A->pMonitorSourceModeSetInterface->pfnCreateNewModeInfo(A->hMonitorSourceModeSet, &m);

    if (!NT_SUCCESS(st))
        return st;
    FillSignal(s, &m->VideoSignalInfo);
    m->Origin = D3DKMDT_MCO_DRIVER;
    m->Preference = D3DKMDT_MP_PREFERRED;
    m->ColorBasis = D3DKMDT_CB_SRGB;
    m->ColorCoeffDynamicRanges.FirstChannel = 8;
    m->ColorCoeffDynamicRanges.SecondChannel = 8;
    m->ColorCoeffDynamicRanges.ThirdChannel = 8;
    m->ColorCoeffDynamicRanges.FourthChannel = 8;
    st = A->pMonitorSourceModeSetInterface->pfnAddMode(A->hMonitorSourceModeSet, m);
    if (!NT_SUCCESS(st)) {
        (VOID)A->pMonitorSourceModeSetInterface->pfnReleaseModeInfo(A->hMonitorSourceModeSet, m);
        if (st == STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET)
            st = STATUS_SUCCESS;
    }
    return st;
}

static NTSTATUS APIENTRY DispRecommendFunctionalVidPn(const HANDLE Adapter, const DXGKARG_RECOMMENDFUNCTIONALVIDPN *const A)
{
    UNREFERENCED_PARAMETER(Adapter); UNREFERENCED_PARAMETER(A);
    return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
}

static NTSTATUS APIENTRY DispIsSupportedVidPn(const HANDLE Adapter, DXGKARG_ISSUPPORTEDVIDPN *A)
{
    SCREEN *s = Adapter;
    const DXGK_VIDPN_INTERFACE *vi = NULL;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *ti = NULL;
    D3DKMDT_HVIDPNTOPOLOGY topo = 0;
    SIZE_T n = 0;
    NTSTATUS st;

    if (!s->Started)
        return STATUS_UNSUCCESSFUL;
    A->IsVidPnSupported = FALSE;
    if (!A->hDesiredVidPn) {            /* "no screen at all" is always possible */
        A->IsVidPnSupported = TRUE;
        return STATUS_SUCCESS;
    }
    st = s->Dxgk.DxgkCbQueryVidPnInterface(A->hDesiredVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &vi);
    if (NT_SUCCESS(st))
        st = vi->pfnGetTopology(A->hDesiredVidPn, &topo, &ti);
    if (!NT_SUCCESS(st))
        return st;
    st = ti->pfnGetNumPathsFromSource(topo, 0, &n);
    if (st == STATUS_GRAPHICS_SOURCE_NOT_IN_TOPOLOGY)
        n = 0;
    else if (!NT_SUCCESS(st))
        return st;
    A->IsVidPnSupported = n <= CHILDREN;
    return STATUS_SUCCESS;
}

static NTSTATUS AddSourceMode(SCREEN *s, const DXGK_VIDPN_INTERFACE *vi, D3DKMDT_HVIDPN vidpn,
                              D3DDDI_VIDEO_PRESENT_SOURCE_ID id)
{
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *mi = NULL;
    const D3DKMDT_VIDPN_SOURCE_MODE *pinned = NULL;
    D3DKMDT_VIDPN_SOURCE_MODE *m = NULL;
    D3DKMDT_HVIDPNSOURCEMODESET set = 0;
    NTSTATUS st = vi->pfnAcquireSourceModeSet(vidpn, id, &set, &mi);

    if (!NT_SUCCESS(st))
        return st;
    st = mi->pfnAcquirePinnedModeInfo(set, &pinned);
    if (NT_SUCCESS(st) && pinned)
        (VOID)mi->pfnReleaseModeInfo(set, pinned);
    (VOID)vi->pfnReleaseSourceModeSet(vidpn, set);
    if (!NT_SUCCESS(st) || pinned)
        return NT_SUCCESS(st) ? STATUS_SUCCESS : st;

    st = vi->pfnCreateNewSourceModeSet(vidpn, id, &set, &mi);
    if (!NT_SUCCESS(st))
        return st;
    st = mi->pfnCreateNewModeInfo(set, &m);
    if (NT_SUCCESS(st)) {
        m->Type = D3DKMDT_RMT_GRAPHICS;
        m->Format.Graphics.PrimSurfSize.cx = s->Info.Width;
        m->Format.Graphics.PrimSurfSize.cy = s->Info.Height;
        m->Format.Graphics.VisibleRegionSize = m->Format.Graphics.PrimSurfSize;
        m->Format.Graphics.Stride = s->Info.Pitch;
        m->Format.Graphics.PixelFormat = D3DDDIFMT_A8R8G8B8;
        m->Format.Graphics.ColorBasis = D3DKMDT_CB_SCRGB;
        m->Format.Graphics.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;
        st = mi->pfnAddMode(set, m);
        if (!NT_SUCCESS(st))
            (VOID)mi->pfnReleaseModeInfo(set, m);
    }
    if (NT_SUCCESS(st) || st == STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET)
        st = vi->pfnAssignSourceModeSet(vidpn, id, set);
    if (!NT_SUCCESS(st))
        (VOID)vi->pfnReleaseSourceModeSet(vidpn, set);
    return st;
}

static NTSTATUS AddTargetMode(SCREEN *s, const DXGK_VIDPN_INTERFACE *vi, D3DKMDT_HVIDPN vidpn,
                              D3DDDI_VIDEO_PRESENT_TARGET_ID id)
{
    const DXGK_VIDPNTARGETMODESET_INTERFACE *mi = NULL;
    const D3DKMDT_VIDPN_TARGET_MODE *pinned = NULL;
    D3DKMDT_VIDPN_TARGET_MODE *m = NULL;
    D3DKMDT_HVIDPNTARGETMODESET set = 0;
    NTSTATUS st = vi->pfnAcquireTargetModeSet(vidpn, id, &set, &mi);

    if (!NT_SUCCESS(st))
        return st;
    st = mi->pfnAcquirePinnedModeInfo(set, &pinned);
    if (NT_SUCCESS(st) && pinned)
        (VOID)mi->pfnReleaseModeInfo(set, pinned);
    (VOID)vi->pfnReleaseTargetModeSet(vidpn, set);
    if (!NT_SUCCESS(st) || pinned)
        return NT_SUCCESS(st) ? STATUS_SUCCESS : st;

    st = vi->pfnCreateNewTargetModeSet(vidpn, id, &set, &mi);
    if (!NT_SUCCESS(st))
        return st;
    st = mi->pfnCreateNewModeInfo(set, &m);
    if (NT_SUCCESS(st)) {
        FillSignal(s, &m->VideoSignalInfo);
        m->Preference = D3DKMDT_MP_PREFERRED;
        st = mi->pfnAddMode(set, m);
        if (!NT_SUCCESS(st))
            (VOID)mi->pfnReleaseModeInfo(set, m);
    }
    if (NT_SUCCESS(st) || st == STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET)
        st = vi->pfnAssignTargetModeSet(vidpn, id, set);
    if (!NT_SUCCESS(st))
        (VOID)vi->pfnReleaseTargetModeSet(vidpn, set);
    return st;
}

static NTSTATUS APIENTRY DispEnumModality(const HANDLE Adapter, const DXGKARG_ENUMVIDPNCOFUNCMODALITY *const A)
{
    SCREEN *s = Adapter;
    const DXGK_VIDPN_INTERFACE *vi = NULL;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *ti = NULL;
    D3DKMDT_HVIDPNTOPOLOGY topo = 0;
    const D3DKMDT_VIDPN_PRESENT_PATH *path = NULL, *next;
    NTSTATUS st, more;

    if (!s->Started)
        return STATUS_UNSUCCESSFUL;
    st = s->Dxgk.DxgkCbQueryVidPnInterface(A->hConstrainingVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &vi);
    if (NT_SUCCESS(st))
        st = vi->pfnGetTopology(A->hConstrainingVidPn, &topo, &ti);
    if (!NT_SUCCESS(st))
        return st;
    more = ti->pfnAcquireFirstPathInfo(topo, &path);
    while (NT_SUCCESS(more) && more != STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET && path) {
        D3DKMDT_VIDPN_PRESENT_PATH p = *path;
        BOOLEAN here = A->EnumPivot.VidPnSourceId == p.VidPnSourceId && A->EnumPivot.VidPnTargetId == p.VidPnTargetId;
        BOOLEAN changed = FALSE;

        st = STATUS_SUCCESS;
        if (!(A->EnumPivotType == D3DKMDT_EPT_VIDPNSOURCE && A->EnumPivot.VidPnSourceId == p.VidPnSourceId))
            st = AddSourceMode(s, vi, A->hConstrainingVidPn, p.VidPnSourceId);
        if (NT_SUCCESS(st) && !(A->EnumPivotType == D3DKMDT_EPT_VIDPNTARGET && A->EnumPivot.VidPnTargetId == p.VidPnTargetId))
            st = AddTargetMode(s, vi, A->hConstrainingVidPn, p.VidPnTargetId);

        if (!(A->EnumPivotType == D3DKMDT_EPT_SCALING && here) &&
            p.ContentTransformation.Scaling == D3DKMDT_VPPS_UNPINNED) {
            RtlZeroMemory(&p.ContentTransformation.ScalingSupport, sizeof(p.ContentTransformation.ScalingSupport));
            p.ContentTransformation.ScalingSupport.Identity = 1;
            changed = TRUE;
        }
        if (!(A->EnumPivotType == D3DKMDT_EPT_ROTATION && here) &&
            p.ContentTransformation.Rotation == D3DKMDT_VPPR_UNPINNED) {
            RtlZeroMemory(&p.ContentTransformation.RotationSupport, sizeof(p.ContentTransformation.RotationSupport));
            p.ContentTransformation.RotationSupport.Identity = 1;
            p.ContentTransformation.RotationSupport.Rotate90 = 1;
            p.ContentTransformation.RotationSupport.Rotate180 = 1;
            p.ContentTransformation.RotationSupport.Rotate270 = 1;
            changed = TRUE;
        }
        if (NT_SUCCESS(st) && changed)
            st = ti->pfnUpdatePathSupportInfo(topo, &p);
        if (!NT_SUCCESS(st)) {
            (VOID)ti->pfnReleasePathInfo(topo, path);
            return st;
        }
        next = NULL;
        more = ti->pfnAcquireNextPathInfo(topo, path, &next);
        (VOID)ti->pfnReleasePathInfo(topo, path);
        path = next;
    }
    return NT_SUCCESS(more) ? STATUS_SUCCESS : more;
}

static NTSTATUS CheckRotation(D3DKMDT_VIDPN_PRESENT_PATH_ROTATION r, D3DKMDT_VIDPN_PRESENT_PATH_ROTATION *out)
{
    switch (r) {
    case D3DKMDT_VPPR_IDENTITY:
    case D3DKMDT_VPPR_ROTATE90:
    case D3DKMDT_VPPR_ROTATE180:
    case D3DKMDT_VPPR_ROTATE270:
        *out = r;
        return STATUS_SUCCESS;
    case D3DKMDT_VPPR_NOTSPECIFIED:
    case D3DKMDT_VPPR_UNINITIALIZED:
        *out = D3DKMDT_VPPR_IDENTITY;
        return STATUS_SUCCESS;
    default:
        return STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED;
    }
}

static NTSTATUS APIENTRY DispCommitVidPn(const HANDLE Adapter, const DXGKARG_COMMITVIDPN *const A)
{
    SCREEN *s = Adapter;
    const DXGK_VIDPN_INTERFACE *vi = NULL;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *ti = NULL;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *mi = NULL;
    const D3DKMDT_VIDPN_SOURCE_MODE *mode = NULL;
    const D3DKMDT_VIDPN_PRESENT_PATH *path = NULL;
    D3DKMDT_HVIDPNTOPOLOGY topo = 0;
    D3DKMDT_HVIDPNSOURCEMODESET set = 0;
    D3DDDI_VIDEO_PRESENT_TARGET_ID target = 0;
    BOOLEAN wanted = FALSE;
    SIZE_T n = 0;
    NTSTATUS st;

    if (!s->Started)
        return STATUS_UNSUCCESSFUL;
    if (A->Flags.PathPoweredOff)
        return STATUS_SUCCESS;
    st = s->Dxgk.DxgkCbQueryVidPnInterface(A->hFunctionalVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &vi);
    if (NT_SUCCESS(st))
        st = vi->pfnGetTopology(A->hFunctionalVidPn, &topo, &ti);
    if (NT_SUCCESS(st))
        st = ti->pfnGetNumPaths(topo, &n);
    if (!NT_SUCCESS(st))
        return st;
    if (n) {
        st = vi->pfnAcquireSourceModeSet(A->hFunctionalVidPn, A->AffectedVidPnSourceId, &set, &mi);
        if (!NT_SUCCESS(st))
            return st;
        st = mi->pfnAcquirePinnedModeInfo(set, &mode);
        if (NT_SUCCESS(st) && mode) {
            wanted = TRUE;
            if (mode->Type != D3DKMDT_RMT_GRAPHICS || mode->Format.Graphics.PixelFormat != D3DDDIFMT_A8R8G8B8 ||
                mode->Format.Graphics.PrimSurfSize.cx != s->Info.Width ||
                mode->Format.Graphics.PrimSurfSize.cy != s->Info.Height)
                st = STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
            (VOID)mi->pfnReleaseModeInfo(set, mode);
        }
        (VOID)vi->pfnReleaseSourceModeSet(A->hFunctionalVidPn, set);
        if (!NT_SUCCESS(st))
            return st;
    }
    if (!wanted) {
        LockScreen(s);
        UnmapScreen(s);
        UnlockScreen(s);
        return STATUS_SUCCESS;
    }
    st = ti->pfnEnumPathTargetsFromSource(topo, A->AffectedVidPnSourceId, 0, &target);
    if (NT_SUCCESS(st))
        st = ti->pfnAcquirePathInfo(topo, A->AffectedVidPnSourceId, target, &path);
    if (!NT_SUCCESS(st))
        return st;
    st = CheckRotation(path->ContentTransformation.Rotation, &s->Rotation);
    (VOID)ti->pfnReleasePathInfo(topo, path);
    if (!NT_SUCCESS(st))
        return st;
    LockScreen(s);
    st = MapScreen(s);
    if (NT_SUCCESS(st)) {
        s->Active = TRUE;
        Black(s);
    }
    UnlockScreen(s);
    return st;
}

static NTSTATUS APIENTRY DispUpdatePath(const HANDLE Adapter, const DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *const A)
{
    SCREEN *s = Adapter;

    return CheckRotation(A->VidPnPresentPathInfo.ContentTransformation.Rotation, &s->Rotation);
}

static NTSTATUS APIENTRY DispSetVisibility(const HANDLE Adapter, const DXGKARG_SETVIDPNSOURCEVISIBILITY *A)
{
    SCREEN *s = Adapter;

    s->Visible = A->Visible;
    if (!A->Visible) {
        LockScreen(s);
        Black(s);
        UnlockScreen(s);
    }
    return STATUS_SUCCESS;
}

/* ---------- the picture ---------- */

static NTSTATUS APIENTRY DispPresent(const HANDLE Adapter, const DXGKARG_PRESENT_DISPLAYONLY *P)
{
    SCREEN *s = Adapter;
    D3DKMDT_VIDPN_PRESENT_PATH_ROTATION rot = P->Flags.Rotate ? s->Rotation : D3DKMDT_VPPR_IDENTITY;
    LARGE_INTEGER t0, t1, f;
    ULONGLONG now;
    NTSTATUS st = STATUS_SUCCESS;
    PARTS parts;
    UCHAR *to;
    ULONG i;

    if (!s->Started)
        return STATUS_UNSUCCESSFUL;
    if (P->BytesPerPixel != 4)
        return STATUS_INVALID_PARAMETER;
    LockScreen(s);
    if (!s->Active || !s->Fb || !s->Visible || s->MonitorPower > PowerDeviceD0) {
        UnlockScreen(s);
        return STATUS_SUCCESS;
    }
    parts.N = 0;
    to = s->Flip.On ? s->Shadow : s->Fb;
    t0 = KeQueryPerformanceCounter(&f);
    /* runs in the caller's context at passive level; the source can be a user-mode address */
    __try {
        for (i = 0; i < P->NumMoves; i++)
            CopyRect32(s, to, P->pSource, P->Pitch, &P->pMoves[i].DestRect, rot, &parts);
        for (i = 0; i < P->NumDirtyRects; i++)
            CopyRect32(s, to, P->pSource, P->Pitch, &P->pDirtyRect[i], rot, &parts);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        st = GetExceptionCode();
    }
    KeMemoryBarrier();
    t1 = KeQueryPerformanceCounter(NULL);
    s->CopyTicks += (ULONGLONG)(t1.QuadPart - t0.QuadPart);
    s->LongestUs = max(s->LongestUs, (ULONG)((t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart));
    if (s->Flip.On)
        ShowShadow(s, &parts);
    UnlockScreen(s);
    if (!NT_SUCCESS(st))
        return st;
    s->Presents++;
    now = KeQueryInterruptTime();
    if (now >= s->NextReport && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        s->NextReport = now + 5 * 10000000ULL;
        LiveReport(s, STATUS_SUCCESS);
        if (s->Armed && now - s->StartTime > 60 * 10000000ULL)
            GuardGood(s);
    }
    return STATUS_SUCCESS;
}

/* ---------- blue screen: called at any interrupt level ---------- */

static NTSTATUS APIENTRY DispSystemEnable(PVOID Context, D3DDDI_VIDEO_PRESENT_TARGET_ID Target,
                                          PDXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS Flags, UINT *Width, UINT *Height,
                                          D3DDDIFORMAT *Format)
{
    SCREEN *s = Context;

    UNREFERENCED_PARAMETER(Target); UNREFERENCED_PARAMETER(Flags);
    if (!s->Fb)
        return STATUS_UNSUCCESSFUL;
    if (s->Flip.On && s->Flip.Direct != 0) {
        RtlZeroMemory(s->Flip.Buf[s->Flip.Front], s->FbSize);
        FlipLeave(&s->Flip, FALSE);
    }
    *Width = Sideways(s->Rotation) ? s->Info.Height : s->Info.Width;
    *Height = Sideways(s->Rotation) ? s->Info.Width : s->Info.Height;
    *Format = D3DDDIFMT_X8R8G8B8;
    return STATUS_SUCCESS;
}

static VOID APIENTRY DispSystemWrite(PVOID Context, PVOID Source, UINT W, UINT H, UINT Stride, UINT X, UINT Y)
{
    SCREEN *s = Context;
    RECT r;

    if (!s->Fb)
        return;
    r.left = (LONG)X;
    r.top = (LONG)Y;
    r.right = (LONG)(X + W);
    r.bottom = (LONG)(Y + H);
    /* move the start of the source back so that desktop coordinates can be used */
    CopyRect32(s, Shown(s), (const UCHAR *)Source - (LONG_PTR)Y * Stride - (LONG_PTR)X * 4, (LONG)Stride, &r, s->Rotation, NULL);
}

/*
 * The full driver mode (render.c) is switched on with the value "Full". If a start in this mode was not good (its
 * mark is still there), the mode is switched off and the tested display-only mode goes on.
 */
static BOOLEAN WantFull(VOID)
{
    HANDLE k = RegOpen(REG_BASE, REG_OPTION_NON_VOLATILE);
    BOOLEAN full;
    ULONG armed;

    full = RegGet(k, L"Full") == T550_FULL_ON;
    armed = RegGet(k, L"ArmedBoot");
    if (RegGet(k, L"InstallBoot") == SharedUserData->BootId) {
        full = FALSE;                   /* only just installed: this mode begins with the next start of Windows */
    } else if (full && armed != 0 && armed != SharedUserData->BootId) {
        RegPut(k, L"Full", T550_FULL_BADSTART);
        RegPut(k, L"FullTold", 0);
        RegPut(k, L"ArmedBoot", 0);
        (VOID)ZwFlushKey(k);
        full = FALSE;
    }
    if (k)
        ZwClose(k);
    return full;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    KMDDOD_INITIALIZATION_DATA d;

    g_Full = WantFull();
    if (g_Full) {
        static DRIVER_INITIALIZATION_DATA f;

        f.Version = DXGKDDI_INTERFACE_VERSION;
        f.DxgkDdiAddDevice = DispAddDevice;
        f.DxgkDdiStartDevice = DispStartDevice;
        f.DxgkDdiStopDevice = DispStopDevice;
        f.DxgkDdiRemoveDevice = DispRemoveDevice;
        f.DxgkDdiDispatchIoRequest = DispDispatchIo;
        f.DxgkDdiInterruptRoutine = DispInterrupt;
        f.DxgkDdiDpcRoutine = DispDpc;
        f.DxgkDdiQueryChildRelations = DispQueryChildRelations;
        f.DxgkDdiQueryChildStatus = DispQueryChildStatus;
        f.DxgkDdiQueryDeviceDescriptor = DispQueryDescriptor;
        f.DxgkDdiSetPowerState = DispSetPower;
        f.DxgkDdiResetDevice = DispResetDevice;
        f.DxgkDdiUnload = DispUnload;
        f.DxgkDdiQueryAdapterInfo = DispQueryAdapterInfo;
        f.DxgkDdiSetPointerPosition = DispSetPointerPosition;
        f.DxgkDdiSetPointerShape = DispSetPointerShape;
        f.DxgkDdiIsSupportedVidPn = DispIsSupportedVidPn;
        f.DxgkDdiRecommendFunctionalVidPn = DispRecommendFunctionalVidPn;
        f.DxgkDdiEnumVidPnCofuncModality = DispEnumModality;
        f.DxgkDdiSetVidPnSourceVisibility = DispSetVisibility;
        f.DxgkDdiCommitVidPn = DispCommitVidPn;
        f.DxgkDdiUpdateActiveVidPnPresentPath = DispUpdatePath;
        f.DxgkDdiRecommendMonitorModes = DispRecommendMonitorModes;
        f.DxgkDdiQueryVidPnHWCapability = DispQueryHwCaps;
        f.DxgkDdiStopDeviceAndReleasePostDisplayOwnership = DispStopAndRelease;
        f.DxgkDdiSystemDisplayEnable = DispSystemEnable;
        f.DxgkDdiSystemDisplayWrite = DispSystemWrite;
        RenderFill(&f);
        return DxgkInitialize(DriverObject, RegistryPath, &f);
    }

    RtlZeroMemory(&d, sizeof(d));
    d.Version = DXGKDDI_INTERFACE_VERSION;
    d.DxgkDdiAddDevice = DispAddDevice;
    d.DxgkDdiStartDevice = DispStartDevice;
    d.DxgkDdiStopDevice = DispStopDevice;
    d.DxgkDdiRemoveDevice = DispRemoveDevice;
    d.DxgkDdiDispatchIoRequest = DispDispatchIo;
    d.DxgkDdiInterruptRoutine = DispInterrupt;
    d.DxgkDdiDpcRoutine = DispDpc;
    d.DxgkDdiQueryChildRelations = DispQueryChildRelations;
    d.DxgkDdiQueryChildStatus = DispQueryChildStatus;
    d.DxgkDdiQueryDeviceDescriptor = DispQueryDescriptor;
    d.DxgkDdiSetPowerState = DispSetPower;
    d.DxgkDdiResetDevice = DispResetDevice;
    d.DxgkDdiUnload = DispUnload;
    d.DxgkDdiQueryAdapterInfo = DispQueryAdapterInfo;
    d.DxgkDdiSetPointerPosition = DispSetPointerPosition;
    d.DxgkDdiSetPointerShape = DispSetPointerShape;
    d.DxgkDdiIsSupportedVidPn = DispIsSupportedVidPn;
    d.DxgkDdiRecommendFunctionalVidPn = DispRecommendFunctionalVidPn;
    d.DxgkDdiEnumVidPnCofuncModality = DispEnumModality;
    d.DxgkDdiSetVidPnSourceVisibility = DispSetVisibility;
    d.DxgkDdiCommitVidPn = DispCommitVidPn;
    d.DxgkDdiUpdateActiveVidPnPresentPath = DispUpdatePath;
    d.DxgkDdiRecommendMonitorModes = DispRecommendMonitorModes;
    d.DxgkDdiQueryVidPnHWCapability = DispQueryHwCaps;
    d.DxgkDdiPresentDisplayOnly = DispPresent;
    d.DxgkDdiStopDeviceAndReleasePostDisplayOwnership = DispStopAndRelease;
    d.DxgkDdiSystemDisplayEnable = DispSystemEnable;
    d.DxgkDdiSystemDisplayWrite = DispSystemWrite;
    return DxgkInitializeDisplayOnlyDriver(DriverObject, RegistryPath, &d);
}
