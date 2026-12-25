/* look.h - a record of what the desktop draws (look.c) */
#ifndef T550_UM_LOOK_H
#define T550_UM_LOOK_H

#include "../common/t550look.h"

BOOL UmLooking(const UM_DEVICE *D);     /* a record is wanted now */
UINT UmLookNumber(void);
#ifdef UM_TRACE
VOID UmLookNow(void);
#endif
UINT UmLookCode(UM_DEVICE *D, const UM_SHADER *S);
VOID UmLookPic(T550_LOOK_PIC *P, const UM_RESOURCE *R, UINT Sub);
VOID UmLookPut(UM_DEVICE *D, UINT Kind, UINT Number, const VOID *Data, UINT Bytes);
VOID UmLookGrid(UM_DEVICE *D, UINT Number, UINT What, UM_RESOURCE *R, UINT Sub, const T550_BOX *Rect, UINT Most);
VOID UmLookMove(UM_DEVICE *D, UINT What, UM_RESOURCE *To, UINT ToSub, const RECT *ToRect, UM_RESOURCE *From, UINT FromSub, const RECT *FromRect, UINT Color, UINT Flags, HRESULT Result);
VOID UmLookShow(UM_DEVICE *D, const UM_RESOURCE *From, UINT Flags);

#endif
