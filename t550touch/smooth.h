/*
 * smooth.h - where is a finger at a given moment?
 *
 * The controller measures about every 19 ms, the panel shows a picture every 16.77 ms.  Passed on as they come, every
 * seventh picture would have no new place, and everything that follows the finger stops for a moment, eight times a
 * second.  So Windows gets one place per picture, worked out for the same moment of each: between two measurements it
 * lies on the line between them, shortly after the last one a little further in the same direction (Android does the
 * same: InputTransport.cpp, resampleTouchState).
 */
#ifndef T550_SMOOTH_H
#define T550_SMOOTH_H

#define SMOOTH_KEEP     4
#define SMOOTH_AHEAD_US 12000           /* at most this far beyond the last measurement */
#define SMOOTH_REST_US  40000           /* nothing new for so long: the finger rests, exactly where it was measured last */
#define SMOOTH_GAP_US   60000           /* after such a pause the older places say nothing about the direction */

typedef struct _SMOOTH {
    ULONGLONG At[SMOOTH_KEEP];          /* when it was measured (us), the newest first */
    LONG      X[SMOOTH_KEEP], Y[SMOOTH_KEEP];
    ULONG     N;
} SMOOTH;

static VOID SmoothStart(SMOOTH *S, ULONGLONG At, LONG X, LONG Y)
{
    S->At[0] = At;
    S->X[0] = X;
    S->Y[0] = Y;
    S->N = 1;
}

static VOID SmoothAdd(SMOOTH *S, ULONGLONG At, LONG X, LONG Y)
{
    ULONG i;

    if (S->N == 0 || At > S->At[0] + SMOOTH_GAP_US) {
        const LONG x = S->X[0], y = S->Y[0];
        const BOOLEAN was = S->N != 0;

        SmoothStart(S, At, X, Y);
        if (was) {                      /* from where it rested until now */
            S->At[1] = At - SMOOTH_AHEAD_US;
            S->X[1] = x;
            S->Y[1] = y;
            S->N = 2;
        }
        return;
    }
    if (At > S->At[0]) {                /* else: two places with the same time, the later one counts */
        for (i = min(S->N, SMOOTH_KEEP - 1u); i > 0; i--) {
            S->At[i] = S->At[i - 1];
            S->X[i] = S->X[i - 1];
            S->Y[i] = S->Y[i - 1];
        }
        S->N = min(S->N + 1, (ULONG)SMOOTH_KEEP);
        S->At[0] = At;
    }
    S->X[0] = X;
    S->Y[0] = Y;
}

static LONG SmoothLine(LONG From, LONG To, ULONGLONG Part, ULONGLONG Whole)    /* From + (To - From) * Part / Whole, rounded */
{
    const LONGLONG d = (LONGLONG)(To - From) * (LONGLONG)Part, w = (LONGLONG)Whole;

    return From + (LONG)((d >= 0 ? d + w / 2 : d - w / 2) / w);
}

static VOID SmoothAt(const SMOOTH *S, ULONGLONG When, LONG *X, LONG *Y)
{
    ULONG i;

    *X = S->X[0];
    *Y = S->Y[0];
    if (S->N < 2)
        return;
    if (When >= S->At[0]) {
        ULONGLONG over = When - S->At[0], d;

        i = S->N > 2 && S->At[0] - S->At[1] < 8000 ? 2 : 1;     /* two that are too close give no good direction */
        d = S->At[0] - S->At[i];
        if (over == 0 || over > SMOOTH_REST_US || d < 4000)
            return;
        over = min(min(over, (ULONGLONG)SMOOTH_AHEAD_US), d);
        *X = SmoothLine(S->X[i], S->X[0], d + over, d);
        *Y = SmoothLine(S->Y[i], S->Y[0], d + over, d);
        return;
    }
    for (i = 1; i < S->N; i++) {
        if (When >= S->At[i]) {
            *X = SmoothLine(S->X[i], S->X[i - 1], When - S->At[i], S->At[i - 1] - S->At[i]);
            *Y = SmoothLine(S->Y[i], S->Y[i - 1], When - S->At[i], S->At[i - 1] - S->At[i]);
            return;
        }
    }
    *X = S->X[S->N - 1];
    *Y = S->Y[S->N - 1];
}

/*
 * how far behind the moment has to lie so that a measurement every Every us is enough: a bit is guessed, not more than 9 ms.
 * That is for places that need 2.8 ms from the controller to here (the slow bus); what comes sooner (Read us) can be newer
 */
#define SMOOTH_READ_US  2800u

static ULONG SmoothLag(ULONG Every, ULONG Read)
{
    return (Every < 16000 ? 9000 : Every > 21000 ? 14000 : Every - 7000) - (Read == 0 || Read > SMOOTH_READ_US ? 0 : SMOOTH_READ_US - Read);
}

#endif /* T550_SMOOTH_H */
