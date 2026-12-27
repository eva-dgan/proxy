#ifndef PROXY_H
#define PROXY_H

#include <errno.h>
#include <netinet/in.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <time.h> 
#include <arpa/inet.h>  
#include <pthread.h>
#include <strings.h>
#include <stdint.h>
#include <ctype.h>
#include <signal.h>
#include "cache.h"
#include "request.h"
#include "log.h"

#define MAX_USERS_COUNT 50
#define PORT 80
#define BUFFER_SIZE 4096

extern int server_socket;
extern volatile sig_atomic_t server_is_on;
extern volatile sig_atomic_t last_sig;
extern int active_workers;
extern pthread_mutex_t workers_mutex;
extern pthread_cond_t workers_cond;


struct FuncArgs {
    int client_socket;
    Cache* cache;
    unsigned long id;
    char client_addr[INET_ADDRSTRLEN + 8];
};

typedef struct {
    char* request;
    Cache* cache;
    CacheItem* item;
    unsigned long id;
} ThreadArgs;

void worker_started(void);
void worker_finished(void);
int server_socket_init();
int is_response_status_ok(char* buffer);
char* extract_url(char* request);
char* extract_host(const char* request, size_t max_host_len);

void* fetch_and_cache_data(void* arg);
int get_content_length(const char* response, size_t response_size, size_t* content_length, size_t* body_offset);
void* handle_client_request(void* args);

void set_params(struct sockaddr_in* server_addr);
void binding_and_listening(int server_socket, struct sockaddr_in* server_addr);
int send_to(int socket, void* data, unsigned int size);

#endif
