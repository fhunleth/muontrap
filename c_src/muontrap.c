// SPDX-FileCopyrightText: 2018 Frank Hunleth
// SPDX-FileCopyrightText: 2023 Jon Carstens
// SPDX-FileCopyrightText: 2025 Fernando Mumbach
// SPDX-FileCopyrightText: 2025 Médi-Rémi Hashim
// SPDX-FileCopyrightText: 2026 David Calvo
// SPDX-FileCopyrightText: 2026 Shawn McCool
//
// SPDX-License-Identifier: Apache-2.0

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// IMPORTANT:
// The FATAL* macros mirror err(3) and errx(3) which also exit. Exiting does not clean up
// the child process which defeats one of the reasons to use MuonTrap in the first place.
// Be careful to use these macros in places where the child is not running.
#ifdef DEBUG
static FILE *debug_fp = NULL;
#define INFO(MSG, ...) do { fprintf(debug_fp, "%d INFO:" MSG "\n", microsecs(), ## __VA_ARGS__); fflush(debug_fp); } while (0)
#define WARN(MSG, ...) do { fprintf(debug_fp, "%d WARN:" MSG "\n", microsecs(), ## __VA_ARGS__); fflush(debug_fp); } while (0)
#define WARNX(MSG, ...) do { fprintf(debug_fp, "%d WARN:" MSG "\n", microsecs(), ## __VA_ARGS__); fflush(debug_fp); } while (0)
#define FATAL(MSG, ...) do { fprintf(debug_fp, "%d  ERR:" MSG "\n", microsecs(), ## __VA_ARGS__); fflush(debug_fp); exit(EXIT_FAILURE); } while (0)
#define FATALX(MSG, ...) do { fprintf(debug_fp, "%d  ERR:" MSG "\n", microsecs(), ## __VA_ARGS__); fflush(debug_fp); exit(EXIT_FAILURE); } while (0)
#else
#define INFO(MSG, ...) ;
#define WARN(MSG, ...) ;
#define WARNX(MSG, ...) ;
#define FATAL(MSG, ...) do { fprintf(stderr, "MUONTRAP: " MSG "\n",  ## __VA_ARGS__); exit(EXIT_FAILURE); } while (0)
#define FATALX(MSG, ...) do { fprintf(stderr, "MUONTRAP: " MSG "\n",  ## __VA_ARGS__); exit(EXIT_FAILURE); } while (0)
#endif

// asprintf can fail, but it's so rare that it's annoying to see the checks in the code.
#define checked_asprintf(MSG, ...) do { if (asprintf(MSG, ## __VA_ARGS__) < 0) FATAL("asprintf"); } while (0)

static struct option long_options[] = {
    {"arg0", required_argument, 0, '0'},
    {"controller", required_argument, 0, 'c'},
    {"help",     no_argument,       0, 'h'},
    {"delay-to-sigkill", required_argument, 0, 'k'},
    {"group", required_argument, 0, 'g'},
    {"set", required_argument, 0, 's'},
    {"uid", required_argument, 0, 'u'},
    {"gid", required_argument, 0, 'a'},
    {"groups", required_argument, 0, 'G'},
    {"stdio-window", required_argument, 0, 'l'},
    {"capture-output", no_argument, 0, 'o'},
    {"capture-stderr", no_argument, 0, 'e'},
    {"capture-stderr-only", no_argument, 0, 'r'},
    {0,          0,                 0, 0 }
};

#define CGROUP_MOUNT_PATH "/sys/fs/cgroup"

struct controller_var {
    struct controller_var *next;
    const char *key;
    const char *value;
};

struct controller_info {
    const char *name;

    struct controller_var *vars;
    struct controller_info *next;
};

static struct controller_info *controllers = NULL;
static const char *cgroup_path = NULL;
static char *full_cgroup_path = NULL;
static char *cgroup_procs_file = NULL;
static int brutal_kill_wait_ms = 500;
static uid_t run_as_uid = 0; // 0 means don't set, since we don't support privilege escalation
static gid_t run_as_gid = 0; // 0 means don't set, since we don't support privilege escalation
static const char *run_as_user_name = NULL; // set when --uid was a name; triggers initgroups()
static gid_t run_as_pw_gid = 0;  // primary gid from getpwnam(); used as initgroups()'s extra gid

// Supplementary group handling. NGROUPS_MAX is the kernel limit (typically
// 65536 on Linux); we cap our own buffer well below that. setgroups() requires
// privileges, so this must be applied before setuid().
#define MAX_SUPPLEMENTARY_GROUPS 256
static int explicit_groups = 0;        // 1 if --groups was given (even with empty list)
static int num_explicit_groups = 0;
static gid_t explicit_group_ids[MAX_SUPPLEMENTARY_GROUPS];

static int signal_pipe[2] = { -1, -1};
static int stdout_pipe[2] = { -1, -1};
static int stderr_pipe[2] = { -1, -1};

