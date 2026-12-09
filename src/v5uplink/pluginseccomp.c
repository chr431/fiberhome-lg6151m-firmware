#define _GNU_SOURCE
#include "pluginseccomp.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stddef.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#if defined(__aarch64__)
#define PLUGIN_AUDIT_ARCH AUDIT_ARCH_AARCH64
#elif defined(__x86_64__)
#define PLUGIN_AUDIT_ARCH AUDIT_ARCH_X86_64
#else
#error "the plugin host's seccomp filters are written for aarch64 and x86_64"
#endif

#define MAX_INSNS 192
#define MAX_NRS 96
#define GUARD_NONE 0xffffffffu     /* an argument value no guarded call carries */

/* The program in words, then the BPF:
 *   if (arch != ours) kill;
 *   nr = syscall number;
 *   if (nr is one of the guarded calls) -> its guard;
 *   if (nr is in the list)              -> allow;
 *   kill;
 *   guard: if (args[n] is one of two values, three for fcntl) allow; kill;
 *   allow.
 * A guard compares the low half of an argument: both architectures here are
 * little-endian, and a descriptor, a request number and an option fit in it. */
static struct sock_filter g_insns[MAX_INSNS];

static size_t g_n;

static void emit(unsigned code, unsigned jt, unsigned jf, unsigned k)
{
    if (g_n >= MAX_INSNS) {
        return;
    }
    g_insns[g_n].code = (unsigned short)code;
    g_insns[g_n].jt = (unsigned char)jt;
    g_insns[g_n].jf = (unsigned char)jf;
    g_insns[g_n].k = k;
    g_n++;
}

/* Where a forward jump lands. */
static void jump_here(size_t at)
{
    g_insns[at].jt = (unsigned char)(g_n - at - 1);
}

/* The numbers a static host needs, by layer - the set two C libraries were
 * measured making (glibc by the kernel's own log, musl under qemu-user's
 * trace), and no more. A call that is not here stops the host, and the run
 * says so by name: a missing number is a finding, not a noise. */
static size_t collect(unsigned *nrs, int strict)
{
    size_t n = 0;

#define ADD(nr) do { if (n < MAX_NRS) nrs[n++] = (unsigned)(nr); } while (0)
    ADD(__NR_read);
    /* musl's stdio fills a FILE by readv: a script is loaded through fread. */
    ADD(__NR_readv);
    /* Under the start layer a write goes anywhere it could - the three
     * descriptors are nothing; under the host layer it is guarded below. */
    if (!strict) {
        ADD(__NR_write);
        ADD(__NR_writev);
    }
    ADD(__NR_close);
    ADD(__NR_lseek);
    /* The channel speaks through send and recv, which are sendto and recvfrom
     * to the kernel - and the channel is the only socket a host can hold. */
    ADD(__NR_sendto);
    ADD(__NR_recvfrom);
    /* ... and waits for it by poll: which of the three a C library uses is
     * its choice (glibc polls, musl's aarch64 ppolls), so all three are here. */
#ifdef __NR_poll
    ADD(__NR_poll);
#endif
#ifdef __NR_ppoll
    ADD(__NR_ppoll);
#endif
#ifdef __NR_ppoll_time64
    ADD(__NR_ppoll_time64);
#endif
    ADD(__NR_fstat);
    ADD(__NR_newfstatat);
#ifdef __NR_statx
    ADD(__NR_statx);
#endif
    ADD(__NR_mmap);
    ADD(__NR_mprotect);
    ADD(__NR_munmap);
    ADD(__NR_mremap);
    ADD(__NR_brk);
    ADD(__NR_madvise);
    ADD(__NR_rt_sigaction);
    ADD(__NR_rt_sigprocmask);
    ADD(__NR_rt_sigreturn);
    ADD(__NR_getrandom);
    /* musl reads the wall clock through it when the vDSO is not there. */
#ifdef __NR_gettimeofday
    ADD(__NR_gettimeofday);
#endif
    ADD(__NR_futex);
    ADD(__NR_nanosleep);
    ADD(__NR_clock_nanosleep);
    ADD(__NR_clock_gettime);
    ADD(__NR_getpid);
    ADD(__NR_gettid);
    ADD(__NR_getuid);
    ADD(__NR_geteuid);
    ADD(__NR_getgid);
    ADD(__NR_getegid);
    ADD(__NR_exit_group);
    ADD(__NR_set_tid_address);
    ADD(__NR_set_robust_list);
#ifdef __NR_rseq
    ADD(__NR_rseq);
#endif
#if defined(__x86_64__) && defined(__NR_arch_prctl)
    ADD(__NR_arch_prctl);        /* a static C library sets its thread pointer with it */
#endif
    ADD(__NR_prlimit64);
    /* The package's own text is read through openat: the root is what stops
     * a host at anything else, not the call. */
    ADD(__NR_openat);
    if (!strict) {
        /* The one exec of a run, and the read-only lookups a host may want
         * while it starts. */
        ADD(__NR_execve);
#ifdef __NR_execveat
        ADD(__NR_execveat);
#endif
        ADD(__NR_getdents64);
        ADD(__NR_readlinkat);
        /* aarch64 has no access of its own: it goes through faccessat. */
#ifdef __NR_access
        ADD(__NR_access);
#endif
        ADD(__NR_faccessat);
#ifdef __NR_faccessat2
        ADD(__NR_faccessat2);
#endif
        ADD(__NR_uname);
        ADD(__NR_getcwd);
        ADD(__NR_getppid);
#ifdef __NR_get_robust_list
        ADD(__NR_get_robust_list);
#endif
    }
#undef ADD
    return n;
}

