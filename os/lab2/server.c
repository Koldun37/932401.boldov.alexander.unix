#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#define DEFAULT_PORT 8080
#define LISTEN_BACKLOG 16
#define RECV_BUFFER_SIZE 4096
#define MAX_ACCEPTS_PER_ITERATION 32

static volatile sig_atomic_t was_sighup = 0;
static volatile sig_atomic_t should_stop = 0;

static void sighup_handler(int signal_number) {
    (void)signal_number;
    was_sighup = 1;
}

static void stop_handler(int signal_number) {
    (void)signal_number;
    should_stop = 1;
}

static int set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);

    if (flags == -1) {
        return -1;
    }

    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1) {
        return -1;
    }

    return 0;
}

static bool parse_port(const char *str, uint16_t *out_port) {
    if (str == NULL || *str == '\0' || out_port == NULL) {
        return false;
    }

    for (const unsigned char *p = (const unsigned char *)str; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') {
            return false;
        }
    }

    char *endptr = NULL;
    errno = 0;

    unsigned long val = strtoul(str, &endptr, 10);

    if (errno != 0 || endptr == str || *endptr != '\0' ||
        val < 1 || val > 65535) {
        return false;
    }

    *out_port = (uint16_t)val;
    return true;
}

static void format_peer(const struct sockaddr_in *addr, char *buf, size_t buf_size) {
    char ip[INET_ADDRSTRLEN];

    if (inet_ntop(AF_INET, &addr->sin_addr, ip, sizeof(ip)) == NULL) {
        snprintf(buf, buf_size, "unknown:0");
        return;
    }

    snprintf(buf, buf_size, "%s:%u", ip, (unsigned)ntohs(addr->sin_port));
}

