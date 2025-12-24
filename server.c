#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <pwd.h>
#include <shadow.h>
#include <crypt.h>

#define MAX_LINE 1024
#define BACKLOG 16

typedef struct {
    int fd;
    bool authed;
    char user[64];
    char root[PATH_MAX];
    char cwd[PATH_MAX];
} session_t;

static ssize_t send_all(int fd, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, 0);
        if (n <= 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static ssize_t send_fmt(int fd, const char *fmt, ...) {
    char buf[MAX_LINE];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof(buf)) {
        return -1;
    }
    return send_all(fd, buf, (size_t)n);
}

static ssize_t recv_line(int fd, char *buf, size_t max) {
    size_t idx = 0;
    while (idx + 1 < max) {
        char c;
        ssize_t n = recv(fd, &c, 1, 0);
        if (n <= 0) {
            return n;
        }
        if (c == '\r') {
            continue;
        }
        buf[idx++] = c;
        if (c == '\n') {
            break;
        }
    }
    buf[idx] = '\0';
    return (ssize_t)idx;
}

static bool path_within_root(const char *root, const char *candidate) {
    size_t root_len = strlen(root);
    if (root_len == 1 && root[0] == '/') {
        return candidate[0] == '/';
    }
    if (strncmp(root, candidate, root_len) != 0) {
        return false;
    }
    if (candidate[root_len] == '\0') {
        return true;
    }
    return candidate[root_len] == '/';
}

static int authenticate_user(const char *user, const char *pass, char home_out[PATH_MAX]) {
    struct passwd *pw = getpwnam(user);
    if (!pw) {
        return -1;
    }

    const char *hash = pw->pw_passwd;
    struct spwd *sp = getspnam(user);
    if (sp && sp->sp_pwdp && sp->sp_pwdp[0] != '\0') {
        hash = sp->sp_pwdp;
    }

    if (!hash || hash[0] == '\0' || hash[0] == '!' || hash[0] == '*') {
        return -1;
    }

    char *crypted = crypt(pass, hash);
    if (!crypted || strcmp(crypted, hash) != 0) {
        return -1;
    }

    if (realpath(pw->pw_dir, home_out) == NULL) {
        return -1;
    }
    return 0;
}

static int resolve_existing(session_t *s, const char *arg, char out[PATH_MAX]) {
    char tmp[PATH_MAX];
    if (arg == NULL || *arg == '\0') {
        snprintf(tmp, sizeof(tmp), "%s", s->cwd);
    } else if (strcmp(arg, "/") == 0) {
        snprintf(tmp, sizeof(tmp), "%s", s->root);
    } else if (arg[0] == '/') {
        snprintf(tmp, sizeof(tmp), "%s%s", s->root, arg);
    } else {
        snprintf(tmp, sizeof(tmp), "%s/%s", s->cwd, arg);
    }

    if (realpath(tmp, out) == NULL) {
        return -1;
    }
    if (!path_within_root(s->root, out)) {
        errno = EACCES;
        return -1;
    }
    return 0;
}

