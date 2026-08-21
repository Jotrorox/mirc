/*
 * mirc - a small IRC server
 *
 * Copyright (c) 2026 Johannes (jotrorox) Müller <mail@jotrorox.com>
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#ifdef _WIN32
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>

/*
 * c11threads_win - a minimal C11 <threads.h> implementation for Windows
 *
 * Maps the subset of the C11 threading interface used by mirc onto the
 * Win32 API, so that the application code itself stays standard C11.
 * (mingw-w64 does not ship <threads.h>.)
 */

typedef int (*thrd_start_t)(void *);

enum {
    mtx_plain = 0,
    mtx_recursive = 1,
    mtx_timed = 2,
};

enum {
    thrd_success = 0,
    thrd_timedout = 1,
    thrd_busy = 2,
    thrd_error = 3,
    thrd_nomem = 4,
};

typedef struct thrd_t {
    HANDLE handle;
    DWORD id;
} thrd_t;

typedef CRITICAL_SECTION mtx_t;

struct thread_start_info {
    thrd_start_t func;
    void *arg;
};

static DWORD WINAPI c11_thread_trampoline(LPVOID param)
{
    struct thread_start_info info = *(struct thread_start_info *)param;
    free(param);
    return (DWORD)info.func(info.arg);
}

static int thrd_create(thrd_t *thr, thrd_start_t func, void *arg)
{
    struct thread_start_info *info = malloc(sizeof(*info));
    if (info == NULL)
        return thrd_nomem;

    info->func = func;
    info->arg = arg;

    thr->handle = CreateThread(NULL, 0, c11_thread_trampoline, info, 0,
                               &thr->id);
    if (thr->handle == NULL) {
        free(info);
        return thrd_error;
    }
    return thrd_success;
}

static int thrd_detach(thrd_t thr)
{
    CloseHandle(thr.handle);
    return thrd_success;
}

static int mtx_init(mtx_t *mtx, int type)
{
    if (type != mtx_plain && type != mtx_recursive)
        return thrd_error;

    InitializeCriticalSection(mtx);
    return thrd_success;
}

static void mtx_destroy(mtx_t *mtx)
{
    DeleteCriticalSection(mtx);
}

static int mtx_lock(mtx_t *mtx)
{
    EnterCriticalSection(mtx);
    return thrd_success;
}

static int mtx_unlock(mtx_t *mtx)
{
    LeaveCriticalSection(mtx);
    return thrd_success;
}

static int thrd_sleep(const struct timespec *duration,
                      struct timespec *remaining)
{
    (void)remaining;

    LONGLONG ms = duration->tv_sec * 1000 +
                  (duration->tv_nsec + 999999) / 1000000;
    Sleep((DWORD)ms);
    return 0;
}

#else
#  include <arpa/inet.h>
#  include <netinet/in.h>
#  include <sys/socket.h>
#  include <threads.h>
#  include <unistd.h>
#endif

#define MIRC_VERSION "mirc-0.2.0"

#define DEFAULT_SERVER_NAME "mirc.server"
#define DEFAULT_NETWORK_NAME "mirc"
#define DEFAULT_PORT 6667
#define BACKLOG 16

#define BUFFER_SIZE 1024
#define LINE_MAX_LEN 512
#define MAX_CLIENTS 128
#define MAX_CHANNELS 64
#define MAX_CHANNELS_PER_CLIENT 16
#define NICK_MAX_LEN 32
#define USER_MAX_LEN 32
#define REALNAME_MAX_LEN 64
#define CHANNEL_NAME_MAX_LEN 50
#define TOPIC_MAX_LEN 390
#define AWAY_MAX_LEN 200

/* RFC 1459 casemapping: []\^ are equivalent to {|}~ */
#define IRC_LOWER(c)                                                   \
    (((c) >= 'A' && (c) <= 'Z')                                        \
         ? (char)((c) - 'A' + 'a')                                     \
         : ((c) == '[') ? '{'                                          \
         : ((c) == ']') ? '}'                                          \
         : ((c) == '\\') ? '|'                                         \
         : ((c) == '^') ? '~'                                          \
                        : (c))

#ifdef _WIN32

typedef SOCKET sock_t;
typedef int sock_len_t;

#  define SOCK_INVALID INVALID_SOCKET
#  define SOCK_EINTR WSAEINTR
#  define SOCK_EWOULDBLOCK WSAEWOULDBLOCK

static bool sock_init(const char *prog)
{
    WSADATA wsa_data;
    if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0) {
        fprintf(stderr, "%s: WSAStartup failed\n", prog);
        return false;
    }
    return true;
}

static void sock_exit(void)
{
    WSACleanup();
}

static sock_t sock_open_stream(void)
{
    return socket(AF_INET, SOCK_STREAM, 0);
}

static int sock_set_reuse_addr(sock_t fd)
{
    const char yes = 1;
    return setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
}

static int sock_bind(sock_t fd, const struct in_addr *addr, uint16_t port)
{
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    sa.sin_addr = *addr;
    return bind(fd, (struct sockaddr *)&sa, sizeof(sa));
}

static int sock_listen(sock_t fd, int backlog)
{
    return listen(fd, backlog);
}

static sock_t sock_accept(sock_t fd, struct sockaddr *addr, sock_len_t *addr_len)
{
    return accept(fd, addr, addr_len);
}

static int sock_recv(sock_t fd, void *buf, size_t len)
{
    return (int)recv(fd, buf, (int)len, 0);
}

static int sock_send_all(sock_t fd, const void *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        int n = (int)send(fd, (const char *)buf + sent, (int)(len - sent), 0);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && WSAGetLastError() == SOCK_EINTR)
            continue;
        return -1;
    }
    return 0;
}

static void sock_close(sock_t fd)
{
    closesocket(fd);
}

static void sock_report_error(const char *context)
{
    fprintf(stderr, "%s: winsock error %d\n", context, WSAGetLastError());
}

#else /* POSIX */

typedef int sock_t;
typedef socklen_t sock_len_t;

#  define SOCK_INVALID (-1)
#  define SOCK_EINTR EINTR
#  define SOCK_EWOULDBLOCK EAGAIN

static bool sock_init(const char *prog)
{
    (void)prog;
    return true;
}

static void sock_exit(void)
{
}

static sock_t sock_open_stream(void)
{
    return socket(AF_INET, SOCK_STREAM, 0);
}

static int sock_set_reuse_addr(sock_t fd)
{
    int yes = 1;
    return setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
}

static int sock_bind(sock_t fd, const struct in_addr *addr, uint16_t port)
{
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    sa.sin_addr = *addr;
    return bind(fd, (struct sockaddr *)&sa, sizeof(sa));
}

static int sock_listen(sock_t fd, int backlog)
{
    return listen(fd, backlog);
}

static sock_t sock_accept(sock_t fd, struct sockaddr *addr, sock_len_t *addr_len)
{
    return accept(fd, addr, addr_len);
}

static int sock_recv(sock_t fd, void *buf, size_t len)
{
    return (int)recv(fd, buf, len, 0);
}

static int sock_send_all(sock_t fd, const void *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, (const char *)buf + sent, len - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno == SOCK_EINTR)
            continue;
        return -1;
    }
    return 0;
}

static void sock_close(sock_t fd)
{
    close(fd);
}

static void sock_report_error(const char *context)
{
    perror(context);
}

#endif

/* ------------------------------------------------------------------ */

struct client {
    sock_t fd;
    char recv_buf[BUFFER_SIZE];
    size_t recv_len;

    char nick[NICK_MAX_LEN + 1];
    char user[USER_MAX_LEN + 1];
    char realname[REALNAME_MAX_LEN + 1];
    char host[64];
    char away[AWAY_MAX_LEN + 1];

    atomic_int refs;
    atomic_bool connected;
    atomic_bool cap_negotiating;
    atomic_bool registered;
    mtx_t send_lock;
};

enum chan_member_modes {
    MEMBER_OP = 1 << 0,
    MEMBER_VOICE = 1 << 1,
};

