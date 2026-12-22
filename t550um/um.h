/* um.h - data of the Direct3D part (t550um.dll) */
#ifndef T550_UM_H
#define T550_UM_H

typedef struct _UM_ADAPTER {
    HANDLE Runtime;
} UM_ADAPTER;

typedef struct _UM_DEVICE {
    HANDLE                 Runtime, Context;
    D3DDDI_DEVICECALLBACKS Cb;
} UM_DEVICE;

typedef struct _UM_SURFACE {            /* one picture: a mip level or a side of a cube */
    UINT   Width, Height, Depth, Rows, Pitch, Slice;    /* Rows: of blocks for compressed formats; Slice 0 = Pitch * Rows */
    UCHAR *Mem;
    BOOL   Foreign;                     /* memory of the program */
} UM_SURFACE;

typedef struct _UM_RESOURCE {
    HANDLE     Runtime;
    UINT       Format, Flags, Bits, Block, Count;
    UM_SURFACE Surf[1];
} UM_RESOURCE;

typedef struct _UM_SHADER {
    UINT Bytes;
    UINT Code[1];
} UM_SHADER;

#endif