static int resolve_new(session_t *s, const char *arg, char out[PATH_MAX]) {
    char combined[PATH_MAX];
    if (arg[0] == '/') {
        snprintf(combined, sizeof(combined), "%s%s", s->root, arg);
    } else {
        snprintf(combined, sizeof(combined), "%s/%s", s->cwd, arg);
    }

    char dirbuf[PATH_MAX];
    char filebuf[PATH_MAX];
    const char *slash = strrchr(combined, '/');
    if (slash == NULL) {
        snprintf(dirbuf, sizeof(dirbuf), "%s", s->cwd);
        snprintf(filebuf, sizeof(filebuf), "%s", combined);
    } else {
        size_t dlen = (size_t)(slash - combined);
        if (dlen >= sizeof(dirbuf)) {
            errno = ENAMETOOLONG;
            return -1;
        }
        memcpy(dirbuf, combined, dlen);
        dirbuf[dlen] = '\0';
        snprintf(filebuf, sizeof(filebuf), "%s", slash + 1);
    }

    char dir_real[PATH_MAX];
    if (realpath(dirbuf, dir_real) == NULL) {
        return -1;
    }
    if (!path_within_root(s->root, dir_real)) {
        errno = EACCES;
        return -1;
    }
    if (snprintf(out, PATH_MAX, "%s/%s", dir_real, filebuf) >= PATH_MAX) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

static void handle_pwd(session_t *s) {
    const char *path = s->cwd;
    size_t root_len = strlen(s->root);
    const char *rel = "/";
    if (strlen(path) > root_len) {
        rel = path + root_len;
    }
    send_fmt(s->fd, "OK %s\n", rel);
}

static void handle_list(session_t *s, const char *arg) {
    char path[PATH_MAX];
    if (resolve_existing(s, arg, path) < 0) {
        send_fmt(s->fd, "ERR %s\n", strerror(errno));
        return;
    }

    struct stat st;
    if (stat(path, &st) < 0 || !S_ISDIR(st.st_mode)) {
        send_fmt(s->fd, "ERR Not a directory\n");
        return;
    }

    DIR *dir = opendir(path);
    if (!dir) {
        send_fmt(s->fd, "ERR %s\n", strerror(errno));
        return;
    }

    send_fmt(s->fd, "OK\n");
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }

        char entry_path[PATH_MAX];
        snprintf(entry_path, sizeof(entry_path), "%s/%s", path, ent->d_name);
        if (stat(entry_path, &st) < 0) {
            continue;
        }
        char type = S_ISDIR(st.st_mode) ? 'd' : 'f';
        send_fmt(s->fd, "%c %lld %s\n", type, (long long)st.st_size, ent->d_name);
    }
    closedir(dir);
    send_fmt(s->fd, "END\n");
}

static void handle_cwd(session_t *s, const char *arg) {
    char path[PATH_MAX];
    if (resolve_existing(s, arg, path) < 0) {
        send_fmt(s->fd, "ERR %s\n", strerror(errno));
        return;
    }

    struct stat st;
    if (stat(path, &st) < 0 || !S_ISDIR(st.st_mode)) {
        send_fmt(s->fd, "ERR Not a directory\n");
        return;
    }

    snprintf(s->cwd, sizeof(s->cwd), "%s", path);
    send_fmt(s->fd, "OK\n");
}

static int send_file(int fd, int file_fd, off_t size) {
    char buf[4096];
    off_t remaining = size;
    while (remaining > 0) {
        ssize_t to_read = (remaining > (off_t)sizeof(buf)) ? (ssize_t)sizeof(buf) : (ssize_t)remaining;
        ssize_t n = read(file_fd, buf, (size_t)to_read);
        if (n <= 0) {
            return -1;
        }
        if (send_all(fd, buf, (size_t)n) < 0) {
            return -1;
        }
        remaining -= n;
    }
    return 0;
}

static int recv_file(int fd, int out_fd, long long size) {
    char buf[4096];
    long long remaining = size;
    while (remaining > 0) {
        ssize_t to_read = (remaining > (long long)sizeof(buf)) ? (ssize_t)sizeof(buf) : (ssize_t)remaining;
        ssize_t n = recv(fd, buf, (size_t)to_read, 0);
        if (n <= 0) {
            return -1;
        }
        if (write(out_fd, buf, (size_t)n) != n) {
            return -1;
        }
        remaining -= n;
    }
    return 0;
}

static void handle_get(session_t *s, const char *arg) {
    char path[PATH_MAX];
    if (resolve_existing(s, arg, path) < 0) {
        send_fmt(s->fd, "ERR %s\n", strerror(errno));
        return;
    }

    struct stat st;
    if (stat(path, &st) < 0 || !S_ISREG(st.st_mode)) {
        send_fmt(s->fd, "ERR Not a file\n");
        return;
    }

    int f = open(path, O_RDONLY);
    if (f < 0) {
        send_fmt(s->fd, "ERR %s\n", strerror(errno));
        return;
    }

    send_fmt(s->fd, "OK %lld\n", (long long)st.st_size);
    if (send_file(s->fd, f, st.st_size) < 0) {
        close(f);
        return;
    }
    close(f);
    send_fmt(s->fd, "END\n");
}

