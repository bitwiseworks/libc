/* $Id$ */
/** @file
 *
 * LIBC SYS - Pseudo-terminal (pty) support.
 *
 * The pty is modelled as a shared-memory "tty object" (the way a kernel models a
 * tty): one named DosAllocSharedMem block holds the termios + winsize + two ring
 * queues (input: master->slave cooked bytes; output: slave->master program output
 * and input echo) + open-state flags, protected by a named mutex, with two named
 * event semaphores for blocking readers.  The line discipline runs inline under
 * the lock, so echo can be injected into the output queue the instant the master
 * writes (a real middleman, unlike two half-duplex pipes).
 *
 * Copyright (c) 2026 phaelonimaire.
 *
 *
 * This file is part of InnoTek LIBC.
 *
 * InnoTek LIBC is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * InnoTek LIBC is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with InnoTek LIBC; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 *
 */


/*******************************************************************************
*   Header Files                                                               *
*******************************************************************************/
#include "libc-alias.h"
#define INCL_BASE
#define INCL_DOSFILEMGR
#define INCL_DOSMEMMGR
#define INCL_DOSSEMAPHORES
#define INCL_DOSERRORS
#define INCL_FSMACROS
#include <os2emx.h>
#include <string.h>
#include <stdio.h>         /* snprintf */
#include <errno.h>
#include <signal.h>        /* kill, SIGINT/SIGQUIT/SIGTSTP */
#include <unistd.h>
#include <termios.h>       /* struct termios, struct winsize                 */
#include <sys/ioctl.h>     /* _TCGA/_TCSA*, FGETHTYPE, HT_DEV_CON, TIOC*WINSZ */
#include <sys/fcntl.h>
#include <sys/select.h>    /* struct fd_set, FD_ISSET/FD_SET/FD_CLR          */
#include <pty.h>           /* openpty prototype (aliased -> _std_openpty)    */
#include <emx/io.h>
#include <386/builtin.h>   /* __atomic_cmpxchg32 (pty_mtx_replace)           */
#define __LIBC_LOG_GROUP __LIBC_LOG_GRP_BACK_IO
#include <InnoTekLIBC/logstrict.h>
#include <InnoTekLIBC/libc.h>
#include <InnoTekLIBC/errno.h>     /* __libc_native2errno */
#include <InnoTekLIBC/backend.h>   /* __libc_Back_ioFileControlStandard */


/*******************************************************************************
*   Defined Constants And Macros                                               *
*******************************************************************************/
/** Ring-buffer capacity (power of two so head/tail wrap with a mask). One slot
 * is always left empty to distinguish full from empty. */
/* 16K rings: with flow control a full ring costs one DosSleep (rounded up
 * to the next clock tick) per refill, so ring size bounds bulk throughput.
 * Both ends are always the same DLL (the system libc), so the shared struct layout is
 * private to it. Must stay a power of two. */
#define PTY_QBUF        16384u
#define PTY_QMASK       (PTY_QBUF - 1u)
#define PTY_EOFQ        32u         /* pending EOF markers kept; more are dropped */

/** True when byte @a c is control character @a idx of @a sh's termios; a
 * c_cc[] entry set to _POSIX_VDISABLE matches nothing. */
#define PTY_CC(sh, idx, c) \
    ((sh)->tios.c_cc[idx] != _POSIX_VDISABLE && (c) == (sh)->tios.c_cc[idx])

/** Magic stamped at the head of the shared tty object. A process that maps a
 * segment by name must NOT trust the name alone (EMX's xf86sup probed a DRVID
 * magic + struct length before believing a device was a pty); we validate
 * magic + size before binding. */
#define PTY_SHARED_MAGIC 0x30595450u    /* "PTY0" */


/*******************************************************************************
*   Structures and Typedefs                                                    *
*******************************************************************************/
/** The shared tty object, mapped by both ends (and by the spawned shell, which
 * obtains it via DosGetNamedSharedMem by name). */
typedef struct __libc_PtyShared
{
    volatile ULONG      magic;              /* PTY_SHARED_MAGIC (validate first)  */
    volatile ULONG      cb;                 /* sizeof(*this) at creation (version) */
    struct termios      tios;               /* line-discipline settings          */
    struct winsize      ws;                 /* window size                        */
    volatile pid_t      fg_pgrp;            /* foreground process GROUP: ISIG and
                                             * SIGWINCH target (0 = unclaimed).
                                             * Set by TIOCSPGRP (tcsetpgrp);
                                             * delivery is kill(-fg_pgrp,...) so a
                                             * whole pipeline gets the signal, not
                                             * one pid. The no-job-control OS/2
                                             * bash claims its own pgrp once at
                                             * startup, and children inherit that
                                             * group -- so ^C reaches them all.   */
    volatile ULONG      fInited;
    volatile unsigned   id;                 /* name-base id: a process that maps  */
                                            /* this object by name derives the    */
                                            /* mutex/event-sem names from it       */

    /* Input queue: cooked bytes flowing master-write -> slave-read. */
    volatile unsigned   in_head, in_tail;
    unsigned char       in_buf[PTY_QBUF];

    /* Output queue: bytes flowing slave-write + master-echo -> master-read. */
    volatile unsigned   out_head, out_tail;
    unsigned char       out_buf[PTY_QBUF];

    /* Canonical-mode line assembly (not yet delivered to the input queue). */
    volatile unsigned   canon_len;
    unsigned char       canon_buf[PTY_QBUF];

    /* Endpoint open-state, for EOF: a reader returns EOF when its source end is
     * closed and its queue has drained. */
    volatile ULONG      master_open;
    volatile ULONG      slave_open;

    /* Canonical-mode EOF markers: VEOF typed at the start of a line must make
     * the slave's next read() return 0. A 0-byte "line" cannot be represented
     * by the input ring itself, so each one is recorded as the in_buf position
     * it sits at; the reader stops in front of the oldest marker and consumes
     * it as a 0-byte read. Discarded with the queue (INTR/QUIT/SUSP) and when
     * ICANON is turned off. */
    volatile unsigned   eof_cnt;
    unsigned            eof_pos[PTY_EOFQ];
    /* 1 = the marker ends a line VEOF delivered ("abc^D"): a read stops in
     * front of it and it is then dropped, not turned into a 0-byte read. */
    unsigned char       eof_delim[PTY_EOFQ];

    /* posix_openpt() creates the master alone. Until the first slave fd is
     * opened (fSlaveSeen) the master is not hung up: its reads wait and its
     * writes queue, instead of reporting EOF/EIO. fLocked is the grantpt/
     * unlockpt lock: while set, the slave cannot be opened by name. */
    volatile ULONG      fSlaveSeen;
    volatile ULONG      fLocked;

    /* Generation of the live mutex. A process that dies holding the mutex
     * leaves it owner-died for good, and every request on it then returns
     * ERROR_SEM_OWNER_DIED without ownership; pty_lock moves to a new mutex
     * named for the next generation, and the process that creates it
     * advances this so later opens use it (pty_mtx_name). */
    volatile ULONG      mtx_gen;
} __libc_PtyShared;

/** Per-fd pty handle (allocated over-sized via __libc_FHAllocate; the backend
 * fields ride after the __LIBC_FH core, like LIBCSOCKETFH). */
typedef struct __libc_PtyFH
{
    LIBCFH              core;               /* pOps=&gPtyOps, fFlags carries F_DEV */
    __libc_PtyShared   *pShared;            /* the shared tty object              */
    HMTX                hmtx;               /* guards pShared                     */
    HEV                 hevIn;              /* posted when the input queue grows  */
    HEV                 hevOut;             /* posted when the output queue grows */
    int                 fMaster;            /* 1 = master end, 0 = slave end      */
    unsigned            mtx_gen;            /* generation of hmtx (see the shared
                                             * mtx_gen)                           */
    unsigned            id;                 /* name-base id, CACHED here on purpose:
                                             * a forked child must rebuild the object
                                             * names WITHOUT dereferencing pShared,
                                             * which is not mapped in it yet.      */
    volatile int        fCancelRead;        /* set by __libc_ptyCancelRead: a read
                                             * on THIS fd returns 0 (EOF) at once */
} __libc_PtyFH, *PLIBCPTYFH;


/*******************************************************************************
*   Internal Functions                                                         *
*******************************************************************************/
static int ptyClose(__LIBC_PFH pFH, int fh);
static int ptyRead(__LIBC_PFH pFH, int fh, void *pvBuf, size_t cbRead, size_t *pcbRead);
static int ptyWrite(__LIBC_PFH pFH, int fh, const void *pvBuf, size_t cbWrite, size_t *pcbWritten);
static int ptyDuplicate(__LIBC_PFH pFH, int fh, int *pfhNew);
static int ptyFileControl(__LIBC_PFH pFH, int fh, int iRequest, int iArg, int *prc);
static int ptyIOControl(__LIBC_PFH pFH, int fh, int iIOControl, int iArg, int *prc);
static int ptySelect(int cFHs, struct fd_set *pRead, struct fd_set *pWrite, struct fd_set *pExcept, struct timeval *tv, int *prc);
static int ptyForkChild(__LIBC_PFH pFH, int fh, __LIBC_PFORKHANDLE pForkHandle, __LIBC_FORKOP enmOperation);
static int ptyOpenByName(const char *pszName, unsigned fFlags, int fMaster, int fhWanted, int *pfh);


/*******************************************************************************
*   Global Variables                                                           *
*******************************************************************************/
/** Pseudo-terminal file-handle operations (io.h:393, positional). */
static const __LIBC_FHOPS gPtyOps =
{
    enmFH_Pty,          /* enmType                                           */
    ptyClose,
    ptyRead,
    ptyWrite,
    ptyDuplicate,
    ptyFileControl,
    ptyIOControl,
    ptySelect,
    NULL,               /* pfnForkParent -- none (spawn inherit uses the pack  */
                        /* path __libc_fhInheritPack, not the atfork hook)      */
    ptyForkChild
};

/** Monotonic id for unique shmem/sem names (combined with the pid). */
static volatile unsigned    gcPtyId = 0;


/*******************************************************************************
*   Ring-buffer helpers (caller holds the mutex)                               *
*******************************************************************************/
static inline unsigned rb_count(unsigned head, unsigned tail)
{
    return (tail - head) & PTY_QMASK;
}

static inline int rb_full(unsigned head, unsigned tail)
{
    return rb_count(head, tail) >= (int)PTY_QMASK;
}

/** Push one byte onto a ring; drops the byte if full (a full tty queue drops,
 * it does not block the writer here). Returns 1 if stored. */
static int rb_push(unsigned char *buf, volatile unsigned *tail, unsigned head, unsigned char c)
{
    if (rb_full(head, *tail))
        return 0;
    buf[*tail] = c;
    *tail = (*tail + 1) & PTY_QMASK;
    return 1;
}

/** Free slots in a ring (capacity is PTY_QMASK, one slot is sacrificed). */
static inline unsigned rb_space(unsigned head, unsigned tail)
{
    return PTY_QMASK - (unsigned)rb_count(head, tail);
}

/** Pop one byte from a ring. Returns 1 if a byte was produced. */
static int rb_pop(const unsigned char *buf, volatile unsigned *head, unsigned tail, unsigned char *pc)
{
    if (((tail - *head) & PTY_QMASK) == 0)
        return 0;
    *pc = buf[*head];
    *head = (*head + 1) & PTY_QMASK;
    return 1;
}


