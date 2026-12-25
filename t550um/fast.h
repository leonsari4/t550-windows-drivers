/* fast.h - long pixel programs of Windows' desktop, written anew so that the chip can keep up (fast.c) */
#ifndef T550_FAST_H
#define T550_FAST_H

typedef struct _FAST_SPLIT {
    unsigned int Sampler;               /* the picture that A depends on */
    unsigned int Saved;                 /* numbers per pixel that B no longer works out */
    unsigned int WordsA, WordsB;
} FAST_SPLIT;

/*
 * The desktop's noise: a small picture that repeats inside of a larger one, read at four places and mixed by the program.
 * Now read once: the chip can mix by itself. T is changed; returns its new length in words (the same = not found)
 */
unsigned int FastNoise(unsigned int *T, unsigned int Words);

/*
 * A program of which a large part depends on one picture only (colours of the blurred background):
 * A works that part out, to be drawn once for each pixel of that picture into another one of the same size (set 0 = its place, 0..1);
 * B is the rest: it reads that other one instead. A and B have room for Room words each. 0 = not possible, or not worth it
 */
int FastSplit(const unsigned int *T, unsigned int Words, unsigned int *A, unsigned int *B, unsigned int Room, FAST_SPLIT *S);

/*
 * What is the same for all pixels, the processor works out, once for every drawing: List gets the instructions for it, the program reads
 * the results from the constants First, First + 1... T is changed; returns its new length (the same = nothing to win)
 */
#define FAST_FOLDS  12                  /* most constants for the results */
unsigned int FastFold(unsigned int *T, unsigned int Words, unsigned int Room, unsigned int First, unsigned int *List, unsigned int ListRoom, unsigned int *ListWords);
void FastWork(const unsigned int *List, unsigned int Words, float (*C)[4]);     /* C: the constants of the program, 256 */

#endif
