/*
 * mirc - a minimal IRC server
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
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#define _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define MIRC_VERSION "0.1.0"

#define SERVER_NAME "mirc"
#define PORT 6667
#define BACKLOG 10
#define BUFFER_SIZE 512
#define MAX_CLIENTS 128

enum message_type {
    MSG_USER = 1,
    MSG_NICK = 2,
    MSG_PING = 3,
    MSG_CAP = 4,
    MSG_PRIVMSG = 5,
    MSG_QUIT = 6,
    MSG_UNKNOWN = -1,
};

struct client_data {
    char *nick;
    char *user_name;
    char *display_name;
    int user_mode;
};

struct client {
    int fd;
    struct client_data data;
    pthread_mutex_t send_lock;

    int refs;
    int disconnected;
    int cap_negotiating;
    int registered;
};

static struct client *clients[MAX_CLIENTS];
static pthread_mutex_t clients_lock = PTHREAD_MUTEX_INITIALIZER;

static void print_usage(FILE *out, const char *prog);
static int add_client(struct client *c);
static void remove_client(struct client *c);
static void *client_thread(void *arg);
static struct client *find_client(const char *nick);
static void release_client(struct client *c);
static enum message_type parse_message_type(const char *message);
static int send_user_message(int cfd, const char *format, ...);
static void try_register_client(struct client *c);

static void print_usage(FILE *out, const char *prog)
{
    fprintf(out, "Usage: %s [OPTIONS]\n", prog);
    fprintf(out, "A minimal IRC server (" SERVER_NAME " " MIRC_VERSION ")\n");
    fprintf(out, "\nOptions:\n");
    fprintf(out, "  -v, --version  Print version information and exit\n");
    fprintf(out, "  -h, --help     Print this help message and exit\n");
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--version") == 0) {
            printf("%s %s\n", SERVER_NAME, MIRC_VERSION);
            return EXIT_SUCCESS;
        }
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(stdout, argv[0]);
            return EXIT_SUCCESS;
        }

        fprintf(stderr, "%s: unknown option: %s\n", argv[0], argv[i]);
        print_usage(stderr, argv[0]);
        return EXIT_FAILURE;
    }

    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        perror("signal");
        return EXIT_FAILURE;
    }

    struct sockaddr_in server_addr;

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd == -1) {
        perror("socket");
        return EXIT_FAILURE;
    }

    int yes = 1;
    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) == -1) {
        perror("setsockopt");
        close(server_fd);
        return EXIT_FAILURE;
    }

    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_port = htons(PORT);
    server_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(server_fd, (struct sockaddr *)&server_addr, sizeof(server_addr)) == -1) {
        perror("bind");
        close(server_fd);
        return EXIT_FAILURE;
    }

    if (listen(server_fd, BACKLOG) == -1) {
        perror("listen");
        close(server_fd);
        return EXIT_FAILURE;
    }

    printf("Listening on 127.0.0.1:%d\n", PORT);

    for (;;) {
        struct sockaddr_in client_addr;
        socklen_t client_addr_size = sizeof(client_addr);

        int client_fd = accept(server_fd,
                               (struct sockaddr *)&client_addr,
                               &client_addr_size);

        if (client_fd == -1) {
            if (errno == EINTR)
                continue;

            perror("accept");
            break;
        }

        struct client *c = calloc(1, sizeof *c);
        if (c == NULL) {
            perror("calloc");
            close(client_fd);
            continue;
        }
        c->fd = client_fd;

        if (pthread_mutex_init(&c->send_lock, NULL) != 0) {
            close(client_fd);
            free(c);
            continue;
        }

        if (add_client(c) != 0) {
            pthread_mutex_destroy(&c->send_lock);
            close(client_fd);
            free(c);
            continue;
        }

        pthread_t t;
        if (pthread_create(&t, NULL, client_thread, c) != 0) {
            remove_client(c);
            pthread_mutex_destroy(&c->send_lock);
            close(client_fd);
            free(c);
            continue;
        }
        pthread_detach(t);
    }

    close(server_fd);
    return EXIT_SUCCESS;
}

static int add_client(struct client *c)
{
    pthread_mutex_lock(&clients_lock);

    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i] == NULL) {
            clients[i] = c;
            pthread_mutex_unlock(&clients_lock);
            return 0;
        }
    }

    pthread_mutex_unlock(&clients_lock);
    return -1;
}

static void remove_client(struct client *c)
{
    pthread_mutex_lock(&clients_lock);

    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i] == c) {
            clients[i] = NULL;
            break;
        }
    }

    pthread_mutex_unlock(&clients_lock);
}

static void *client_thread(void *arg)
{
    struct client *c = arg;

    for (;;) {
        char buf[BUFFER_SIZE];
        size_t buf_len = 0;

        while (buf_len < sizeof(buf) - 1) {
            ssize_t n = recv(c->fd, buf + buf_len, 1, 0);

            if (n == 0)
                goto client_thread_done;

            if (n == -1) {
                perror("recv");
                goto client_thread_done;
            }

            buf_len++;

            if (buf_len >= 2 &&
                buf[buf_len - 2] == '\r' &&
                buf[buf_len - 1] == '\n') {
                break;
            }
        }

        buf[buf_len] = '\0';
        buf[strcspn(buf, "\r\n")] = '\0';

        switch (parse_message_type(buf)) {
        case MSG_USER: {
            char *save = NULL;

            strtok_r(buf, " ", &save);
            char *username = strtok_r(NULL, " ", &save);
            char *mode_text = strtok_r(NULL, " ", &save);
            char *unused = strtok_r(NULL, " ", &save);

            char *realname = save;
            while (realname != NULL && *realname == ' ')
                realname++;

            const char *nick = c->data.nick != NULL ? c->data.nick : "*";

            if (username == NULL ||
                mode_text == NULL ||
                unused == NULL ||
                realname == NULL ||
                *realname == '\0') {
                send_user_message(c->fd,
                                  ":" SERVER_NAME " 461 %s USER :Not enough parameters",
                                  nick);
                break;
            }

            if (*realname == ':')
                realname++;

            errno = 0;
            char *end = NULL;
            long parsed_mode = strtol(mode_text, &end, 10);

            if (errno != 0 || end == mode_text || *end != '\0' ||
                parsed_mode < 0 || parsed_mode > INT_MAX) {
                /* TODO: Send an error or reject the USER */
                break;
            }

            char *username_copy = strdup(username);
            char *realname_copy = strdup(realname);

            if (username_copy == NULL || realname_copy == NULL) {
                free(username_copy);
                free(realname_copy);
                break;
            }

            free(c->data.user_name);
            free(c->data.display_name);

            c->data.user_name = username_copy;
            c->data.display_name = realname_copy;
            c->data.user_mode = (int)parsed_mode;

            try_register_client(c);
            break;
        }

        case MSG_NICK: {
            char *save = NULL;
            strtok_r(buf, " ", &save);
            char *new_nick = strtok_r(NULL, " ", &save);

            if (new_nick != NULL && new_nick[0] != '\0') {
                char *nick_copy = strdup(new_nick);

                if (nick_copy != NULL) {
                    pthread_mutex_lock(&clients_lock);
                    free(c->data.nick);
                    c->data.nick = nick_copy;
                    pthread_mutex_unlock(&clients_lock);

                    try_register_client(c);
                }
            }
            break;
        }

        case MSG_PING: {
            char *save = NULL;
            strtok_r(buf, " ", &save);
            char *token = strtok_r(NULL, " ", &save);

            if (token == NULL) {
                send_user_message(c->fd,
                                  ":" SERVER_NAME " 409 %s :No origin specified",
                                  c->data.nick != NULL ? c->data.nick : "*");
                break;
            }

            send_user_message(c->fd, "PONG %s", token);
            break;
        }

        case MSG_CAP: {
            char *save = NULL;
            strtok_r(buf, " ", &save);
            char *subcommand = strtok_r(NULL, " ", &save);

            if (subcommand == NULL)
                break;

            if (strcmp(subcommand, "LS") == 0) {
                c->cap_negotiating = 1;
                send_user_message(c->fd, ":" SERVER_NAME " CAP * LS :");
            } else if (strcmp(subcommand, "END") == 0) {
                c->cap_negotiating = 0;
                try_register_client(c);
            }
            break;
        }

        case MSG_PRIVMSG: {
            char *save = NULL;
            strtok_r(buf, " ", &save);
            char *target = strtok_r(NULL, " ", &save);
            char *message = save;

            if (target == NULL) {
                /* TODO: return 411 error */
                break;
            }

            if (message == NULL) {
                /* TODO: return 412 error */
                break;
            }

            if (message[0] == ':')
                message++;

            if (target[0] == '#') {
                /* TODO: channel support */
                break;
            }

            struct client *target_client = find_client(target);

            if (target_client != NULL) {
                pthread_mutex_lock(&target_client->send_lock);
                const char *reply_nick =
                    c->data.nick != NULL ? c->data.nick : "*";
                send_user_message(target_client->fd,
                                  ":%s PRIVMSG %s :%s",
                                  reply_nick,
                                  target,
                                  message);
                pthread_mutex_unlock(&target_client->send_lock);

                release_client(target_client);
            } else {
                /* TODO: return 401 error (unknown nick) */
            }
            break;
        }

        case MSG_QUIT:
            goto client_thread_done;

        default:
            break;
        }
    }