/*******************************************************************************
*   Locking + wakeup                                                           *
*******************************************************************************/
/** Name of generation @a gen of a pty's mutex. Generation 0 is the name the
 * pty was created with. */
static void pty_mtx_name(char *psz, size_t cb, unsigned id, unsigned gen)
{
    if (gen)
        snprintf(psz, cb, "\\SEM32\\LIBCPTY\\%08x.m%x", id, gen);
    else
        snprintf(psz, cb, "\\SEM32\\LIBCPTY\\%08x.m", id);
}

#define PTY_MTX_RECOVER_MAX 8   /* generations tried in one pty_lock call */

/** Move @a p off the owner-died mutex @a hDead: create the next generation's
 * mutex, or open it if another process already has (DosCreateMutexSem returns
 * ERROR_DUPLICATE_NAME for a name that exists). An open that returns
 * ERROR_SEM_OWNER_DIED still opens the handle: that generation is dead too, so
 * close it and try the next. Never goes back to an older generation than the
 * shared one. Threads sharing the fd: the new handle is installed only if
 * p->hmtx is still @a hDead (compare-and-swap); a thread that loses closes its
 * own handle and uses the one installed. @returns 0, or -1 keeping the old
 * handle. */
static int pty_mtx_replace(PLIBCPTYFH p, HMTX hDead)
{
    __libc_PtyShared *sh = p->pShared;
    unsigned gen = p->mtx_gen + 1;
    unsigned cTries = 0;
    char     szMtx[64];
    HMTX     hmtx;
    ULONG    rc;
    if (p->hmtx != hDead)
        return 0;                       /* another thread already moved this fd */
    if (sh->mtx_gen > gen)
        gen = sh->mtx_gen;
    {
        FS_VAR_SAVE_LOAD();
        for (;; gen++)
        {
            pty_mtx_name(szMtx, sizeof szMtx, p->id, gen);
            hmtx = NULLHANDLE;
            rc = DosCreateMutexSem((PSZ)szMtx, &hmtx, 0, FALSE);
            if (rc == NO_ERROR)
            {
                if (sh->mtx_gen < gen)
                    sh->mtx_gen = gen;
            }
            else if (rc == ERROR_DUPLICATE_NAME)
            {
                rc = DosOpenMutexSem((PSZ)szMtx, &hmtx);
                if (rc == ERROR_SEM_OWNER_DIED)
                    DosCloseMutexSem(hmtx);
            }
            if (rc != ERROR_SEM_OWNER_DIED || ++cTries >= PTY_MTX_RECOVER_MAX)
                break;
        }
        if (rc == NO_ERROR)
        {
            if (__atomic_cmpxchg32((volatile uint32_t *)&p->hmtx, hmtx, hDead))
            {
                p->mtx_gen = gen;
                DosCloseMutexSem(hDead);
            }
            else
                DosCloseMutexSem(hmtx);
        }
        FS_RESTORE();
    }
    return rc == NO_ERROR ? 0 : -1;
}

/** Bring the shared object back into range after its mutex holder died part
 * way through an update. Idempotent: every process that recovers runs it. */
static void pty_repair(__libc_PtyShared *sh)
{
    sh->in_head  &= PTY_QMASK;
    sh->in_tail  &= PTY_QMASK;
    sh->out_head &= PTY_QMASK;
    sh->out_tail &= PTY_QMASK;
    if (sh->canon_len > PTY_QMASK)
        sh->canon_len = PTY_QMASK;
    if (sh->eof_cnt > PTY_EOFQ)
        sh->eof_cnt = PTY_EOFQ;
}

static void pty_lock(PLIBCPTYFH p)
{
    ULONG    rc;
    HMTX     hUsed;
    unsigned cRecover = 0;
    /* Retry on ERROR_INTERRUPT: a signal delivered to a thread blocked here makes
     * DosRequestMutexSem return WITHOUT the mutex. Ignoring that rc meant every
     * ring mutation after it ran unsynchronised across processes -- a reader could
     * advance sh->out_head (in SHARED memory) past bytes it never copied and return
     * only the tail of a message.
     * ERROR_SEM_OWNER_DIED: the holder died; the request did not take the mutex,
     * and no later one ever will. Move to the next generation (pty_mtx_replace)
     * and request that instead. A request that failed on a handle another
     * thread of this fd has since replaced is retried on the current one. */
    for (;;)
    {
        FS_VAR_SAVE_LOAD();
        hUsed = p->hmtx;
        do
            rc = DosRequestMutexSem(hUsed, SEM_INDEFINITE_WAIT);
        while (rc == ERROR_INTERRUPT);
        FS_RESTORE();
        if (rc == NO_ERROR)
            break;
        if (++cRecover > PTY_MTX_RECOVER_MAX)
            break;
        if (p->hmtx != hUsed)
            continue;
        if (rc != ERROR_SEM_OWNER_DIED || pty_mtx_replace(p, hUsed) != 0)
            break;
    }
    if (cRecover && rc == NO_ERROR)
        pty_repair(p->pShared);
}

static void pty_unlock(PLIBCPTYFH p)
{
    FS_VAR_SAVE_LOAD();
    DosReleaseMutexSem(p->hmtx);
    FS_RESTORE();
}

static void pty_post(HEV hev)
{
    FS_VAR_SAVE_LOAD();
    DosPostEventSem(hev);
    FS_RESTORE();
}

/* OS/2 returns this from a blocking sem wait when a signal (e.g. a cooperative
 * DosKillProcess or Ctrl-C, delivered via DosFlagProcess) pokes the thread. */
#ifndef ERROR_INTERRUPT
#define ERROR_INTERRUPT 95
#endif
#ifndef ERROR_TIMEOUT
#define ERROR_TIMEOUT 640
#endif
#ifndef DC_SEM_SHARED
#define DC_SEM_SHARED 0x01      /* shared muxwait (bsedos.h) -- holds named sems */
#endif
/* FIONREAD comes from <sys/filio.h> (via <sys/ioctl.h>); this fallback repeats
 * the SAME encoding so the request codes match what ioctl() dispatches. */
#ifndef FIONREAD
#define FIONREAD    _IOR('f', 127, int)
#endif

/** Reset a wakeup sem to its non-signalled level. The caller MUST call this
 * BEFORE it drains+checks the queue: a reset that runs after observing
 * the queue empty can erase a post that raced the check, losing the wakeup.
 * Resetting first is safe -- readiness lives in the ring queue, not in the sem,
 * so a post that arrives after the reset re-signals it and the following wait
 * returns at once. */
static void pty_wait_reset(HEV hev)
{
    ULONG cPost = 0;
    FS_VAR_SAVE_LOAD();
    DosResetEventSem(hev, &cPost);
    FS_RESTORE();
}

/** Block until the wakeup sem is posted or @a cMillies elapses; return the
 * DosWaitEventSem rc so the caller can tell a normal data wake (NO_ERROR) from
 * ERROR_INTERRUPT (a signal poked us -- the reader must bail with -EINTR, not
 * silently re-loop, or a cooperative kill / Ctrl-C on a blocked reader never
 * takes effect) and ERROR_TIMEOUT (slice expired -- re-check the queue).
 * The wait must be BOUNDED. The reset-then-check idiom is only safe with
 * one waiter per sem; with two slave fds (our /dev/tty hook creates one) the
 * second waiter's pty_wait_reset erases the post the first is about to wait
 * on, and an indefinite wait then blocks forever on data that is already
 * queued. A bounded slice turns that lost wakeup into <=40ms of latency, the
 * same recovery ptySelect's poll-muxwait loop uses. Does NOT reset -- that
 * already happened in pty_wait_reset before the queue check. */
static ULONG pty_wait(HEV hev, ULONG cMillies)
{
    ULONG rc;
    FS_VAR_SAVE_LOAD();
    rc = DosWaitEventSem(hev, cMillies);
    FS_RESTORE();
    return rc;
}

/** Bounded sleep used by a writer waiting for the reader to drain a full
 * ring. A plain sleep (not a sem wait) on purpose: the direction's event sem is
 * posted by WRITERS when data arrives, so a writer waiting on it would wake on
 * its own posts and spin. Drain has no sem; polling a ~scheduler-tick slice is
 * deadlock-free and costs at most one tick per PTY_QMASK bytes of bulk output. */
static void pty_msleep(ULONG cMillies)
{
    FS_VAR_SAVE_LOAD();
    DosSleep(cMillies);
    FS_RESTORE();
}

/** Milliseconds from the system's QSV_MS_COUNT counter, for measuring
 * elapsed time (wraps; subtract two readings as ULONG). */
static ULONG pty_ms_now(void)
{
    ULONG ul = 0;
    FS_VAR_SAVE_LOAD();
    DosQuerySysInfo(QSV_MS_COUNT, QSV_MS_COUNT, &ul, sizeof(ul));
    FS_RESTORE();
    return ul;
}


/** Read-readiness of one pty end, from level state only (never blocks): true
 * when a read would not block -- data is queued, or the source end has closed
 * so the read returns EOF at once. Does not hold the lock on entry. */
static int pty_read_ready(PLIBCPTYFH p)
{
    __libc_PtyShared *sh = p->pShared;
    int ready;
    if (!sh)
        return 1;               /* broken/closed -> ready, let read() reap it */
    pty_lock(p);
    if (p->fMaster)
        ready = rb_count(sh->out_head, sh->out_tail) != 0 || (sh->fSlaveSeen && !sh->slave_open);
    else
        ready = rb_count(sh->in_head, sh->in_tail) != 0 || sh->eof_cnt
             || !sh->master_open;
    pty_unlock(p);
    return ready;
}

/** Write-readiness of one pty end: true when a write of at least one
 * byte would not block. Writes flow-control, so this must not simply
 * answer "always ready".
 * The slave needs 2 slots (worst case: NL under OPOST+ONLCR); a closed far
 * end is "ready" so the write can return its error promptly. */
static int pty_write_ready(PLIBCPTYFH p)
{
    __libc_PtyShared *sh = p->pShared;
    int ready;
    if (!sh)
        return 1;
    pty_lock(p);
    if (p->fMaster)
        ready = rb_space(sh->in_head, sh->in_tail) >= 1 || (sh->fSlaveSeen && !sh->slave_open);
    else
        ready = rb_space(sh->out_head, sh->out_tail) >= 2 || !sh->master_open;
    pty_unlock(p);
    return ready;
}


/*******************************************************************************
*   Line discipline                                                            *
*******************************************************************************/
/** Emit one output byte (echo or program output) with output post-processing.
 * NL->CR-NL expansion requires BOTH OPOST and ONLCR, per termios; keying
 * it off OPOST alone would corrupt output for OPOST-without-ONLCR users. Caller
 * holds the lock; posts hevOut for a blocked master reader. */
static void disc_out(__libc_PtyShared *sh, unsigned char c)
{
    if ((sh->tios.c_oflag & OPOST) && (sh->tios.c_oflag & ONLCR) && c == '\n')
        rb_push(sh->out_buf, &sh->out_tail, sh->out_head, '\r');
    rb_push(sh->out_buf, &sh->out_tail, sh->out_head, c);
}

