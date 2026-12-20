/* als.h - CM3323 light sensor, a second virtual HID sensor of the rotation sensor driver (same I2C bus) */
#ifndef T550ALS_H
#define T550ALS_H

typedef struct _ALS {
    VHFHANDLE  Vhf;
    BOOLEAN    VhfStarted;
    PT550_LOG  Log;
    PT550_I2C  Bus;

    /* chip, worker only (the caller holds the bus mutex) */
    BOOLEAN    ChipOk;
    BOOLEAN    Active;
    ULONG      Tries, Fails, Reads, Reports;
    ULONGLONG  NextUs;
    USHORT     Rgbw[4];
    ULONG      LastSent;

    /* what Windows set and the latest value (Lock, may be taken at DISPATCH_LEVEL) */
    KSPIN_LOCK Lock;
    UCHAR      ReportingState, PowerState, SensorState;
    ULONG      IntervalMs;
    USHORT     SensPct;         /* 0.01 % */
    ULONG      CentiLux;        /* 0.01 lux */
    BOOLEAN    SendNext;
    ULONG      GetFeatures, SetFeatures, GetInputs, BadRequests;
} ALS, *PALS;

VOID AlsCreate(PALS L, PDEVICE_OBJECT Dev, PT550_LOG Log, PT550_I2C Bus);
VOID AlsDelete(PALS L);
VOID AlsReset(PALS L);                      /* before the worker starts */
VOID AlsTick(PALS L, ULONGLONG NowUs);      /* worker, bus mutex held */
VOID AlsOff(PALS L);                        /* worker stopped */
VOID AlsStatus(PALS L, T550_TEXT *T);

#endif
