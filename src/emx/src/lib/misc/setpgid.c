/* setpgid.c (emx+gcc) -- Copyright (c) 1994-1995 by Eberhard Mattes */

#include "libc-alias.h"
#include <unistd.h>
#include <errno.h>
#include <sys/types.h>
#include <InnoTekLIBC/sharedpm.h>

/* The SPM has carried a per-process pgrp all along -- inherited by children on
   spawn, and already used by __libc_spmEnumProcessesByPGrp() and
   __libc_spmSigQueuePGrp() to deliver signals to a whole group. Only the setter
   was missing, so this returned ENOSYS and job control could never initialise
   (a shell reports "initialize_job_control: setpgid: Function not implemented").
   Wired to __libc_spmSetPGrp(). */

int _STD(setpgid) (pid_t pid, pid_t pgid)
{
  int rc = __libc_spmSetPGrp (pid, pgid);
  if (!rc)
    return 0;
  errno = -rc;
  return -1;
}