/** Echo one input byte back to the master (used in canonical/ECHO mode). Control
 * chars other than \n/\t are shown as ^X. Caller holds the lock. Echo is
 * best-effort (a real tty drops echo under output pressure too), but the ^X
 * PAIR is all-or-nothing: pushing '^' and then failing on the letter left a
 * stray caret in the stream. */
static void disc_echo(__libc_PtyShared *sh, unsigned char c)
{
    if (c == '\n' || c == '\t')
        disc_out(sh, c);
    else if (c < 0x20)
    {
        if (rb_space(sh->out_head, sh->out_tail) < 2)
            return;
        rb_push(sh->out_buf, &sh->out_tail, sh->out_head, '^');
        rb_push(sh->out_buf, &sh->out_tail, sh->out_head, (unsigned char)(c + '@'));
    }
    else
        rb_push(sh->out_buf, &sh->out_tail, sh->out_head, c);
}

/** Erase the last char of the canonical line, echoing "\b \b" if ECHO. */
static void disc_erase(__libc_PtyShared *sh)
{
    if (sh->canon_len == 0)
        return;
    sh->canon_len--;
    if (sh->tios.c_lflag & ECHO)
    {
        rb_push(sh->out_buf, &sh->out_tail, sh->out_head, '\b');
        rb_push(sh->out_buf, &sh->out_tail, sh->out_head, ' ');
        rb_push(sh->out_buf, &sh->out_tail, sh->out_head, '\b');
    }
}

/** Flush the assembled canonical line into the input queue.
 * Callers must reserve rb_space(in) >= canon_len (+1 for a trailing NL
 * they append) BEFORE consuming the flush-triggering byte, so these pushes
 * cannot fail; ptyWrite's canonical branch flow-controls when space is short.
 * Bytes beyond canon_buf capacity are still discarded while ASSEMBLING the
 * line - that is the MAX_CANON overlong-line rule, not a defect. */
static void disc_flush_line(__libc_PtyShared *sh)
{
    unsigned i;
    for (i = 0; i < sh->canon_len; i++)
        rb_push(sh->in_buf, &sh->in_tail, sh->in_head, sh->canon_buf[i]);
    sh->canon_len = 0;
}

/** Drop the oldest EOF marker. */
static void eofq_pop(__libc_PtyShared *sh)
{
    unsigned i;
    for (i = 1; i < sh->eof_cnt; i++)
    {
        sh->eof_pos[i - 1]   = sh->eof_pos[i];
        sh->eof_delim[i - 1] = sh->eof_delim[i];
    }
    sh->eof_cnt--;
}

/** Drop line-end markers the reader has reached: they only stop a read. */
static void eofq_skip_delim(__libc_PtyShared *sh)
{
    while (sh->eof_cnt && sh->eof_delim[0] && sh->eof_pos[0] == sh->in_head)
        eofq_pop(sh);
}

/** Outside ICANON, canon_buf holds only the unread tail of a line that was
 * still being assembled when ICANON was turned off. Move as much of it
 * as fits into the input ring, keeping the rest, in order, at the front of
 * canon_buf; never drop it. Returns the number of bytes moved. Every path
 * that adds to or reads from the ring in raw mode calls this first/after, so
 * the leftover always reaches the reader ahead of later input. */
static unsigned canon_drain(__libc_PtyShared *sh)
{
    unsigned moved = 0;
    while (moved < sh->canon_len
           && rb_push(sh->in_buf, &sh->in_tail, sh->in_head, sh->canon_buf[moved]))
        moved++;
    if (moved)
    {
        memmove(sh->canon_buf, sh->canon_buf + moved, sh->canon_len - moved);
        sh->canon_len -= moved;
    }
    return moved;
}


/*******************************************************************************
*   Operations                                                                 *
*******************************************************************************/

static int ptyClose(__LIBC_PFH pFH, int fh)
{
    PLIBCPTYFH pPty = (PLIBCPTYFH)pFH;
    LIBCLOG_ENTER("pFH=%p fh=%d fMaster=%d\n", (void *)pFH, fh, pPty->fMaster);
    if (pPty->pShared)
    {
        pty_lock(pPty);
        /* Reference counts (see ptyAllocEnd): drop this fd's reference to its
         * end; the far end sees EOF only when this reaches 0. */
        if (pPty->fMaster) { if (pPty->pShared->master_open) pPty->pShared->master_open--; }
        else               { if (pPty->pShared->slave_open)  pPty->pShared->slave_open--; }
        pty_unlock(pPty);
        /* wake any reader blocked on the far end so it can re-check / see EOF */
        pty_post(pPty->hevIn);
        pty_post(pPty->hevOut);
    }
    FS_VAR_SAVE_LOAD();
    if (pPty->hevIn  != NULLHANDLE) DosCloseEventSem(pPty->hevIn);
    if (pPty->hevOut != NULLHANDLE) DosCloseEventSem(pPty->hevOut);
    if (pPty->hmtx   != NULLHANDLE) DosCloseMutexSem(pPty->hmtx);
    if (pPty->pShared)              DosFreeMem(pPty->pShared);
    FS_RESTORE();
    pPty->hevIn = pPty->hevOut = NULLHANDLE;
    pPty->hmtx = NULLHANDLE;
    pPty->pShared = NULL;
    LIBCLOG_RETURN_INT(0);
}


/** Read cooked input (slave) or program output+echo (master) from the queue,
 * blocking until data or EOF unless O_NONBLOCK. */
static int ptyRead(__LIBC_PFH pFH, int fh, void *pvBuf, size_t cbRead, size_t *pcbRead)
{
    PLIBCPTYFH pPty = (PLIBCPTYFH)pFH;
    __libc_PtyShared *sh = pPty->pShared;
    LIBCLOG_ENTER("pFH=%p fh=%d cbRead=%d fMaster=%d\n", (void *)pFH, fh, cbRead, pPty->fMaster);
    unsigned char *dst = (unsigned char *)pvBuf;
    int nonblock = (pPty->core.fFlags & O_NONBLOCK) != 0;

    HEV hev = pPty->fMaster ? pPty->hevOut : pPty->hevIn;

    if (!sh)                        /* racing a close: treat as EOF, like
                                     * pty_read_ready does */
    {
        *pcbRead = 0;
        LIBCLOG_RETURN_INT(0);
    }

    /* Fallback: if nobody has claimed the terminal via TIOCSPGRP (the
     * OS/2 bash port compiles job control out and never calls tcsetpgrp), the
     * first process to READ the slave claims the foreground group -- but ONLY
     * if it is a process group LEADER (getpgrp() == getpid()). An interactive
     * shell has setpgid(0, pid)'d itself before its first read, so it
     * qualifies and its children inherit the claimed group; a slave that
     * never left its inherited group (cat, less, bash -c) does NOT qualify --
     * claiming there would capture the MASTER's own group, and ^C would kill
     * the terminal itself. An explicit TIOCSPGRP still overrides. */
    if (!pPty->fMaster && !sh->fg_pgrp && getpgrp() == getpid())
    {
        pty_lock(pPty);
        if (!sh->fg_pgrp)
            sh->fg_pgrp = getpgrp();
        pty_unlock(pPty);
    }

    /* Non-canonical slave reads follow VMIN/VTIME (termios): VMIN > 0 waits
     * for VMIN bytes (fewer if cbRead is smaller), and with VTIME > 0 only
     * until VTIME tenths of a second pass with no new byte once one has
     * arrived; VMIN == 0 returns what is there, after waiting up to VTIME
     * tenths of a second for a first byte. msStart/msLast/cLast time that. */
    ULONG    msStart = pty_ms_now(), msLast = msStart;
    unsigned cLast = 0;

    for (;;)
    {
        size_t n = 0;
        int src_closed;
        int fRaw = 0;
        unsigned vmin = 0, vtime = 0;
        ULONG wait = 40;

        /* Lost-wakeup rule: reset the wakeup sem BEFORE looking at the
         * queue. If a writer posts between our drain and the wait, that post now
         * survives (it re-signals after this reset) and the wait returns at once,
         * instead of a post-then-reset ordering that erased it and blocked us
         * forever on data that was already queued. */
        pty_wait_reset(hev);

        if (pPty->fCancelRead)     /* __libc_ptyCancelRead: EOF, input untouched */
        {
            *pcbRead = 0;
            LIBCLOG_RETURN_INT(0);
        }

        pty_lock(pPty);
        if (pPty->fMaster)
        {
            while (n < cbRead && rb_pop(sh->out_buf, &sh->out_head, sh->out_tail, &dst[n]))
                n++;
            src_closed = sh->fSlaveSeen && !sh->slave_open;
        }
        else
        {
            size_t lim = cbRead;
            eofq_skip_delim(sh);
            if (sh->eof_cnt)
            {
                unsigned before = rb_count(sh->in_head, sh->eof_pos[0]);
                if (before == 0)
                {
                    /* EOF marker at the head of the queue: a 0-byte read. */
                    eofq_pop(sh);
                    pty_unlock(pPty);
                    *pcbRead = 0;
                    LIBCLOG_RETURN_INT(0);
                }
                if (before < lim)
                    lim = before;   /* stop in front of the marker */
            }
            fRaw  = !(sh->tios.c_lflag & ICANON);
            vmin  = sh->tios.c_cc[VMIN];
            vtime = sh->tios.c_cc[VTIME];
            if (fRaw)
            {
                unsigned avail;
                if (sh->canon_len)
                    canon_drain(sh);
                avail = rb_count(sh->in_head, sh->in_tail);
                if (avail != cLast)
                {
                    cLast  = avail;
                    msLast = pty_ms_now();
                }
                if (   vmin && !nonblock && sh->master_open
                    && avail < (vmin < cbRead ? vmin : cbRead))
                {
                    ULONG msIdle = pty_ms_now() - msLast;
                    if (!vtime || !avail)
                        lim = 0;            /* wait for more */
                    else if (msIdle < vtime * 100u)
                    {
                        lim = 0;            /* inter-byte timer still running */
                        if (vtime * 100u - msIdle < wait)
                            wait = vtime * 100u - msIdle;
                    }
                }
            }
            while (n < lim && rb_pop(sh->in_buf, &sh->in_head, sh->in_tail, &dst[n]))
            {
                n++;
                if (dst[n - 1] == '\n' && (sh->tios.c_lflag & ICANON))
                    break;          /* a canonical read returns one line */
            }
            eofq_skip_delim(sh);
            if (sh->canon_len && !(sh->tios.c_lflag & ICANON))
                canon_drain(sh);    /* refill from the leftover line */
            src_closed = !sh->master_open;
        }
        pty_unlock(pPty);

        if (n > 0)
        {
            *pcbRead = n;
            LIBCLOG_RETURN_INT(0);
        }
        if (src_closed)            /* drained + peer gone -> EOF */
        {
            *pcbRead = 0;
            LIBCLOG_RETURN_INT(0);
        }
        if (nonblock)
            LIBCLOG_ERROR_RETURN_INT(-EAGAIN);
        if (fRaw && !vmin)
        {
            ULONG ms = pty_ms_now() - msStart;
            if (ms >= vtime * 100u)         /* VTIME == 0: a poll */
            {
                *pcbRead = 0;
                LIBCLOG_RETURN_INT(0);
            }
            if (vtime * 100u - ms < wait)
                wait = vtime * 100u - ms;
        }
        if (!wait)
            wait = 1;
        /* A signal (cooperative kill / Ctrl-C) breaks the wait: report EINTR so
         * a blocked reader unwinds instead of spinning back into the queue.
         * ERROR_TIMEOUT just re-loops (reset + re-drain), which is the
         * recovery for a wakeup another waiter's reset erased. */
        if (pty_wait(hev, wait) == ERROR_INTERRUPT)
            LIBCLOG_ERROR_RETURN_INT(-EINTR);
    }
}


