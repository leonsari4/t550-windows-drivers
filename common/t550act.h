/*
 * t550act.h - button actions shared by t550keys and t550touch: key reports from actions, and handing the
 * actions that need a program (IOCTL_T550_BTN_WAIT) to the T550 service.
 */
#ifndef T550ACT_H
#define T550ACT_H

typedef struct _T550_ACTQ {
    WDFQUEUE Wait;
    ULONG    Sent, Unsent;
} T550_ACTQ;

/* registry names of the actions, by T550_BTN_* */
static const PCWSTR g_ActReg[T550_BTN_COUNT] = {L"ActRecent", L"ActBack", L"ActHome", L"ActVolUp", L"ActVolDown",
                                                L"ActPower", L"ActHold", L"ActLong"};
static const CHAR *g_ActBtn[T550_BTN_COUNT] = {"Recent", "Back", "Home", "Volume Up", "Volume Down", "Power",
                                               "Power hold", "Power long hold"};

static __inline NTSTATUS T550ActInit(WDFDEVICE Device, T550_ACTQ *Q)
{
    WDF_IO_QUEUE_CONFIG cfg;

    WDF_IO_QUEUE_CONFIG_INIT(&cfg, WdfIoQueueDispatchManual);
    cfg.PowerManaged = WdfFalse;
    return WdfIoQueueCreate(Device, &cfg, WDF_NO_OBJECT_ATTRIBUTES, &Q->Wait);
}

/* TRUE = the request now waits for a button; FALSE = the caller completes it with *Status */
static __inline BOOLEAN T550ActWait(T550_ACTQ *Q, WDFREQUEST Request, size_t OutLen, NTSTATUS *Status)
{
    if (OutLen < sizeof(T550_BTN_EVENT)) {
        *Status = STATUS_BUFFER_TOO_SMALL;
        return FALSE;
    }
    *Status = WdfRequestForwardToIoQueue(Request, Q->Wait);
    return NT_SUCCESS(*Status) ? TRUE : FALSE;
}

/* call without holding a lock; FALSE = the service is not listening */
static __inline BOOLEAN T550ActSend(T550_ACTQ *Q, ULONG Button, ULONG Action)
{
    WDFREQUEST      r;
    T550_BTN_EVENT *e;
    NTSTATUS        s;

    if (!NT_SUCCESS(WdfIoQueueRetrieveNextRequest(Q->Wait, &r))) {
        Q->Unsent++;
        return FALSE;
    }
    s = WdfRequestRetrieveOutputBuffer(r, sizeof(*e), (PVOID *)&e, NULL);
    if (NT_SUCCESS(s)) {
        e->Button = Button;
        e->Action = Action;
        Q->Sent++;
    }
    WdfRequestCompleteWithInformation(r, s, NT_SUCCESS(s) ? sizeof(*e) : 0);
    return NT_SUCCESS(s) ? TRUE : FALSE;
}

/* the state of all held buttons (actions, 0 = up) as one keyboard and one consumer report */
static __inline VOID T550ActReports(const ULONG *Held, ULONG Count, UCHAR *Modifiers, UCHAR Keys[6], USHORT *Usages,
                                    ULONG MaxUsages)
{
    ULONG i, k = 0, u = 0;

    *Modifiers = 0;
    RtlZeroMemory(Keys, 6);
    RtlZeroMemory(Usages, MaxUsages * sizeof(USHORT));
    for (i = 0; i < Count; i++) {
        if (T550_ACT_KIND(Held[i]) == 2) {
            *Modifiers |= (UCHAR)(Held[i] >> 8);
            if ((Held[i] & 0xFF) != 0 && k < 6) {
                Keys[k++] = (UCHAR)Held[i];
            }
        } else if (T550_ACT_KIND(Held[i]) == 3 && u < MaxUsages) {
            Usages[u++] = (USHORT)Held[i];
        }
    }
}

/* one line for the status text; no ")" and no "," inside: the app reads up to them */
static __inline VOID T550ActText(T550_TEXT *T, ULONG Action)
{
    switch (T550_ACT_KIND(Action)) {
    case 1:
        T550Text(T, "%s", Action == T550_ACT_SCREEN ? "screen off/on" : Action == T550_ACT_LOCK ? "lock + screen off"
                                                                                                : "nothing");
        break;
    case 2:
        T550Text(T, "keys %02x+%02x", (Action >> 8) & 0xFF, Action & 0xFF);
        break;
    case 3:
        T550Text(T, "media %03x", Action & 0xFFFF);
        break;
    case 4:
        T550Text(T, "%s", Action == T550_ACT_SLIDE ? "slide to shut down" : Action == T550_ACT_SHUTDOWN ? "shut down" :
                          Action == T550_ACT_RESTART ? "restart" : "custom program");
        break;
    default:
        T550Text(T, "?");
        break;
    }
}

#endif
