/*
 * t550gpu.h - what the Direct3D part (t550um.dll) and the graphics driver (t550disp.sys) tell each other
 *
 * The user-mode part never sends commands of the chip: it describes jobs.  The kernel part checks each one against
 * the size of the memory it names and builds the chip's commands itself, because the Adreno 306 is used without page
 * tables: a wrong address could reach any memory of the tablet.
 */
#ifndef T550GPU_H
#define T550GPU_H

/* private data of an allocation */
#define T550_ALLOC_MAGIC    0x35354C41u
#define T550_ALLOC_OWN      0           /* of the user-mode part; other kinds: D3DKMDT_STANDARDALLOCATION_TYPE */
#define T550_ALLOC_PRIMARY  1           /* what the panel shows: stored turned */

typedef struct _T550_ALLOC_INFO {
    unsigned int       Magic, Kind;
    unsigned int       Width, Height, Pitch, Format;        /* of the first picture in it */
    unsigned long long Bytes;
} T550_ALLOC_INFO;

/* pictures always start at a multiple of 256 bytes, their lines are a multiple of 128 bytes long */
#define T550_PITCH(Bytes)   (((Bytes) + 127) & ~127u)
#define T550_SURF(Offset)   (((Offset) + 255) & ~255u)

typedef struct _T550_BOX { int Left, Top, Right, Bottom; } T550_BOX;

/* a picture of 4 bytes per pixel inside an allocation */
typedef struct _T550_PIC {
    unsigned int Index;                 /* in the allocation list of the job */
    unsigned int Offset, Pitch, Width, Height;
} T550_PIC;

/* jobs, one after the other; Size = to the next one, a multiple of 8 */
#define T550_CMD_COPY       1
#define T550_CMD_FILL       2

typedef struct _T550_CMD {
    unsigned int Kind, Size;
} T550_CMD;

typedef struct _T550_CMD_COPY_DATA {    /* stretches if the rectangles differ; the pictures must not be the same */
    T550_CMD Head;
    T550_PIC Src, Dst;
    T550_BOX SrcRect, DstRect;
} T550_CMD_COPY_DATA;

typedef struct _T550_CMD_FILL_DATA {
    T550_CMD Head;
    T550_PIC Dst;
    T550_BOX Rect;
    unsigned int Color, Reserved[2];
} T550_CMD_FILL_DATA;

typedef char T550_CMD_SIZES[(sizeof(T550_CMD_COPY_DATA) & 7) == 0 && (sizeof(T550_CMD_FILL_DATA) & 7) == 0 ? 1 : -1];

#define T550_CMDS_MAX       100         /* most jobs in one buffer */

#endif
