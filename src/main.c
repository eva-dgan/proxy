#include <arpa/inet.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <time.h>

#include "proxy.h"

int server_socket = -1;
volatile sig_atomic_t server_is_on = 1;
volatile sig_atomic_t last_sig = SIGTERM;
static volatile sig_atomic_t shutdown_signals = 0;
int active_workers = 0;
pthread_mutex_t workers_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t workers_cond = PTHREAD_COND_INITIALIZER;

void worker_started(void) {
    pthread_mutex_lock(&workers_mutex);
    active_workers++;
    pthread_mutex_unlock(&workers_mutex);
}

void worker_finished(void) {
    pthread_mutex_lock(&workers_mutex);

    active_workers--;

    if (active_workers == 0) {
        pthread_cond_broadcast(&workers_cond);
    }

    pthread_mutex_unlock(&workers_mutex);
}

Cache* cache = NULL;

void signal_handler(int signum) {
    shutdown_signals++;
    last_sig = signum;

    if (shutdown_signals >= 2) {
        _Exit(128 + signum);
    }
    server_is_on = 0;
}

int main(void) {
    log_init();

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));

	sa.sa_handler = signal_handler;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;

	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

    struct sockaddr_in server_addr, client_addr;

    server_socket = server_socket_init();
    set_params(&server_addr);
    binding_and_listening(server_socket, &server_addr);

    cache = (Cache*)malloc(sizeof(Cache));
    if (cache == NULL) {
        log_error(0, "START", "Не удалось выделить память под кэш");
        close(server_socket);
        return -1;
    }
    init_cache(cache);

    log_info(0, "START", "Готов принимать подключения (остановка: Ctrl+C)");

    unsigned long next_conn_id = 1;

    while (server_is_on) {
        socklen_t client_addr_len = sizeof(client_addr);

        int client_socket = accept(server_socket, (struct sockaddr*)&client_addr, &client_addr_len);
        if (client_socket < 0) {
            if (!server_is_on || errno == EINTR || errno == EBADF || errno == EINVAL) {
                break;
            }
            log_error(0, "NET", "Ошибка accept: %s", strerror(errno));
            continue;
        }

        struct FuncArgs* args = malloc(sizeof(struct FuncArgs));
        if (args == NULL) {
            log_error(0, "NET", "Не удалось выделить память под аргументы клиента");
            close(client_socket);
            continue;
        }

        args->client_socket = client_socket;
        args->cache = cache;
        args->id = next_conn_id++;

        char ip[INET_ADDRSTRLEN] = "?";
        inet_ntop(AF_INET, &client_addr.sin_addr, ip, sizeof(ip));
        snprintf(args->client_addr, sizeof(args->client_addr), "%s:%u", ip, (unsigned)ntohs(client_addr.sin_port));

        pthread_t tid;
        worker_started();
        int err = pthread_create(&tid, NULL, handle_client_request, args);
        if (err != 0) {
            worker_finished();
            log_error(0, "NET", "Не удалось создать поток для клиента %s: %s", args->client_addr, strerror(err));
            free(args);
            close(client_socket);
            continue;
        }
        pthread_detach(tid);
    }

    log_info(0, "STOP", "Остановка сервера, закрываю сокет и освобождаю кэш...");

    if (server_socket >= 0) {
        shutdown(server_socket, SHUT_RDWR);
        close(server_socket);
        server_socket = -1;
    }

	cache_broadcast_shutdown(cache);

    struct timespec deadline;
	clock_gettime(CLOCK_REALTIME, &deadline);
	deadline.tv_sec += 3;

	pthread_mutex_lock(&workers_mutex);

	while (active_workers > 0) {
    	int err = pthread_cond_timedwait(
        	&workers_cond,
        	&workers_mutex,
        	&deadline
    	);

    	if (err == ETIMEDOUT) {
        	pthread_mutex_unlock(&workers_mutex);

        	log_warn(0, "STOP", "Таймаут вышел, принудительно завершаю процесс");
        	_exit(128 + (int)last_sig);
    	}

    	if (err != 0) {
        	pthread_mutex_unlock(&workers_mutex);

        	log_error(0, "STOP", "Ошибка ожидания потоков: %s", strerror(err));
        	_exit(128 + (int)last_sig);
    	}
	}

	pthread_mutex_unlock(&workers_mutex);

    destroy_cache(cache);
    cache = NULL;
    return 0;
}