struct channel {
    char name[CHANNEL_NAME_MAX_LEN + 1];
    char topic[TOPIC_MAX_LEN + 1];
    char topic_by[NICK_MAX_LEN + USER_MAX_LEN + 2];
    long topic_time;
    long created;
    bool topic_protected;
    bool no_external_msgs;
    bool invite_only;
    bool moderated;
    struct chan_member {
        struct client *c;
        unsigned modes;
    } members[MAX_CLIENTS];
    size_t nmembers;
};

static struct client *clients[MAX_CLIENTS];
static struct channel *channels[MAX_CHANNELS];
static mtx_t state_lock;

static uint16_t server_port = DEFAULT_PORT;
static char server_bind_addr[64] = "127.0.0.1";
static char server_name[64] = DEFAULT_SERVER_NAME;
static char network_name[64] = DEFAULT_NETWORK_NAME;

struct client;
static void send_numeric(struct client *c, int num, const char *format, ...);

#define MAX_MOTD_LINES 32
static char motd_lines[MAX_MOTD_LINES][LINE_MAX_LEN];
static int nmotd_lines;
static bool motd_from_config;

/*
 * send_motd - emit the 375/372/376 MOTD reply burst
 */
static void send_motd(struct client *c)
{
    send_numeric(c, 375, ":- %s Message of the day -", server_name);

    if (nmotd_lines == 0)
        send_numeric(c, 422, ":MOTD File is missing");

    for (int i = 0; i < nmotd_lines; i++)
        send_numeric(c, 372, ":%s", motd_lines[i]);

    send_numeric(c, 376, ":End of /MOTD command.");
}

/* ------------------------------------------------------------------ */
/*
 * Configuration: optional INI file plus command line overrides.
 *
 *     [server]
 *     name = irc.example.com
 *     network = ExampleNet
 *     bind = 0.0.0.0
 *     port = 6667
 *
 *     [motd]
 *     file = /etc/mirc/motd.txt
 */

static char *ini_trim(char *s)
{
    while (*s == ' ' || *s == '\t')
        s++;

    char *end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t' ||
                       end[-1] == '\r' || end[-1] == '\n'))
        *--end = '\0';

    return s;
}

static void set_default_motd(void)
{
    nmotd_lines = 0;
    snprintf(motd_lines[nmotd_lines++], LINE_MAX_LEN, "Welcome to %s (%s)",
             server_name, MIRC_VERSION);
    snprintf(motd_lines[nmotd_lines++], LINE_MAX_LEN,
             "This server is running mirc.");
}

static bool load_motd_file(const char *path, char *err, size_t errlen)
{
    FILE *fp = fopen(path, "r");
    if (fp == NULL) {
        snprintf(err, errlen, "cannot open motd file '%s'", path);
        return false;
    }

    nmotd_lines = 0;
    char line[LINE_MAX_LEN];
    while (nmotd_lines < MAX_MOTD_LINES &&
           fgets(line, sizeof(line), fp) != NULL) {
        line[strcspn(line, "\r\n")] = '\0';
        snprintf(motd_lines[nmotd_lines++], LINE_MAX_LEN, "%s", line);
    }
    fclose(fp);

    if (nmotd_lines == 0) {
        snprintf(err, errlen, "motd file '%s' is empty", path);
        return false;
    }
    return true;
}

static bool parse_port(const char *value, uint16_t *out)
{
    char *end = NULL;
    long port = strtol(value, &end, 10);

    if (end == value || *end != '\0' || port < 1 || port > 65535)
        return false;

    *out = (uint16_t)port;
    return true;
}

/*
 * load_config_file - apply settings from an INI file.
 *
 * Unknown sections and keys are ignored so that the file format stays
 * forward compatible. Returns false with a message in err on fatal errors
 * (unreadable file, bad values).
 */
static bool load_config_file(const char *path, char *err, size_t errlen)
{
    FILE *fp = fopen(path, "r");
    if (fp == NULL) {
        snprintf(err, errlen, "cannot open config file '%s'", path);
        return false;
    }

    char line[1024];
    int lineno = 0;
    char section[64] = "";

    while (fgets(line, sizeof(line), fp) != NULL) {
        lineno++;

        /* Strip comments and surrounding whitespace. */
        char *hash = strpbrk(line, "#;");
        if (hash != NULL)
            *hash = '\0';

        char *text = ini_trim(line);
        if (*text == '\0')
            continue;

        if (*text == '[') {
            char *close = strchr(text, ']');
            if (close == NULL) {
                snprintf(err, errlen, "%s:%d: unterminated section header",
                         path, lineno);
                fclose(fp);
                return false;
            }
            *close = '\0';
            snprintf(section, sizeof(section), "%s", ini_trim(text + 1));
            continue;
        }

        char *eq = strchr(text, '=');
        if (eq == NULL) {
            snprintf(err, errlen, "%s:%d: expected key = value", path,
                     lineno);
            fclose(fp);
            return false;
        }
        *eq = '\0';

        char *key = ini_trim(text);
        char *value = ini_trim(eq + 1);

        /* Strip matching double quotes around the value. */
        size_t vlen = strlen(value);
        if (vlen >= 2 && value[0] == '"' && value[vlen - 1] == '"') {
            value[vlen - 1] = '\0';
            value++;
        }

        if (*key == '\0' || *value == '\0') {
            snprintf(err, errlen, "%s:%d: empty key or value", path, lineno);
            fclose(fp);
            return false;
        }

        if (strcmp(key, "port") == 0) {
            if (!parse_port(value, &server_port)) {
                snprintf(err, errlen, "%s:%d: invalid port '%s'", path,
                         lineno, value);
                fclose(fp);
                return false;
            }
        } else if (strcmp(key, "bind") == 0 ||
                   strcmp(key, "address") == 0) {
            snprintf(server_bind_addr, sizeof(server_bind_addr), "%s",
                     value);
        } else if (strcmp(key, "name") == 0 ||
                   strcmp(key, "server_name") == 0 ||
                   strcmp(key, "servername") == 0) {
            snprintf(server_name, sizeof(server_name), "%s", value);
        } else if (strcmp(key, "network") == 0) {
            snprintf(network_name, sizeof(network_name), "%s", value);
        } else if (strcmp(key, "motd_file") == 0 ||
                   strcmp(key, "motd") == 0 ||
                   (strcmp(section, "motd") == 0 &&
                    strcmp(key, "file") == 0)) {
            if (!load_motd_file(value, err, errlen)) {
                fclose(fp);
                return false;
            }
            motd_from_config = true;
        }
        /* unknown keys are ignored */
    }

    fclose(fp);
    return true;
}

/* ------------------------------------------------------------------ */

static void print_usage(FILE *out, const char *prog);
struct client;

static char irc_fold(unsigned char ch)
{
    return IRC_LOWER(ch);
}

static bool irc_equal(const char *a, const char *b)
{
    while (*a != '\0' && *b != '\0') {
        if (irc_fold((unsigned char)*a) != irc_fold((unsigned char)*b))
            return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static bool valid_nick(const char *nick)
{
    size_t len = strlen(nick);
    static const char special[] = "[]\\`_^{|}";

    if (len == 0 || len > NICK_MAX_LEN)
        return false;
    if (!((*nick >= 'a' && *nick <= 'z') || (*nick >= 'A' && *nick <= 'Z') ||
          strchr(special, *nick) != NULL))
        return false;

    for (const char *p = nick + 1; *p != '\0'; p++) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || strchr(special, *p) != NULL ||
              *p == '-'))
            return false;
    }
    return true;
}

static bool valid_channel_name(const char *name)
{
    size_t len = strlen(name);

    if (len == 0 || len > CHANNEL_NAME_MAX_LEN)
        return false;
    if (name[0] != '#' && name[0] != '&')
        return false;

    for (const char *p = name + 1; *p != '\0'; p++) {
        if (*p == ' ' || *p == ',' || *p == '\a')
            return false;
    }
    return true;
}