#define DEFAULT_STDIO_WINDOW 10240 // Allow up to 10 KB out to Elixir at a time
#define ACK_WAIT_TIMEOUT_MS 10000 // Max time to wait for stdio acks before exiting
#define DRAIN_TIMEOUT_MS 10000 // Max time to spend draining stdio after the child exits
static int stdio_bytes_max = DEFAULT_STDIO_WINDOW;
static int stdio_bytes_avail = DEFAULT_STDIO_WINDOW;
static int capture_output = 0; // Don't capture output by default
static int capture_stderr = 0; // If capturing output, don't capture stderr by default
static int capture_stderr_only = 0; // Capture stderr only, ignore stdout

#define FOREACH_CONTROLLER for (struct controller_info *controller = controllers; controller != NULL; controller = controller->next)

static void move_pid_to_cgroups(pid_t pid);

static void usage()
{
    printf("Usage: muontrap [OPTION] -- <program> <args>\n");
    printf("\n");
    printf("Options:\n");

    printf("--arg0,-0 <arg0>\n");
    printf("--controller,-c <cgroup controller> (may be specified multiple times)\n");
    printf("--group,-g <cgroup path>\n");
    printf("--set,-s <cgroup variable>=<value>\n (may be specified multiple times)\n");
    printf("--delay-to-sigkill,-k <milliseconds>\n");
    printf("--stdio-window <bytes>\n");
    printf("--capture-output\n");
    printf("--capture-stderr\n");
    printf("--capture-stderr-only\n");
    printf("--uid <uid/user> drop privilege to this uid or user\n");
    printf("--gid <gid/group> drop privilege to this gid or group\n");
    printf("--groups <list> set supplementary groups (comma-separated gids/names;\n");
    printf("                empty string drops all). Overrides initgroups().\n");
    printf("-- the program to run and its arguments come after this\n");
}

static int microsecs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (ts.tv_sec * 1000000) + (ts.tv_nsec / 1000);
}

void sigchild_handler(int signum)
{
    if (signal_pipe[1] >= 0 &&
            write(signal_pipe[1], &signum, sizeof(signum)) < 0)
        WARN("write(signal_pipe)");
}

