/* ioctl.h (emx+gcc) */

#ifndef _SYS_IOCTL_H
#define _SYS_IOCTL_H

#if defined (__cplusplus)
extern "C" {
#endif

#include <sys/ioccom.h>
#include <sys/sockio.h>
#include <sys/filio.h>

#if !defined (TCGETA)
#define TCGETA      1
#define TCSETA      2
#define TCSETAW     3
#define TCSETAF     4
#define TCFLSH      5
#define TCSBRK      6
#define TCXONC      7
#endif

#define _TCGA       8           /* Used internally for tcgetattr() */
#define _TCSANOW    9           /* Used internally for tcsetattr() */
#define _TCSADRAIN  10          /* Used internally for tcsetattr() */
#define _TCSAFLUSH  11          /* Used internally for tcsetattr() */

#if !defined (FGETHTYPE)
#define FGETHTYPE  32
#endif

/* Window-size ioctls for pseudo-terminals (openpty). The argument is a
   struct winsize * (declared in <sys/termios.h>). Encoded with the BSD
   ioccom macros; group 't' matches historical tty ioctls. */
/* The TIOC*WINSZ encodings below take sizeof(struct winsize), so the type must be
   COMPLETE here -- a forward declaration made <sys/ioctl.h> unusable on its own
   (sizeof of an incomplete type is a hard error). In-tree callers happened to
   include <termios.h> first and so never noticed. No include cycle: sys/termios.h
   pulls in only <sys/cdefs.h>. */
#include <sys/termios.h>
#if !defined (TIOCGWINSZ)
#define TIOCGWINSZ  _IOR('t', 104, struct winsize)   /* get window size */
#define TIOCSWINSZ  _IOW('t', 103, struct winsize)   /* set window size */
#endif

/* Foreground-process-group ioctls for pseudo-terminals. The argument is a
   pid_t * naming the terminal's foreground process group, which the line
   discipline signals as a group on VINTR/VQUIT/VSUSP. tcsetpgrp() and
   tcgetpgrp() are implemented on top of these. Classic BSD numbers. */
#if !defined (TIOCGPGRP)
#define TIOCGPGRP   _IOR('t', 119, int)              /* get fg process group */
#define TIOCSPGRP   _IOW('t', 118, int)              /* set fg process group */
#endif

#if !defined (HT_FILE)
#define HT_FILE         0
#define HT_UPIPE        1
#define HT_NPIPE        2
#define HT_DEV_OTHER    3
#define HT_DEV_NUL      4
#define HT_DEV_CON      5
#define HT_DEV_CLK      7
#define HT_SOCKET       8
#define HT_ISDEV(n)     ((n) >= HT_DEV_OTHER && (n) <= HT_DEV_CLK)
#endif

#if defined (__cplusplus)
}
#endif

#endif /* not _SYS_IOCTL_H */
