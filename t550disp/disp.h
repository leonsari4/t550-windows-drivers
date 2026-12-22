/* disp.h - shared by the two modes of the T550 screen driver: disp.c (display only) and render.c (full driver) */
#ifndef T550_DISP_H
#define T550_DISP_H

#define DXGKDDI_INTERFACE_VERSION DXGKDDI_INTERFACE_VERSION_WIN8
#include <ntddk.h>
#include <windef.h>
#include <ntddvdeo.h>
#include <d3dkmddi.h>
#include <dispmprt.h>
#include "../common/t550ioctl.h"
#include "flip.h"

#define T550_TAG   'sD5T'
#define VIEWS      1
#define CHILDREN   1
#define MAX_RECTS  16

/* parts of the screen; too many of them become the whole screen */
typedef struct _PARTS {
    ULONG N;
    RECT  R[MAX_RECTS];
} PARTS;

typedef struct _SCREEN {
    PDEVICE_OBJECT           Pdo;
    DXGKRNL_INTERFACE        Dxgk;
    DXGK_DISPLAY_INFORMATION Info;      /* size, pitch, format and address of the picture memory */
    UCHAR                   *Fb;        /* mapped picture memory */
    SIZE_T                   FbSize;
    BOOLEAN                  Started;
    BOOLEAN                  Active;    /* a mode is set and the picture memory is mapped */
    BOOLEAN                  Visible;
    DEVICE_POWER_STATE       MonitorPower;
    D3DKMDT_VIDPN_PRESENT_PATH_ROTATION Rotation;
    ULONGLONG                StartTime;     /* interrupt time, 100 ns */
    ULONGLONG                NextReport;
    ULONG                    Presents;      /* pictures copied since the start */
    ULONGLONG                CopyTicks;     /* time spent in them and the pixels copied */
    ULONGLONG                CopyPixels;
    ULONG                    LongestUs;
    KEVENT                   Lock;          /* pictures, mapping and swapping: one at a time */
    FLIP                     Flip;
    UCHAR                   *Shadow;        /* the whole screen in ordinary memory, only while swapping */
    PARTS                    Stale;         /* what the hidden buffer still misses */
    struct _RENDER          *Render;        /* only in the full mode (render.c) */
    BOOLEAN                  Armed;         /* confirmed driver: take the mark away after a minute */
} SCREEN;

#define REG_BASE  L"\\Registry\\Machine\\" T550_DISP_REG
#define REG_LIVE  REG_BASE L"\\" T550_DISP_LIVE

HANDLE RegOpen(PCWSTR Path, ULONG Options);
ULONG  RegGet(HANDLE Key, PCWSTR Name);
VOID   RegPut(HANDLE Key, PCWSTR Name, ULONG Value);
VOID   LockScreen(SCREEN *s);
VOID   UnlockScreen(SCREEN *s);

/* the registry entry that a full driver must have and a display-only one should not (disp.c) */
VOID   NameUserDriver(SCREEN *s, BOOLEAN Full);

/* TRUE = this start of Windows runs the full mode */
extern BOOLEAN g_Full;

/* used by both modes */
DXGKDDI_START_DEVICE                                DispStartDevice;
DXGKDDI_STOP_DEVICE                                 DispStopDevice;
DXGKDDI_REMOVE_DEVICE                               DispRemoveDevice;
DXGKDDI_STOP_DEVICE_AND_RELEASE_POST_DISPLAY_OWNERSHIP DispStopAndRelease;

VOID   LiveReport(SCREEN *s, NTSTATUS Status);
VOID   GuardGood(SCREEN *s);

/* render.c: is the graphics chip at work in the full mode? */
BOOLEAN RenderHasChip(SCREEN *s);
/* render.c: puts the full driver's own functions in place of the display-only ones */
VOID RenderFill(DRIVER_INITIALIZATION_DATA *d);

/* a whole picture, turned for the panel, into one of the buffers that it can show; with the lock held */
VOID ScreenCopy(SCREEN *s, UCHAR *To, const UCHAR *From, ULONG Pitch, D3DKMDT_VIDPN_PRESENT_PATH_ROTATION Rotation);

#endif
