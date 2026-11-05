/* isatty.c (emx+gcc) -- Copyright (c) 1990-1996 by Eberhard Mattes
                      -- Copyright (c) 2003 by Knut St. Osmunden */

#include "libc-alias.h"
#include <io.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <emx/syscalls.h>

int _STD(isatty)(int handle)
{
    /*
     * Use __ioctl2 that knows how to query non-standard handles rather than
     * call isatty and osQueryHType.
     */

    int type;
    if (__ioctl2(handle, FGETHTYPE, (int)&type) == -1)
        return 0;
    if (type == HT_DEV_CON)
        return 1;

    errno = ENOTTY;
    return 0;
}
