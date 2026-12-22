/*
 * trial.c - small drawings before Windows may use the chip for drawing
 *
 * Every one uses programs from the real translator and goes the same way as a program's job: check, command list, chip.
 * The wanted pictures come from the simulated chip (tools: mktrial.py in the test folder). What went wrong is kept for
 * the report.
 */
#ifdef T550_ON_PC
#include "pc.h"
#else
#include "disp.h"
#endif
#include "draw.h"
#include "trial.h"
#include "trial_gen.h"

#define ITEMS_AT    0x0000              /* places in the memory for the trial */
#define TARGET_AT   0x18000
#define TEXTURE_AT  0x19000
#define PITCH       128
#define GUARD       0xFF406080u         /* what the target holds before; also right of the picture, where nothing may change */
#define TOLERANCE   4                   /* steps of 255: the chip calculates a little differently */

C_ASSERT(ARRAYSIZE(s_Trial) <= TRIAL_COUNT);

static ULONG Off(ULONG A, ULONG B)      /* the largest difference of the four parts */
{
    ULONG i, most = 0;

    for (i = 0; i < 32; i += 8) {
        const LONG d = (LONG)(A >> i & 255) - (LONG)(B >> i & 255);

        most = max(most, (ULONG)(d < 0 ? -d : d));
    }
    return most;
}

/* FALSE = the chip hangs, Out says at which one */
static BOOLEAN One(ULONG N, volatile UCHAR *Mem, ULONG Pa, ULONG *Words, TRIAL_RUN Run, PVOID Context, TRIAL_RESULT *Out)
{
    const T550_CMD_DRAW_DATA *d = (const T550_CMD_DRAW_DATA *)s_Trial[N].Draw;
    volatile ULONG           *target = (volatile ULONG *)(Mem + TARGET_AT), *tex = (volatile ULONG *)(Mem + TEXTURE_AT);
    DRAW_ITEM                 item[8];
    ULONG                     i, k, x, y, at = ITEMS_AT, n, place = Pa + TEXTURE_AT;

    RtlZeroMemory(item, sizeof(item));
    for (i = 0; i < s_Trial[N].Items && i < ARRAYSIZE(item); i++) {
        const ULONG    bytes = s_Trial[N].Item[i].Bytes;
        const ULONG   *from = s_Trial[N].Data + s_Trial[N].Item[i].At;
        volatile ULONG *to = (volatile ULONG *)(Mem + at);

        for (k = 0; k < (bytes + 3) / 4; k++)
            to[k] = from[k];
        item[i].Data = (const UCHAR *)from;
        item[i].Bytes = bytes;
        item[i].Pa = Pa + at;
        item[i].IsCode = s_Trial[N].Item[i].IsCode;
        if (item[i].IsCode && !DrawReadCode((const ULONGLONG *)from, bytes, s_Trial[N].Item[i].Pixel, &item[i].Code))
            return TRUE;                /* stays "not done" */
        at = (at + bytes + 511) & ~255u;
    }
    if (at > TARGET_AT || !DrawCheck(d, s_Trial[N].DrawBytes, item, s_Trial[N].Items))
        return TRUE;
    for (i = 0; i < PITCH / 4 * TRIAL_SIDE; i++)
        target[i] = GUARD;
    for (y = 0; y < 8; y++)
        for (x = 0; x < 8; x++)
            tex[y * PITCH / 4 + x] = s_TrialTex[y * 8 + x];
    n = DrawBegin(Words);
    n += DrawWords(Words + n, d, item, Pa + TARGET_AT, &place);
    if (!Run(Context, Words, n))
        return FALSE;
    Out->Done |= 1u << N;
    for (y = 0; y < TRIAL_SIDE; y++) {
        for (x = 0; x < PITCH / 4; x++) {
            const ULONG got = target[y * PITCH / 4 + x], want = x < TRIAL_SIDE ? s_Trial[N].Want[y * TRIAL_SIDE + x] : GUARD, off = Off(got, want);

            Out->Test[N].Most = (USHORT)max(Out->Test[N].Most, off);
            if (off > TOLERANCE && Out->Test[N].Wrong++ == 0) {
                Out->Test[N].Place = y << 16 | x;
                Out->Test[N].Got = got;
                Out->Test[N].Want = want;
            }
        }
    }
    if (Out->Test[N].Wrong > TRIAL_EDGE)
        Out->Bad |= 1u << N;
    return TRUE;
}

BOOLEAN DrawTrial(volatile UCHAR *Mem, ULONG Pa, ULONG *Words, TRIAL_RUN Run, PVOID Context, TRIAL_RESULT *Out)
{
    ULONG i;

    RtlZeroMemory(Out, sizeof(*Out));
    Out->Count = ARRAYSIZE(s_Trial);
    for (i = 0; i < ARRAYSIZE(s_Trial); i++) {
        if (!One(i, Mem, Pa, Words, Run, Context, Out)) {
            Out->Hang = i + 1;
            return FALSE;
        }
    }
    return Out->Bad == 0 && Out->Done == (1u << ARRAYSIZE(s_Trial)) - 1;
}
