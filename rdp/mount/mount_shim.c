/* Mounts a FUSE folder through fusermount3 and moves messages between it and the kernel. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

typedef struct rm_mount {
    int device; /* where the kernel asks, or -1 */
    int keeper; /* fusermount3 unmounts when this closes, however we end */
    pid_t helper;
    char folder[256];
} rm_mount;

static void rm_free(rm_mount *m) {
    if (m->device >= 0) close(m->device);
    if (m->keeper >= 0) close(m->keeper);
    if (m->helper > 0) while (waitpid(m->helper, NULL, 0) < 0 && errno == EINTR) {}
    if (m->folder[0]) rmdir(m->folder);
    free(m);
}

void rm_close(rm_mount *m) { rm_free(m); }

/* fusermount3 opens the device, as it is the one that may mount it, and passes it on. */
static int receive_device(int from) {
    char byte;
    union { struct cmsghdr head; char room[CMSG_SPACE(sizeof(int))]; } control;
    struct iovec data = {.iov_base = &byte, .iov_len = 1};
    struct msghdr message = {.msg_iov = &data, .msg_iovlen = 1, .msg_control = control.room, .msg_controllen = sizeof control.room};
    ssize_t n;
    while ((n = recvmsg(from, &message, MSG_CMSG_CLOEXEC)) < 0 && errno == EINTR) {}
    struct cmsghdr *c = n > 0 ? CMSG_FIRSTHDR(&message) : NULL;
    if (!c || c->cmsg_type != SCM_RIGHTS) return -1;
    int fd;
    memcpy(&fd, CMSG_DATA(c), sizeof fd);
    return fd;
}

static pid_t start_helper(const char *folder, const char *options, int socket) {
    /* The helper finds its end of the socket under this number, and nothing else of ours. */
    enum { SOCKET = 3 };
    size_t count = 0;
    while (environ[count]) count++;
    char **with = calloc(count + 2, sizeof *with);
    if (!with) return -1;
    memcpy(with, environ, count * sizeof *with);
    with[count] = "_FUSE_COMMFD=3";

    char *const words[] = {"fusermount3", "-o", (char *)options, "--", (char *)folder, NULL};
    pid_t pid = -1;
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, socket, SOCKET);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    if (posix_spawnp(&pid, words[0], &actions, NULL, words, with) != 0) pid = -1;
    posix_spawn_file_actions_destroy(&actions);
    free(with);
    return pid;
}

/* Removes the empty folders of processes that were killed. What is mounted or in use stays. */
static void sweep(const char *runtime) {
    DIR *all = opendir(runtime);
    if (!all) return;
    for (struct dirent *e; (e = readdir(all));) {
        int pid = 0;
        if (sscanf(e->d_name, "blood-rdp-%d-", &pid) == 1 && pid > 0 && kill(pid, 0) != 0 && errno == ESRCH)
            unlinkat(dirfd(all), e->d_name, AT_REMOVEDIR);
    }
    closedir(all);
}

static rm_mount *rm_new(void) {
    rm_mount *m = calloc(1, sizeof *m);
    if (m) m->device = m->keeper = -1;
    return m;
}

/* Mounts the folder, which is there, or frees everything. */
static rm_mount *rm_attach(rm_mount *m, const char *options) {
    int ends[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) != 0) goto fail;
    m->keeper = ends[0];
    m->helper = start_helper(m->folder, options, ends[1]);
    close(ends[1]);
    if (m->helper < 0) goto fail;
    m->device = receive_device(m->keeper);
    if (m->device < 0 || fcntl(m->device, F_SETFL, O_RDWR | O_NONBLOCK) != 0) goto fail;
    return m;
fail:
    rm_free(m);
    return NULL;
}

rm_mount *rm_open(void) {
    rm_mount *m = rm_new();
    if (!m) return NULL;
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (!runtime || *runtime != '/') runtime = "/tmp";
    sweep(runtime);
    int n = snprintf(m->folder, sizeof m->folder, "%s/blood-rdp-%d-XXXXXX", runtime, (int)getpid());
    if (n <= 0 || (size_t)n >= sizeof m->folder || !mkdtemp(m->folder)) {
        m->folder[0] = 0;
        rm_free(m);
        return NULL;
    }
    return rm_attach(m, "ro,nosuid,nodev,noatime,auto_unmount,fsname=blood-rdp,subtype=blood-rdp");
}

/* Every client gets a folder of its own: ~/tsclient, or ~/tsclient-2 if that is taken, and so on. */
rm_mount *rm_open_shares(void) {
    const char *home = getenv("HOME");
    struct stat above, here;
    if (!home || *home != '/' || stat(home, &above) != 0) return NULL;
    rm_mount *m = rm_new();
    if (!m) return NULL;
    for (int i = 1; i <= 99; i++) {
        int n = i == 1 ? snprintf(m->folder, sizeof m->folder, "%s/tsclient", home)
                       : snprintf(m->folder, sizeof m->folder, "%s/tsclient-%d", home, i);
        if (n <= 0 || (size_t)n >= sizeof m->folder) break;
        /* An empty folder that is no mount was left by a server that was killed. Removing it shows that it is. */
        if (lstat(m->folder, &here) == 0 && here.st_dev == above.st_dev && S_ISDIR(here.st_mode)) rmdir(m->folder);
        if (mkdir(m->folder, 0700) == 0) return rm_attach(m, "nosuid,nodev,noatime,auto_unmount,fsname=blood-rdp,subtype=blood-rdp");
        if (errno != EEXIST) break;
    }
    m->folder[0] = 0;
    rm_free(m);
    return NULL;
}

int32_t rm_fd(rm_mount *m) { return m->device; }

uint64_t rm_folder(rm_mount *m, uint8_t *out, size_t cap) {
    size_t n = strlen(m->folder);
    if (n > cap) n = cap;
    memcpy(out, m->folder, n);
    return n;
}

/* Reads the kernel's next question. Returns its length, or 0 if there is none now. */
uint64_t rm_read(rm_mount *m, uint8_t *out, size_t cap) {
    while (m->device >= 0) {
        ssize_t n = read(m->device, out, cap);
        if (n > 0) return (uint64_t)n;
        if (n < 0 && errno == EAGAIN) return 0;
        /* ENOENT: whoever asked has given up. */
        if (n < 0 && (errno == EINTR || errno == ENOENT)) continue;
        close(m->device); /* somebody unmounted it */
        m->device = -1;
    }
    return 0;
}

/* One whole answer. The kernel refuses it if whoever asked has given up, which is as good. */
void rm_write(rm_mount *m, const uint8_t *data, size_t n) {
    while (m->device >= 0 && write(m->device, data, n) < 0 && errno == EINTR) {}
}