void enable_signal_handlers()
{
    struct sigaction sa;
    sa.sa_handler = sigchild_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;

    sigaction(SIGCHLD, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGQUIT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
}

void disable_signal_handlers()
{
    sigaction(SIGCHLD, NULL, NULL);
    sigaction(SIGINT, NULL, NULL);
    sigaction(SIGQUIT, NULL, NULL);
    sigaction(SIGTERM, NULL, NULL);
}

static int fork_exec(const char *path, char *const *argv)
{
    INFO("Running %s", path);
    for (char *const *arg = argv; *arg != NULL; arg++) {
        INFO("  arg: %s", *arg);
    }

    pid_t pid = fork();
    if (pid == 0) {
        // child

        // Move to the container
        if (cgroup_path)
            move_pid_to_cgroups(getpid());

        // muontrap's stdin carries flow control acknowledgments from Erlang,
        // so don't let the child read them.
        int stdin_fd = open("/dev/null", O_RDONLY);
        if (stdin_fd < 0)
            FATAL("Can't open /dev/null");

        if (dup2(stdin_fd, STDIN_FILENO) < 0)
            FATAL("dup2 STDIN_FILENO");

        close(stdin_fd);

        if (capture_stderr_only) {
            // Capture stderr only, send stdout to /dev/null
            int dev_null_fd = open("/dev/null", O_WRONLY);
            if (dev_null_fd < 0)
                FATAL("Can't open /dev/null");

            // Send stdout to /dev/null
            if (dup2(dev_null_fd, STDOUT_FILENO) < 0)
                FATAL("dup2 STDOUT_FILENO");

            // Capture stderr
            if (dup2(stderr_pipe[1], STDERR_FILENO) < 0)
                FATAL("dup2 STDERR_FILENO");

            close(dev_null_fd);
        } else if (capture_output) {
            // Replace stdout a with flow controlled versions
            if (dup2(stdout_pipe[1], STDOUT_FILENO) < 0)
                FATAL("dup2 STDOUT_FILENO");

            // If capturing stderr too, do the same thing.
            if (capture_stderr) {
                if (dup2(stderr_pipe[1], STDERR_FILENO) < 0)
                    FATAL("dup2 STDERR_FILENO");
            }
        } else {
            // Not capturing stdout, so send it to /dev/null to get it dropped with as little processing as possible
            int dev_null_fd = open("/dev/null", O_WRONLY);
            if (dev_null_fd < 0)
                FATAL("Can't open /dev/null");

            if (dup2(dev_null_fd, STDOUT_FILENO) < 0)
                FATAL("dup2 STDOUT_FILENO");

            // If not capturing output at all, but the user says to capture
            // stderr, send stderr to /dev/null as well. As odd as this sounds
            // here, it's due to the `:stderr_to_stdout` option mapping to
            // `capture_stderr`.
            if (capture_stderr) {
                if (dup2(dev_null_fd, STDERR_FILENO) < 0)
                    FATAL("dup2 STDERR_FILENO");
            }

            close(dev_null_fd);
        }

        // Drop/change privilege if requested
        // See https://wiki.sei.cmu.edu/confluence/display/c/POS36-C.+Observe+correct+revocation+order+while+relinquishing+privileges
        if (run_as_gid > 0 && setgid(run_as_gid) < 0)
            FATAL("setgid(%d)", run_as_gid);

        // Supplementary groups must be set before setuid() drops root.
        // Explicit --groups wins; otherwise, if --uid was a username, fall back
        // to initgroups() so /etc/group memberships apply. A numeric --uid with
        // no --groups leaves the parent's supplementary groups in place.
        if (explicit_groups) {
            if (setgroups(num_explicit_groups, explicit_group_ids) < 0)
                FATAL("setgroups()");
        } else if (run_as_user_name) {
            // Pass the effective primary gid so initgroups() doesn't add the
            // user's passwd gid as a supplementary group when --gid has
            // overridden the primary.
            gid_t init_gid = (run_as_gid > 0) ? run_as_gid : run_as_pw_gid;
            if (initgroups(run_as_user_name, init_gid) < 0)
                FATAL("initgroups(%s)", run_as_user_name);
        }

        if (run_as_uid > 0 && setuid(run_as_uid) < 0)
            FATAL("setuid(%d)", run_as_uid);

        execvp(path, argv);

        // Not supposed to reach here.
        exit(EXIT_FAILURE);
    } else {

        return pid;
    }
}

static int mkdir_p(const char *abspath, int start_index)
{
    int rc = 0;
    int last_errno = 0;
    char *group_path = strdup(abspath);
    for (int i = start_index; ; i++) {
        if (group_path[i] == '/' || group_path[i] == 0) {
            char save = group_path[i];
            group_path[i] = 0;
            rc = mkdir(group_path, 0755);
            if (rc < 0)
                last_errno = errno;

            group_path[i] = save;
            if (save == 0)
                break;
        }
    }
    free(group_path);

    // Return the last call to mkdir since that's the one that matters
    // and earlier directories are likely already created.
    errno = last_errno;
    return rc;
}

static void create_cgroups()
{
    int start_index = strlen(CGROUP_MOUNT_PATH) + 1;
    INFO("Create cgroup: mkdir -p %s", full_cgroup_path);
    if (mkdir_p(full_cgroup_path, start_index) < 0) {
        if (errno == EEXIST)
            FATALX("'%s' already exists. Please specify a deeper group_path or clean up the cgroup",
                 full_cgroup_path);
        else
            FATAL("Couldn't create '%s'. Check permissions.", full_cgroup_path);
    }
}

static int write_file(const char *path, const char *value)
{
   FILE *fp = fopen(path, "w");
   if (!fp)
       return -1;

   int rc = fwrite(value, 1, strlen(value), fp);
   fclose(fp);
   return rc;
}

static int controller_listed(const char *buf, const char *name)
{
    size_t name_len = strlen(name);
    const char *p = buf;
    while ((p = strstr(p, name)) != NULL) {
        int prev_ok = (p == buf || isspace((unsigned char) p[-1]));
        int next_ok = (p[name_len] == 0 || isspace((unsigned char) p[name_len]));
        if (prev_ok && next_ok)
            return 1;
        p++;
    }
    return 0;
}

static void enable_controllers()
{
    // In cgroup v2, controllers must be enabled in the parent cgroup's
    // subtree_control before they're available to children. Best-effort:
    // failures here are silently ignored because the parent's subtree_control
    // may already be set up by systemd or root, and writing to it may not be
    // permitted. verify_controllers_available() below catches the real
    // failure case (controller not present in our cgroup.controllers).
    char *parent_path = strdup(full_cgroup_path);
    char *last_slash = strrchr(parent_path, '/');
    if (!last_slash || last_slash == parent_path) {
        free(parent_path);
        return;
    }
    *last_slash = '\0';

    char *subtree_control_file;
    checked_asprintf(&subtree_control_file, "%s/cgroup.subtree_control", parent_path);

    FOREACH_CONTROLLER {
        char *enable_str;
        checked_asprintf(&enable_str, "+%s", controller->name);
        INFO("Enable controller: echo '%s' > %s", enable_str, subtree_control_file);
        (void) write_file(subtree_control_file, enable_str);
        free(enable_str);
    }

    free(subtree_control_file);
    free(parent_path);
}

static void verify_controllers_available()
{
    char *controllers_file;
    checked_asprintf(&controllers_file, "%s/cgroup.controllers", full_cgroup_path);

    FILE *fp = fopen(controllers_file, "r");
    if (!fp)
        FATAL("Can't read '%s'", controllers_file);

    char buf[1024];
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    buf[n] = 0;
    fclose(fp);

    FOREACH_CONTROLLER {
        if (!controller_listed(buf, controller->name)) {
            FATALX("Controller '%s' is not available in '%s'.\n"
                   "Enable it in the parent cgroup's cgroup.subtree_control. "
                   "This usually requires root, e.g.:\n"
                   "  echo +%s | sudo tee %s/cgroup.subtree_control",
                   controller->name, full_cgroup_path,
                   controller->name, CGROUP_MOUNT_PATH);
        }
    }
    free(controllers_file);
}

static void update_cgroup_settings()
{
    FOREACH_CONTROLLER {
        for (struct controller_var *var = controller->vars;
             var != NULL;
             var = var->next) {
            char *setting_file;
            checked_asprintf(&setting_file, "%s/%s", full_cgroup_path, var->key);
            if (write_file(setting_file, var->value) < 0)
                FATAL("Error writing '%s' to '%s'", var->value, setting_file);
            free(setting_file);
        }
    }
}

static void move_pid_to_cgroups(pid_t pid)
{
    FILE *fp = fopen(cgroup_procs_file, "w");
    if (fp == NULL ||
        fprintf(fp, "%d", pid) < 0)
        FATAL("Can't add pid to %s", cgroup_procs_file);
    fclose(fp);
}

static void destroy_cgroups()
{
    // Only remove the final directory, since we don't keep track of
    // what we actually create.
    INFO("rmdir %s", full_cgroup_path);
    if (rmdir(full_cgroup_path) < 0) {
        INFO("Error removing %s (%s)", full_cgroup_path, strerror(errno));
        WARN("Error removing %s", full_cgroup_path);
    }
}

static int procfile_killall(const char *group_path, int sig)
{
    int children_killed = 0;

    FILE *fp = fopen(group_path, "r");
    if (!fp)
        return children_killed;

    int pid;
    while (fscanf(fp, "%d", &pid) == 1) {
        INFO("  kill -%d %d", sig, pid);
        kill(pid, sig);
        children_killed++;
    }
    fclose(fp);
    return children_killed;
}

static int kill_children(int sig)
{
    INFO("killall -%d from %s", sig, cgroup_procs_file);
    return procfile_killall(cgroup_procs_file, sig);
}

// Atomic kill via cgroup.kill (kernel 5.14+, 2021). On success, the kernel
// sends SIGKILL to every process in the cgroup in one shot. Returns 0 on
// success, -1 if cgroup.kill is unavailable (older kernel, no cgroup_path,
// or write failed). Caller falls back to per-pid signaling.
static int try_cgroup_kill()
{
    if (!full_cgroup_path)
        return -1;

    char *kill_file;
    checked_asprintf(&kill_file, "%s/cgroup.kill", full_cgroup_path);
    int rc = write_file(kill_file, "1");
    free(kill_file);

    if (rc < 0)
        return -1;

    INFO("cgroup.kill triggered");
    return 0;
}

#ifdef DEBUG
static void read_proc_cmdline(int pid, char *cmdline)
{
    char *cmdline_filename;

    checked_asprintf(&cmdline_filename, "/proc/%d/cmdline", pid);
    FILE *fp = fopen(cmdline_filename, "r");
    if (fp) {
        size_t len = fread(cmdline, 1, 128, fp);
        if (len > 0)
            cmdline[len] = 0;
        else
            strcpy(cmdline, "<NULL>");
        fclose(fp);
    } else {
        sprintf(cmdline, "Error reading %s", cmdline_filename);
    }

    free(cmdline_filename);
}

static void procfile_dump_children(const char *group_path)
{
    INFO("---Begin child list for %s", group_path);
    FILE *fp = fopen(group_path, "r");
    if (!fp) {
        INFO("Error reading child list!");
        return;
    }

    int pid;
    while (fscanf(fp, "%d", &pid) == 1) {
        char cmdline[129];
        read_proc_cmdline(pid, cmdline);
        INFO("  %d: %s", pid, cmdline);
    }
    fclose(fp);
    INFO("---End child list for %s", group_path);
}

static void dump_all_children_from_cgroups()
{
    if (cgroup_procs_file)
        procfile_dump_children(cgroup_procs_file);
}
#endif

static void finish_controller_init()
{
    // Verify cgroup v2 unified hierarchy is present.
    char *root_controllers;
    checked_asprintf(&root_controllers, "%s/cgroup.controllers", CGROUP_MOUNT_PATH);
    if (access(root_controllers, R_OK) < 0) {
        FATALX("cgroup v2 unified hierarchy not detected at %s.\n"
               "MuonTrap requires cgroup v2. See the MuonTrap docs for setup.",
               CGROUP_MOUNT_PATH);
    }
    free(root_controllers);

    checked_asprintf(&full_cgroup_path, "%s/%s", CGROUP_MOUNT_PATH, cgroup_path);
    checked_asprintf(&cgroup_procs_file, "%s/cgroup.procs", full_cgroup_path);
}

static int wait_for_sigchld(pid_t pid_to_match, int timeout_ms)
{
    struct pollfd fds[1];
    fds[0].fd = signal_pipe[0];
    fds[0].events = POLLIN;

    int end_timeout_us = microsecs() + (1000 * timeout_ms);
    int next_time_to_wait_ms = timeout_ms;
    do {
        INFO("poll - %d ms", next_time_to_wait_ms);
        if (poll(fds, 1, next_time_to_wait_ms) < 0) {
            if (errno == EINTR)
                continue;

            WARN("poll");
            return -1;
        }

        if (fds[0].revents) {
            int signal;
            ssize_t amt = read(signal_pipe[0], &signal, sizeof(signal));
            if (amt < 0) {
                WARN("read signal_pipe");
                return -1;
            }

            INFO("signal_pipe - SIGNAL %d", signal);
            switch (signal) {
            case SIGCHLD: {
                int status;
                pid_t pid = wait(&status);
                if (pid_to_match == pid) {
                    INFO("cleaned up matching pid %d.", pid);
                    return 0;
                }
                INFO("cleaned up pid %d.", pid);
                break;
            }

            case SIGTERM:
            case SIGQUIT:
            case SIGINT:
                return -1;

            default:
                WARNX("unexpected signal: %d", signal);
                return -1;
            }
        }

        next_time_to_wait_ms = (end_timeout_us - microsecs()) / 1000;
    } while (next_time_to_wait_ms > 0);

    INFO("timed out waiting for pid %d", pid_to_match);
    return -1;
}

static void cleanup_all_children()
{
    // In order to cleanup the cgroup, all processes need to exit.
    // The immediate child of muontrap will have either exited
    // at this point, so any other processes are orphaned descendents.
    // I.e., Their parent is now PID 1 and we won't get a SIGCHLD when
    // they die. We only know who they are since they're in the cgroup.

    // Prefer cgroup.kill (kernel 5.14+) for atomic kill of the whole cgroup.
    // Falls back to per-pid SIGKILL on older kernels. The per-pid kill loop
    // below also serves to wait for processes to actually exit before rmdir.
    (void) try_cgroup_kill();

    // Send every child a SIGKILL (no-op if cgroup.kill already did it)
    int children_left = kill_children(SIGKILL);
    if (children_left > 0) {
        INFO("Found %d pids and sent them a SIGKILL", children_left);
        // poll to see if the cleanup is done every 1 ms
        int poll_intervals = brutal_kill_wait_ms / 1;
        do {
            usleep(1000);

            // Check for children and send SIGKILLs again. This
            // handles the race where we a new process was spawned
            // when we iterated through the pids the previous time.
            children_left = kill_children(SIGKILL);
            INFO("%d pids are still around", children_left);
            poll_intervals--;
        } while (poll_intervals && children_left);

        if (children_left > 0) {
            WARNX("Failed to kill %d pids!", children_left);
#ifdef DEBUG
            dump_all_children_from_cgroups();
#endif
        }
    }
}

static void kill_child_nicely(pid_t child)
{
    // Start with SIGTERM
    int rc = kill(child, SIGTERM);
    INFO("kill -%d %d -> %d (%s)", SIGTERM, child, rc, rc < 0 ? strerror(errno) : "success");
    if (rc < 0)
        return;

    // Wait a little for the child to exit
    if (wait_for_sigchld(child, brutal_kill_wait_ms) < 0) {
        // Child didn't exit, so SIGKILL it.
        rc = kill(child, SIGKILL);
        INFO("kill -%d %d -> %d (%s)", SIGKILL, child, rc, rc < 0 ? strerror(errno) : "success");
        if (rc < 0)
            return;

        if (wait_for_sigchld(child, brutal_kill_wait_ms) < 0)
            WARNX("SIGKILL didn't work on %d", child);
    }
}

static struct controller_info *add_controller(const char *name)
{
    // If the controller exists, don't add it twice.
    for (struct controller_info *c = controllers; c != NULL; c = c->next) {
        if (strcmp(name, c->name) == 0)
            return c;
    }

    struct controller_info *new_controller = malloc(sizeof(struct controller_info));
    new_controller->name = name;
    new_controller->vars = NULL;
    new_controller->next = controllers;
    controllers = new_controller;

    return new_controller;
}

static void add_controller_setting(struct controller_info *controller, const char *key, const char *value)
{
    struct controller_var *new_var = malloc(sizeof(struct controller_var));
    new_var->key = key;
    new_var->value = value;
    new_var->next = controller->vars;
    controller->vars = new_var;
}

#if defined(__linux__)
static int process_stdio(int from_fd)
{
    ssize_t written;
    if (stdio_bytes_avail <= 0)
        return 0;

retry:
    written = splice(from_fd, NULL, STDOUT_FILENO, NULL, stdio_bytes_avail, SPLICE_F_MOVE);
    if (written < 0) {
        if (errno == EINTR)
            goto retry;

        WARN("failed to splice stdio (%d bytes)", stdio_bytes_avail);
        return -1;
    }
    stdio_bytes_avail -= written;
    return 0;
}
#else
static int process_stdio(int from_fd)
{
    if (stdio_bytes_avail <= 0)
        return 0;

    size_t max_to_read = stdio_bytes_avail > 4096 ? 4096 : stdio_bytes_avail;
    char buff[max_to_read];
    ssize_t got = read(from_fd, buff, max_to_read);

    if (got > 0) {
        for (ssize_t i = 0; i < got;) {
            ssize_t written = write(STDOUT_FILENO, &buff[i], got - i);

            if (written <= 0) {
                if (errno == EINTR)
                    continue;

                WARN("failed to copy stdio");
                return -1;
            }
            stdio_bytes_avail -= written;
            i += written;
        }
    }
    return 0;
}
#endif

// Process acknowledgments from Erlang for captured output. Returns -1 on
// EOF, a read error, or more acks than bytes sent.
static int process_acks()
{
    uint8_t acknowledgments[32];
    ssize_t amt = read(STDIN_FILENO, acknowledgments, sizeof(acknowledgments));
    if (amt > 0) {
        // More than one acknowledgment may have come in, so process them all.
        // NOTE: each ack is 1+its_value
        int total_acks = amt;
        for (ssize_t i = 0; i < amt; i++)
            total_acks += acknowledgments[i];

        stdio_bytes_avail += total_acks;
        if (stdio_bytes_avail > stdio_bytes_max) {
            WARNX("Too many acks %d/%d, got %d", (int) stdio_bytes_avail, (int) stdio_bytes_max, total_acks);
            return -1;
        }
    } else if (amt == 0) {
        INFO("eof on STDIN_FILENO");
        return -1;
    } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        INFO("read STDIN_FILENO error: %s", strerror(errno));
        return -1;
    }

    return 0;
}