static int install(int strict, int chan_fd)
{
    unsigned nrs[MAX_NRS];
    size_t nnrs = collect(nrs, strict);
    /* A guarded call passes on one of two argument values - three for fcntl -
     * and on nothing else: isatty's one ioctl; what a C library asks of a
     * descriptor (the file flags and the close-on-exec mark its stdio asks,
     * and the mark musl's fstat asks of a number that answered EBADF); while
     * the start layer is the last one, the two prctls that stack a filter;
     * and once the host layer is on, a write, to the channel alone. */
    struct guard {
        unsigned nr;
        int arg;
        unsigned a;
        unsigned b;
        unsigned c;                /* GUARD_NONE when the call has two values */
    } guards[4];
    size_t nguards = 0;
    size_t at[4];
    size_t jallow[MAX_NRS + 8];
    size_t njallow = 0;
    size_t allow;
    struct sock_fprog prog;

    for (size_t i = 0; i < 4; i++) {
        guards[i].c = GUARD_NONE;
    }
    if (strict) {
        guards[nguards].nr = __NR_write;
        guards[nguards].arg = 0;
        guards[nguards].a = (unsigned)chan_fd;
        guards[nguards].b = (unsigned)chan_fd;
        nguards++;
        guards[nguards].nr = __NR_writev;
        guards[nguards].arg = 0;
        guards[nguards].a = (unsigned)chan_fd;
        guards[nguards].b = (unsigned)chan_fd;
        nguards++;
    }
    guards[nguards].nr = __NR_ioctl;
    guards[nguards].arg = 1;
    guards[nguards].a = TCGETS;
    guards[nguards].b = TCGETS;
    nguards++;
    /* musl's fstat is a fstatat on an empty path, and when the kernel answers
     * EBADF it asks F_GETFD to tell a bad descriptor from a kernel without the
     * flag. On the box that ask stopped the host by signal 31 (2026-12-05,
     * alpha.43.dev.7) wherever a plugin looked at a closed number; glibc
     * never makes it. The mark is a read of a descriptor the host already
     * holds: it gives nothing away that fstat does not. */
    guards[nguards].nr = __NR_fcntl;
    guards[nguards].arg = 1;
    guards[nguards].a = F_GETFL;
    guards[nguards].b = F_SETFD;
    guards[nguards].c = F_GETFD;
    nguards++;
    if (!strict) {
        guards[nguards].nr = __NR_prctl;
        guards[nguards].arg = 0;
        guards[nguards].a = PR_SET_NO_NEW_PRIVS;
        guards[nguards].b = PR_SET_SECCOMP;
        nguards++;
    }

    g_n = 0;
    emit(BPF_LD | BPF_W | BPF_ABS, 0, 0, offsetof(struct seccomp_data, arch));
    emit(BPF_JMP | BPF_JEQ | BPF_K, 1, 0, PLUGIN_AUDIT_ARCH);
    emit(BPF_RET | BPF_K, 0, 0, SECCOMP_RET_KILL_PROCESS);
    emit(BPF_LD | BPF_W | BPF_ABS, 0, 0, offsetof(struct seccomp_data, nr));
    /* The guarded calls leave the list for their guard. */
    for (size_t i = 0; i < nguards; i++) {
        at[i] = g_n;
        emit(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, guards[i].nr);
    }
    for (size_t i = 0; i < nnrs; i++) {
        jallow[njallow++] = g_n;
        emit(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, nrs[i]);
    }
    emit(BPF_RET | BPF_K, 0, 0, SECCOMP_RET_KILL_PROCESS);
    for (size_t i = 0; i < nguards; i++) {
        jump_here(at[i]);
        emit(BPF_LD | BPF_W | BPF_ABS, 0, 0,
             offsetof(struct seccomp_data, args[guards[i].arg]));
        jallow[njallow++] = g_n;
        emit(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, guards[i].a);
        if (guards[i].b != guards[i].a) {
            jallow[njallow++] = g_n;
            emit(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, guards[i].b);
        }
        if (guards[i].c != GUARD_NONE) {
            jallow[njallow++] = g_n;
            emit(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, guards[i].c);
        }
        emit(BPF_RET | BPF_K, 0, 0, SECCOMP_RET_KILL_PROCESS);
    }
    allow = g_n;
    emit(BPF_RET | BPF_K, 0, 0, SECCOMP_RET_ALLOW);

    for (size_t i = 0; i < njallow; i++) {
        g_insns[jallow[i]].jt = (unsigned char)(allow - jallow[i] - 1);
    }

    prog.len = (unsigned short)g_n;
    prog.filter = g_insns;
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        return -1;
    }
    if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0) {
        return -1;
    }
    return 0;
}

int plugin_seccomp_start(void)
{
    return install(0, -1);
}

int plugin_seccomp_host(int chan_fd)
{
    return install(1, chan_fd);
}