/*
 * next_comma_token - split a comma separated list in place
 */
static char *next_comma_token(char **cursor)
{
    char *s = *cursor;

    if (s == NULL)
        return NULL;

    char *token = s;
    while (*s != '\0' && *s != ',')
        s++;

    if (*s == ',') {
        *s = '\0';
        *cursor = s + 1;
    } else {
        *cursor = NULL;
    }

    return token;
}

/*
 * send_line - serialize one outbound message under the client's send lock
 */
static int client_send(struct client *c, const char *line)
{
    char buf[LINE_MAX_LEN + 2];
    size_t len = strlen(line);

    if (len > LINE_MAX_LEN - 2)
        len = LINE_MAX_LEN - 2;

    memcpy(buf, line, len);
    buf[len++] = '\r';
    buf[len++] = '\n';

    mtx_lock(&c->send_lock);
    int rc = sock_send_all(c->fd, buf, len);
    mtx_unlock(&c->send_lock);
    return rc;
}

static int send_fmt(struct client *c, const char *format, ...)
{
    char line[LINE_MAX_LEN];
    va_list args;

    va_start(args, format);
    vsnprintf(line, sizeof(line), format, args);
    va_end(args);

    return client_send(c, line);
}

static void send_numeric(struct client *c, int num, const char *format, ...)
{
    char body[LINE_MAX_LEN - 48];
    va_list args;

    va_start(args, format);
    vsnprintf(body, sizeof(body), format, args);
    va_end(args);

    const char *nick = c->nick[0] != '\0' ? c->nick : "*";
    send_fmt(c, ":%s %03d %s %s", server_name, num, nick, body);
}

static const char *user_prefix(const struct client *c)
{
    static _Thread_local char prefix[NICK_MAX_LEN + USER_MAX_LEN + 128];

    snprintf(prefix, sizeof(prefix), "%s!%s@%s",
             c->nick[0] != '\0' ? c->nick : "*",
             c->user[0] != '\0' ? c->user : "unknown",
             c->host[0] != '\0' ? c->host : "unknown");
    return prefix;
}

/* ------------------------------------------------------------------ */

static int add_client(struct client *c)
{
    mtx_lock(&state_lock);

    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i] == NULL) {
            clients[i] = c;
            mtx_unlock(&state_lock);
            return 0;
        }
    }

    mtx_unlock(&state_lock);
    return -1;
}

static void remove_client_from_state(struct client *c)
{
    mtx_lock(&state_lock);

    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i] == c) {
            clients[i] = NULL;
            break;
        }
    }

    /* Drop all channel memberships (releases each membership reference). */
    for (int ci = 0; ci < MAX_CHANNELS; ci++) {
        struct channel *ch = channels[ci];
        if (ch == NULL)
            continue;

        for (size_t m = 0; m < ch->nmembers; m++) {
            if (ch->members[m].c != c)
                continue;

            memmove(&ch->members[m], &ch->members[m + 1],
                    (ch->nmembers - m - 1) * sizeof(ch->members[0]));
            ch->nmembers--;
            atomic_fetch_sub(&c->refs, 1);
            break;
        }

        if (ch->nmembers == 0) {
            channels[ci] = NULL;
            free(ch);
        }
    }

    mtx_unlock(&state_lock);
}

static struct client *find_client(const char *nick)
{
    struct client *result = NULL;

    mtx_lock(&state_lock);

    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *c = clients[i];

        if (c != NULL && c->nick[0] != '\0' && irc_equal(c->nick, nick)) {
            atomic_fetch_add(&c->refs, 1);
            result = c;
            break;
        }
    }

    mtx_unlock(&state_lock);
    return result;
}

static void release_client(struct client *c)
{
    atomic_fetch_sub(&c->refs, 1);
}

static struct channel *find_channel(const char *name)
{
    for (int i = 0; i < MAX_CHANNELS; i++) {
        struct channel *ch = channels[i];
        if (ch != NULL && irc_equal(ch->name, name))
            return ch;
    }
    return NULL;
}

static struct channel *get_or_create_channel(const char *name)
{
    struct channel *ch = find_channel(name);
    if (ch != NULL)
        return ch;

    for (int i = 0; i < MAX_CHANNELS; i++) {
        if (channels[i] != NULL)
            continue;

        struct channel *fresh = calloc(1, sizeof *fresh);
        if (fresh == NULL)
            return NULL;

        snprintf(fresh->name, sizeof(fresh->name), "%s", name);
        fresh->created = (long)time(NULL);
        channels[i] = fresh;
        return fresh;
    }

    return NULL;
}

static bool channel_has_member(const struct channel *ch, const struct client *c)
{
    for (size_t i = 0; i < ch->nmembers; i++) {
        if (ch->members[i].c == c)
            return true;
    }
    return false;
}

static struct chan_member *channel_member(struct channel *ch,
                                          struct client *c)
{
    for (size_t i = 0; i < ch->nmembers; i++) {
        if (ch->members[i].c == c)
            return &ch->members[i];
    }
    return NULL;
}

static void channel_broadcast(struct channel *ch, const struct client *skip,
                              const char *format, ...)
{
    char line[LINE_MAX_LEN];
    va_list args;

    va_start(args, format);
    vsnprintf(line, sizeof(line), format, args);
    va_end(args);

    for (size_t i = 0; i < ch->nmembers; i++) {
        struct client *m = ch->members[i].c;
        if (m == skip)
            continue;
        client_send(m, line);
    }
}

/* ------------------------------------------------------------------ */

static void try_register_client(struct client *c)
{
    if (atomic_load(&c->registered) || atomic_load(&c->cap_negotiating))
        return;
    if (c->nick[0] == '\0' || c->user[0] == '\0')
        return;

    atomic_store(&c->registered, true);

    send_numeric(c, 1, ":Welcome to the mIRC-style Internet Relay Chat Network %s",
                 c->nick);
    send_numeric(c, 2, ":Your host is %s, running version %s",
                 server_name, MIRC_VERSION);
    send_numeric(c, 3, ":This server was created %s", __DATE__);
    send_numeric(c, 4, "%s %s o o", server_name, MIRC_VERSION);
    send_numeric(c, 5, "CHANTYPES=#& PREFIX=(ov)@+ CHANMODES=be,k,l,imnpst NETWORK=%s CASEMAPPING=rfc1459 :are supported by this server",
                 network_name);

    mtx_lock(&state_lock);
    int nusers = 0;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i] != NULL && clients[i]->registered)
            nusers++;
    }
    mtx_unlock(&state_lock);

    send_numeric(c, 251, ":There are %d users and 0 invisible on 1 servers",
                 nusers);
    send_numeric(c, 252, "0 :operator(s) online");
    send_numeric(c, 254, "%d :channels formed", 0);
    send_motd(c);

    printf("client registered: %s (%s)\n", c->nick, c->host);
}

/* ------------------------------------------------------------------ */

struct irc_message {
    char *prefix;
    char *command;
    char *params[15];
    int nparams;
};

static void parse_irc_message(char *line, struct irc_message *msg)
{
    memset(msg, 0, sizeof(*msg));

    while (*line == ' ')
        line++;

    if (*line == ':') {
        msg->prefix = ++line;
        while (*line != '\0' && *line != ' ')
            line++;
        if (*line != '\0')
            *line++ = '\0';
        while (*line == ' ')
            line++;
    }

    if (*line == '\0')
        return;

    msg->command = line;

    while (*line != '\0' && *line != ' ')
        line++;
    if (*line != '\0')
        *line++ = '\0';

    while (*line == ' ')
        line++;

    while (*line != '\0' && msg->nparams < 15) {
        if (*line == ':') {
            msg->params[msg->nparams++] = line + 1;
            break;
        }

        msg->params[msg->nparams++] = line;

        while (*line != '\0' && *line != ' ')
            line++;
        if (*line != '\0')
            *line++ = '\0';
        while (*line == ' ')
            line++;
    }
}

/* ------------------------------------------------------------------ */

