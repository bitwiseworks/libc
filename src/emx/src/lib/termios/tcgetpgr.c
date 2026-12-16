/* tcgetpgr.c (emx+gcc) -- Copyright (c) 1994-1995 by Eberhard Mattes */

#include "libc-alias.h"
#include <unistd.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/ioctl.h>

/* Query the terminal's foreground process group -- see tcsetpgrp(). */

pid_t _STD(tcgetpgrp) (int fd)
{
  pid_t pgrp = 0;
  if (ioctl (fd, TIOCGPGRP, &pgrp) != 0)
    return -1;
  return pgrp;
}
