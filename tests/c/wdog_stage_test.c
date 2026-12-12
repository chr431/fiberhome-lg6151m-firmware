/* wdog_stage_test - the real v5wdog binary in both of its stages, with a
 * regular file standing in for /dev/watchdog: open() succeeds, the ioctls
 * fail quietly, and the magic close - the one byte that decides whether the
 * kernel stops the dog - is there to read afterwards.
 *
 * The handover between the stages rests on that byte. The boot stage must
 * never write it (a hung rcS is reset only if the dog stays armed), and the
 * supervised stage must write it on a graceful stop (a reboot must not be
 * reset on the way down). What each stage decided is read back from the
 * kernel-log stand-in, the record a reset leaves behind. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "lg_util.h"

#define NAME "wdog_stage_test"

static int checks;
static int failures;

#define CHECK(cond) do { \
    checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        failures++; \
    } \
} while (0)

static const char *bin;
static char dir[] = "/tmp/wdog-stage-XXXXXX";
static char scratch[512];
static char dev[512];
static char kmsg[512];
static char pidfile[512];

/* Wait for a process to end, giving up well after anything under test
 * should. The test is a subreaper, so the boot stage - a grandchild started
 * by rcS's stand-in - is waited for here too. */
static int wait_for(pid_t pid, int *status)
{
    int i;

    for (i = 0; i < 400; i++) {
        if (waitpid(pid, status, WNOHANG) == pid) {
            return 1;
        }
        usleep(50000);
    }
    kill(pid, SIGKILL);
    (void)waitpid(pid, status, 0);
    return 0;
}

static char *slurp(const char *path)
{
    static char buf[16384];
    int fd;
    ssize_t n;

    buf[0] = '\0';
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        return buf;
    }
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n > 0) {
        buf[n] = '\0';
    }
    return buf;
}

static pid_t spawn(char *const argv[])
{
    pid_t pid = fork();

    if (pid == 0) {
        int null = open("/dev/null", O_RDWR);

        if (null >= 0) {
            dup2(null, 0);
            dup2(null, 1);
            dup2(null, 2);
        }
        execv(argv[0], argv);
        _exit(127);
    }
    return pid;
}

/* Wait until the kernel-log stand-in holds a line, bounded; on a timeout the
 * record is printed, since what the binary said instead is the diagnosis. */
static int logged(const char *needle)
{
    int i;

    for (i = 0; i < 100; i++) {
        if (strstr(slurp(kmsg), needle) != NULL) {
            return 1;
        }
        usleep(50000);
    }
    printf("  (no '%s' in the record; it holds: %s)\n", needle, slurp(kmsg));
    return 0;
}

static void empty(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT, 0644);

    if (fd >= 0) {
        close(fd);
    }
    if (truncate(path, 0) != 0 && errno != ENOENT) {
        printf("FAIL %s: cannot empty %s\n", NAME, path);
        failures++;
    }
}

static void reset(void)
{
    empty(dev);
    empty(kmsg);
    (void)unlink(pidfile);
}

/* 1. rcS's stand-in starts the boot stage, waits until it is armed, and
 *    exits: the stage must end by itself, write no magic close, and record
 *    the handover. */
static void boot_stage_hands_over_when_rcs_exits(void)
{
    char *argv[] = { (char *)bin, "--boot-stage", "--device", dev, "--kmsg", kmsg,
                     "--interval", "5", NULL };
    int status = 0;
    pid_t rcs, feeder;

    reset();
    rcs = fork();
    if (rcs == 0) {
        pid_t f = spawn(argv);
        FILE *fp = fopen(pidfile, "w");

        if (fp != NULL) {
            fprintf(fp, "%ld\n", (long)f);
            fclose(fp);
        }
        if (!logged("rcS runs under the dog")) {
            _exit(99);
        }
        usleep(200000);
        _exit(0);
    }
    CHECK(waitpid(rcs, &status, 0) == rcs);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    feeder = (pid_t)atol(slurp(pidfile));
    CHECK(feeder > 0);
    CHECK(wait_for(feeder, &status));
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(slurp(dev)[0] == '\0');
    CHECK(strstr(slurp(kmsg), "rcS finished; handing the dog over") != NULL);
}

/* 2. rcS that never returns: the budget, not the parent, ends the stage. */
static void boot_stage_releases_the_dog_at_its_budget(void)
{
    char *argv[] = { (char *)bin, "--boot-stage", "--device", dev, "--kmsg", kmsg,
                     "--interval", "1", "--budget", "1", NULL };
    int status = 0;
    pid_t pid;

    reset();
    pid = spawn(argv);
    CHECK(wait_for(pid, &status));
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 3);
    CHECK(slurp(dev)[0] == '\0');
    CHECK(strstr(slurp(kmsg), "releasing the dog") != NULL);
}