static void cmd_nick(struct client *c, struct irc_message *msg)
{
    if (msg->nparams < 1 || msg->params[0][0] == '\0') {
        send_numeric(c, 431, ":No nickname given");
        return;
    }

    char nick[NICK_MAX_LEN + 1];
    snprintf(nick, sizeof(nick), "%s", msg->params[0]);

    if (!valid_nick(nick)) {
        send_numeric(c, 432, "%s :Erroneous nickname", nick);
        return;
    }

    mtx_lock(&state_lock);

    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *other = clients[i];
        if (other == NULL || other == c || !atomic_load(&other->connected))
            continue;
        if (other->nick[0] != '\0' && irc_equal(other->nick, nick)) {
            mtx_unlock(&state_lock);
            send_numeric(c, 433, "%s :Nickname is already in use", nick);
            return;
        }
    }

    bool was_registered = atomic_load(&c->registered);

    if (was_registered && strcmp(c->nick, nick) != 0) {
        char old[NICK_MAX_LEN + 1];
        snprintf(old, sizeof(old), "%s", c->nick);
        snprintf(c->nick, sizeof(c->nick), "%s", nick);

        for (int ci = 0; ci < MAX_CHANNELS; ci++) {
            struct channel *ch = channels[ci];
            if (ch == NULL || !channel_has_member(ch, c))
                continue;
            channel_broadcast(ch, NULL, ":%s NICK :%s", old, nick);
        }
    } else {
        snprintf(c->nick, sizeof(c->nick), "%s", nick);
    }

    mtx_unlock(&state_lock);

    if (!was_registered)
        try_register_client(c);
}

static void cmd_user(struct client *c, struct irc_message *msg)
{
    if (msg->nparams < 4) {
        send_numeric(c, 461, "USER :Not enough parameters");
        return;
    }

    if (c->user[0] != '\0') {
        send_numeric(c, 462, ":You may not reregister");
        return;
    }

    snprintf(c->user, sizeof(c->user), "%.31s", msg->params[0]);
    snprintf(c->realname, sizeof(c->realname), "%.63s", msg->params[3]);

    try_register_client(c);
}

static void cmd_ping(struct client *c, struct irc_message *msg)
{
    const char *token = msg->nparams >= 1 ? msg->params[0] : "";

    if (token[0] == '\0') {
        send_numeric(c, 409, ":No origin specified");
        return;
    }

    send_fmt(c, ":%s PONG %s :%s", server_name, server_name, token);
}

static void cmd_pong(struct client *c, struct irc_message *msg)
{
    (void)c;
    (void)msg;
}

static void cmd_quit(struct client *c, struct irc_message *msg)
{
    const char *reason = msg->nparams >= 1 ? msg->params[0] : "Client quit";
    char line[LINE_MAX_LEN];

    snprintf(line, sizeof(line), ":%s QUIT :%.*s", user_prefix(c),
             LINE_MAX_LEN - 40, reason);

    mtx_lock(&state_lock);
    for (int ci = 0; ci < MAX_CHANNELS; ci++) {
        struct channel *ch = channels[ci];
        if (ch != NULL && channel_has_member(ch, c)) {
            for (size_t m = 0; m < ch->nmembers; m++) {
                if (ch->members[m].c != c)
                    client_send(ch->members[m].c, line);
            }
        }
    }
    mtx_unlock(&state_lock);

    atomic_store(&c->connected, false);
}

static void cmd_privmsg(struct client *c, struct irc_message *msg)
{
    if (msg->nparams < 1) {
        send_numeric(c, 411, ":No recipient given (PRIVMSG)");
        return;
    }
    if (msg->nparams < 2) {
        send_numeric(c, 412, ":No text to send");
        return;
    }

    const char *target = msg->params[0];
    const char *text = msg->params[1];

    if (target[0] == '#' || target[0] == '&') {
        mtx_lock(&state_lock);

        struct channel *ch = find_channel(target);
        if (ch == NULL) {
            mtx_unlock(&state_lock);
            send_numeric(c, 403, "%s :No such channel", target);
            return;
        }
        if (!channel_has_member(ch, c)) {
            mtx_unlock(&state_lock);
            send_numeric(c, 442, "%s :You're not on that channel", target);
            return;
        }

        channel_broadcast(ch, c, ":%s PRIVMSG %s :%.*s", user_prefix(c),
                          ch->name, LINE_MAX_LEN - 80, text);
        mtx_unlock(&state_lock);
        return;
    }

    struct client *target_client = find_client(target);

    if (target_client == NULL) {
        send_numeric(c, 401, "%s :No such nick/channel", target);
        return;
    }

    send_fmt(target_client, ":%s PRIVMSG %s :%.*s", user_prefix(c), target,
             LINE_MAX_LEN - 80, text);
    release_client(target_client);
}

static void cmd_notice(struct client *c, struct irc_message *msg)
{
    if (msg->nparams < 2)
        return;

    const char *target = msg->params[0];
    const char *text = msg->params[1];

    if (target[0] == '#' || target[0] == '&') {
        mtx_lock(&state_lock);

        struct channel *ch = find_channel(target);
        if (ch != NULL && channel_has_member(ch, c))
            channel_broadcast(ch, c, ":%s NOTICE %s :%.*s", user_prefix(c),
                              ch->name, LINE_MAX_LEN - 80, text);

        mtx_unlock(&state_lock);
        return;
    }

    struct client *target_client = find_client(target);

    if (target_client != NULL) {
        send_fmt(target_client, ":%s NOTICE %s :%.*s", user_prefix(c), target,
                 LINE_MAX_LEN - 80, text);
        release_client(target_client);
    }
}

static void cmd_join(struct client *c, struct irc_message *msg)
{
    if (msg->nparams < 1 || msg->params[0][0] == '\0') {
        send_numeric(c, 461, "JOIN :Not enough parameters");
        return;
    }

    char targets[256];
    snprintf(targets, sizeof(targets), "%s", msg->params[0]);

    char *cursor = targets;
    for (char *tok = next_comma_token(&cursor); tok != NULL && *tok != '\0';
         tok = next_comma_token(&cursor)) {

        if (!valid_channel_name(tok)) {
            send_numeric(c, 476, "%s :Bad Channel Mask", tok);
            continue;
        }

        mtx_lock(&state_lock);

        struct channel *ch = get_or_create_channel(tok);
        if (ch == NULL) {
            mtx_unlock(&state_lock);
            send_numeric(c, 403, "%s :No such channel", tok);
            continue;
        }

        if (channel_has_member(ch, c)) {
            mtx_unlock(&state_lock);
            continue;
        }

        if (ch->nmembers >= MAX_CLIENTS) {
            mtx_unlock(&state_lock);
            send_numeric(c, 471, "%s :Cannot join channel (+l)", tok);
            continue;
        }

        bool creating = ch->nmembers == 0;

        ch->members[ch->nmembers].c = c;
        ch->members[ch->nmembers].modes = creating ? MEMBER_OP : 0;
        ch->nmembers++;
        atomic_fetch_add(&c->refs, 1);

        channel_broadcast(ch, NULL, ":%s JOIN %s", user_prefix(c), ch->name);

        char names_line[LINE_MAX_LEN];
        size_t used =
            snprintf(names_line, sizeof(names_line), "= %s :", ch->name);

        for (size_t m = 0; m < ch->nmembers && used < sizeof(names_line) - 8;
             m++) {
            const char *sym =
                (ch->members[m].modes & MEMBER_OP)
                    ? "@"
                    : (ch->members[m].modes & MEMBER_VOICE) ? "+" : "";
            used += snprintf(names_line + used, sizeof(names_line) - used,
                             "%s%s ", sym, ch->members[m].c->nick);
        }

        channel_broadcast(ch, NULL, ":%s 353 %s %s", server_name, c->nick,
                          names_line);
        channel_broadcast(ch, NULL, ":%s 366 %s %s :End of /NAMES list",
                          server_name, c->nick, ch->name);

        mtx_unlock(&state_lock);

        if (creating)
            printf("channel created: %s\n", ch->name);
    }
}

