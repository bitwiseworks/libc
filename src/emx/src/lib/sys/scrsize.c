/* sys/scrsize.c (emx+gcc) -- Copyright (c) 1992-1996 by Eberhard Mattes */

#include "libc-alias.h"
#define INCL_VIO
#define INCL_FSMACROS
#include <os2emx.h>
#include <stdlib.h>
#include <string.h>             /* memset */
#include <stdint.h>             /* uintptr_t */
#include <termios.h>            /* struct winsize (pty path) */
#include <sys/ioctl.h>          /* TIOCGWINSZ */
#include <emx/io.h>             /* __libc_FH, enmFH_Pty */
#include <os2thunk.h>
#include <emx/syscalls.h>

void _scrsize (int *dst)
{
  VIOMODEINFO vmi1, vmi2, *pvmi;
  FS_VAR();

  /* At most one of vmi1, vmi2 crosses a 64Kbyte boundary.  Use one
     which doesn't. */

  /* PTY PATH.  A pty-hosted client's terminal geometry comes from the pty's
   * winsize -- which the terminal updates on every resize -- not from the VIO
   * session.  Such a process usually has NO session at all, in which case
   * VioGetMode below leaves the struct untouched and we would hand back
   * whatever the struct held.  Prefer TIOCGWINSZ when stdout or stdin is a
   * pty; this is what lets a resizable terminal report its real size. */
  {
    int fd;
    for (fd = 1; fd >= 0; fd--)         /* stdout first, then stdin */
      {
        PLIBCFH pFH = __libc_FH (fd);
        if (pFH && pFH->pOps && pFH->pOps->enmType == enmFH_Pty)
          {
            struct winsize ws;
            memset (&ws, 0, sizeof ws);
            if (__ioctl2 (fd, TIOCGWINSZ, (int)(uintptr_t)&ws) >= 0
                && ws.ws_col > 0 && ws.ws_row > 0)
              {
                dst[0] = ws.ws_col;
                dst[1] = ws.ws_row;
                return;
              }
          }
      }
  }

  pvmi = _THUNK_PTR_STRUCT_OK (&vmi1) ? &vmi1 : &vmi2;
  pvmi->cb = sizeof (*pvmi);
  FS_SAVE_LOAD();
  VioGetMode (pvmi, 0);
  FS_RESTORE();
  dst[0] = pvmi->col;
  dst[1] = pvmi->row;
}