/** Write: master = keystrokes into the input discipline; slave = program output
 * through OPOST.
 *
 * Writes are FLOW CONTROLLED: reporting every byte written while a full ring
 * silently drops some would lose the middle of any burst larger than the
 * ring, with write() returning success. A full ring stops consumption at
 * that byte: what fit is reported (short writes are
 * legal for a tty; every sane caller loops), and if NOTHING fit the call
 * blocks in bounded sleep slices until the reader drains (or fails with
 * -EAGAIN under O_NONBLOCK, -EIO when the far end is gone).
 *
 * Blocking bounds: the SLAVE side blocks
 * indefinitely (POSIX tty semantics for a slow reader); the MASTER side is
 * bounded to PTY_WR_MASTER_SLICES slices and then returns short (or -EAGAIN if
 * nothing fit) -- a master is a UI pump, and an unbounded master write plus a
 * producing slave is a bidirectional deadlock. Known gap, deliberate: a
 * HANDLED signal during the sleep does not produce -EINTR (default-action
 * signals still terminate mid-sleep via exception dispatch; a pending-check
 * per slice cannot see delivered-unblocked signals and would misfire on
 * blocked-pending ones like a shell's SIGCHLD).
 *
 * ISIG signals are recorded under the lock and SENT AFTER pty_unlock --
 * a group signal can deliver synchronously to the CALLER (if it is in the
 * target group). Dying in kill() while holding the cross-process mutex
 * would leave it owner-died: every process then moves to a new mutex
 * (pty_lock), and the update the holder had started is left as it stood.
 * longjmp-ing out of kill() while holding it would leave it owned by a live
 * thread, so every other process would block on it. If the send fails with
 * ESRCH the claimed group is dead: clear fg_pgrp so the next slave reader
 * re-claims (stale-claim recovery).
 *
 * INTR/QUIT/SUSP flush the pending input (in ring + canonical line)
 * unless NOFLSH, so pre-interrupt type-ahead is not executed afterwards.
 * (POSIX also flushes OUTPUT for INTR/QUIT; deliberately not done here so the
 * interrupt does not eat output already in flight to the display.)
 *
 * Echo remains best-effort -- a real tty also drops echo under pressure. */
#define PTY_WR_MASTER_SLICES 64     /* master-side blocking bound, in sleeps of
                                     * at least one clock tick each */
static int ptyWrite(__LIBC_PFH pFH, int fh, const void *pvBuf, size_t cbWrite, size_t *pcbWritten)
{
    PLIBCPTYFH pPty = (PLIBCPTYFH)pFH;
    __libc_PtyShared *sh = pPty->pShared;
    LIBCLOG_ENTER("pFH=%p fh=%d cbWrite=%d fMaster=%d\n", (void *)pFH, fh, cbWrite, pPty->fMaster);
    const unsigned char *src = (const unsigned char *)pvBuf;
    size_t done = 0;
    int nonblock = (pPty->core.fFlags & O_NONBLOCK) != 0;
    unsigned slices = 0;

    if (!sh)
        LIBCLOG_ERROR_RETURN_INT(-EBADF);

    for (;;)
    {
        int wake_in = 0, wake_out = 0;
        int far_closed;
        int signo = 0;                  /* delivered after unlock */
        pid_t sigpgrp = 0;

        pty_lock(pPty);
        if (pPty->fMaster)
        {
            /* INPUT discipline: keystrokes master -> slave. */
            tcflag_t lf   = sh->tios.c_lflag;
            tcflag_t iflg = sh->tios.c_iflag;
            for (; done < cbWrite && !signo; done++)
            {
                unsigned char c = src[done];

                /* c_iflag CR/NL translation (what a real tty does): a typed Enter is
                 * CR, and ICRNL (default) maps it to NL so the canonical line flushes.
                 * bash's readline clears ICRNL for raw mode, so CR then passes through
                 * and readline maps it itself -- both correct because we honor c_iflag. */
                if (c == '\r')      { if (iflg & IGNCR) continue; if (iflg & ICRNL) c = '\n'; }
                else if (c == '\n') { if (iflg & INLCR) c = '\r'; }

                if (lf & ISIG)
                {
                    /* Signal the foreground process GROUP so every member
                     * of a pipeline gets it. Record here, send after unlock
                     * (see above); flush pending input first. The byte is
                     * consumed; the inner loop exits via !signo so at most one
                     * signal is recorded per locked pass. */
                    int s = 0;
                    if      (PTY_CC(sh, VINTR, c)) s = SIGINT;
                    else if (PTY_CC(sh, VQUIT, c)) s = SIGQUIT;
                    else if (PTY_CC(sh, VSUSP, c)) s = SIGTSTP;
                    if (s)
                    {
                        if (sh->fg_pgrp)
                        {
                            signo = s;
                            sigpgrp = sh->fg_pgrp;
                        }
                        if (!(lf & NOFLSH))
                        {
                            sh->in_head = sh->in_tail;      /* drop type-ahead */
                            sh->canon_len = 0;
                            sh->eof_cnt = 0;
                        }
                        continue;       /* consume the byte; loop exits on signo */
                    }
                }

                if (lf & ICANON)
                {
                    if (PTY_CC(sh, VERASE, c)) { disc_erase(sh); wake_out = 1; continue; }
                    if (PTY_CC(sh, VKILL, c))
                    {
                        while (sh->canon_len) disc_erase(sh);
                        wake_out = 1;
                        continue;
                    }
                    if (PTY_CC(sh, VEOF, c))   /* deliver the line so far (no NL) */
                    {
                        /* reserve space BEFORE consuming, else retry later */
                        if (rb_space(sh->in_head, sh->in_tail) < sh->canon_len)
                            break;
                        {
                            unsigned char fDelim = sh->canon_len != 0;
                            if (fDelim)
                                disc_flush_line(sh);    /* "abc^D": deliver abc */
                            if (sh->eof_cnt < PTY_EOFQ)
                            {
                                sh->eof_delim[sh->eof_cnt] = fDelim;
                                sh->eof_pos[sh->eof_cnt++] = sh->in_tail; /* EOF or line end */
                            }
                        }
                        wake_in = 1;
                        continue;
                    }
                    if (c == '\n'
                        && rb_space(sh->in_head, sh->in_tail) < sh->canon_len + 1u)
                        break;          /* line + NL must fit; retry later */
                    if (c == '\n' || sh->canon_len < PTY_QMASK - 1u)
                        sh->canon_buf[sh->canon_len++] = c;
                    if (lf & ECHO) { disc_echo(sh, c); wake_out = 1; }
                    if (c == '\n')
                    {
                        disc_flush_line(sh);
                        wake_in = 1;
                    }
                }
                else
                {
                    /* raw: deliver immediately, echo if enabled. FLOW CONTROL:
                     * stop (do not consume) when the input ring is full -- this
                     * is the pty-layer half of paste reliability. */
                    if (sh->canon_len)          /* leftover line goes first */
                    {
                        if (canon_drain(sh))
                            wake_in = 1;
                        if (sh->canon_len)
                            break;              /* still queued: retry later */
                    }
                    if (rb_space(sh->in_head, sh->in_tail) < 1)
                        break;
                    rb_push(sh->in_buf, &sh->in_tail, sh->in_head, c);
                    wake_in = 1;
                    if (lf & ECHO) { disc_echo(sh, c); wake_out = 1; }
                }
            }
            far_closed = sh->fSlaveSeen && !sh->slave_open;
        }
        else
        {
            /* OUTPUT discipline: program output slave -> master.
             * FLOW CONTROL: '\n' under OPOST+ONLCR needs two slots (CR
             * expansion); stop before a byte that does not fit. */
            tcflag_t of = sh->tios.c_oflag;
            for (; done < cbWrite; done++)
            {
                unsigned char c = src[done];
                unsigned need = ((of & OPOST) && (of & ONLCR) && c == '\n') ? 2u : 1u;
                if (rb_space(sh->out_head, sh->out_tail) < need)
                    break;
                disc_out(sh, c);
                wake_out = 1;
            }
            far_closed = !sh->master_open;
        }
        pty_unlock(pPty);

        if (wake_in)  pty_post(pPty->hevIn);
        if (wake_out) pty_post(pPty->hevOut);

        if (signo)                              /* send outside the lock */
        {
            if (kill(-sigpgrp, signo) < 0 && errno == ESRCH)
            {
                /* claimed group is dead: unclaim so the next slave reader
                 * re-claims, instead of ^C staying inert forever. */
                pty_lock(pPty);
                if (sh->fg_pgrp == sigpgrp)
                    sh->fg_pgrp = 0;
                pty_unlock(pPty);
            }
            continue;                           /* resume consuming input */
        }

        if (done >= cbWrite)
            break;                              /* everything consumed */
        if (far_closed)
        {
            if (!done)
                LIBCLOG_ERROR_RETURN_INT(-EIO); /* writing into a dead tty */
            break;                              /* report the part that fit */
        }
        if (nonblock)
        {
            if (!done)
                LIBCLOG_ERROR_RETURN_INT(-EAGAIN);
            break;
        }
        if (pPty->fMaster && ++slices > PTY_WR_MASTER_SLICES)
        {
            if (!done)
                LIBCLOG_ERROR_RETURN_INT(-EAGAIN);  /* bounded master */
            break;
        }
        /* Ring full, reader alive, blocking mode: sleep one bounded slice and
         * retry. See pty_msleep for why this is a sleep and not a sem wait. */
        pty_msleep(16);
    }

    *pcbWritten = done;
    LIBCLOG_RETURN_INT(0);
}


/**
 * dup()/dup2() of a pty end. *pfhNew carries the requested target fd (dup2
 * pre-closes it) or -1 for the lowest free fd. We re-attach the same shared tty
 * object by name for the SAME end, so the new fd holds its own kernel refs and
 * bumps the end's open-count -- exactly like a fresh open. This is what lets a
 * shell dup2 the slave onto 0/1/2.
 */
static int ptyDuplicate(__LIBC_PFH pFH, int fh, int *pfhNew)
{
    PLIBCPTYFH p = (PLIBCPTYFH)pFH;
    char szShm[64];
    int  fhWanted;
    (void)fh;
    if (!p->pShared) return -EINVAL;
    fhWanted = pfhNew ? *pfhNew : -1;
    snprintf(szShm, sizeof szShm, "\\SHAREMEM\\LIBCPTY\\%08x", p->pShared->id);
    /* As for any dup()/dup2(): the new descriptor does not inherit the
     * close-on-exec / no-inherit flags of the old one (the native and socket
     * backends clear them the same way). A shell saves fd 1 to a close-on-exec
     * descriptor around a builtin's redirect and dup2()s it back; copying the
     * flag would leave fd 1 close-on-exec, and every later child would start
     * without its standard output. */
    return ptyOpenByName(szShm, pFH->fFlags & ~((FD_CLOEXEC << __LIBC_FH_FDFLAGS_SHIFT) | O_NOINHERIT),
                         p->fMaster, fhWanted, pfhNew);
}