static void cmd_part(struct client *c, struct irc_message *msg)
{
    if (msg->nparams < 1 || msg->params[0][0] == '\0') {
        send_numeric(c, 461, "PART :Not enough parameters");
        return;
    }

    char targets[256];
    snprintf(targets, sizeof(targets), "%s", msg->params[0]);

    char *cursor = targets;
    for (char *tok = next_comma_token(&cursor); tok != NULL && *tok != '\0';
         tok = next_comma_token(&cursor)) {

        mtx_lock(&state_lock);

        struct channel *ch = find_channel(tok);
        struct chan_member *member = ch != NULL ? channel_member(ch, c) : NULL;

        if (member == NULL) {
            mtx_unlock(&state_lock);
            send_numeric(c, ch == NULL ? 403 : 442,
                         "%s :%s", tok,
                         ch == NULL ? "No such channel"
                                    : "You're not on that channel");
            continue;
        }

        const char *reason = msg->nparams >= 2 ? msg->params[1] : "";

        if (reason[0] != '\0')
            channel_broadcast(ch, NULL, ":%s PART %s :%.*s", user_prefix(c),
                              ch->name, LINE_MAX_LEN - 80, reason);
        else
            channel_broadcast(ch, NULL, ":%s PART %s", user_prefix(c),
                              ch->name);

        size_t idx = (size_t)(member - &ch->members[0]);
        memmove(&ch->members[idx], &ch->members[idx + 1],
                (ch->nmembers - idx - 1) * sizeof(ch->members[0]));
        ch->nmembers--;
        release_client(c);

        bool remove = ch->nmembers == 0;
        if (remove) {
            for (int ci = 0; ci < MAX_CHANNELS; ci++) {
                if (channels[ci] == ch) {
                    channels[ci] = NULL;
                    break;
                }
            }
        }

        mtx_unlock(&state_lock);

        if (remove)
            free(ch);
    }
}

static void cmd_topic(struct client *c, struct irc_message *msg)
{
    if (msg->nparams < 1) {
        send_numeric(c, 461, "TOPIC :Not enough parameters");
        return;
    }

    mtx_lock(&state_lock);

    struct channel *ch = find_channel(msg->params[0]);
    struct chan_member *member = ch != NULL ? channel_member(ch, c) : NULL;

    if (ch == NULL) {
        mtx_unlock(&state_lock);
        send_numeric(c, 403, "%s :No such channel", msg->params[0]);
        return;
    }

    if (member == NULL) {
        mtx_unlock(&state_lock);
        send_numeric(c, 442, "%s :You're not on that channel", ch->name);
        return;
    }

    if (msg->nparams < 2) {
        if (ch->topic[0] == '\0') {
            mtx_unlock(&state_lock);
            send_numeric(c, 331, "%s :No topic is set", ch->name);
            return;
        }

        char topic_copy[TOPIC_MAX_LEN + 1];
        snprintf(topic_copy, sizeof(topic_copy), "%s", ch->topic);
        char by_copy[sizeof(ch->topic_by)];
        snprintf(by_copy, sizeof(by_copy), "%s", ch->topic_by);
        long when = ch->topic_time;

        mtx_unlock(&state_lock);

        send_numeric(c, 332, "%s :%s", ch->name, topic_copy);
        if (when > 0)
            send_numeric(c, 333, "%s %s %ld", ch->name, by_copy, when);
        return;
    }

    if (ch->topic_protected &&
        !(member->modes & MEMBER_OP)) {
        mtx_unlock(&state_lock);
        send_numeric(c, 482, "%s :You're not channel operator", ch->name);
        return;
    }

    snprintf(ch->topic, sizeof(ch->topic), "%.*s", TOPIC_MAX_LEN,
             msg->params[1]);
    snprintf(ch->topic_by, sizeof(ch->topic_by), "%s", c->nick);
    ch->topic_time = (long)time(NULL);

    channel_broadcast(ch, NULL, ":%s TOPIC %s :%s", user_prefix(c), ch->name,
                      ch->topic);

    mtx_unlock(&state_lock);
}

static void send_names_reply_locked(struct client *c, struct channel *ch)
{
    char line[LINE_MAX_LEN];
    size_t used = snprintf(line, sizeof(line), "= %s :", ch->name);

    for (size_t m = 0; m < ch->nmembers && used < sizeof(line) - 8; m++) {
        const char *sym = (ch->members[m].modes & MEMBER_OP)
                              ? "@"
                              : (ch->members[m].modes & MEMBER_VOICE) ? "+"
                                                                      : "";
        used += snprintf(line + used, sizeof(line) - used, "%s%s ", sym,
                         ch->members[m].c->nick);
    }

    send_numeric(c, 353, "%s", line);
    send_numeric(c, 366, "%s :End of /NAMES list", ch->name);
}

static void cmd_names(struct client *c, struct irc_message *msg)
{
    if (msg->nparams < 1 || msg->params[0][0] == '\0') {
        send_numeric(c, 366, "* :End of /NAMES list");
        return;
    }

    char targets[256];
    snprintf(targets, sizeof(targets), "%s", msg->params[0]);

    char *cursor = targets;
    for (char *tok = next_comma_token(&cursor); tok != NULL && *tok != '\0';
         tok = next_comma_token(&cursor)) {

        mtx_lock(&state_lock);

        struct channel *ch = find_channel(tok);
        if (ch == NULL)
            send_numeric(c, 366, "%s :End of /NAMES list", tok);
        else
            send_names_reply_locked(c, ch);

        mtx_unlock(&state_lock);
    }
}

static void cmd_list(struct client *c, struct irc_message *msg)
{
    (void)msg;

    send_numeric(c, 321, "Channel :Users Name");

    mtx_lock(&state_lock);

    for (int i = 0; i < MAX_CHANNELS; i++) {
        struct channel *ch = channels[i];
        if (ch == NULL)
            continue;

        char topic[TOPIC_MAX_LEN + 1];
        snprintf(topic, sizeof(topic), "%s", ch->topic);
        char name[CHANNEL_NAME_MAX_LEN + 1];
        snprintf(name, sizeof(name), "%s", ch->name);
        size_t members = ch->nmembers;

        mtx_unlock(&state_lock);
        send_numeric(c, 322, "%s %zu :%s", name, members, topic);
        mtx_lock(&state_lock);
    }

    mtx_unlock(&state_lock);
    send_numeric(c, 323, ":End of /LIST");
}

static void cmd_kick(struct client *c, struct irc_message *msg)
{
    if (msg->nparams < 2) {
        send_numeric(c, 461, "KICK :Not enough parameters");
        return;
    }

    mtx_lock(&state_lock);

    struct channel *ch = find_channel(msg->params[0]);
    struct chan_member *me = ch != NULL ? channel_member(ch, c) : NULL;

    if (me == NULL) {
        mtx_unlock(&state_lock);
        send_numeric(c, ch == NULL ? 403 : 442, "%s :%s", msg->params[0],
                     ch == NULL ? "No such channel"
                                : "You're not on that channel");
        return;
    }

    if (!(me->modes & MEMBER_OP)) {
        mtx_unlock(&state_lock);
        send_numeric(c, 482, "%s :You're not channel operator", ch->name);
        return;
    }

    struct client *victim = NULL;
    struct chan_member *vm = NULL;
    for (size_t m = 0; m < ch->nmembers; m++) {
        if (irc_equal(ch->members[m].c->nick, msg->params[1])) {
            victim = ch->members[m].c;
            vm = &ch->members[m];
            break;
        }
    }

    if (victim == NULL) {
        mtx_unlock(&state_lock);
        send_numeric(c, 441, "%s %s :They aren't on that channel",
                     msg->params[1], ch->name);
        return;
    }

    const char *reason = msg->nparams >= 3 ? msg->params[2] : victim->nick;
    channel_broadcast(ch, NULL, ":%s KICK %s %s :%.*s", user_prefix(c),
                      ch->name, victim->nick, LINE_MAX_LEN - 96, reason);

    size_t idx = (size_t)(vm - &ch->members[0]);
    memmove(&ch->members[idx], &ch->members[idx + 1],
            (ch->nmembers - idx - 1) * sizeof(ch->members[0]));
    ch->nmembers--;
    release_client(victim);

    bool remove = ch->nmembers == 0;
    if (remove) {
        for (int ci = 0; ci < MAX_CHANNELS; ci++) {
            if (channels[ci] == ch) {
                channels[ci] = NULL;
                break;
            }
        }
    }

    mtx_unlock(&state_lock);

    if (remove)
        free(ch);
}