int main(int argc, char *argv[]) {
    uint16_t port = DEFAULT_PORT;

    if (argc > 2) {
        fprintf(stderr, "Использование: %s [порт]\n", argv[0]);
        return EXIT_FAILURE;
    }

    if (argc == 2 && !parse_port(argv[1], &port)) {
        fprintf(stderr, "Ошибка: некорректный порт '%s' (допустимо 1..65535)\n",
                argv[1]);
        return EXIT_FAILURE;
    }

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);

    if (server_fd == -1) {
        perror("socket");
        return EXIT_FAILURE;
    }

    if (server_fd >= FD_SETSIZE) {
        fprintf(stderr,
                "Ошибка: дескриптор серверного сокета (%d) >= FD_SETSIZE (%d)\n",
                server_fd, FD_SETSIZE);
        close(server_fd);
        return EXIT_FAILURE;
    }

    int reuse = 1;

    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR,
                   &reuse, sizeof(reuse)) == -1) {
        perror("setsockopt(SO_REUSEADDR)");
        close(server_fd);
        return EXIT_FAILURE;
    }

    if (set_nonblocking(server_fd) == -1) {
        perror("fcntl(O_NONBLOCK)");
        close(server_fd);
        return EXIT_FAILURE;
    }

    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));

    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(port);

    if (bind(server_fd, (struct sockaddr *)&address, sizeof(address)) == -1) {
        perror("bind");
        close(server_fd);
        return EXIT_FAILURE;
    }

    if (listen(server_fd, LISTEN_BACKLOG) == -1) {
        perror("listen");
        close(server_fd);
        return EXIT_FAILURE;
    }

    struct sigaction sa_hup;
    memset(&sa_hup, 0, sizeof(sa_hup));

    sa_hup.sa_handler = sighup_handler;
    sigemptyset(&sa_hup.sa_mask);
    sa_hup.sa_flags = 0;

    if (sigaction(SIGHUP, &sa_hup, NULL) == -1) {
        perror("sigaction(SIGHUP)");
        close(server_fd);
        return EXIT_FAILURE;
    }

    struct sigaction sa_stop;
    memset(&sa_stop, 0, sizeof(sa_stop));

    sa_stop.sa_handler = stop_handler;
    sigemptyset(&sa_stop.sa_mask);
    sa_stop.sa_flags = 0;

    if (sigaction(SIGINT, &sa_stop, NULL) == -1 ||
        sigaction(SIGTERM, &sa_stop, NULL) == -1) {
        perror("sigaction(SIGINT/SIGTERM)");
        close(server_fd);
        return EXIT_FAILURE;
    }

    sigset_t blocked_mask;
    sigset_t original_mask;

    sigemptyset(&blocked_mask);
    sigaddset(&blocked_mask, SIGHUP);
    sigaddset(&blocked_mask, SIGINT);
    sigaddset(&blocked_mask, SIGTERM);

    if (sigprocmask(SIG_BLOCK, &blocked_mask, &original_mask) == -1) {
        perror("sigprocmask");
        close(server_fd);
        return EXIT_FAILURE;
    }

    sigset_t wait_mask = original_mask;

    sigdelset(&wait_mask, SIGHUP);
    sigdelset(&wait_mask, SIGINT);
    sigdelset(&wait_mask, SIGTERM);

    printf("Сервер запущен (PID: %ld), прослушивается TCP-порт %u.\n",
           (long)getpid(), (unsigned)port);

    printf("Отправка сигнала: kill -HUP %ld | Завершение: Ctrl+C или kill -TERM %ld\n",
           (long)getpid(), (long)getpid());

    fflush(stdout);

    int client_fd = -1;
    char active_peer[64] = {0};
    char buffer[RECV_BUFFER_SIZE];
    int exit_code = EXIT_SUCCESS;

    while (!should_stop) {
        if (was_sighup) {
            was_sighup = 0;

            printf("[СИГНАЛ] Получен SIGHUP, сервер продолжает работу.\n");
            fflush(stdout);
        }

        if (should_stop) {
            break;
        }

        fd_set read_fds;
        FD_ZERO(&read_fds);

        FD_SET(server_fd, &read_fds);

        int max_fd = server_fd;

        if (client_fd != -1) {
            FD_SET(client_fd, &read_fds);

            if (client_fd > max_fd) {
                max_fd = client_fd;
            }
        }

        int ready = pselect(max_fd + 1, &read_fds,
                            NULL, NULL, NULL, &wait_mask);

        int saved_errno = (ready == -1) ? errno : 0;

        if (was_sighup) {
            was_sighup = 0;

            printf("[СИГНАЛ] Получен SIGHUP, сервер продолжает работу.\n");
            fflush(stdout);
        }

        if (should_stop) {
            printf("[ВЫХОД] Получен сигнал завершения, остановка сервера...\n");
            fflush(stdout);
            break;
        }

        if (ready == -1) {
            if (saved_errno == EINTR) {
                continue;
            }

            errno = saved_errno;
            perror("pselect");
            exit_code = EXIT_FAILURE;
            break;
        }

        if (ready == 0) {
            continue;
        }

        if (client_fd != -1 && FD_ISSET(client_fd, &read_fds)) {
            ssize_t received = recv(client_fd, buffer, sizeof(buffer), 0);

            if (received > 0) {
                printf("[ДАННЫЕ] От клиента %s получено байт: %zd\n",
                       active_peer, received);
                fflush(stdout);
            } else if (received == 0) {
                printf("[ОТКЛЮЧЕНИЕ] Клиент %s закрыл соединение.\n",
                       active_peer);
                fflush(stdout);

                close(client_fd);
                client_fd = -1;
                active_peer[0] = '\0';
            } else {
                int recv_errno = errno;

                if (recv_errno != EAGAIN &&
                    recv_errno != EWOULDBLOCK &&
                    recv_errno != EINTR) {

                    errno = recv_errno;
                    perror("recv");

                    printf("[ОТКЛЮЧЕНИЕ] Соединение с клиентом %s закрыто из-за ошибки.\n",
                           active_peer);
                    fflush(stdout);

                    close(client_fd);
                    client_fd = -1;
                    active_peer[0] = '\0';
                }
            }
        }

        if (FD_ISSET(server_fd, &read_fds)) {
            bool accept_error = false;

            for (int attempts = 0;
                 attempts < MAX_ACCEPTS_PER_ITERATION;
                 ++attempts) {

                struct sockaddr_in client_addr;
                socklen_t client_len = sizeof(client_addr);

                int new_fd = accept(server_fd,
                                    (struct sockaddr *)&client_addr,
                                    &client_len);

                if (new_fd == -1) {
                    int accept_errno = errno;

                    if (accept_errno == EAGAIN ||
                        accept_errno == EWOULDBLOCK) {
                        break;
                    }

                    if (accept_errno == EINTR ||
                        accept_errno == ECONNABORTED) {
                        continue;
                    }

                    errno = accept_errno;
                    perror("accept");

                    exit_code = EXIT_FAILURE;
                    accept_error = true;
                    break;
                }

                char peer[64];
                format_peer(&client_addr, peer, sizeof(peer));

                if (client_fd == -1) {
                    if (new_fd >= FD_SETSIZE) {
                        fprintf(stderr,
                                "[ПОДКЛЮЧЕНИЕ] %s отклонено: дескриптор (%d) >= FD_SETSIZE (%d).\n",
                                peer, new_fd, FD_SETSIZE);

                        close(new_fd);
                        continue;
                    }

                    if (set_nonblocking(new_fd) == -1) {
                        perror("fcntl(client O_NONBLOCK)");
                        close(new_fd);
                        continue;
                    }

                    client_fd = new_fd;

                    snprintf(active_peer, sizeof(active_peer),
                             "%s", peer);

                    printf("[ПОДКЛЮЧЕНИЕ] Новый клиент %s принят и оставлен открытым (fd=%d).\n",
                           active_peer, client_fd);
                    fflush(stdout);
                } else {
                    printf("[ПОДКЛЮЧЕНИЕ] Новый клиент %s подключился и сразу закрыт (уже есть активный %s).\n",
                           peer, active_peer);
                    fflush(stdout);

                    close(new_fd);
                }
            }

            if (accept_error) {
                break;
            }
        }
    }

    if (client_fd != -1) {
        if (close(client_fd) == -1) {
            perror("close(client)");
            exit_code = EXIT_FAILURE;
        }

        client_fd = -1;
    }

    if (close(server_fd) == -1) {
        perror("close(server)");
        exit_code = EXIT_FAILURE;
    }

    if (sigprocmask(SIG_SETMASK, &original_mask, NULL) == -1) {
        perror("sigprocmask(restore)");
        exit_code = EXIT_FAILURE;
    }

    printf("Сервер корректно завершил работу.\n");

    return exit_code;
}