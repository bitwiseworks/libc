#include "libc-alias.h"
#include <stdlib.h>
#include <errno.h>
#include <emx/syscalls.h>
#include <emx/io.h>             /* __libc_ptyTTYName */

/* Return 0 (name in buf) on success, non-zero on failure -- io/ttyname.c returns
 * the buffer iff this returns 0, else NULL. A pty slave/master fd now has a
 * name (the one openpty() handed out). A physical OS/2 console fd has no Unix tty
 * name, so leave it unnamed (NULL) rather than return the old uninitialised
 * "ttyname() not implemented" garbage. */
int __ttyname (int handle, char *buf, size_t buf_size)
{
  if (buf_size)
    buf[0] = '\0';
  if (__libc_ptyTTYName (handle, buf, buf_size) == 0)
    return 0;
  errno = ENOTTY;
  return -1;
}
