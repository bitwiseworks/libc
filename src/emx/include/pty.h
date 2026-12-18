/* pty.h -- pseudo-terminal helpers (BSD libutil convention).
   Added for pseudo-terminal support in LIBC Next. */

#ifndef _PTY_H
#define _PTY_H

#include <sys/cdefs.h>
#include <sys/types.h>

struct termios;
struct winsize;

__BEGIN_DECLS
int openpty(int *__amaster, int *__aslave, char *__name,
            const struct termios *__termp, const struct winsize *__winp);
pid_t forkpty(int *__amaster, char *__name,
              const struct termios *__termp, const struct winsize *__winp);

/* openpts() -- attach to an existing pty's slave end by name from another
   process. LIBC Next extension (no /dev/pts on OS/2); the name is what
   openpty() wrote to its __name argument. Returns a slave fd or -1/errno. */
int openpts(const char *__name, int __flags);
__END_DECLS

#endif /* not _PTY_H */