// Wait for Erlang to acknowledge all captured output before exiting. Exiting
// with acks in flight makes the Erlang-side write fail with EPIPE, and the
// port kills the process that ran the command with reason :epipe.
static void wait_for_acks()
{
    struct pollfd fds[1];
    fds[0].fd = STDIN_FILENO;
    fds[0].events = POLLIN;

    while (stdio_bytes_avail < stdio_bytes_max) {
        int rc = poll(fds, 1, ACK_WAIT_TIMEOUT_MS);
        if (rc < 0 && errno == EINTR)
            continue;

        if (rc <= 0) {
            // Erlang should have acknowledged by now, so give up rather than hang.
            WARNX("gave up waiting for acks (%d/%d)", (int) stdio_bytes_avail, (int) stdio_bytes_max);
            return;
        }

        if (fds[0].revents & POLLHUP) {
            // Erlang closed the port, so no more acks are coming.
            return;
        }

        if (process_acks() < 0)
            return;
    }
}

// Forward output that the child left in the pipes.
//
// process_stdio() only moves as much as the flow control window allows, and
// child_wait_loop() stops polling the output fds once that window is empty, so
// returning when the child is reaped drops whatever is still queued. Everything
// the child wrote is in the pipe by now, so a zero-timeout poll is enough to
// recognize an empty one and this costs nothing when it already is. The timeout
// only applies if something that inherited the pipe outlives the child and
// keeps writing, since draining forever would hold up cleanup.
static void drain_stdio()
{
    int drain_fds[2];
    int num_fds = 0;

    if (capture_stderr_only) {
        drain_fds[num_fds++] = stderr_pipe[0];
    } else if (capture_output) {
        drain_fds[num_fds++] = stdout_pipe[0];
        if (capture_stderr)
            drain_fds[num_fds++] = stderr_pipe[0];
    }

    int end_timeout_us = microsecs() + (1000 * DRAIN_TIMEOUT_MS);
    struct pollfd fds[1];
    fds[0].events = POLLIN;

    for (int i = 0; i < num_fds; i++) {
        fds[0].fd = drain_fds[i];

        while (microsecs() - end_timeout_us < 0) {
            int rc = poll(fds, 1, 0);
            if (rc < 0 && errno == EINTR)
                continue;

            if (rc <= 0)
                break;

            if (stdio_bytes_avail <= 0)
                wait_for_acks();

            if (stdio_bytes_avail <= 0 || process_stdio(drain_fds[i]) < 0)
                return;
        }
    }
}