static int ptyFileControl(__LIBC_PFH pFH, int fh, int iRequest, int iArg, int *prc)
{
    LIBCLOG_ENTER("pFH=%p fh=%d iRequest=%d iArg=%#x\n", (void *)pFH, fh, iRequest, iArg);
    switch (iRequest)
    {
        case F_GETFD:
            *prc = (pFH->fFlags & __LIBC_FH_FDFLAGS_MASK) >> __LIBC_FH_FDFLAGS_SHIFT;
            LIBCLOG_RETURN_INT(0);
        case F_GETFL:
            *prc = pFH->fFlags & __LIBC_FH_GETFL_MASK;
            LIBCLOG_RETURN_INT(0);
        case F_SETFD:
        case F_SETFL:
            /* MUST delegate -- fcntl() dispatches straight here for any handle with
             * pOps, and nothing else updates pFH->fFlags. Returning 0 without doing
             * the work silently defeated BOTH O_NONBLOCK (ptyRead's `nonblock` never
             * became true, so reads blocked where the caller was promised EAGAIN) and
             * FD_CLOEXEC (the inherit-pack never skipped the fd, so every spawned
             * child leaked an extra reference to this end). The socket backend
             * delegates these two for exactly this reason -- see tcpipver.c. */
            LIBCLOG_RETURN_INT(__libc_Back_ioFileControlStandard(pFH, fh, iRequest, iArg, prc));
        default:
            LIBCLOG_ERROR_RETURN_INT(-EINVAL);
    }
}


static int ptyIOControl(__LIBC_PFH pFH, int fh, int iIOControl, int iArg, int *prc)
{
    PLIBCPTYFH pPty = (PLIBCPTYFH)pFH;
    LIBCLOG_ENTER("pFH=%p fh=%d iIOControl=%d iArg=%#x\n", (void *)pFH, fh, iIOControl, iArg);
    switch (iIOControl)
    {
        case FGETHTYPE:                     /* _isterm() path -> terminal */
            *(int *)iArg = HT_DEV_CON;
            *prc = 0;
            LIBCLOG_RETURN_INT(0);

        case _TCGA:                         /* tcgetattr() */
            pty_lock(pPty);
            memcpy((void *)iArg, &pPty->pShared->tios, sizeof(struct termios));
            pty_unlock(pPty);
            *prc = 0;
            LIBCLOG_RETURN_INT(0);

        case _TCSANOW:                      /* tcsetattr() */
        case _TCSADRAIN:
        case _TCSAFLUSH:
        {
            __libc_PtyShared *sh = pPty->pShared;
            int wake = 0;
            pty_lock(pPty);
            if (iIOControl == _TCSAFLUSH)
            {
                /* discard input received but not read */
                sh->in_head   = sh->in_tail;
                sh->canon_len = 0;
                sh->eof_cnt   = 0;
            }
            else if (   (sh->tios.c_lflag & ICANON)
                     && !(((const struct termios *)iArg)->c_lflag & ICANON))
            {
                /* Leaving canonical mode: a partly typed (or pasted) line still
                 * in canon_buf becomes readable NOW, ahead of anything typed
                 * after the switch -- as on Linux. What does not fit in the ring
                 * stays in canon_buf and drains first (canon_drain). Left
                 * there unhandled, it was overtaken by later raw bytes and surfaced only at the next canonical
                 * NL, i.e. in some other program's input. EOF markers
                 * have no meaning without ICANON; drop them so a stray ^D
                 * cannot become a 0-byte read for a raw-mode reader. */
                wake = canon_drain(sh) != 0;   /* what does not fit stays queued */
                sh->eof_cnt = 0;
            }
            memcpy(&sh->tios, (const void *)iArg, sizeof(struct termios));
            pty_unlock(pPty);
            if (wake)
                pty_post(pPty->hevIn);
            *prc = 0;
            LIBCLOG_RETURN_INT(0);
        }

        case FIONREAD:              /* bytes immediately readable on this end */
        {
            __libc_PtyShared *sh = pPty->pShared;
            unsigned cb;
            pty_lock(pPty);
            cb = pPty->fMaster ? rb_count(sh->out_head, sh->out_tail)
                               : rb_count(sh->in_head, sh->eof_cnt ? sh->eof_pos[0]
                                                                   : sh->in_tail);
            pty_unlock(pPty);
            /* readline's rl_gather_tyi() asks with FIONREAD to decide how many
             * keystrokes to collect; failing it (the old -EINVAL) pushed it onto
             * a degraded one-char-at-a-time fallback. Every terminal client
             * expects this to work, and __ioctl2.c's own "@todo lots of FIO*
             * things to go!!" is exactly this gap. */
            *(int *)iArg = (int)cb;
            *prc = 0;
            LIBCLOG_RETURN_INT(0);
        }

        case TIOCGWINSZ:
            pty_lock(pPty);
            memcpy((void *)iArg, &pPty->pShared->ws, sizeof(struct winsize));
            pty_unlock(pPty);
            *prc = 0;
            LIBCLOG_RETURN_INT(0);

        case TIOCSWINSZ:
        {
            pid_t pg;
            pty_lock(pPty);
            memcpy(&pPty->pShared->ws, (const void *)iArg, sizeof(struct winsize));
            pg = pPty->pShared->fg_pgrp;    /* snapshot under the lock */
            pty_unlock(pPty);
            if (pg)
                kill(-pg, SIGWINCH);        /* whole group, sent unlocked */
            *prc = 0;
            LIBCLOG_RETURN_INT(0);
        }

        case TIOCSPGRP:                     /* set ISIG/SIGWINCH target (H-1) */
            pty_lock(pPty);
            pPty->pShared->fg_pgrp = *(const pid_t *)iArg;
            pty_unlock(pPty);
            *prc = 0;
            LIBCLOG_RETURN_INT(0);

        case TIOCGPGRP:
        {
            pid_t pg;
            pty_lock(pPty);
            pg = pPty->pShared->fg_pgrp;
            pty_unlock(pPty);
            /* Nobody has claimed this terminal yet -> report the CALLER's group
             * as the foreground one. A shell's job-control init runs
             *     while (tcgetpgrp(tty) != getpgrp()) kill(0, SIGTTIN);
             * so answering 0 (or some other process's group) would stop the
             * shell on SIGTTIN forever instead of letting it take the tty. The
             * first process to ask is, by construction, the one running on it. */
            if (!pg)
                pg = getpgrp();
            *(pid_t *)iArg = pg;
            *prc = 0;
            LIBCLOG_RETURN_INT(0);
        }

        default:
            LIBCLOG_ERROR_RETURN_INT(-EINVAL);
    }
}


/** Cap on event sems muxwaited in one select() call (OS/2 mux limit is 64).
 * A terminal selects on one or two pty ends, so this is never approached. */
#define PTY_SEL_MAXSEM  64

/** Fill the caller's fd_sets with only the ready descriptors, computing
 * readiness against the request snapshot (reqR/reqW/reqE). Read-ready pty ends
 * that are NOT ready contribute their wakeup sem to aRec[] for the muxwait.
 * Returns the count of ready descriptors; *pcSem gets the sem count. */
static int pty_sel_fill(int cFHs,
                        const struct fd_set *reqR, const struct fd_set *reqW, const struct fd_set *reqE,
                        struct fd_set *pRead, struct fd_set *pWrite, struct fd_set *pExcept,
                        SEMRECORD *aRec, int *pcSem)
{
    int nready = 0, cSem = 0, i;

    if (pRead)   FD_ZERO(pRead);
    if (pWrite)  FD_ZERO(pWrite);
    if (pExcept) FD_ZERO(pExcept);

    for (i = 0; i < cFHs; i++)
    {
        int wantR = reqR && FD_ISSET(i, reqR);
        int wantW = reqW && FD_ISSET(i, reqW);
        /* except: a pty has no exceptional condition -> never ready, and it is
         * ignored below (reqE bits simply never propagate). */
        if (!wantR && !wantW)
            continue;

        if (wantW)
        {
            /* Writes flow-control, so report real readiness
             * from ring space. A not-ready write end is picked up by the
             * poll-muxwait slice loop's periodic re-check (<=40ms latency),
             * same as a missed read wake. */
            PLIBCFH pFHw = __libc_FH(i);
            if (pty_write_ready((PLIBCPTYFH)pFHw))
            {
                FD_SET(i, pWrite);
                nready++;
            }
        }
        if (wantR)
        {
            PLIBCFH pFH = __libc_FH(i);
            PLIBCPTYFH p = (PLIBCPTYFH)pFH;
            if (pty_read_ready(p))
            {
                FD_SET(i, pRead);
                nready++;
            }
            else if (cSem < PTY_SEL_MAXSEM)
            {
                aRec[cSem].hsemCur = (HSEM)(p->fMaster ? p->hevOut : p->hevIn);
                aRec[cSem].ulUser  = (ULONG)i;
                cSem++;
            }
        }
    }

    *pcSem = cSem;
    return nready;
}

