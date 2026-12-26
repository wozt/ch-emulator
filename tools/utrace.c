/* utrace <tid> [seconds] — capture utopia ioctl payloads at syscall entry
 * ARM32: r7=syscall nr, r0=fd, r1=cmd, r2=arg. ioctl nr = 54 on ARM EABI. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ptrace.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/uio.h>
#include <time.h>
#include <errno.h>

/* pt_regs layout for ARM: r0..r12, sp, lr, pc, cpsr — 18 regs */
#define REGS_N 18

static unsigned long peek(pid_t pid, unsigned long addr) {
    return ptrace(PTRACE_PEEKDATA, pid, (void*)addr, 0);
}

int main(int argc, char **argv) {
    pid_t tid = atoi(argv[1]);
    int secs = argc > 2 ? atoi(argv[2]) : 10;
    if (ptrace(PTRACE_ATTACH, tid, 0, 0) < 0) { perror("attach"); return 1; }
    int status;
    waitpid(tid, &status, 0);
    if (ptrace(PTRACE_SYSCALL, tid, 0, 0) < 0) { perror("syscall"); return 1; }
    time_t end = time(NULL) + secs;
    int in_syscall = 0;
    while (time(NULL) < end) {
        if (waitpid(tid, &status, 0) < 0) break;
        if (WIFEXITED(status) || WIFSIGNALED(status)) break;
        struct user_regs { unsigned long r[REGS_N]; } regs;
        struct iovec io = { &regs, sizeof(regs) };
        if (ptrace(PTRACE_GETREGSET, tid, (void*)1 /*NT_PRSTATUS*/, &io) < 0) {
            /* fallback: GETREGS */
            if (ptrace(PTRACE_GETREGS, tid, 0, &regs) < 0) { perror("getregs"); break; }
        }
        unsigned long sc = regs.r[7];
        if (!in_syscall) {
            /* syscall entry */
            if (sc == 54 && ((regs.r[1] >> 8) & 0xff) == 0x55) {
                unsigned long argp = regs.r[2];
                unsigned long w0 = peek(tid, argp);
                unsigned long w1 = peek(tid, argp + 4);
                unsigned long a0 = peek(tid, w1);
                unsigned long a1 = peek(tid, w1 + 4);
                unsigned long a2 = peek(tid, w1 + 8);
                unsigned long a3 = peek(tid, w1 + 12);
                printf("cmd=%lu(0x%lx) parg=0x%lx args: %08lx %08lx %08lx %08lx\n",
                       w0, w0, w1, a0, a1, a2, a3);
                fflush(stdout);
            } else if (sc == 999) {
                printf("ioctl other-fd=%lu nr=0x%lx\n", regs.r[0], regs.r[1]);
                fflush(stdout);
            }
            in_syscall = 1;
        } else {
            in_syscall = 0;
        }
        if (ptrace(PTRACE_SYSCALL, tid, 0, 0) < 0) break;
    }
    ptrace(PTRACE_DETACH, tid, 0, 0);
    return 0;
}
