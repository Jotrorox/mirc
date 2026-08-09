#define _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <stdarg.h>
#include <pthread.h>
#include <limits.h>
#include <signal.h>

#define PORT 6667
#define BACKLOG 10
#define BUFFER_SIZE 512
#define MAX_CLIENTS 128

enum MessageType
{
    USER = 1,
    NICK = 2,
    PING = 3,
    CAP = 4,
    PRIVMSG = 5,
    QUIT = 6,
    UNKNOWN = -1,
};

struct client_data
{
    char *nick;
    char *user_name;
    char *display_name;
    int user_mode;
};

struct client
{
    int fd;
    struct client_data data;
    pthread_mutex_t send_lock;

    int refs;
    int disconnected;
    int cap_negotiating;
    int registered;
};

int add_client(struct client *c);
void remove_client(struct client *c);
void *client_thread(void *arg);
struct client *find_client(const char *nick);
void release_client(struct client *c);
int parse_message_type(char *message);
int send_user_message(int cfd, const char *format, ...);
void try_register_client(struct client *c);

struct client *clients[MAX_CLIENTS];
pthread_mutex_t clients_lock = PTHREAD_MUTEX_INITIALIZER;

int main(void)
{
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        perror("signal");
        return EXIT_FAILURE;
    }

    int server_fd;
    struct sockaddr_in server_addr;

    server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd == -1)
    {
        perror("socket");
        return EXIT_FAILURE;
    }

    int yes = 1;
    if (setsockopt(server_fd,
                   SOL_SOCKET,
                   SO_REUSEADDR,
                   &yes,
                   sizeof(yes)) == -1)
    {
        perror("setsockopt");
        close(server_fd);
        return EXIT_FAILURE;
    }

    memset(&server_addr, 0, sizeof(server_addr));

    server_addr.sin_family = AF_INET;
    server_addr.sin_port = htons(PORT);

    server_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(server_fd,
             (struct sockaddr *)&server_addr,
             sizeof(server_addr)) == -1)
    {
        perror("bind");
        close(server_fd);
        return EXIT_FAILURE;
    }

    if (listen(server_fd, BACKLOG) == -1)
    {
        perror("listen");
        close(server_fd);
        return EXIT_FAILURE;
    }

    printf("Listening on 127.0.0.1:%d\n", PORT);

    for (;;)
    {
        struct sockaddr_in client_addr;
        socklen_t client_addr_size = sizeof(client_addr);

        int client_fd = accept(
            server_fd,
            (struct sockaddr *)&client_addr,
            &client_addr_size);

        if (client_fd == -1)
        {
            if (errno == EINTR)
                continue;

            perror("accept");
            break;
        }

        struct client *c = calloc(1, sizeof *c);
        if (c == NULL)
        {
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

int add_client(struct client *c) 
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

void remove_client(struct client *c)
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

void *client_thread(void *arg)
{
    struct client *c = arg;
    c->disconnected = 0;

    for (;;)
    {
        char buf[BUFFER_SIZE];
        size_t buf_len = 0;
        while (buf_len < sizeof(buf) - 1)
        {
            ssize_t n = recv(c->fd, buf + buf_len, 1, 0);

            if (n == 0)
                goto client_thread_done;

            if (n == -1)
            {
                perror("recv");
                goto client_thread_done;
            }

            buf_len++;

            if (buf_len >= 2 &&
                buf[buf_len - 2] == '\r' &&
                buf[buf_len - 1] == '\n')
            {
                break;
            }
        }

        buf[buf_len] = '\0';
        buf[strcspn(buf, "\r\n")] = '\0';

        if (strncmp(buf, "CAP ", 4) == 0)
            fprintf(stderr, "IRC client -> server: %s\n", buf);

        switch (parse_message_type(buf))
        {
        case USER: {
            char *save = NULL;

            char *command = strtok_r(buf, " ", &save);
            char *username = strtok_r(NULL, " ", &save);
            char *mode_text = strtok_r(NULL, " ", &save);
            char *unused = strtok_r(NULL, " ", &save);

            char* realname = save;
            while (realname != NULL && *realname == ' ') realname++;

            if (command == NULL ||
                username == NULL ||
                mode_text == NULL ||
                unused == NULL ||
                realname == NULL ||
                *realname == '\0') {
                send_user_message(c->fd, ":mirc 461 %s USER :Not enough parameters", c->data.nick != NULL ? c->data.nick : "*");
                break;
            }

            if (*realname == ':') realname++;

            char *end = NULL;
            errno = 0;
            long parsed_mode = strtol(mode_text, &end, 10);

            if (errno != 0 || end == mode_text || *end != '\0' ||
                parsed_mode < 0 || parsed_mode > INT_MAX) {
                // TODO: Send an error or reject the USER
                break;
            }

            char *username_copy = strdup(username);
            char *realname_copy = strdup(realname);

            free(c->data.user_name);
            free(c->data.display_name);

            c->data.user_name = username_copy;
            c->data.display_name = realname_copy;
            c->data.user_mode = (int)parsed_mode;

            try_register_client(c);
            break;
        }

        case NICK: {
            strtok(buf, " ");
            char *new_nick = strtok(NULL, " ");
            if (new_nick != NULL) {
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

        case PING: {
            char *save = NULL;
            strtok_r(buf, " ", &save);
            char *token = strtok_r(NULL, " ", &save);

            if (token == NULL) {
                send_user_message(c->fd,
                                ":mirc 409 %s :No origin specified",
                                c->data.nick != NULL ? c->data.nick : "*");
                break;
            }

            send_user_message(c->fd, "PONG %s", token);
            break;
        }

        case CAP: {
            char *save = NULL;
            strtok_r(buf, " ", &save);
            char *subcommand = strtok_r(NULL, " ", &save);

            if (subcommand != NULL && strcmp(subcommand, "LS") == 0) {
                c->cap_negotiating = 1;
                send_user_message(c->fd, ":mirc CAP * LS :");
            } else if (subcommand != NULL && strcmp(subcommand, "END") == 0) {
                c->cap_negotiating = 0;
                try_register_client(c);
            }
            break;
        }

        case PRIVMSG: {
            char *save = NULL;
            strtok_r(buf, " ", &save);
            char *target = strtok_r(NULL, " ", &save);
            char *message = save;

            if (target == NULL) {
                // TODO: return 411 error
                break;
            }

            if (message == NULL) {
                // TODO: return 412 error
                break;
            }
            
            if (message[0] == ':')
                message++;

            if (target[0] == '#')
            {
                // Channel
                break;
            }
            
            struct client *target_client = find_client(target);
            if (target_client) {
                pthread_mutex_lock(&target_client->send_lock);
                const char *reply_nick = c->data.nick != NULL ? c->data.nick : "*";
                send_user_message(target_client->fd, ":%s PRIVMSG %s :%s", reply_nick, target, message);
                pthread_mutex_unlock(&target_client->send_lock);
            } else {
                // return error
            }

            if (target_client != NULL)
                release_client(target_client);
            break;
        }

        case QUIT:
            goto client_thread_done;
            break;

        default:
            printf("Received %zu raw bytes: ", buf_len);
            fwrite(buf, 1, buf_len, stdout);
            putchar('\n');
            break;
        }
    }

client_thread_done:
    pthread_mutex_lock(&clients_lock);
    c->disconnected = 1;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i] == c) {
            clients[i] = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&clients_lock);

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

struct client *find_client(const char *nick)
{
    struct client *result = NULL;

    pthread_mutex_lock(&clients_lock);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i] != NULL && clients[i]->data.nick != NULL &&
            nick != NULL && !clients[i]->disconnected &&
            strcmp(clients[i]->data.nick, nick) == 0) {
            clients[i]->refs += 1;
            result = clients[i];
            break;
        }
    }

    pthread_mutex_unlock(&clients_lock);
    return result;
}