static void handle_put(session_t *s, const char *path_arg, const char *size_arg) {
    long long size = atoll(size_arg);
    if (size < 0) {
        send_fmt(s->fd, "ERR Invalid size\n");
        return;
    }

    char dest[PATH_MAX];
    if (resolve_new(s, path_arg, dest) < 0) {
        send_fmt(s->fd, "ERR %s\n", strerror(errno));
        return;
    }

    int f = open(dest, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (f < 0) {
        send_fmt(s->fd, "ERR %s\n", strerror(errno));
        return;
    }

    if (send_fmt(s->fd, "OK\n") < 0) {
        close(f);
        return;
    }

    if (recv_file(s->fd, f, size) < 0) {
        close(f);
        return;
    }
    close(f);
    send_fmt(s->fd, "END\n");
}

static void trim_newline(char *s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r')) {
        s[len - 1] = '\0';
        len--;
    }
}

static void *session_thread(void *arg) {
    session_t *s = (session_t *)arg;
    send_fmt(s->fd, "OK Ready - AUTH required\n");

    char line[MAX_LINE];
    while (1) {
        ssize_t n = recv_line(s->fd, line, sizeof(line));
        if (n <= 0) {
            break;
        }
        trim_newline(line);
        if (line[0] == '\0') {
            continue;
        }

        char *cmd = strtok(line, " ");
        char *a1 = strtok(NULL, " ");
        char *a2 = strtok(NULL, " ");

        if (cmd == NULL) {
            continue;
        }

        if (strcasecmp(cmd, "QUIT") == 0) {
            send_fmt(s->fd, "BYE\n");
            break;
        } else if (strcasecmp(cmd, "AUTH") == 0) {
            if (s->authed) {
                send_fmt(s->fd, "ERR Already authenticated\n");
                continue;
            }
            if (!a1 || !a2) {
                send_fmt(s->fd, "ERR Missing credentials\n");
                continue;
            }
            char home[PATH_MAX];
            if (authenticate_user(a1, a2, home) == 0) {
                s->authed = true;
                snprintf(s->user, sizeof(s->user), "%s", a1);
                snprintf(s->root, sizeof(s->root), "%s", home);
                snprintf(s->cwd, sizeof(s->cwd), "%s", home);
                send_fmt(s->fd, "OK\n");
            } else {
                send_fmt(s->fd, "ERR Auth failed\n");
            }
        } else if (!s->authed) {
            send_fmt(s->fd, "ERR Not authenticated\n");
        } else if (strcasecmp(cmd, "PWD") == 0) {
            handle_pwd(s);
        } else if (strcasecmp(cmd, "LIST") == 0) {
            handle_list(s, a1 ? a1 : "");
        } else if (strcasecmp(cmd, "CWD") == 0) {
            handle_cwd(s, a1 ? a1 : "/");
        } else if (strcasecmp(cmd, "GET") == 0) {
            if (!a1) {
                send_fmt(s->fd, "ERR Missing path\n");
            } else {
                handle_get(s, a1);
            }
        } else if (strcasecmp(cmd, "PUT") == 0) {
            if (!a1 || !a2) {
                send_fmt(s->fd, "ERR Missing args\n");
            } else {
                handle_put(s, a1, a2);
            }
        } else {
            send_fmt(s->fd, "ERR Unknown command\n");
        }
    }

    close(s->fd);
    free(s);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <port> [root_dir]\n", argv[0]);
        return 1;
    }

    int port = atoi(argv[1]);
    const char *root_arg = (argc >= 3) ? argv[2] : ".";

    char root[PATH_MAX];
    if (realpath(root_arg, root) == NULL) {
        perror("realpath");
        return 1;
    }

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        perror("socket");
        return 1;
    }

    int opt = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(srv);
        return 1;
    }

    if (listen(srv, BACKLOG) < 0) {
        perror("listen");
        close(srv);
        return 1;
    }

    printf("Server listening on port %d, root=%s\n", port, root);

    while (1) {
        struct sockaddr_in cli_addr;
        socklen_t cli_len = sizeof(cli_addr);
        int cfd = accept(srv, (struct sockaddr *)&cli_addr, &cli_len);
        if (cfd < 0) {
            perror("accept");
            continue;
        }

        session_t *s = calloc(1, sizeof(session_t));
        if (!s) {
            close(cfd);
            continue;
        }
        s->fd = cfd;
        snprintf(s->root, sizeof(s->root), "%s", root);
        snprintf(s->cwd, sizeof(s->cwd), "%s", root);

        pthread_t tid;
        if (pthread_create(&tid, NULL, session_thread, s) != 0) {
            perror("pthread_create");
            close(cfd);
            free(s);
            continue;
        }
        pthread_detach(tid);
    }
}