/* 3. The supervised stage disarms on a graceful stop: the byte is written. */
static void supervised_stage_disarms_on_sigterm(void)
{
    char *argv[] = { (char *)bin, "--device", dev, "--kmsg", kmsg, "--interval", "5",
                     "--super-sock", "/nonexistent/super.sock", "--netd-sock", "/nonexistent/netd.sock",
                     "--ssh-port", "1", "--ssh-port-file", "/nonexistent/ssh.port",
                     "--panic-streak", "/nonexistent/streak", NULL };
    int status = 0;
    pid_t pid;

    reset();
    pid = spawn(argv);
    CHECK(logged("armed "));
    CHECK(kill(pid, SIGTERM) == 0);
    CHECK(wait_for(pid, &status));
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(strcmp(slurp(dev), "V") == 0);
}

/* 4. The supervised stage started while another opener held the device (the
 *    handover still in flight): it keeps trying, and takes the device once
 *    it is free, without a restart. */
static void supervised_stage_takes_a_late_device(void)
{
    char *argv[] = { (char *)bin, "--device", dev, "--kmsg", kmsg, "--interval", "1",
                     "--super-sock", "/nonexistent/super.sock", "--netd-sock", "/nonexistent/netd.sock",
                     "--ssh-port", "1", "--ssh-port-file", "/nonexistent/ssh.port",
                     "--panic-streak", "/nonexistent/streak", NULL };
    int status = 0;
    int fd;
    pid_t pid;

    reset();
    (void)unlink(dev);
    pid = spawn(argv);
    CHECK(logged("retrying every 1s"));
    fd = open(dev, O_WRONLY | O_CREAT, 0644);
    CHECK(fd >= 0);
    close(fd);
    CHECK(logged("armed "));
    CHECK(kill(pid, SIGTERM) == 0);
    CHECK(wait_for(pid, &status));
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(strcmp(slurp(dev), "V") == 0);
}

/* 5. The port file: a port is read, and anything else is the fallback. */
static void ssh_port_file(void)
{
    int fd;

    snprintf(scratch, sizeof(scratch), "%s/port", dir);
    CHECK(lg_ssh_port(scratch, 22) == 22);
    fd = open(scratch, O_WRONLY | O_CREAT, 0644);
    CHECK(fd >= 0);
    CHECK(write(fd, "2222\n", 5) == 5);
    close(fd);
    CHECK(lg_ssh_port(scratch, 22) == 2222);
    CHECK(lg_ssh_port(scratch, 2022) == 2222);
    fd = open(scratch, O_WRONLY | O_TRUNC, 0644);
    CHECK(write(fd, "dropbear\n", 9) == 9);
    close(fd);
    CHECK(lg_ssh_port(scratch, 22) == 22);
    fd = open(scratch, O_WRONLY | O_TRUNC, 0644);
    CHECK(write(fd, "70000\n", 6) == 6);
    close(fd);
    CHECK(lg_ssh_port(scratch, 22) == 22);
    CHECK(lg_ssh_port("/nonexistent/ssh.port", 22) == 22);
}

/* 6. The supervised stage probes the port S40ssh serves, not a fixed 22, and
 *    follows it if it changes: the file is read on every cycle. */
static void supervised_stage_probes_the_published_port(void)
{
    char *argv[] = { (char *)bin, "--device", dev, "--kmsg", kmsg, "--interval", "1",
                     "--super-sock", "/nonexistent/super.sock", "--netd-sock", "/nonexistent/netd.sock",
                     "--ssh-port-file", scratch, "--panic-streak", "/nonexistent/streak", NULL };
    int status = 0;
    int fd;
    pid_t pid;

    reset();
    snprintf(scratch, sizeof(scratch), "%s/ssh.port", dir);
    (void)unlink(scratch);
    pid = spawn(argv);
    CHECK(logged("ssh probe on port 22"));
    fd = open(scratch, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0);
    CHECK(write(fd, "2222\n", 5) == 5);
    close(fd);
    CHECK(logged("ssh probe on port 2222"));
    CHECK(kill(pid, SIGTERM) == 0);
    CHECK(wait_for(pid, &status));
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(strcmp(slurp(dev), "V") == 0);
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s <path to v5wdog>\n", NAME);
        return 2;
    }
    bin = argv[1];
    if (mkdtemp(dir) == NULL) {
        fprintf(stderr, "%s: no scratch directory\n", NAME);
        return 2;
    }
    snprintf(dev, sizeof(dev), "%s/watchdog", dir);
    snprintf(kmsg, sizeof(kmsg), "%s/kmsg", dir);
    snprintf(pidfile, sizeof(pidfile), "%s/feeder.pid", dir);
    /* The stage's parent is a stand-in that exits on purpose; without this
     * the orphaned stage would go to init and its exit could not be read. */
    if (prctl(PR_SET_CHILD_SUBREAPER, 1) != 0) {
        fprintf(stderr, "%s: cannot become a subreaper\n", NAME);
        return 2;
    }

    boot_stage_hands_over_when_rcs_exits();
    boot_stage_releases_the_dog_at_its_budget();
    supervised_stage_disarms_on_sigterm();
    supervised_stage_takes_a_late_device();
    ssh_port_file();
    supervised_stage_probes_the_published_port();

    unlink(dev);
    unlink(kmsg);
    unlink(pidfile);
    rmdir(dir);
    printf("%s: %d checks, %d failures\n", NAME, checks, failures);
    return failures == 0 ? 0 : 1;
}