static int ptySelect(int cFHs, struct fd_set *pRead, struct fd_set *pWrite, struct fd_set *pExcept, struct timeval *tv, int *prc)
{
    LIBCLOG_ENTER("cFHs=%d pRead=%p pWrite=%p pExcept=%p tv=%p\n",
                  cFHs, (void *)pRead, (void *)pWrite, (void *)pExcept, (void *)tv);
    struct fd_set  reqR, reqW, reqE;
    SEMRECORD      aRec[PTY_SEL_MAXSEM];
    int            nready, cSem;
    ULONG          cMillies;
    int            fPoll = tv && tv->tv_sec == 0 && tv->tv_usec == 0;

    /* Snapshot the request; the fill pass rewrites the caller's sets in place. */
    if (pRead)   reqR = *pRead;   else FD_ZERO(&reqR);
    if (pWrite)  reqW = *pWrite;  else FD_ZERO(&reqW);
    if (pExcept) reqE = *pExcept; else FD_ZERO(&reqE);
    if (cFHs > FD_SETSIZE)
        cFHs = FD_SETSIZE;

    /* First pass: anything ready now, or a pure poll -> answer immediately. */
    nready = pty_sel_fill(cFHs, &reqR, &reqW, &reqE, pRead, pWrite, pExcept, aRec, &cSem);
    if (nready > 0 || fPoll)
    {
        *prc = nready;
        LIBCLOG_RETURN_INT(0);
    }

    /* Nothing ready and the caller wants to block. Because nready == 0 no read
     * end was ready, so aRec now holds the wakeup sem of every requested read
     * end (hevOut for a master, hevIn for a slave; posted by ptyWrite/ptyClose).
     *
     * We use the reset-recheck-wait idiom: reset those sems, RE-CHECK readiness
     * from level state (the ring queues / open flags), and only muxwait if still
     * not ready. Resetting cannot lose data -- readiness lives in the queue, not
     * in the sem -- and it clears any stale post from an earlier write so the
     * muxwait actually blocks instead of returning at once. tv is honoured; with
     * nothing to wait on (e.g. only exceptfds) we fall back to a timed sleep. */
    cMillies = SEM_INDEFINITE_WAIT;
    if (tv)
    {
        cMillies = (ULONG)tv->tv_sec * 1000 + (ULONG)tv->tv_usec / 1000;
        if (!cMillies && tv->tv_usec)
            cMillies = 1;
    }

    /* Robust blocking wait via a POLL-MUXWAIT LOOP. We poll in short slices: each slice
     * RE-CHECKS readiness from the ring-queue LEVEL state (the authority), then
     * muxwaits only up to the slice for a prompt wake. A missed wake is caught by
     * the next slice's re-check within ~40ms instead of being lost forever, while a
     * good post still wakes the muxwait immediately. The reset-before-recheck
     * still prevents a racing post from being erased. */
    {
        ULONG       elapsed = 0;
        const ULONG slice   = 40;               /* ms per poll slice */
        const ULONG msStart = pty_ms_now();
        for (;;)
        {
            int   i;
            ULONG cIgnore;

            /* reset the wake sems BEFORE re-checking the queues */
            if (cSem > 0)
            {
                FS_VAR_SAVE_LOAD();
                for (i = 0; i < cSem; i++)
                    DosResetEventSem((HEV)aRec[i].hsemCur, &cIgnore);
                FS_RESTORE();
            }

            /* re-check readiness from level state (refreshes aRec + cSem) */
            nready = pty_sel_fill(cFHs, &reqR, &reqW, &reqE, pRead, pWrite, pExcept, aRec, &cSem);
            if (nready > 0)
            {
                *prc = nready;
                LIBCLOG_RETURN_INT(0);
            }

            if (cMillies != SEM_INDEFINITE_WAIT && elapsed >= cMillies)
                break;                          /* timed out */

            {
                ULONG wait = slice;
                if (cMillies != SEM_INDEFINITE_WAIT && cMillies - elapsed < slice)
                    wait = cMillies - elapsed;
                if (wait == 0)
                    wait = 1;

                if (cSem > 0)
                {
                    HMUX  hmux   = NULLHANDLE;
                    ULONG ulUser = 0;
                    ULONG rcWait = ERROR_TIMEOUT;
                    FS_VAR_SAVE_LOAD();
                    if (DosCreateMuxWaitSem(NULL, &hmux, (ULONG)cSem, aRec,
                                            DCMW_WAIT_ANY | DC_SEM_SHARED) == NO_ERROR)
                    {
                        rcWait = DosWaitMuxWaitSem(hmux, wait, &ulUser);
                        DosCloseMuxWaitSem(hmux);
                    }
                    else
                        DosSleep(wait);         /* muxwait unavailable -> plain poll */
                    FS_RESTORE();
                    /* A signal broke the wait -> select() returns EINTR (matches
                     * ptyRead; lets a blocked selector see a delivered signal). */
                    if (rcWait == ERROR_INTERRUPT)
                        LIBCLOG_ERROR_RETURN_INT(-EINTR);
                }
                else
                {
                    FS_VAR_SAVE_LOAD();          /* nothing to wait on -> timed sleep */
                    DosSleep(wait);
                    FS_RESTORE();
                }
                elapsed = pty_ms_now() - msStart;
            }
        }
    }

    /* Timed out: report level state one last time (0 is a legal timeout result). */
    nready = pty_sel_fill(cFHs, &reqR, &reqW, &reqE, pRead, pWrite, pExcept, aRec, &cSem);
    *prc = nready;
    LIBCLOG_RETURN_INT(0);
}


/**
 * fork() child-side hook: re-establish this pty end in the freshly forked child.
 *
 * The child gets a page copy of this struct, so it carries the PARENT's pointer
 * and OS/2 handles -- none of which are valid here: the shared-memory mapping and
 * the named semaphores belong to the parent process. Re-attach everything BY NAME,
 * exactly as the (proven) spawn/inherit path does, using the id cached in the fh
 * because pShared must NOT be dereferenced before it is mapped.
 *
 * Leaving this a no-op is why an interactive shell HUNG on every external command:
 * the shell forks, the child's stdin/out/err pty ends were never re-attached, and
 * the fork handshake never completed. (`exec ls`, which does not fork, worked.)
 */
static int ptyForkChild(__LIBC_PFH pFH, int fh, __LIBC_PFORKHANDLE pForkHandle, __LIBC_FORKOP enmOperation)
{
    PLIBCPTYFH pPty = (PLIBCPTYFH)pFH;
    LIBCLOG_ENTER("pFH=%p fh=%d enmOperation=%d\n", (void *)pFH, fh, enmOperation);
    char    szShm[64], szMtx[64], szIev[64], szOev[64];
    PVOID   pvShared = NULL;
    HMTX    hmtx  = NULLHANDLE;
    HEV     hevIn = NULLHANDLE, hevOut = NULLHANDLE;
    ULONG   rc;

    (void)pForkHandle;
    if (enmOperation != __LIBC_FORK_OP_FORK_CHILD)
        LIBCLOG_RETURN_INT(0);          /* nothing to do for the other phases */

    snprintf(szShm, sizeof szShm, "\\SHAREMEM\\LIBCPTY\\%08x", pPty->id);
    snprintf(szIev, sizeof szIev, "\\SEM32\\LIBCPTY\\%08x.i",  pPty->id);
    snprintf(szOev, sizeof szOev, "\\SEM32\\LIBCPTY\\%08x.o",  pPty->id);

    {
        FS_VAR_SAVE_LOAD();
        rc = DosGetNamedSharedMem(&pvShared, (PSZ)szShm, PAG_READ | PAG_WRITE);
        if (rc == NO_ERROR)
        {
            pPty->mtx_gen = ((__libc_PtyShared *)pvShared)->mtx_gen;
            pty_mtx_name(szMtx, sizeof szMtx, pPty->id, pPty->mtx_gen);
            rc = DosOpenMutexSem((PSZ)szMtx, &hmtx);
            if (rc == ERROR_SEM_OWNER_DIED)
                rc = NO_ERROR;          /* opened; pty_lock moves off it */
        }
        if (rc == NO_ERROR)
            rc = DosOpenEventSem((PSZ)szIev, &hevIn);
        if (rc == NO_ERROR)
            rc = DosOpenEventSem((PSZ)szOev, &hevOut);
        if (rc != NO_ERROR)
        {
            if (hevOut)   DosCloseEventSem(hevOut);
            if (hevIn)    DosCloseEventSem(hevIn);
            if (hmtx)     DosCloseMutexSem(hmtx);
            if (pvShared) DosFreeMem(pvShared);
            FS_RESTORE();
            LIBCLOG_ERROR_RETURN_INT(-__libc_native2errno(rc));
        }

        pPty->pShared = (__libc_PtyShared *)pvShared;
        pPty->hmtx    = hmtx;
        pPty->hevIn   = hevIn;
        pPty->hevOut  = hevOut;
        FS_RESTORE();

        /* This process now holds the end too: bump the reference count so the far
         * end doesn't see EOF when only one of us closes (see ptyAllocEnd). */
        pty_lock(pPty);
        if (pPty->fMaster) pPty->pShared->master_open++;
        else               pPty->pShared->slave_open++;
        pty_unlock(pPty);
    }
    LIBCLOG_RETURN_INT(0);
}


/*******************************************************************************
*   Construction                                                               *
*******************************************************************************/

/** Sane initial termios: canonical, echo, standard control chars. */
static void ptyInitTermios(struct termios *t)
{
    memset(t, 0, sizeof(*t));
    t->c_iflag = ICRNL;
    t->c_oflag = OPOST | ONLCR;     /* NL expansion requires both */
    t->c_cflag = CREAD | CS8;
    t->c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK;
    t->c_cc[VINTR]  = 0x03;     /* ^C */
    t->c_cc[VQUIT]  = 0x1c;     /* ^\ */
    t->c_cc[VERASE] = 0x7f;     /* DEL */
    t->c_cc[VKILL]  = 0x15;     /* ^U */
    t->c_cc[VEOF]   = 0x04;     /* ^D */
    t->c_cc[VSUSP]  = 0x1a;     /* ^Z */
    t->c_cc[VMIN]   = 1;
    t->c_cc[VTIME]  = 0;
}

/** Allocate one pty end fd bound to gPtyOps and the shared object + sems.
 * @a fhWanted is the fd to bind at (-1 = lowest free); @a fFlags are the libc
 * fh flags (F_DEV|O_RDWR for a fresh end, or the inherited flags on exec). */
static int ptyAllocEnd(int fhWanted, unsigned fFlags, __libc_PtyShared *pShared,
                       HMTX hmtx, unsigned mtxGen, HEV hevIn, HEV hevOut, int fMaster, int *pfh)
{
    PLIBCFH pFHLibc;
    int rc = __libc_FHAllocate(fhWanted, fFlags, sizeof(__libc_PtyFH), &gPtyOps, &pFHLibc, pfh);
    if (rc)
        return rc < 0 ? rc : -EMFILE;
    PLIBCPTYFH pPty = (PLIBCPTYFH)pFHLibc;
    pPty->pShared = pShared;
    pPty->hmtx    = hmtx;
    pPty->mtx_gen = mtxGen;
    pPty->hevIn   = hevIn;
    pPty->hevOut  = hevOut;
    pPty->fMaster = fMaster;
    pPty->id      = pShared->id;    /* cache for ptyForkChild (see the struct) */
    pPty->fCancelRead = 0;          /* the handle comes from _hmalloc: not zeroed */

    /* This end now has one more open fd. master_open/slave_open are reference
     * COUNTS across all processes (not booleans): a reader sees EOF only when
     * the far end's count reaches 0, so one process closing its copy of an end
     * does not fake EOF while another process still holds it. */
    pty_lock(pPty);
    if (fMaster) pShared->master_open++;
    else       { pShared->slave_open++; pShared->fSlaveSeen = 1; }
    pty_unlock(pPty);
    return 0;
}


/**
 * Create a new tty object and bind its master end in this process.
 *
 * @returns 0 with *pfhMaster and *pId set, or a negative -errno.
 * @param   termp       initial termios, or NULL for the defaults.
 * @param   winp        initial window size, or NULL for 0x0.
 * @param   fFlags      libc fh flags for the master fd.
 * @param   fLocked     1 to create the slave locked (posix_openpt), 0 unlocked.
 */