static void cmd_invite(struct client *c, struct irc_message *msg)
{
    if (msg->nparams < 2) {
        send_numeric(c, 461, "INVITE :Not enough parameters");
        return;
    }

    mtx_lock(&state_lock);

    struct channel *ch = find_channel(msg->params[1]);
    struct chan_member *me = ch != NULL ? channel_member(ch, c) : NULL;

    if (me == NULL) {
        mtx_unlock(&state_lock);
        send_numeric(c, ch == NULL ? 403 : 442, "%s :%s", msg->params[1],
                     ch == NULL ? "No such channel"
                                : "You're not on that channel");
        return;
    }

    struct client *target = NULL;
    for (int i = 0; i < MAX_CLIENTS && target == NULL; i++) {
        struct client *other = clients[i];
        if (other != NULL && other->registered &&
            irc_equal(other->nick, msg->params[0]))
            target = other;
    }

    if (target == NULL) {
        mtx_unlock(&state_lock);
        send_numeric(c, 401, "%s :No such nick/channel", msg->params[0]);
        return;
    }

    if (channel_has_member(ch, target)) {
        mtx_unlock(&state_lock);
        send_numeric(c, 443, "%s %s :is already on channel", target->nick,
                     ch->name);
        return;
    }

    channel_broadcast(ch, NULL, ":%s INVITE %s :%s", user_prefix(c),
                      target->nick, ch->name);
    send_fmt(target, ":%s INVITE %s :%s", user_prefix(c), target->nick,
             ch->name);
    send_numeric(c, 341, "%s %s", target->nick, ch->name);

    mtx_unlock(&state_lock);
}

static void cmd_mode(struct client *c, struct irc_message *msg)
{
    if (msg->nparams < 1) {
        send_numeric(c, 461, "MODE :Not enough parameters");
        return;
    }

    const char *target = msg->params[0];

    if (target[0] != '#' && target[0] != '&') {
        if (irc_equal(target, c->nick)) {
            if (msg->nparams < 2)
                send_numeric(c, 221, "+");
            else
                send_numeric(c, 501, ":Unknown MODE flag");
        } else {
            send_numeric(c, 502, ":Can't change mode for other users");
        }
        return;
    }

    mtx_lock(&state_lock);

    struct channel *ch = find_channel(target);
    if (ch == NULL) {
        mtx_unlock(&state_lock);
        send_numeric(c, 403, "%s :No such channel", target);
        return;
    }

    struct chan_member *me = channel_member(ch, c);

    if (msg->nparams < 2 || msg->params[1][0] == '\0') {
        char modes[16] = "+";
        size_t mi = 1;

        if (ch->invite_only)
            modes[mi++] = 'i';
        if (ch->moderated)
            modes[mi++] = 'm';
        if (!ch->no_external_msgs)
            modes[mi++] = 'n';
        if (ch->topic_protected)
            modes[mi++] = 't';
        modes[mi] = '\0';

        mtx_unlock(&state_lock);
        send_numeric(c, 324, "%s %s", ch->name, modes);
        send_numeric(c, 329, "%s %ld", ch->name, ch->created);
        return;
    }

    if (me == NULL) {
        mtx_unlock(&state_lock);
        send_numeric(c, 442, "%s :You're not on that channel", ch->name);
        return;
    }

    bool adding = true;
    char applied[64];
    size_t ai = 0;
    char key[32] = "";

    for (const char *p = msg->params[1]; *p != '\0'; p++) {
        switch (*p) {
        case '+':
            adding = true;
            continue;
        case '-':
            adding = false;
            continue;
        default:
            break;
        }

        switch (*p) {
        case 't':
            ch->topic_protected = adding;
            applied[ai++] = adding ? '+' : '-';
            applied[ai++] = 't';
            break;
        case 'n':
            ch->no_external_msgs = adding;
            applied[ai++] = adding ? '+' : '-';
            applied[ai++] = 'n';
            break;
        case 'i':
            ch->invite_only = adding;
            applied[ai++] = adding ? '+' : '-';
            applied[ai++] = 'i';
            break;
        case 'm':
            ch->moderated = adding;
            applied[ai++] = adding ? '+' : '-';
            applied[ai++] = 'm';
            break;
        case 'o':
        case 'v': {
            unsigned bit = *p == 'o' ? MEMBER_OP : MEMBER_VOICE;

            if (msg->nparams < 3) {
                mtx_unlock(&state_lock);
                send_numeric(c, 461, "MODE :Not enough parameters");
                return;
            }

            struct chan_member *tm = NULL;
            for (size_t m = 0; m < ch->nmembers; m++) {
                if (irc_equal(ch->members[m].c->nick, msg->params[2])) {
                    tm = &ch->members[m];
                    break;
                }
            }

            if (tm == NULL) {
                char tname[NICK_MAX_LEN + 1];
                snprintf(tname, sizeof(tname), "%s", msg->params[2]);
                mtx_unlock(&state_lock);
                send_numeric(c, 441, "%s %s :They aren't on that channel",
                             tname, ch->name);
                return;
            }

            if (adding)
                tm->modes |= bit;
            else
                tm->modes &= ~bit;

            applied[ai++] = adding ? '+' : '-';
            applied[ai++] = *p;
            break;
        }
        case 'k':
            if (adding && msg->nparams >= 3)
                snprintf(key, sizeof(key), "%.31s", msg->params[2]);
            applied[ai++] = adding ? '+' : '-';
            applied[ai++] = 'k';
            break;
        case 'l':
        case 'b':
        case 'e':
            /* accepted silently */
            break;
        default:
            mtx_unlock(&state_lock);
            send_numeric(c, 472, "%c :is unknown mode char to me", *p);
            return;
        }
    }

    applied[ai] = '\0';

    if (ai > 0)
        channel_broadcast(ch, NULL, ":%s MODE %s %s%s%s", user_prefix(c),
                          ch->name, applied,
                          key[0] != '\0' ? " " : "", key);

    mtx_unlock(&state_lock);
}

static void send_who_reply_locked(struct client *c, struct channel *ch)
{
    for (size_t m = 0; m < ch->nmembers; m++) {
        struct client *mc = ch->members[m].c;
        char host[64];
        char user[USER_MAX_LEN + 1];
        char nick[NICK_MAX_LEN + 1];

        snprintf(host, sizeof(host), "%s", mc->host);
        snprintf(user, sizeof(user), "%s", mc->user[0] != '\0'
                                                ? mc->user
                                                : "unknown");
        snprintf(nick, sizeof(nick), "%s", mc->nick);

        mtx_unlock(&state_lock);
        send_numeric(c, 352, "%s %s %s %s %s H :0 %s", ch->name, user, host,
                     server_name, nick,
                     mc->realname[0] != '\0' ? mc->realname : "unknown");
        mtx_lock(&state_lock);
    }
}

static void cmd_who(struct client *c, struct irc_message *msg)
{
    if (msg->nparams < 1) {
        send_numeric(c, 315, ":End of WHO list");
        return;
    }

    const char *target = msg->params[0];

    if (target[0] == '#' || target[0] == '&') {
        mtx_lock(&state_lock);

        struct channel *ch = find_channel(target);
        if (ch != NULL)
            send_who_reply_locked(c, ch);

        mtx_unlock(&state_lock);
        send_numeric(c, 315, "%s :End of WHO list", target);
        return;
    }

    struct client *found = find_client(target);
    if (found != NULL) {
        send_numeric(c, 352, "* %s %s %s %s %s H :0 %s",
                     found->user[0] != '\0' ? found->user : "unknown",
                     found->host, server_name, found->nick,
                     found->realname[0] != '\0' ? found->realname : "unknown");
        release_client(found);
    }

    send_numeric(c, 315, "%s :End of WHO list", target);
}

