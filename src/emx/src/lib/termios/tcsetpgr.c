/* tcsetpgr.c (emx+gcc) -- Copyright (c) 1994-1995 by Eberhard Mattes */

#include "libc-alias.h"
#include <unistd.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/ioctl.h>

/* Set the terminal's foreground process group. Dispatches through ioctl() so a
   file-handle backend that models a terminal (e.g. a pty) can service it; a
   handle with no such backend fails, as it should for a non-tty. */

int _STD(tcsetpgrp) (int fd, pid_t pgrp)
{
  return ioctl (fd, TIOCSPGRP, &pgrp);
}
