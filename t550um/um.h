/* um.h - data of the Direct3D part (t550um.dll) */
#ifndef T550_UM_H
#define T550_UM_H

typedef struct _UM_ADAPTER {
    HANDLE Runtime;
} UM_ADAPTER;

typedef struct _UM_SURFACE {            /* one picture: a mip level or a side of a cube */
    UINT   Width, Height, Depth, Rows, Pitch, Slice;    /* Rows: of blocks for compressed formats; Slice 0 = Pitch * Rows */
    UINT   Offset;                      /* inside the allocation */
    UCHAR *Mem;                         /* in ordinary memory instead */
} UM_SURFACE;

typedef struct _UM_RESOURCE {
    HANDLE        Runtime;
    UINT          Format, Flags, Bits, Block, Count;
    D3DKMT_HANDLE Alloc;                /* graphics memory; 0 = every surface has its Mem */
    UINT          Bytes;
    BOOL          Opened;               /* made by somebody else */
    UCHAR        *Own;                  /* memory of ours behind Mem */
    UINT          Locks;                /* how often it is locked now */
    UCHAR        *Map;                  /* where, while it is */
    UM_SURFACE    Surf[1];
} UM_RESOURCE;

typedef struct _UM_SHADER {
    UINT Bytes;
    UINT Code[1];
} UM_SHADER;

typedef struct _UM_DEVICE {
    HANDLE                    Runtime, Context;
    D3DDDI_DEVICECALLBACKS    Cb;
    /* the buffer being filled */
    UCHAR                    *Cmd;
    UINT                      CmdSize, CmdUsed, Cmds;
    D3DDDI_ALLOCATIONLIST    *List;
    UINT                      ListSize, ListUsed;
    D3DDDI_PATCHLOCATIONLIST *Patch;
    UINT                      PatchSize;
    /* state */
    UM_RESOURCE              *Target;
    UINT                      TargetSub;
    D3DDDIARG_VIEWPORTINFO    View;
} UM_DEVICE;

#endif