static void cmd_whois(struct client *c, struct irc_message *msg)
{
    if (msg->nparams < 1 || msg->params[msg->nparams - 1][0] == '\0') {
        send_numeric(c, 431, ":No nickname given");
        return;
    }

    const char *target_nick = msg->params[msg->nparams - 1];
    struct client *target = find_client(target_nick);

    if (target == NULL) {
        send_numeric(c, 406, "%s :There was no such nickname", target_nick);
        send_numeric(c, 318, "%s :End of /WHOIS list", target_nick);
        return;
    }

    char nick[NICK_MAX_LEN + 1];
    char user[USER_MAX_LEN + 1];
    char host[64];
    char realname[REALNAME_MAX_LEN + 1];

    snprintf(nick, sizeof(nick), "%s", target->nick);
    snprintf(user, sizeof(user), "%s", target->user);
    snprintf(host, sizeof(host), "%s", target->host);
    snprintf(realname, sizeof(realname), "%s", target->realname);

    release_client(target);

    send_numeric(c, 311, "%s %s %s * :%s", nick, user, host,
                 realname[0] != '\0' ? realname : "unknown");
    send_numeric(c, 312, "%s %s :%s", nick, server_name, server_name);

    char chans[LINE_MAX_LEN - 100] = "";
    size_t used = 0;

    mtx_lock(&state_lock);
    for (int ci = 0; ci < MAX_CHANNELS; ci++) {
        struct channel *ch = channels[ci];
        if (ch == NULL || !channel_has_member(ch, target))
            continue;
        used += snprintf(chans + used, sizeof(chans) - used, "@%s ",
                         ch->name);
        if (used >= sizeof(chans) - 2)
            break;
    }
    mtx_unlock(&state_lock);

    if (used > 0)
        send_numeric(c, 319, "%s :%s", nick, chans);
    if (target->away[0] != '\0')
        send_numeric(c, 301, "%s :%s", nick, target->away);

    send_numeric(c, 318, "%s :End of /WHOIS list", nick);
}

static void cmd_away(struct client *c, struct irc_message *msg)
{
    if (msg->nparams >= 1 && msg->params[0][0] != '\0') {
        snprintf(c->away, sizeof(c->away), "%.*s", AWAY_MAX_LEN,
                 msg->params[0]);
        send_numeric(c, 306, ":You have been marked as being away");
    } else {
        c->away[0] = '\0';
        send_numeric(c, 305, ":You are no longer marked as being away");
    }
}

static void cmd_ison(struct client *c, struct irc_message *msg)
{
    if (msg->nparams < 1) {
        send_numeric(c, 461, "ISON :Not enough parameters");
        return;
    }

    char online[LINE_MAX_LEN - 64] = "";
    size_t used = 0;

    for (int p = 0; p < msg->nparams; p++) {
        struct client *target = find_client(msg->params[p]);
        if (target == NULL)
            continue;

        used += snprintf(online + used, sizeof(online) - used, "%s ",
                         target->nick);
        release_client(target);
        if (used >= sizeof(online) - 2)
            break;
    }

    send_numeric(c, 303, ":%s", online);
}

static void cmd_motd(struct client *c, struct irc_message *msg)
{
    (void)msg;
    send_motd(c);
}

static void cmd_lusers(struct client *c, struct irc_message *msg)
{
    (void)msg;

    mtx_lock(&state_lock);
    int nusers = 0;
    int nchans = 0;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i] != NULL && clients[i]->registered)
            nusers++;
    }
    for (int i = 0; i < MAX_CHANNELS; i++) {
        if (channels[i] != NULL)
            nchans++;
    }
    mtx_unlock(&state_lock);

    send_numeric(c, 251, ":There are %d users and 0 invisible on 1 servers",
                 nusers);
    send_numeric(c, 252, "0 :operator(s) online");
    send_numeric(c, 254, "%d :channels formed", nchans);
}

static void cmd_time(struct client *c, struct irc_message *msg)
{
    (void)msg;

    time_t now = time(NULL);
    char buf[64];
    strftime(buf, sizeof(buf), "%a %b %d %Y %H:%M:%S %z",
             localtime(&now));
    send_numeric(c, 391, "%s :%s", server_name, buf);
}

static void cmd_version(struct client *c, struct irc_message *msg)
{
    (void)msg;
    send_numeric(c, 351, "%s. %s :%s", MIRC_VERSION, server_name, server_name);
}

static void cmd_cap(struct client *c, struct irc_message *msg)
{
    if (msg->nparams < 1)
        return;

    const char *sub = msg->params[0];

    if (strncasecmp(sub, "LS", 3) == 0) {
        atomic_store(&c->cap_negotiating, true);
        send_fmt(c, ":%s CAP %s LS :", server_name,
                 msg->nparams >= 2 ? msg->params[1] : "*");
    } else if (strncasecmp(sub, "REQ", 4) == 0) {
        /* No capabilities are supported: reject every request. */
        send_fmt(c, ":%s CAP %s NAK :%s", server_name,
                 msg->nparams >= 2 ? msg->params[1] : "*", "");
    } else if (strncasecmp(sub, "END", 4) == 0) {
        atomic_store(&c->cap_negotiating, false);
        try_register_client(c);
    }
}

static void dispatch_command(struct client *c, struct irc_message *msg)
{
    static const struct {
        const char *name;
        void (*handler)(struct client *, struct irc_message *);
    } table[] = {
        { "NICK", cmd_nick },
        { "USER", cmd_user },
        { "PING", cmd_ping },
        { "PONG", cmd_pong },
        { "QUIT", cmd_quit },
        { "PRIVMSG", cmd_privmsg },
        { "NOTICE", cmd_notice },
        { "JOIN", cmd_join },
        { "PART", cmd_part },
        { "TOPIC", cmd_topic },
        { "NAMES", cmd_names },
        { "LIST", cmd_list },
        { "KICK", cmd_kick },
        { "INVITE", cmd_invite },
        { "MODE", cmd_mode },
        { "WHO", cmd_who },
        { "WHOIS", cmd_whois },
        { "AWAY", cmd_away },
        { "ISON", cmd_ison },
        { "MOTD", cmd_motd },
        { "LUSERS", cmd_lusers },
        { "TIME", cmd_time },
        { "VERSION", cmd_version },
        { "CAP", cmd_cap },
    };

    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        if (strcasecmp(msg->command, table[i].name) == 0) {
            table[i].handler(c, msg);
            return;
        }
    }

    if (strcmp(msg->command, "PASS") == 0)
        return;

    send_numeric(c, 421, "%s :Unknown command", msg->command);
}

/* ------------------------------------------------------------------ */

static void handle_line(struct client *c, char *line)
{
    struct irc_message msg;

    parse_irc_message(line, &msg);

    if (msg.command == NULL || msg.command[0] == '\0')
        return;

    if (!atomic_load(&c->registered) && strcasecmp(msg.command, "NICK") != 0 &&
        strcasecmp(msg.command, "USER") != 0 &&
        strcasecmp(msg.command, "CAP") != 0 &&
        strcasecmp(msg.command, "PASS") != 0 &&
        strcasecmp(msg.command, "QUIT") != 0) {
        send_numeric(c, 451, ":You have not registered");
        return;
    }

    dispatch_command(c, &msg);
}