static int child_wait_loop(pid_t child_pid, int *still_running)
{
    struct pollfd fds[4];
    fds[0].fd = STDIN_FILENO;
    fds[0].events = POLLIN | POLLHUP; // POLLERR is implicit
    fds[1].fd = signal_pipe[0];
    fds[1].events = POLLIN;
    fds[2].fd = stdout_pipe[0];
    fds[2].events = POLLIN;
    fds[3].fd = stderr_pipe[0];
    fds[3].events = POLLIN;
    int poll_num = 2;

    for (;;) {
        poll_num = 2;
        // Also poll stdout and optionally stderr when capturing output and accepting stdio data
        if (capture_stderr_only && stdio_bytes_avail > 0) {
            // Only polling stderr in stderr-only mode
            // fds[2] will be stderr_pipe since we're not using stdout_pipe
            fds[2].fd = stderr_pipe[0];
            fds[2].events = POLLIN;
            poll_num++;
        } else if (capture_output && stdio_bytes_avail > 0) {
            poll_num++;

            if (capture_stderr)
                poll_num++;
        }

        if (poll(fds, poll_num, -1) < 0) {
            if (errno == EINTR)
                continue;

            WARN("poll");
            return EXIT_FAILURE;
        }

        if (fds[0].revents & POLLHUP) {
            // Erlang signals that it's done by closing stdin. Exit immediately.
            INFO("stdin closed. Exiting...");
            return EXIT_FAILURE;
        }

        if (fds[0].revents & POLLIN) {
            if (process_acks() < 0)
                return EXIT_FAILURE;
        }

        if (poll_num > 2 && fds[2].revents) {
            if (process_stdio(fds[2].fd) < 0)
                return EXIT_FAILURE;
        }

        if (poll_num > 3 && fds[3].revents) {
            if (process_stdio(fds[3].fd) < 0)
                return EXIT_FAILURE;
        }

        if (fds[1].revents) {
            int signal;
            ssize_t amt = read(signal_pipe[0], &signal, sizeof(signal));
            if (amt < 0) {
                WARN("read signal_pipe");
                return EXIT_FAILURE;
            }

            switch (signal) {
            case SIGCHLD: {
                int status;
                pid_t dying_pid = wait(&status);
                if (dying_pid == child_pid) {
                    // Let the caller know that the child isn't running and has been cleaned up
                    *still_running = 0;

                    int exit_status;
                    if (WIFSIGNALED(status)) {
                        // Crash on signal, return the signal in the exit status. See POSIX:
                        // http://pubs.opengroup.org/onlinepubs/9699919799/utilities/V3_chap02.html#tag_18_08_02
                        exit_status = 128 + WTERMSIG(status);
                        INFO("child terminated via signal %d. our exit status: %d", status, exit_status);
                    } else if (WIFEXITED(status)) {
                        exit_status = WEXITSTATUS(status);
                        INFO("child exited with exit status: %d", exit_status);
                    } else {
                        INFO("child terminated with unexpected status: %d", status);
                        exit_status = EXIT_FAILURE;
                    }

                    drain_stdio();
                    return exit_status;
                } else {
                    INFO("something else caused sigchild: pid=%d, status=%d. our child=%d", dying_pid, status, child_pid);
                }
                break;
            }

            case SIGTERM:
            case SIGQUIT:
            case SIGINT:
                return EXIT_FAILURE;

            default:
                WARNX("unexpected signal: %d", signal);
                return EXIT_FAILURE;
            }
        }
    }
}