static int ptyCreate(const struct termios *termp, const struct winsize *winp,
                     unsigned fFlags, int fLocked, int *pfhMaster, unsigned *pId)
{
    PVOID   pvShared = NULL;
    HMTX    hmtx = NULLHANDLE;
    HEV     hevIn = NULLHANDLE, hevOut = NULLHANDLE;
    ULONG   rc;
    char    szShm[64], szMtx[64], szIev[64], szOev[64];
    unsigned id;
    int     erc;

    FS_VAR();

    /* Named shared tty object (another process obtains it by name). A name
     * still held from an earlier pty (pid reuse, counter wrap) is skipped. */
    {
        unsigned cTries = 0;
        do
        {
            id = ((unsigned)getpid() << 12) ^ (++gcPtyId & 0xfff);
            snprintf(szShm, sizeof(szShm), "\\SHAREMEM\\LIBCPTY\\%08x",   id);
            FS_SAVE_LOAD();
            rc = DosAllocSharedMem(&pvShared, (PSZ)szShm, sizeof(__libc_PtyShared),
                                   PAG_COMMIT | PAG_READ | PAG_WRITE);
            FS_RESTORE();
        } while (rc == ERROR_ALREADY_EXISTS && ++cTries < 0x1000);
    }
    pty_mtx_name(szMtx, sizeof szMtx, id, 0);
    snprintf(szIev, sizeof(szIev), "\\SEM32\\LIBCPTY\\%08x.i",    id);
    snprintf(szOev, sizeof(szOev), "\\SEM32\\LIBCPTY\\%08x.o",    id);

    FS_SAVE_LOAD();
    if (rc != NO_ERROR) goto fail_os2;

    /* Named mutex + two event sems (another process reopens them by name). */
    rc = DosCreateMutexSem((PSZ)szMtx, &hmtx, 0, FALSE);
    if (rc != NO_ERROR) goto fail_os2;
    rc = DosCreateEventSem((PSZ)szIev, &hevIn, 0, FALSE);
    if (rc != NO_ERROR) goto fail_os2;
    rc = DosCreateEventSem((PSZ)szOev, &hevOut, 0, FALSE);
    if (rc != NO_ERROR) goto fail_os2;

    FS_RESTORE();

    /* Initialise the shared tty object. */
    {
        __libc_PtyShared *sh = (__libc_PtyShared *)pvShared;
        memset(sh, 0, sizeof(*sh));
        sh->magic       = PTY_SHARED_MAGIC;
        sh->cb          = sizeof(*sh);
        if (termp) memcpy(&sh->tios, termp, sizeof(struct termios));
        else       ptyInitTermios(&sh->tios);
        if (winp)  memcpy(&sh->ws, winp, sizeof(struct winsize));
        sh->fg_pgrp     = 0;
        sh->id          = id;
        sh->master_open = 0;    /* ptyAllocEnd increments these counts */
        sh->slave_open  = 0;
        sh->fSlaveSeen  = 0;
        sh->fLocked     = fLocked ? 1 : 0;
        sh->fInited     = 1;
    }

    /* The master fd owns the just-created handles. Nothing is fd-owned yet, so
     * a failure here closes the raw handles once, below. */
    erc = ptyAllocEnd(-1, fFlags, (__libc_PtyShared *)pvShared, hmtx, 0, hevIn, hevOut, 1 /*master*/, pfhMaster);
    if (erc) goto fail_errno;
    *pId = id;
    return 0;

fail_os2:
    if (hevIn  != NULLHANDLE) DosCloseEventSem(hevIn);
    if (hevOut != NULLHANDLE) DosCloseEventSem(hevOut);
    if (hmtx   != NULLHANDLE) DosCloseMutexSem(hmtx);
    if (pvShared)             DosFreeMem(pvShared);
    FS_RESTORE();
    return -__libc_native2errno(rc);

fail_errno:
    FS_SAVE_LOAD();
    if (hevIn  != NULLHANDLE) DosCloseEventSem(hevIn);
    if (hevOut != NULLHANDLE) DosCloseEventSem(hevOut);
    if (hmtx   != NULLHANDLE) DosCloseMutexSem(hmtx);
    if (pvShared)             DosFreeMem(pvShared);
    FS_RESTORE();
    return erc;
}


/**
 * openpty() - create a pseudo-terminal pair.  BSD signature.
 *
 * @returns 0 on success with the amaster/aslave fds set; -1 (errno) on failure.
 */
int _STD(openpty)(int *amaster, int *aslave, char *name,
                  const struct termios *termp, const struct winsize *winp)
{
    LIBCLOG_ENTER("amaster=%p aslave=%p name=%p termp=%p winp=%p\n",
                  (void *)amaster, (void *)aslave, (void *)name, (void *)termp, (void *)winp);
    char     szShm[64];
    unsigned id;
    int      fhMaster = -1, fhSlave = -1;
    int      erc;

    if (!amaster || !aslave)
    {
        errno = EINVAL;
        LIBCLOG_ERROR_RETURN_INT(-1);
    }

    erc = ptyCreate(termp, winp, F_DEV | O_RDWR, 0 /*unlocked*/, &fhMaster, &id);
    if (erc) { errno = -erc; LIBCLOG_ERROR_RETURN_INT(-1); }

    /* The slave re-attaches BY NAME so it holds its OWN kernel refs (own shared-
     * mem mapping + own sem opens); then closing either end -- here or in a
     * spawned process -- can't free the object out from under the other. */
    snprintf(szShm, sizeof szShm, "\\SHAREMEM\\LIBCPTY\\%08x", id);
    erc = ptyOpenByName(szShm, F_DEV | O_RDWR, 0 /*slave*/, -1, &fhSlave);
    if (erc) { __libc_FHClose(fhMaster); errno = -erc; LIBCLOG_ERROR_RETURN_INT(-1); }

    *amaster = fhMaster;
    *aslave  = fhSlave;
    /* BSD openpty fills @a name with the slave's tty name. We hand out the
     * Unix-shaped form (openpts/ptsname accept and derive from it). */
    if (name)
        snprintf(name, 32, "/dev/pty/%08x", id);

    LIBCLOG_RETURN_MSG(0, "ret 0 *amaster=%d *aslave=%d\n", fhMaster, fhSlave);
}


/**
 * forkpty() - openpty() and fork(). BSD signature. The child gets the slave
 * as its standard input, output and error, leads a new process group and is
 * the terminal's foreground group (there is no setsid() here to give it a
 * session); the parent gets the master in @a amaster.
 *
 * @returns the child's pid in the parent, 0 in the child, -1 (errno) on failure.
 */
pid_t _STD(forkpty)(int *amaster, char *name,
                    const struct termios *termp, const struct winsize *winp)
{
    LIBCLOG_ENTER("amaster=%p name=%p termp=%p winp=%p\n",
                  (void *)amaster, (void *)name, (void *)termp, (void *)winp);
    int   fhMaster, fhSlave, fd;
    pid_t pid;

    if (!amaster)
    {
        errno = EINVAL;
        LIBCLOG_ERROR_RETURN_INT(-1);
    }
    if (_STD(openpty)(&fhMaster, &fhSlave, name, termp, winp) != 0)
        LIBCLOG_ERROR_RETURN_INT(-1);

    pid = fork();
    if (pid < 0)
    {
        int err = errno;
        close(fhMaster);
        close(fhSlave);
        errno = err;
        LIBCLOG_ERROR_RETURN_INT(-1);
    }
    if (pid == 0)
    {
        close(fhMaster);
        setpgid(0, 0);
        for (fd = 0; fd <= 2; fd++)
            if (fd != fhSlave && dup2(fhSlave, fd) != fd)
                _exit(1);
        if (fhSlave > 2)
            close(fhSlave);
        tcsetpgrp(0, getpid());
        LIBCLOG_RETURN_INT(0);
    }
    close(fhSlave);
    *amaster = fhMaster;
    LIBCLOG_RETURN_INT(pid);
}

/**
 * Re-open an existing shared tty object by its \SHAREMEM name, binding a fresh
 * fd (of the requested end) in THIS process. This is how a spawned process
 * attaches to a pty created by another: map the named shared object, read its
 * name-base id, open the mutex + two event sems by the derived names, allocate
 * a gPtyOps fd, and mark this end open. Shared by openpts(), open() of a
 * pty name, the exec-inherit unpack path and open("/dev/tty").
 *
 * @returns 0 with *pfh set, or a negative -errno.
 */
/** Parse the 8-hex name-base id out of a pty name -- accepts both the Unix-shaped
 * "/dev/pty/<id>" (what openpty/ptsname hand out) and the raw "\SHAREMEM\..\<id>"
 * form: take the tail after the last '/' or '\\' and read it as hex. */
