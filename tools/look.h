/* look.h - asks Windows' desktop for a record of what it draws (common/t550look.h) and saves it; for t550info.c and for tests */
#ifndef T550_TOOLS_LOOK_H
#define T550_TOOLS_LOOK_H

#include "../common/t550look.h"

typedef struct _LOOK_RESULT {
    LONG  Opened, Draws, Frames;
    BOOL  Full;
    DWORD Bytes, Error;
} LOOK_RESULT;

static T550_LOOK *LookOpen(HANDLE *Memory)
{
    SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, FALSE};
    T550_LOOK          *l = NULL;

    /* administrators, the system, and the account of Windows' desktop (read and write only) */
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;0x6;;;S-1-5-90-0)", SDDL_REVISION_1, &sa.lpSecurityDescriptor, NULL)) {
        return NULL;
    }
    *Memory = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, T550_LOOK_BYTES, T550_LOOK_NAME);
    LocalFree(sa.lpSecurityDescriptor);
    if (*Memory != NULL) {
        l = MapViewOfFile(*Memory, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, T550_LOOK_BYTES);
        if (l == NULL) {
            CloseHandle(*Memory);
        }
    }
    if (l != NULL) {
        l->State = T550_LOOK_IDLE;
        l->Bytes = T550_LOOK_BYTES;
        l->Version = T550_LOOK_VERSION;
        l->Used = sizeof(*l);
        l->Frame = l->Draws = l->Part = l->Opened = 0;
        l->Magic = T550_LOOK_MAGIC;
    }
    return l;
}

/*
 * An invisible window over the whole screen, which changes a little: so the desktop has to draw everything below it anew.
 * It takes no touch and does not become the active one, so open menus stay open.
 */
static HWND LookVeil(void)
{
    HWND w = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"STATIC", L"", WS_POPUP, 0, 0, GetSystemMetrics(SM_CXSCREEN),
                             GetSystemMetrics(SM_CYSCREEN), NULL, NULL, GetModuleHandleW(NULL), NULL);

    if (w != NULL) {
        SetLayeredWindowAttributes(w, 0, 1, LWA_ALPHA);
        ShowWindow(w, SW_SHOWNOACTIVATE);
    }
    return w;
}

static void LookWait(HWND Veil, DWORD Ms)
{
    const ULONGLONG until = GetTickCount64() + Ms;
    MSG             m;

    do {
        while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
            DispatchMessageW(&m);
        }
        if (Veil != NULL) {
            static BYTE turn;

            SetLayeredWindowAttributes(Veil, 0, (BYTE)(1 + (++turn & 1)), LWA_ALPHA);
        }
        Sleep(15);
    } while (GetTickCount64() < until);
}

/* records Frames pictures, for at most Ms */
static void LookRecord(T550_LOOK *L, LONG Part, LONG Frames, DWORD Ms)
{
    const LONG      from = L->Frame;
    const ULONGLONG until = GetTickCount64() + Ms;
    HWND            veil = LookVeil();

    L->Part = Part;
    if (L->State == T550_LOOK_IDLE) {
        InterlockedExchange(&L->State, T550_LOOK_RECORD);
    }
    while (L->State == T550_LOOK_RECORD && L->Frame - from < Frames && GetTickCount64() < until) {
        LookWait(veil, 30);
    }
    (void)InterlockedCompareExchange(&L->State, T550_LOOK_IDLE, T550_LOOK_RECORD);
    LookWait(veil, 300);                /* the picture that was being drawn is finished, and the desktop lets the memory go */
    if (veil != NULL) {
        DestroyWindow(veil);
    }
}

static void LookKeys(WORD A, WORD B)    /* A is held while B is pressed; B 0 = only A */
{
    INPUT i[4];
    UINT  n = 0;

    memset(i, 0, sizeof(i));
    i[n].type = INPUT_KEYBOARD;
    i[n++].ki.wVk = A;
    if (B != 0) {
        i[n].type = INPUT_KEYBOARD;
        i[n++].ki.wVk = B;
        i[n].type = INPUT_KEYBOARD;
        i[n].ki.wVk = B;
        i[n++].ki.dwFlags = KEYEVENTF_KEYUP;
    }
    i[n].type = INPUT_KEYBOARD;
    i[n].ki.wVk = A;
    i[n++].ki.dwFlags = KEYEVENTF_KEYUP;
    (void)SendInput(n, i, sizeof(i[0]));
}

/* the whole thing, some 25 seconds. Menus: opens Start, then the Action Center; else it records what is there */
static BOOL LookRun(const wchar_t *Path, BOOL Menus, LOOK_RESULT *R)
{
    HANDLE     memory, f;
    T550_LOOK *l = LookOpen(&memory);
    DWORD      w = 0;
    BOOL       ok;

    memset(R, 0, sizeof(*R));
    if (l == NULL) {
        R->Error = GetLastError();
        return FALSE;
    }
    if (Menus) {
        LookKeys(VK_LWIN, 0);
        LookWait(NULL, 4000);
    }
    LookRecord(l, 1, 3, 10000);
    if (Menus) {
        LookKeys(VK_LWIN, 0);
        LookWait(NULL, 1500);
        LookKeys(VK_LWIN, 'A');
        LookWait(NULL, 4000);
        LookRecord(l, 2, 3, 10000);
        LookKeys(VK_LWIN, 'A');
    }
    R->Opened = l->Opened;
    R->Draws = l->Draws;
    R->Frames = l->Frame;
    R->Full = l->State == T550_LOOK_FULL;
    R->Bytes = min((DWORD)l->Used, T550_LOOK_BYTES);
    f = CreateFileW(Path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    ok = f != INVALID_HANDLE_VALUE && WriteFile(f, l, R->Bytes, &w, NULL) && w == R->Bytes;
    if (!ok) {
        R->Error = GetLastError();
    }
    if (f != INVALID_HANDLE_VALUE) {
        CloseHandle(f);
    }
    UnmapViewOfFile(l);
    CloseHandle(memory);
    return ok;
}

#endif