void release_client(struct client *c)
{
    pthread_mutex_lock(&clients_lock);
    c->refs--;
    pthread_mutex_unlock(&clients_lock);
}

int parse_message_type(char *message)
{
    char tmp[strlen(message) + 1];

    strcpy(tmp, message);

    char *command = strtok(tmp, " ");

    if (!strcmp(command, "USER"))
        return USER;
    if (!strcmp(command, "NICK"))
        return NICK;
    if (!strcmp(command, "PING"))
        return PING;
    if (!strcmp(command, "CAP"))
        return CAP;
    if (!strcmp(command, "PRIVMSG"))
        return PRIVMSG;
    if (!strcmp(command, "QUIT"))
        return QUIT;

    return UNKNOWN;
}

void try_register_client(struct client *c)
{
    if (c->registered || c->cap_negotiating ||
        c->data.nick == NULL || c->data.user_name == NULL)
        return;

    c->registered = 1;
    send_user_message(c->fd, ":mirc 001 %s :Welcome to mirc, %s", c->data.nick, c->data.nick);
    send_user_message(c->fd, ":mirc 002 %s :Your host is mirc", c->data.nick);
    send_user_message(c->fd, ":mirc 003 %s :This server was created for mirc", c->data.nick);
    send_user_message(c->fd, ":mirc 004 %s mirc 0.1 o o", c->data.nick);
    send_user_message(c->fd, ":mirc 422 %s :MOTD File is missing", c->data.nick);
}

int send_user_message(int cfd, const char *format, ...)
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

    if (strncmp(buf, ":mirc CAP ", 10) == 0)
        fprintf(stderr, "IRC server -> client: %.*s\n", len - 2, buf);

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
