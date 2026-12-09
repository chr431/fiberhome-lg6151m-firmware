/* pluginsandbox - start a plugin host where it can do nothing but talk.
 *
 * The confinement of ADR-0054 (the design's section 7), built in this order
 * before the plugin's first byte is read:
 *
 *  1. the runner opens the host binary, because its path will not exist once
 *     the root has changed;
 *  2. the owner process creates the namespaces - mount, pid (empty), network
 *     (empty), ipc, uts - and forks again: a pid namespace takes effect for
 *     the children of the process that made it, so the second is PID 1 there
 *     and becomes the host;
 *  3. the host swaps the root for a tmpfs holding only the package's text,
 *     read-only; opens three descriptors to nothing and the channel in its
 *     place; drops to the plugin's account; sets the limits and the first
 *     seccomp filter; and starts the host binary through the open descriptor
 *     - the one exec of a run;
 *  4. the host adds its own, stricter filter before it reads a byte;
 *  5. the owner waits and passes the host's wait status up a pipe. The
 *     deadline is the runner's: a TERM to the owner kills PID 1 of the
 *     namespace, and the owner's process group - which the host cannot leave
 *     - is killed after it.
 *
 * The owner never returns on success: it is a process, not a function. The
 * package's rules are checked here too, on every run, the way a hook's path
 * is checked. Original code, MIT.
 */
#ifndef PLUGINSANDBOX_H
#define PLUGINSANDBOX_H

#include <stddef.h>
#include <sys/types.h>

#include "pluginmanifest.h"

/* A package on every run: a directory in place, root's, holding plugin.json
 * and at most eight .lua files - regular files, no link, no other file; a
 * manifest that passes its own rules against the links the image has and the
 * capabilities it serves; and the manifest's entry among the files. 0 with
 * the manifest in *m when the runner will start it, -1 and the reason when
 * it has stopped validating. */
int plugin_package_check(const char *dir, const char *id, const char *const *links,
                         size_t nlinks, unsigned caps, struct plugin_manifest *m,
                         char *err, size_t errsz);

/* A host binary the runner will start: a regular file in place, root's,
 * executable. */
int plugin_host_check(const char *path, char *err, size_t errsz);

struct plugin_sandbox {
    pid_t owner;                /* the process that holds the namespaces */
    int chan;                   /* the runner's end of the channel */
    int status_fd;              /* where the owner reports how the host ended */
};

struct plugin_sandbox_req {
    const char *host;           /* the host binary */
    const char *package;        /* the package's directory */
    const char *root;           /* an empty directory the caller made: the
                                 * tmpfs is mounted over it in the owner's
                                 * mount namespace, and the caller removes it */
    uid_t uid;                  /* the plugin's account */
    gid_t gid;
    long address_space_bytes;   /* 0 = the design's 32 MiB */
    int cpu_seconds;            /* 0 = the design's 10 s */
};

/* Fork the owner. 0 and a sandbox to finish; -1 and the reason. */
int plugin_sandbox_start(const struct plugin_sandbox_req *req, struct plugin_sandbox *sb,
                         char *err, size_t errsz);

/* What the host came to. */
struct plugin_exit {
    int known;                  /* 0 when the owner did not report */
    int exited;                 /* the host exited; 0 when a signal ended it */
    int code;
    int signal;
    int setup_errno;            /* set when the sandbox itself could not be built */
    char step[24];              /* and the step it stopped at */
};

/* Stop the host if it still runs, reap the owner, and say how the host ended. */
int plugin_sandbox_finish(struct plugin_sandbox *sb, struct plugin_exit *how);

#endif /* PLUGINSANDBOX_H */
