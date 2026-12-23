/*
 * t550sig.h - signals between the T550 drivers, for smooth animations.  Kernel callback objects: whoever comes first
 * makes them, and they stay until the next start; a signal that nobody listens to is lost, and that is fine.
 *
 * T550_SIG_BOOST  t550touch, t550keys, t550disp -> t550plat    Argument1 = T550_BOOST_*: full speed, now
 * T550_SIG_BEAT   t550disp -> t550touch              Argument1 = when (T550NowUs) the screen has taken a new picture
 *
 * Both come at PASSIVE_LEVEL; a listener only notes the time and wakes its own thread.
 */
#ifndef T550SIG_H
#define T550SIG_H

#define T550_SIG_BOOST      L"\\Callback\\T550Boost"
#define T550_SIG_BEAT       L"\\Callback\\T550Beat"

#define T550_BOOST_TOUCH    1       /* a finger is on the screen, or a key goes down or up */
#define T550_BOOST_PICTURE  2       /* a new picture is on its way to the panel */

/* the name has to be permanent, else it is gone as soon as ExCreateCallback returns (1.0.48) */
static __inline PCALLBACK_OBJECT T550SigOpen(_In_ PCWSTR Name)
{
    UNICODE_STRING    n;
    OBJECT_ATTRIBUTES oa;
    PCALLBACK_OBJECT  cb = NULL;

    RtlInitUnicodeString(&n, Name);
    InitializeObjectAttributes(&oa, &n, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE | OBJ_PERMANENT, NULL, NULL);
    return NT_SUCCESS(ExCreateCallback(&cb, &oa, TRUE, TRUE)) ? cb : NULL;
}

#endif /* T550SIG_H */
