#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <stdarg.h>

#define PORT 6667
#define BACKLOG 10
#define BUFFER_SIZE 512

enum MessageType {
    USER = 1,
    NICK = 2,
    UNKNOWN = -1,
};


int parse_message_type(char *message);
int send_user_message(int cfd, const char* format, ...);

int main(void)
{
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

        printf("Waiting for connection...\n");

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

        printf("Client connected.\n");

        for (;;)
        {
            char buffer[BUFFER_SIZE];
            size_t len = 0;

            while (len < sizeof(buffer) - 1)
            {
                ssize_t n = recv(client_fd, buffer + len, 1, 0);

                if (n == 0)
                {
                    printf("Client disconnected.\n");
                    goto done;
                }

                if (n == -1)
                {
                    perror("recv");
                    goto done;
                }

                len++;

                if (len >= 2 &&
                    buffer[len - 2] == '\r' &&
                    buffer[len - 1] == '\n')
                {
                    break;
                }
            }

            buffer[len] = '\0';
            buffer[strcspn(buffer, "\r\n")] = '\0';

            switch (parse_message_type(buffer))
            {
            case USER:
                strtok(buffer, " ");
                char* name = strtok(NULL, " ");
                printf("User nicked as %s\n", name);
                send_user_message(client_fd, ":mirc 001 %s :Welcome to mirc\r\n", name);
                break;
            
            case NICK:
                strtok(buffer, " ");
                printf("User logged in as %s\n", strtok(NULL, " "));
                break;
            
            default:
                printf("Received %zu raw bytes: ", len);
                fwrite(buffer, 1, len, stdout);
                putchar('\n');
                break;
            }
        }

    done:
        close(client_fd);
    }

    close(server_fd);
    return EXIT_SUCCESS;
}

int parse_message_type(char *message) {
    char tmp[strlen(message) + 1];

    strcpy(tmp, message);

    char *command = strtok(tmp, " ");

    if (!strcmp(command, "USER")) return USER;
    if (!strcmp(command, "NICK")) return NICK;

    return UNKNOWN;
}

int send_user_message(int cfd, const char* format, ...) {
    va_list args;
    char buf[BUFFER_SIZE];

    va_start(args, format);
    vsnprintf(buf, BUFFER_SIZE, format, args);
    va_end(args);

    ssize_t n = send(cfd, buf, strlen(buf), 0);
    if (n == -1) printf("Error sending message\n");

    va_end(args);
    return n;
}