client_thread_done:
    remove_client(c);

    /* Wait until no other thread holds a reference to us anymore. */
    for (;;) {
        pthread_mutex_lock(&clients_lock);
        int refs = c->refs;
        pthread_mutex_unlock(&clients_lock);
        if (refs == 0)
            break;
        usleep(1000);
    }

    pthread_mutex_destroy(&c->send_lock);
    free(c->data.nick);
    free(c->data.user_name);
    free(c->data.display_name);
    close(c->fd);
    free(c);
    return NULL;
}

static struct client *find_client(const char *nick)
{
    struct client *result = NULL;

    pthread_mutex_lock(&clients_lock);

    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i] != NULL &&
            clients[i]->data.nick != NULL &&
            !clients[i]->disconnected &&
            strcmp(clients[i]->data.nick, nick) == 0) {
            clients[i]->refs += 1;
            result = clients[i];
            break;
        }
    }

    pthread_mutex_unlock(&clients_lock);
    return result;
}

static void release_client(struct client *c)
{
    pthread_mutex_lock(&clients_lock);
    c->refs--;
    pthread_mutex_unlock(&clients_lock);
}

static enum message_type parse_message_type(const char *message)
{
    if (message == NULL)
        return MSG_UNKNOWN;

    size_t cmd_len = strcspn(message, " ");
    const char *cmd = message;

