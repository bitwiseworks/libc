/* getpass2.c (emx+gcc) -- Copyright (c) 1993-1994 by Kai Uwe Rommel */
/*                         Copyright (c) 1994-1995 by Eberhard Mattes */

#include "libc-alias.h"
#include <stdio.h>
#include <stdlib.h>
#include <conio.h>
#include <unistd.h>
#include <pwd.h>
#include <termios.h>
#include <emx/io.h>             /* __libc_FH, enmFH_Pty */

char *_getpass2 (const char *prompt, int kbd)
{
  static char pbuf[_PASSWORD_LEN+1];
  int c, i;
  int restore = 0;
  struct termios tio_old, tio;
  PLIBCFH pFH;
  int fd = 0;

  /* On a pseudo-terminal, echo belongs to the pty's line discipline, not to
     the keyboard read below (getch() does not echo, but the pty already has
     by the time the character is read). Turn ECHO off for the duration, as
     POSIX getpass() does, or the password appears on the screen. getch()
     reads the first pty slave on fd 0, 1 or 2 (sys/__read_kbd.c), so that is
     the fd whose echo is turned off; fgetc(stdin) reads fd 0. */
  if (kbd)
    for (fd = 0; fd <= 2; fd++)
      {
        unsigned id;
        int fMaster;
        if (__libc_ptyPackInfo (__libc_FH (fd), &id, &fMaster) == 0
            && !fMaster)
          break;
      }
  pFH = fd <= 2 ? __libc_FH (fd) : NULL;
  if (pFH && pFH->pOps && pFH->pOps->enmType == enmFH_Pty
      && tcgetattr (fd, &tio_old) == 0)
    {
      tio = tio_old;
      tio.c_lflag &= ~(ECHO | ECHONL);
      if (tcsetattr (fd, TCSAFLUSH, &tio) == 0)
        restore = 1;
    }

  fputs (prompt, stderr);
  fflush (stderr);
  i = 0;
  for (;;)
    {
      c = (kbd ? getch () : fgetc (stdin));
      if (c == EOF || c == '\r' || c == '\n')
        break;         /* EOF: end of input (or error) ends the password */
      if (c == '\b' || c == 127)
        {
          if (i > 0) --i;
        }
      else if (c == 0x15 || c == 0x1b)
        i = 0;
      else if (i < sizeof (pbuf)-1)
        pbuf[i++] = (char)c;
    }
  pbuf[i] = 0;
  if (restore)
    tcsetattr (fd, TCSAFLUSH, &tio_old);
  fputs ("\r\n", stderr);
  fflush (stderr);
  return pbuf;
}
