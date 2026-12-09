/* pluginseccomp - the two allow-lists a plugin host runs behind (ADR-0054).
 *
 * A plugin may not open a socket, start a process, signal one or become root
 * again, and the proof is not that the interpreter has no function for it: a
 * system call outside the list kills the process (SIGSYS). There are two
 * layers, and both are deny-by-default:
 *
 *  - the start layer, which the runner installs before the one exec of a run:
 *    what a static binary needs to start, plus read-only lookups;
 *  - the host layer, which the host installs before it reads a byte of the
 *    plugin: the same without exec and without the lookups, and with write
 *    allowed to the channel's descriptor alone.
 *
 * The filter is written for the architecture it is compiled for, and a call
 * made under another one is refused too. Original code, MIT.
 */
#ifndef PLUGINSECCOMP_H
#define PLUGINSECCOMP_H

/* 0 when the filter is in place in the calling thread, -1 and errno. The
 * caller must already have dropped every privilege it means to drop: a filter
 * is not a boundary until there is nothing left to gain. */
int plugin_seccomp_start(void);

/* `chan_fd` is the one descriptor the host may write to. */
int plugin_seccomp_host(int chan_fd);

#endif /* PLUGINSECCOMP_H */