static int pty_id_from_name(const char *name, unsigned *pid)
{
    const char *p, *s1, *s2;
    unsigned v = 0;
    int n = 0;
    s1 = strrchr(name, '/');
    s2 = strrchr(name, '\\');
    p  = s1 > s2 ? s1 : s2;             /* NULL sorts low, so the present one wins */
    p  = p ? p + 1 : name;
    for (; *p; p++)
    {
        char c = *p;
        unsigned d;
        if      (c >= '0' && c <= '9') d = (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (unsigned)(c - 'A' + 10);
        else return -1;
        v = (v << 4) | d;
        n++;
    }
    if (!n) return -1;
    *pid = v;
    return 0;
}

static int ptyOpenByName(const char *pszName, unsigned fFlags, int fMaster, int fhWanted, int *pfh)
{
    PVOID   pvShared = NULL;
    HMTX    hmtx = NULLHANDLE;
    HEV     hevIn = NULLHANDLE, hevOut = NULLHANDLE;
    ULONG   rc;
    unsigned id, mtxGen;
    char    szMtx[64], szIev[64], szOev[64];
    int     erc;
    __libc_PtyShared *sh;
    FS_VAR_SAVE_LOAD();

    /* Map the shared tty object created by the other process. */
    rc = DosGetNamedSharedMem(&pvShared, (PSZ)pszName, PAG_READ | PAG_WRITE);
    if (rc != NO_ERROR) { FS_RESTORE(); return -__libc_native2errno(rc); }
    sh = (__libc_PtyShared *)pvShared;
    /* Don't trust the name: validate the magic + size before binding an fd to a
     * segment another process created (as EMX's xf86sup did).
     * CONSTRAINT: the exact-size check makes PTY_QBUF part of the wire format.
     * All DLL users share one build (the system libc), but a STATICALLY linked
     * kLIBC binary carries its own sizeof and fails here with EINVAL after any
     * ring resize -- on the exec-inherit path that silently drops its pty fds.
     * If static users ever matter, carry the ring size in the header and check
     * a fixed prefix instead. */
    if (sh->magic != PTY_SHARED_MAGIC || sh->cb != sizeof(*sh) || !sh->fInited)
    {
        DosFreeMem(pvShared);
        FS_RESTORE();
        return -EINVAL;
    }
    id = sh->id;
    mtxGen = sh->mtx_gen;

    /* The sem names are derived from the id embedded in the shared object. */
    pty_mtx_name(szMtx, sizeof szMtx, id, mtxGen);
    snprintf(szIev, sizeof szIev, "\\SEM32\\LIBCPTY\\%08x.i", id);
    snprintf(szOev, sizeof szOev, "\\SEM32\\LIBCPTY\\%08x.o", id);

    rc = DosOpenMutexSem((PSZ)szMtx, &hmtx);   /* owner-died: opened; pty_lock moves off it */
    if (rc != NO_ERROR && rc != ERROR_SEM_OWNER_DIED) goto fail;
    rc = DosOpenEventSem((PSZ)szIev, &hevIn);  if (rc != NO_ERROR) goto fail;
    rc = DosOpenEventSem((PSZ)szOev, &hevOut); if (rc != NO_ERROR) goto fail;
    FS_RESTORE();

    /* ptyAllocEnd bumps this end's open-count (under the mutex). Each fd holds
     * its OWN kernel refs (this DosGetNamedSharedMem + the DosOpen*Sem above), so
     * every close is self-balancing and the object lives via OS/2's own named-
     * object refcounting until the last fd anywhere closes. */
    erc = ptyAllocEnd(fhWanted, fFlags, sh, hmtx, mtxGen, hevIn, hevOut, fMaster, pfh);
    if (erc)
    {
        FS_VAR_SAVE_LOAD();
        DosCloseEventSem(hevIn); DosCloseEventSem(hevOut);
        DosCloseMutexSem(hmtx);  DosFreeMem(pvShared);
        FS_RESTORE();
        return erc;
    }
    return 0;

fail:
    if (hevIn  != NULLHANDLE) DosCloseEventSem(hevIn);
    if (hevOut != NULLHANDLE) DosCloseEventSem(hevOut);
    if (hmtx   != NULLHANDLE) DosCloseMutexSem(hmtx);
    if (pvShared)             DosFreeMem(pvShared);
    FS_RESTORE();
    return -__libc_native2errno(rc);
}


/**
 * Open a new slave fd on the pty named @a pszName ("/dev/pty/<id>", as
 * openpty() and ptsname() hand out, or the \SHAREMEM name). Used by openpts()
 * and by open() of a pty name.
 *
 * @returns 0 with *pfh set, or a negative -errno: -ENOENT for no such pty,
 *          -EIO while the slave is locked (posix_openpt() without unlockpt()).
 */
int __libc_ptyOpenSlave(const char *pszName, unsigned fFlags, int *pfh)
{
    unsigned id;
    char     szShm[64];
    int      erc, fh = -1;
    if (!pszName || pty_id_from_name(pszName, &id) != 0)
        return -ENOENT;
    snprintf(szShm, sizeof szShm, "\\SHAREMEM\\LIBCPTY\\%08x", id);
    /* Refuse a locked slave BEFORE binding an fd: a bound-then-closed slave
     * would count as the slave having come and gone, i.e. a hang-up. */
    {
        PVOID  pv = NULL;
        ULONG  rc;
        int    fLocked;
        FS_VAR_SAVE_LOAD();
        rc = DosGetNamedSharedMem(&pv, (PSZ)szShm, PAG_READ);
        if (rc != NO_ERROR) { FS_RESTORE(); return -ENOENT; }
        fLocked = ((__libc_PtyShared *)pv)->magic == PTY_SHARED_MAGIC
               && ((__libc_PtyShared *)pv)->cb == sizeof(__libc_PtyShared)
               && ((__libc_PtyShared *)pv)->fLocked;
        DosFreeMem(pv);
        FS_RESTORE();
        if (fLocked)
            return -EIO;
    }
    erc = ptyOpenByName(szShm, fFlags, 0 /*slave*/, -1 /*lowest free fd*/, &fh);
    if (erc)
        return erc == -EINVAL ? -ENOENT : erc;
    *pfh = fh;
    return 0;
}


/**
 * openpts() - attach to an existing pty's slave end by name, from another
 * process (a LIBC Next extension; there is no /dev/pts on OS/2). The
 * name is the string openpty() wrote to its @a name argument. @a flags may
 * add O_NONBLOCK and O_NOINHERIT. Returns a slave fd, or -1 with errno.
 */
int _STD(openpts)(const char *name, int flags)
{
    LIBCLOG_ENTER("name=%s flags=%#x\n", name ? name : "<null>", flags);
    int fh = -1, erc;
    unsigned fFlags = F_DEV | O_RDWR | (flags & O_NONBLOCK);
    if (flags & O_NOINHERIT)
        fFlags |= O_NOINHERIT | (FD_CLOEXEC << __LIBC_FH_FDFLAGS_SHIFT);
    if (!name) { errno = EINVAL; LIBCLOG_ERROR_RETURN_INT(-1); }
    erc = __libc_ptyOpenSlave(name, fFlags, &fh);
    if (erc) { errno = -erc; LIBCLOG_ERROR_RETURN_INT(-1); }
    LIBCLOG_RETURN_INT(fh);
}


/*******************************************************************************
*   exec-inherit bridge (called from filehandles.c pack/unpack)               *
*******************************************************************************/

/** Pack side: if @a pFH is a pty end, report its shared-object id + which end.
 * @returns 0 (and fills *pId/*pfMaster) for a pty, -1 otherwise. */
int __libc_ptyPackInfo(PLIBCFH pFH, unsigned *pId, int *pfMaster)
{
    PLIBCPTYFH p = (PLIBCPTYFH)pFH;
    if (!pFH || !pFH->pOps || pFH->pOps->enmType != enmFH_Pty || !p->pShared)
        return -1;
    *pId      = p->pShared->id;
    *pfMaster = p->fMaster;
    return 0;
}


/** Make read() on pty fd @a fh -- blocked now or issued later -- return 0
 * (EOF) without consuming any input. Per descriptor: other fds on the same
 * tty, in this or any other process, read on normally.
 *
 * For the spawn stdin proxy: when a non-LIBC child exits, __spawnve must
 * unblock its fdMapper thread, which sits in read() on the caller's stdin. On
 * a pty that read otherwise waits for the next keystroke -- so the exec stub
 * cannot exit, the shell gets no SIGCHLD and prints no prompt until a key is
 * pressed, and that key is then fed to the dead child's pipe and lost.
 * @returns 0, or -1 if @a fh is not a pty. */
int __libc_ptyCancelRead(int fh)
{
    PLIBCPTYFH p = (PLIBCPTYFH)__libc_FH(fh);
    if (!p || !p->core.pOps || p->core.pOps->enmType != enmFH_Pty)
        return -1;
    p->fCancelRead = 1;
    pty_post(p->fMaster ? p->hevOut : p->hevIn);    /* wake it now, not next slice */
    return 0;
}


/** Unpack side: re-attach the shared tty object named by @a id in this (spawned)
 * process, binding the end at fd @a iFH with the inherited @a fFlags. */
int __libc_ptyInherit(int iFH, unsigned id, int fMaster, unsigned fFlags)
{
    char szShm[64];
    int  fh = -1, erc;
    snprintf(szShm, sizeof szShm, "\\SHAREMEM\\LIBCPTY\\%08x", id);
    erc = ptyOpenByName(szShm, fFlags, fMaster, iFH, &fh);
    return erc ? erc : 0;
}


/** open("/dev/tty") support. The controlling terminal is the pty slave sitting
 * on fd 0/1/2 (the process's stdin/out/err). bash's readline opens "/dev/tty"
 * for rl_instream; kLIBC rewrites that to the CON device, which for a process
 * spawned without a real console read()s EINVAL -> readline spins (editing on) or
 * sees EOF and quits (editing off). Here we instead bind a fresh slave fd to the
 * SAME shared tty object, so "/dev/tty" reads the real pty. Returns 0 with *pfh
 * set, or -1 if this process has no pty on 0/1/2 (caller falls back to CON). */
int __libc_ptyOpenControllingTty(unsigned fFlags, int *pfh)
{
    int fd;
    for (fd = 0; fd <= 2; fd++)
    {
        PLIBCFH    pFH = __libc_FH(fd);
        PLIBCPTYFH p   = (PLIBCPTYFH)pFH;
        if (pFH && pFH->pOps && pFH->pOps->enmType == enmFH_Pty && !p->fMaster && p->pShared)
        {
            char szShm[64];
            int  rcOpen;
            snprintf(szShm, sizeof szShm, "\\SHAREMEM\\LIBCPTY\\%08x", p->pShared->id);
            /* bind a fresh slave fd (lowest free) to the same shared tty object */
            rcOpen = ptyOpenByName(szShm, fFlags, 0 /*slave*/, -1, pfh) ? -1 : 0;
            return rcOpen;
        }
    }
    return -1;                              /* no controlling pty on 0/1/2 */
}

/** Look up @a fd as a pty master: returns the handle, or NULL with errno set
 * (EBADF: not an open fd; EINVAL: not a pty master). */
static PLIBCPTYFH ptyMasterFH(int fd)
{
    PLIBCFH    pFH = __libc_FH(fd);
    PLIBCPTYFH p   = (PLIBCPTYFH)pFH;
    if (!pFH)
    {
        errno = EBADF;
        return NULL;
    }
    if (!pFH->pOps || pFH->pOps->enmType != enmFH_Pty || !p->fMaster || !p->pShared)
    {
        errno = EINVAL;
        return NULL;
    }
    return p;
}


/**
 * posix_openpt() - open a new pty master. The slave is created locked:
 * grantpt() + unlockpt() unlock it, ptsname() names it, and open() of that
 * name (or openpts()) opens it.
 *
 * @a oflag must request O_RDWR and may add O_NOCTTY (a master never becomes
 * a controlling terminal here, so it has no further effect) and O_NOINHERIT
 * (close the fd on exec). Anything else is EINVAL.
 */
int _STD(posix_openpt)(int oflag)
{
    LIBCLOG_ENTER("oflag=%#x\n", oflag);
    int      fh = -1, erc;
    unsigned id;
    unsigned fFlags = F_DEV | O_RDWR;
    if ((oflag & O_ACCMODE) != O_RDWR || (oflag & ~(O_ACCMODE | O_NOCTTY | O_NOINHERIT)))
    {
        errno = EINVAL;
        LIBCLOG_ERROR_RETURN_INT(-1);
    }
    if (oflag & O_NOINHERIT)
        fFlags |= O_NOINHERIT | (FD_CLOEXEC << __LIBC_FH_FDFLAGS_SHIFT);
    erc = ptyCreate(NULL, NULL, fFlags, 1 /*locked*/, &fh, &id);
    if (erc) { errno = -erc; LIBCLOG_ERROR_RETURN_INT(-1); }
    LIBCLOG_RETURN_INT(fh);
}

/** ptsname() - the slave's name for a master fd, derived from the shared object's
 * stored id. Forward-slash form; not thread-safe (static buffer, as POSIX
 * allows). NULL with EBADF or EINVAL if @a fd is not a pty master. */
char *_STD(ptsname)(int fd)
{
    static char buf[24];
    PLIBCPTYFH p = ptyMasterFH(fd);
    if (!p)
        return NULL;
    snprintf(buf, sizeof buf, "/dev/pty/%08x", p->pShared->id);
    return buf;
}

/** __libc_ptyTTYName() - ttyname() support: name ANY pty fd (master or
 * slave) as "/dev/pty/<id>", into the caller's buffer. Uses the id CACHED in the
 * PtyFH (ptyAllocEnd sets it for BOTH ends), not pShared->id, so it stays valid
 * in a forked child whose pShared may not be mapped -- exactly the sshd case
 * (openpty() in the parent, ttyname(slave) after fork). Returns 0 on a pty fd
 * (buf filled), -1/ENOTTY otherwise. Called from sys/__ttyname.c so ttyname()/
 * isatty-namers work on a pty; OpenSSH pty_allocate() fatal()s without it. */
int __libc_ptyTTYName(int fh, char *pszBuf, size_t cbBuf)
{
    PLIBCFH    pFH = __libc_FH(fh);
    PLIBCPTYFH p   = (PLIBCPTYFH)pFH;
    if (!pFH || !pFH->pOps || pFH->pOps->enmType != enmFH_Pty)
    {
        errno = ENOTTY;
        return -1;
    }
    snprintf(pszBuf, cbBuf, "/dev/pty/%08x", p->id);
    return 0;
}

/** grantpt() - OS/2 has no device nodes to chown/chmod, so there is nothing to
 * grant beyond checking that @a fd is a pty master. */
int _STD(grantpt)(int fd)
{
    return ptyMasterFH(fd) ? 0 : -1;
}

/** unlockpt() - allow the slave of master @a fd to be opened. */
int _STD(unlockpt)(int fd)
{
    PLIBCPTYFH p = ptyMasterFH(fd);
    if (!p)
        return -1;
    p->pShared->fLocked = 0;
    return 0;
}
