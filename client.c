#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define MAX_LINE 1024

static void print_line(const char *line) {
    fputs(line, stderr);
    size_t len = strlen(line);
    if (len == 0 || line[len - 1] != '\n') {
        fputc('\n', stderr);
    }
}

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

static void trim_newline(char *s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r')) {
        s[len - 1] = '\0';
        len--;
    }
}

static int connect_server(const char *host, int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        fprintf(stderr, "Invalid host %s\n", host);
        close(fd);
        return -1;
    }

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("connect");
        close(fd);
        return -1;
    }
    return fd;
}

static int recv_expected(int fd, const char *expected) {
    char line[MAX_LINE];
    if (recv_line(fd, line, sizeof(line)) <= 0) {
        fprintf(stderr, "Connection closed\n");
        return -1;
    }
    if (strncmp(line, expected, strlen(expected)) != 0) {
        print_line(line);
        return -1;
    }
    return 0;
}

static int download_file(int fd, const char *remote, const char *local) {
    if (send_fmt(fd, "GET %s\n", remote) < 0) {
        return -1;
    }

    char line[MAX_LINE];
    if (recv_line(fd, line, sizeof(line)) <= 0) {
        fprintf(stderr, "Connection closed\n");
        return -1;
    }

    long long size = 0;
    if (sscanf(line, "OK %lld", &size) != 1) {
        print_line(line);
        return -1;
    }

    FILE *out = fopen(local, "wb");
    if (!out) {
        perror("fopen");
        return -1;
    }

    long long remaining = size;
    char buf[4096];
    while (remaining > 0) {
        ssize_t to_read = (remaining > (long long)sizeof(buf)) ? (ssize_t)sizeof(buf) : (ssize_t)remaining;
        ssize_t n = recv(fd, buf, (size_t)to_read, 0);
        if (n <= 0) {
            perror("recv");
            fclose(out);
            return -1;
        }
        if (fwrite(buf, 1, (size_t)n, out) != (size_t)n) {
            perror("fwrite");
            fclose(out);
            return -1;
        }
        remaining -= n;
    }
    fclose(out);

    if (recv_expected(fd, "END") < 0) {
        return -1;
    }
    printf("Saved %s (%lld bytes)\n", local, size);
    return 0;
}

static int upload_file(int fd, const char *local, const char *remote) {
    struct stat st;
    if (stat(local, &st) < 0 || !S_ISREG(st.st_mode)) {
        perror("stat");
        return -1;
    }

    FILE *in = fopen(local, "rb");
    if (!in) {
        perror("fopen");
        return -1;
    }

    if (send_fmt(fd, "PUT %s %lld\n", remote, (long long)st.st_size) < 0) {
        fclose(in);
        return -1;
    }

    if (recv_expected(fd, "OK") < 0) {
        fclose(in);
        return -1;
    }

    char buf[4096];
    size_t nread;
    while ((nread = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (send_all(fd, buf, nread) < 0) {
            perror("send");
            fclose(in);
            return -1;
        }
    }
    fclose(in);

    if (recv_expected(fd, "END") < 0) {
        return -1;
    }
    printf("Uploaded %s -> %s\n", local, remote);
    return 0;
}

static void handle_list(int fd, const char *path) {
    if (path) {
        send_fmt(fd, "LIST %s\n", path);
    } else {
        send_fmt(fd, "LIST\n");
    }

    char line[MAX_LINE];
    if (recv_line(fd, line, sizeof(line)) <= 0) {
        fprintf(stderr, "Connection closed\n");
        return;
    }
    if (strncmp(line, "OK", 2) != 0) {
        print_line(line);
        return;
    }

    while (1) {
        ssize_t n = recv_line(fd, line, sizeof(line));
        if (n <= 0) {
            fprintf(stderr, "Connection closed\n");
            return;
        }
        trim_newline(line);
        if (strcmp(line, "END") == 0) {
            break;
        }
        printf("%s\n", line);
    }
}

static int do_auth(int fd, const char *user, const char *pass, bool *authed) {
    if (send_fmt(fd, "AUTH %s %s\n", user, pass) < 0) {
        return -1;
    }
    char line[MAX_LINE];
    if (recv_line(fd, line, sizeof(line)) <= 0) {
        fprintf(stderr, "Connection closed\n");
        return -1;
    }
    if (strncmp(line, "OK", 2) == 0) {
        *authed = true;
        printf("%s", line);
        return 0;
    }
    print_line(line);
    return -1;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <host> <port> [user pass]\n", argv[0]);
        return 1;
    }

    const char *host = argv[1];
    int port = atoi(argv[2]);

    int fd = connect_server(host, port);
    if (fd < 0) {
        return 1;
    }

    char line[MAX_LINE];
    if (recv_line(fd, line, sizeof(line)) <= 0) {
        fprintf(stderr, "No greeting\n");
        close(fd);
        return 1;
    }
    printf("%s", line);

    bool authed = false;
    if (argc >= 5) {
        if (do_auth(fd, argv[3], argv[4], &authed) != 0) {
            close(fd);
            return 1;
        }
    }

    while (1) {
        printf("ftp> ");
        if (!fgets(line, sizeof(line), stdin)) {
            break;
        }
        trim_newline(line);
        if (line[0] == '\0') {
            continue;
        }

        char *cmd = strtok(line, " \t");
        char *arg1 = strtok(NULL, " \t");
        char *arg2 = strtok(NULL, " \t");

        if (strcasecmp(cmd, "quit") == 0 || strcasecmp(cmd, "exit") == 0) {
            send_fmt(fd, "QUIT\n");
            if (recv_line(fd, line, sizeof(line)) > 0) {
                printf("%s", line);
            }
            break;
        } else if (strcasecmp(cmd, "auth") == 0 || strcasecmp(cmd, "login") == 0) {
            if (!arg1 || !arg2) {
                printf("Usage: auth <user> <pass>\n");
                continue;
            }
            do_auth(fd, arg1, arg2, &authed);
        } else if (!authed) {
            printf("Not authenticated. Use auth <user> <pass> first.\n");
            continue;
        } else if (strcasecmp(cmd, "pwd") == 0) {
            send_fmt(fd, "PWD\n");
            if (recv_line(fd, line, sizeof(line)) > 0) {
                printf("%s", line);
            } else {
                printf("Connection closed\n");
                break;
            }
        } else if (strcasecmp(cmd, "cd") == 0) {
            if (!arg1) {
                printf("Usage: cd <path>\n");
                continue;
            }
            send_fmt(fd, "CWD %s\n", arg1);
            if (recv_line(fd, line, sizeof(line)) > 0) {
                printf("%s", line);
            } else {
                printf("Connection closed\n");
                break;
            }
        } else if (strcasecmp(cmd, "ls") == 0) {
            handle_list(fd, arg1);
        } else if (strcasecmp(cmd, "get") == 0) {
            if (!arg1) {
                printf("Usage: get <remote> [local]\n");
                continue;
            }
            const char *dest = arg2 ? arg2 : arg1;
            download_file(fd, arg1, dest);
        } else if (strcasecmp(cmd, "put") == 0) {
            if (!arg1) {
                printf("Usage: put <local> [remote]\n");
                continue;
            }
            const char *target = arg2 ? arg2 : arg1;
            upload_file(fd, arg1, target);
        } else if (strcasecmp(cmd, "help") == 0) {
            printf("Commands: auth <user> <pass>, ls [path], cd <path>, pwd, get <remote> [local], put <local> [remote], quit\n");
        } else {
            printf("Unknown command\n");
        }
    }

    close(fd);
    return 0;
}
