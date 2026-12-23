/* sim.h - a simulated Adreno 306 for tests (sim.c); never part of a release */
#ifndef T550_SIM_H
#define T550_SIM_H

typedef struct _SIM {
    unsigned int  Reg[0x4000];
    unsigned int  Samp[16][2], Tex[16][4], Mip[16 * 14];
    unsigned int  Vs[4096], Fs[4096];           /* programs that were loaded */
    float         ConstV[512][4], ConstF[512][4];
    unsigned int  Draws, Pixels, Tiles;
    unsigned char Small[0x20000];               /* the chip's own memory; lines one after the other, the real order inside a tile does not matter */
    int           Depth;                        /* lists inside lists */
    int           Drawn;                        /* since the last flush: textures of that memory are stale */
    unsigned char *(*Mem)(void *Context, unsigned int Pa, unsigned int Bytes);      /* NULL = not allowed */
    void         *Context;
} SIM;

/* NULL = all right, else what is wrong with the commands */
const char *SimRun(SIM *S, const unsigned int *Words, unsigned int N);

#endif
