/* sys/read_kbd.c (emx+gcc) -- Copyright (c) 1993-1996 by Eberhard Mattes */

#include "libc-alias.h"
#define INCL_DOSFILEMGR
#define INCL_KBD
#define INCL_FSMACROS
#include <os2emx.h>
#include <emx/syscalls.h>
#include <sys/select.h>         /* fd_set (pty poll path) */
#include <sys/time.h>           /* struct timeval */
#include <errno.h>              /* errno (EINTR vs EOF disambiguation) */
#include <emx/io.h>             /* __libc_FH, enmFH_Pty */
#include "syscalls.h"

static KBDINFO info;
static KBDKEYINFO key;

int __read_kbd (int echo, int wait, int sig)
{
  USHORT info_rc, rc;
  USHORT info_mask;
  ULONG n;
  int ret;
  char c;
  static int more = -1;
  FS_VAR();

  if (more >= 0)
    {
      ret = more;
      more = -1;
      return ret;
    }
  /* PTY PATH.  Console input here normally goes to the OS/2 keyboard subsystem
   * (KbdCharIn, below), which knows nothing about a pseudo-terminal.  Interactive
   * LIBC clients -- the OS/2 readline port among them -- get their keystrokes
   * through _read_kbd() rather than read()ing the tty fd, so on a pty they would
   * receive NOTHING; and because such a process has no VIO session, KbdCharIn
   * returns immediately instead of waiting, so the caller busy-loops at 100% CPU.  On a pty (see below),
   * take the character from the pty instead.  This makes the whole class of
   * console clients work on a pty, not just one program.
   *
   * The keyboard is the controlling terminal, not necessarily stdin: a pager
   * reads its data from stdin and its keys from the terminal (`seq 1 300 | less`,
   * where less reads keys with getch()).  So use the first pty slave on fd 0, 1
   * or 2 -- the same rule as open("/dev/tty") (__libc_ptyOpenControllingTty).
   *
   * Echo is deliberately NOT done here: the pty's line discipline owns echo (it
   * echoes on the master write when termios ECHO is set), so echoing again would
   * double every character. */
  {
    int fdKbd;
    for (fdKbd = 0; fdKbd <= 2; fdKbd++)
      {
        unsigned id;
        int fMaster;
        if (__libc_ptyPackInfo (__libc_FH (fdKbd), &id, &fMaster) == 0
            && !fMaster)
          break;
      }
    if (fdKbd <= 2)
      {
        unsigned char ch;
        if (!wait)
          {
            struct fd_set rfds;
            struct timeval tv;
            FD_ZERO (&rfds);
            FD_SET (fdKbd, &rfds);
            tv.tv_sec = 0;
            tv.tv_usec = 0;
            if (__select (fdKbd + 1, &rfds, NULL, NULL, &tv) <= 0)
              return -1;                /* no key available right now */
          }
        {
          int n = __read (fdKbd, &ch, 1);
          if (n == 1)
            return (int)ch;
          /* _read_kbd collapses EOF and error into -1. Disambiguate via errno
           * so a caller (readline's rl_getc) can tell a SIGNAL-interrupted read
           * (errno==EINTR, e.g. SIGWINCH on a window resize -- must NOT be
           * treated as end-of-input) from a genuine EOF/close. __read leaves
           * errno set on n<0 (EINTR/EIO/...); force a clean errno on n==0 so a
           * stale EINTR from an earlier call can't masquerade as a signal. */
          if (n == 0)
            errno = 0;
          return -1;
        }
      }
  }

  FS_SAVE_LOAD();
  info_mask = 0;                /* Keep the compiler happy */
  info.cb = sizeof (info);
  info_rc = KbdGetStatus (&info, 0);
  if (info_rc == 0)
    {
      info_mask = info.fsMask;
      info.fsMask &= ~0x7f;
      if (sig)
        info.fsMask |= KEYBOARD_ASCII_MODE;
      else
        info.fsMask |= KEYBOARD_BINARY_MODE;
      info.cb = sizeof (info);
      KbdSetStatus (&info, 0);
    }

again:
  rc = KbdCharIn (&key, (wait ? IO_WAIT : IO_NOWAIT), 0);
  if (rc != 0)
    ret = -1;
  else if (!(key.fbStatus & KBDTRF_FINAL_CHAR_IN))
    {
      if (wait)
        goto again;
      ret = -1;
    }
  else if ((key.chChar == 0 || key.chChar == 0xe0)
           && key.fbStatus & KBDTRF_EXTENDED_CODE)
    {
      more = key.chScan;
      ret = 0;
    }
  else
    {
      ret = key.chChar;
      if (echo)
        {
          c = (char)ret;
          DosWrite (1, &c, 1, &n);
        }
    }

  if (info_rc == 0)
    {
      info.cb = sizeof (info);
      info.fsMask = info_mask;
      KbdSetStatus (&info, 0);
    }

  FS_RESTORE();
  return ret;
}