int main(int argc, char *argv[])
{
#ifdef DEBUG
    char filename[64];
    sprintf(filename, "muontrap-%d.log", getpid());
    debug_fp = fopen(filename, "w");
    if (!debug_fp)
        debug_fp = stderr;
#endif
    INFO("muontrap argc=%d", argc);
    if (argc == 1) {
        usage();
        exit(EXIT_FAILURE);
    }

    int opt;
    char *argv0 = NULL;
    struct controller_info *current_controller = NULL;
    while ((opt = getopt_long(argc, argv, "a:c:g:hk:s:u:G:0:", long_options, NULL)) != -1) {
        switch (opt) {
        case 'a': // --gid
        {
            char *endptr;
            run_as_gid = strtoul(optarg, &endptr, 0);
            if (*endptr != '\0') {
                struct group *group = getgrnam(optarg);
                if (!group)
                    FATALX("Unknown group '%s'", optarg);
                run_as_gid = group->gr_gid;
            }
            if (run_as_gid == 0)
                FATALX("Setting the group to root or gid 0 is not allowed");
            break;
        }

        case 'c':
            current_controller = add_controller(optarg);
            break;

        case 'g':
            if (cgroup_path)
                FATALX("Only one cgroup group_path supported.");
            cgroup_path = optarg;
            break;

        case 'h':
            usage();
            exit(EXIT_SUCCESS);

        case 'k': // --delay-to-sigkill
            brutal_kill_wait_ms = strtoul(optarg, NULL, 0);
            break;

        case 'l': // --stdio-window
            stdio_bytes_max = strtol(optarg, NULL, 0);
            if (stdio_bytes_max < 16)
                stdio_bytes_max = 16;

            stdio_bytes_avail = stdio_bytes_max;
            break;

        case 'o': // --capture-output
            capture_output = 1;
            break;

        case 'e': // --capture-stderr
            capture_stderr = 1;
            break;

        case 'r': // --capture-stderr-only
            capture_stderr_only = 1;
            break;

        case 's':
        {
            if (!current_controller)
                FATALX("Specify a cgroup controller (-c) before setting a variable");

            char *equalsign = strchr(optarg, '=');
            if (!equalsign)
                FATALX("No '=' found when setting a variable: '%s'", optarg);

            // NULL terminate the key. We can do this since we're already modifying
            // the arguments by using getopt.
            *equalsign = '\0';
            add_controller_setting(current_controller, optarg, equalsign + 1);
            break;
        }

        case 'u': // --uid
        {
            char *endptr;
            run_as_uid = strtoul(optarg, &endptr, 0);
            if (*endptr != '\0') {
                struct passwd *passwd = getpwnam(optarg);
                if (!passwd)
                    FATALX("Unknown user '%s'", optarg);
                run_as_uid = passwd->pw_uid;
                run_as_pw_gid = passwd->pw_gid;
                run_as_user_name = optarg;
            }
            if (run_as_uid == 0)
                FATALX("Setting the user to root or uid 0 is not allowed");
            break;
        }

        case 'G': // --groups
        {
            explicit_groups = 1;
            num_explicit_groups = 0;
            // optarg is a comma-separated list of gids and/or group names.
            // An empty string means "no supplementary groups."
            char *list = strdup(optarg);
            if (!list)
                FATAL("strdup");
            char *saveptr = NULL;
            char *tok = strtok_r(list, ",", &saveptr);
            while (tok) {
                if (num_explicit_groups >= MAX_SUPPLEMENTARY_GROUPS)
                    FATALX("Too many supplementary groups (max %d)", MAX_SUPPLEMENTARY_GROUPS);

                // Treat the token as numeric only if it consists entirely of
                // digits. This rejects signed values like "-1" that strtoul
                // would otherwise silently wrap into a valid-looking gid.
                int is_numeric = (*tok != '\0');
                for (const char *p = tok; *p; p++) {
                    if (*p < '0' || *p > '9') {
                        is_numeric = 0;
                        break;
                    }
                }

                gid_t gid;
                if (is_numeric) {
                    errno = 0;
                    char *endptr;
                    unsigned long parsed = strtoul(tok, &endptr, 10);
                    gid = (gid_t)parsed;
                    if (errno == ERANGE || (unsigned long)gid != parsed)
                        FATALX("Group id '%s' is out of range", tok);
                } else {
                    struct group *grp = getgrnam(tok);
                    if (!grp)
                        FATALX("Unknown group '%s'", tok);
                    gid = grp->gr_gid;
                }
                if (gid == 0)
                    FATALX("Supplementary group id 0 is not allowed");
                explicit_group_ids[num_explicit_groups++] = gid;
                tok = strtok_r(NULL, ",", &saveptr);
            }
            free(list);
            break;
        }

        case '0': // --argv0
            argv0 = optarg;
            break;

        default:
            usage();
            exit(EXIT_FAILURE);
        }
    }

    if (argc == optind)
        FATALX("Specify a program to run");

    if (cgroup_path == NULL && controllers)
        FATALX("Specify a cgroup group_path (-g)");

    if (cgroup_path && !controllers)
        FATALX("Specify a cgroup controller (-c) if you specify a group_path");

    if (cgroup_path)
        finish_controller_init();

    // Finished processing commandline. Initialize and run child.

    if (pipe(signal_pipe) < 0)
        FATAL("pipe");
    if (fcntl(signal_pipe[0], F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(signal_pipe[1], F_SETFD, FD_CLOEXEC) < 0)
        WARN("fcntl(FD_CLOEXEC)");

    if (capture_stderr_only) {
        // Only capturing stderr, create stderr pipe
        if (pipe(stderr_pipe) < 0)
            FATAL("pipe");
        if (fcntl(stderr_pipe[0], F_SETFD, FD_CLOEXEC) < 0 ||
            fcntl(stderr_pipe[1], F_SETFD, FD_CLOEXEC) < 0)
            WARN("fcntl(FD_CLOEXEC)");
    } else if (capture_output) {
        if (pipe(stdout_pipe) < 0)
            FATAL("pipe");
        if (fcntl(stdout_pipe[0], F_SETFD, FD_CLOEXEC) < 0 ||
            fcntl(stdout_pipe[1], F_SETFD, FD_CLOEXEC) < 0)
            WARN("fcntl(FD_CLOEXEC)");

        if (capture_stderr) {
            if (pipe(stderr_pipe) < 0)
                FATAL("pipe");
            if (fcntl(stderr_pipe[0], F_SETFD, FD_CLOEXEC) < 0 ||
                fcntl(stderr_pipe[1], F_SETFD, FD_CLOEXEC) < 0)
                WARN("fcntl(FD_CLOEXEC)");
        }
    }

    enable_signal_handlers();

    if (cgroup_path) {
        create_cgroups();
        enable_controllers();
        verify_controllers_available();
        update_cgroup_settings();
    }

    const char *program_name = argv[optind];
    if (argv0)
        argv[optind] = argv0;
    pid_t pid = fork_exec(program_name, &argv[optind]);

    int still_running = 1;
    int exit_status = child_wait_loop(pid, &still_running);

    if (still_running) {
        // Kill our immediate child if it's still running
        kill_child_nicely(pid);
    }

    // Cleanup all descendents if using cgroups
    if (cgroup_path) {
        cleanup_all_children();
        destroy_cgroups();
    }
    disable_signal_handlers();

    wait_for_acks();
    exit(exit_status);
}
