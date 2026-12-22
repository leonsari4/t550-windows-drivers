/*
 * crash.h - reads the small crash file of a program (minidump) and says in one text why and where it ended.
 * Plain C without Windows headers, so that it can be tested on any system.  Every offset is checked: the file is
 * not trusted.
 */
#ifndef T550_CRASH_H
#define T550_CRASH_H

#include <stdio.h>
#include <string.h>

typedef struct _CRASH {
    const unsigned char *P;
    size_t               N;
} CRASH;

static unsigned long long CrashGet(const CRASH *C, unsigned long long At, unsigned Bytes)
{
    unsigned long long v = 0;
    unsigned           i;

    if (At > C->N || C->N - At < Bytes) {
        return 0;
    }
    for (i = 0; i < Bytes; i++) {
        v |= (unsigned long long)C->P[At + i] << (8 * i);
    }
    return v;
}

static void CrashAdd(char *Out, size_t Len, const char *S)
{
    size_t n = strlen(Out);

    if (n + 1 < Len) {
        strncat(Out, S, Len - n - 1);
    }
}

/* "dwmcore.dll+1a2b3c" for an address, or 0 if it is in no module */
static int CrashWhere(const CRASH *C, unsigned long long Mods, unsigned long long Addr, char *Out, size_t Len)
{
    unsigned long long n = CrashGet(C, Mods, 4), i, k, m, base, size, name, chars, from;

    for (i = 0; i < n && i < 1024; i++) {
        m = Mods + 4 + i * 108;
        base = CrashGet(C, m, 8);
        size = CrashGet(C, m + 8, 4);
        if (Addr < base || Addr - base >= size) {
            continue;
        }
        name = CrashGet(C, m + 20, 4);
        chars = CrashGet(C, name, 4) / 2;
        if (chars > 512) {
            return 0;
        }
        for (from = k = 0; k < chars; k++) {        /* only the file name: the path could name the user */
            if (CrashGet(C, name + 4 + 2 * k, 2) == '\\') {
                from = k + 1;
            }
        }
        for (k = 0; from + k < chars && k + 24 < Len; k++) {
            unsigned long long ch = CrashGet(C, name + 4 + 2 * (from + k), 2);

            Out[k] = (char)(ch >= 32 && ch < 127 ? ch : '?');
        }
        snprintf(Out + k, Len - k, "+%llx", Addr - base);
        return 1;
    }
    return 0;
}

/* 1 = Out holds the text */
static int CrashText(const unsigned char *Data, size_t Size, char *Out, size_t Len)
{
    CRASH              c;
    unsigned long long n, dir, i, ex = 0, mods = 0, thr = 0, id, stack = 0, bytes = 0, at, v, last = 0;
    char               t[160];
    int                shown = 0;

    c.P = Data;
    c.N = Size;
    Out[0] = 0;
    if (CrashGet(&c, 0, 4) != 0x504D444D) {         /* MDMP */
        return 0;
    }
    n = CrashGet(&c, 8, 4);
    dir = CrashGet(&c, 12, 4);
    for (i = 0; i < n && i < 256; i++) {
        unsigned long long type = CrashGet(&c, dir + 12 * i, 4), rva = CrashGet(&c, dir + 12 * i + 8, 4);

        if (type == 3) {
            thr = rva;
        } else if (type == 4) {
            mods = rva;
        } else if (type == 6) {
            ex = rva;
        }
    }
    if (ex == 0) {
        return 0;
    }
    id = CrashGet(&c, ex, 4);
    snprintf(t, sizeof(t), "code %08llx at ", CrashGet(&c, ex + 8, 4));
    CrashAdd(Out, Len, t);
    if (mods == 0 || !CrashWhere(&c, mods, CrashGet(&c, ex + 24, 8), t, sizeof(t))) {
        snprintf(t, sizeof(t), "%llx", CrashGet(&c, ex + 24, 8));
    }
    CrashAdd(Out, Len, t);
    n = CrashGet(&c, ex + 32, 4);
    for (i = 0; i < n && i < 15; i++) {
        snprintf(t, sizeof(t), "%s%llx", i == 0 ? ", values " : " ", CrashGet(&c, ex + 40 + 8 * i, 8));
        CrashAdd(Out, Len, t);
    }
    n = thr != 0 ? CrashGet(&c, thr, 4) : 0;
    for (i = 0; i < n && i < 1024; i++) {
        at = thr + 4 + 48 * i;
        if (CrashGet(&c, at, 4) == id) {
            bytes = CrashGet(&c, at + 32, 4);
            stack = CrashGet(&c, at + 36, 4);
        }
    }
    /* everything on the stack that points into a module: the way to the fault, newest first (with some old rests) */
    for (i = 0; mods != 0 && i + 8 <= bytes && i < 0x40000 && shown < 60; i += 8) {
        v = CrashGet(&c, stack + i, 8);
        if (v != 0 && v != last && CrashWhere(&c, mods, v, t, sizeof(t))) {
            CrashAdd(Out, Len, shown == 0 ? ", stack " : " ");
            CrashAdd(Out, Len, t);
            shown++;
            last = v;
        }
    }
    return 1;
}

#endif