static int client_thread(void *arg)
{
    struct client *c = arg;

    printf("connection opened from %s\n", c->host);

    for (;;) {
        /* Extract a complete \r\n-terminated line from the buffer. */
        char *newline = memchr(c->recv_buf, '\n', c->recv_len);

        while (newline == NULL) {
            if (c->recv_len >= sizeof(c->recv_buf) - 1) {
                /* Oversized line: drop everything up to here. */
                c->recv_len = 0;
                send_numeric(c, 417, ":Input line was too long");
            }

            int n = sock_recv(c->fd, c->recv_buf + c->recv_len,
                              sizeof(c->recv_buf) - 1 - c->recv_len);

            if (n <= 0) {
                if (n == -1)
                    sock_report_error("recv");
                goto disconnect;
            }

            c->recv_len += (size_t)n;
            newline = memchr(c->recv_buf, '\n', c->recv_len);
        }

        size_t line_len = (size_t)(newline - c->recv_buf);
        char line[LINE_MAX_LEN];
        size_t copy = line_len < LINE_MAX_LEN - 1 ? line_len : LINE_MAX_LEN - 1;

        memcpy(line, c->recv_buf, copy);
        line[copy] = '\0';
        line[strcspn(line, "\r\n")] = '\0';

        size_t rest = c->recv_len - line_len - 1;
        memmove(c->recv_buf, newline + 1, rest);
        c->recv_len = rest;

        if (!atomic_load(&c->connected))
            goto disconnect;

        if (line[0] != '\0')
            handle_line(c, line);
    }

disconnect:
    
    remove_client_from_state(c);

    /* Wait until no other thread holds a reference to us anymore. */
    while (atomic_load(&c->refs) > 0) {
        const struct timespec pause = { .tv_sec = 0, .tv_nsec = 1000000 };
        thrd_sleep(&pause, NULL);
    }

    mtx_destroy(&c->send_lock);
    sock_close(c->fd);
    free(c);
    printf("connection closed\n");
    return thrd_success;
}

/* ------------------------------------------------------------------ */

static void print_usage(FILE *out, const char *prog)
{
    fprintf(out, "Usage: %s [OPTIONS]\n", prog);
    fprintf(out, "A minimal IRC server (%s %s)\n", server_name, MIRC_VERSION);
    fprintf(out, "\nOptions:\n");
    fprintf(out, "  -p, --port PORT   Port to listen on (default %d)\n",
            DEFAULT_PORT);
    fprintf(out, "  -b, --bind ADDR   Address to bind (default %s)\n",
            server_bind_addr);
    fprintf(out, "  -n, --name NAME   Server name reported to clients\n");
    fprintf(out, "  -N, --network NET Network name reported to clients\n");
    fprintf(out, "  -v, --version     Print version information and exit\n");
    fprintf(out, "  -h, --help        Print this help message and exit\n");
}

int main(int argc, char **argv)
{
    const char *prog = argc > 0 ? argv[0] : "mirc";

    for (int i = 1; i < argc; i++) {
        const char *value = NULL;

        if (i + 1 < argc)
            value = argv[i + 1];

        if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--version") == 0) {
            printf("%s %s\n", server_name, MIRC_VERSION);
            return EXIT_SUCCESS;
        }
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(stdout, prog);
            return EXIT_SUCCESS;
        }
        if ((strcmp(argv[i], "-c") == 0 ||
             strcmp(argv[i], "--config") == 0) &&
            value != NULL) {
            char err[256];
            if (!load_config_file(value, err, sizeof(err))) {
                fprintf(stderr, "%s: %s\n", prog, err);
                return EXIT_FAILURE;
            }
            i++;
            continue;
        }
        if ((strcmp(argv[i], "-n") == 0 || strcmp(argv[i], "--name") == 0) &&
            value != NULL) {
            snprintf(server_name, sizeof(server_name), "%s", value);
            i++;
            continue;
        }
        if ((strcmp(argv[i], "-N") == 0 ||
             strcmp(argv[i], "--network") == 0) &&
            value != NULL) {
            snprintf(network_name, sizeof(network_name), "%s", value);
            i++;
            continue;
        }
        if ((strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--port") == 0) &&
            value != NULL) {
            char *end = NULL;
            long port = strtol(value, &end, 10);

            if (end == value || *end != '\0' || port < 1 || port > 65535) {
                fprintf(stderr, "%s: invalid port: %s\n", prog, value);
                return EXIT_FAILURE;
            }
            server_port = (uint16_t)port;
            i++;
            continue;
        }
        if ((strcmp(argv[i], "-b") == 0 || strcmp(argv[i], "--bind") == 0) &&
            value != NULL) {
            snprintf(server_bind_addr, sizeof(server_bind_addr), "%s", value);
            i++;
            continue;
        }

        fprintf(stderr, "%s: unknown option: %s\n", prog, argv[i]);
        print_usage(stderr, prog);
        return EXIT_FAILURE;
    }

    /*
     * Build the default MOTD last so it reflects the final server name
     * unless a custom MOTD file was loaded from the configuration.
     */
    if (!motd_from_config)
        set_default_motd();

#ifndef _WIN32
    /*
     * SIGPIPE has no equivalent on Winsock; writes to dead connections
     * simply fail there. Ignore it so POSIX behaves the same way.
     */
    signal(SIGPIPE, SIG_IGN);
#endif

    if (!sock_init(prog))
        return EXIT_FAILURE;

    if (mtx_init(&state_lock, mtx_plain) != thrd_success) {
        fprintf(stderr, "%s: failed to initialize state lock\n", prog);
        sock_exit();
        return EXIT_FAILURE;
    }

    sock_t server_fd = sock_open_stream();
    if (server_fd == SOCK_INVALID) {
        sock_report_error("socket");
        goto out_fail_lock;
    }

    if (sock_set_reuse_addr(server_fd) == -1) {
        sock_report_error("setsockopt");
        sock_close(server_fd);
        goto out_fail_lock;
    }

    struct in_addr bind_addr;
    if (inet_pton(AF_INET, server_bind_addr, &bind_addr) != 1) {
        fprintf(stderr, "%s: invalid bind address: %s\n", prog,
                server_bind_addr);
        sock_close(server_fd);
        goto out_fail_lock;
    }

    if (sock_bind(server_fd, &bind_addr, server_port) == -1) {
        sock_report_error("bind");
        sock_close(server_fd);
        goto out_fail_lock;
    }

    if (sock_listen(server_fd, BACKLOG) == -1) {
        sock_report_error("listen");
        sock_close(server_fd);
        goto out_fail_lock;
    }

    printf("%s %s listening on %s:%u\n", server_name, MIRC_VERSION,
           server_bind_addr, (unsigned)server_port);

    for (;;) {
        struct sockaddr_in peer;
        sock_len_t peer_len = sizeof(peer);

        sock_t client_fd = sock_accept(server_fd, (struct sockaddr *)&peer,
                                       &peer_len);

        if (client_fd == SOCK_INVALID) {
            if (errno == SOCK_EINTR)
                continue;

            sock_report_error("accept");
            break;
        }

        struct client *c = calloc(1, sizeof *c);
        if (c == NULL) {
            fputs("calloc failed\n", stderr);
            sock_close(client_fd);
            continue;
        }
        c->fd = client_fd;
        atomic_store(&c->connected, true);

        char ip[INET_ADDRSTRLEN] = "unknown";
        inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
        snprintf(c->host, sizeof(c->host), "%s", ip);

        if (mtx_init(&c->send_lock, mtx_plain) != thrd_success) {
            sock_close(client_fd);
            free(c);
            continue;
        }

        if (add_client(c) != 0) {
            mtx_destroy(&c->send_lock);
            sock_close(client_fd);
            free(c);
            continue;
        }

        thrd_t t;
        if (thrd_create(&t, client_thread, c) != thrd_success) {
            remove_client_from_state(c);
            mtx_destroy(&c->send_lock);
            sock_close(client_fd);
            free(c);
            continue;
        }
        thrd_detach(t);
    }

    sock_close(server_fd);
    mtx_destroy(&state_lock);
    sock_exit();
    return EXIT_SUCCESS;

out_fail_lock:
    mtx_destroy(&state_lock);
    sock_exit();
    return EXIT_FAILURE;
}