    if (cmd_len == 4 && strncmp(cmd, "USER", cmd_len) == 0)
        return MSG_USER;
    if (cmd_len == 4 && strncmp(cmd, "NICK", cmd_len) == 0)
        return MSG_NICK;
    if (cmd_len == 4 && strncmp(cmd, "PING", cmd_len) == 0)
        return MSG_PING;
    if (cmd_len == 3 && strncmp(cmd, "CAP", cmd_len) == 0)
        return MSG_CAP;
    if (cmd_len == 7 && strncmp(cmd, "PRIVMSG", cmd_len) == 0)
        return MSG_PRIVMSG;
    if (cmd_len == 4 && strncmp(cmd, "QUIT", cmd_len) == 0)
        return MSG_QUIT;

    return MSG_UNKNOWN;
}

static void try_register_client(struct client *c)
{
    if (c->registered || c->cap_negotiating ||
        c->data.nick == NULL || c->data.user_name == NULL)
        return;

    c->registered = 1;
    send_user_message(c->fd, ":" SERVER_NAME " 001 %s :Welcome to " SERVER_NAME ", %s",
                      c->data.nick, c->data.nick);
    send_user_message(c->fd, ":" SERVER_NAME " 002 %s :Your host is " SERVER_NAME,
                      c->data.nick);
    send_user_message(c->fd, ":" SERVER_NAME " 003 %s :This server was created for " SERVER_NAME,
                      c->data.nick);
    send_user_message(c->fd, ":" SERVER_NAME " 004 %s " SERVER_NAME " 0.1 o o",
                      c->data.nick);
    send_user_message(c->fd, ":" SERVER_NAME " 422 %s :MOTD File is missing",
                      c->data.nick);
}

static int send_user_message(int cfd, const char *format, ...)
{
    va_list args;
    char buf[BUFFER_SIZE];

    va_start(args, format);
    int len = vsnprintf(buf, sizeof(buf) - 2, format, args);
    va_end(args);

    if (len < 0 || len > (int)sizeof(buf) - 3)
        return -1;

    buf[len++] = '\r';
    buf[len++] = '\n';
    buf[len] = '\0';

    size_t sent = 0;
    while (sent < (size_t)len) {
        ssize_t n = send(cfd, buf + sent, (size_t)len - sent, 0);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        return -1;
    }

    return len;
}
