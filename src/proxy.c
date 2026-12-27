#include "proxy.h"
#include <netdb.h>
#include <sys/types.h>

//вычисление длительности операции
static double seconds_since(const struct timespec* start) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)(now.tv_sec - start->tv_sec) + (double)(now.tv_nsec - start->tv_nsec) / 1e9;
}

//создание слушающего сокета
int server_socket_init() {
    int server_socket = socket(AF_INET, SOCK_STREAM, 0);
    if (server_socket < 0) {
        log_error(0, "START", "Не удалось создать сокет: %s", strerror(errno));
        exit(-1);
    }
    int option = 1;
    setsockopt(server_socket, SOL_SOCKET, SO_REUSEADDR, &option, sizeof(option));
    return server_socket;
}

//заполнение адреса
void set_params(struct sockaddr_in* server_addr) {
    memset(server_addr, 0, sizeof(*server_addr));
    server_addr->sin_family = AF_INET;
    server_addr->sin_addr.s_addr = INADDR_ANY;
    server_addr->sin_port = htons(PORT);
}

void binding_and_listening(int server_socket, struct sockaddr_in* server_addr) {
    if (bind(server_socket, (struct sockaddr*)server_addr, sizeof(*server_addr)) < 0) {
        log_error(0, "START", "Не удалось занять порт %d: %s", PORT, strerror(errno));
        exit(-1);
    }

    if (listen(server_socket, MAX_USERS_COUNT) < 0) {
        log_error(0, "START", "Ошибка listen: %s", strerror(errno));
        exit(-1);
    }

    log_info(0, "START", "Прокси запущен, порт %d (очередь подключений: %d)", PORT, MAX_USERS_COUNT);
}

//гарантированная отправка
static int send_counted(int socket, const char* data, size_t size, size_t* sent_out) {
    size_t total_sent = 0;
    int result = 0;

    while (total_sent < size) {
        ssize_t sent = send(socket, data + total_sent, size - total_sent, MSG_NOSIGNAL);
        if (sent < 0 && errno == EINTR) {
    		continue;
		}
        if (sent <= 0) {
            result = -1;
            break;
        }
        total_sent += (size_t)sent;
    }

    *sent_out = total_sent;
    return result;
}

int send_to(int socket, void* data, unsigned int size) {
    size_t sent = 0;
    if (send_counted(socket, (const char*)data, size, &sent) < 0) {
        return -1;
    }
    return (int)sent;
}

//парсинг урла
char* extract_url(char* request) {
    if (!request) return NULL;

    const char* method_end = strstr(request, " ");
    if (!method_end) return NULL;

    const char* url_end = strstr(method_end + 1, " ");
    if (!url_end) return NULL;

    size_t url_length = (size_t)(url_end - (method_end + 1));
    if (url_length == 0 || url_length >= MAX_URL_LEN) return NULL;

    char* url = (char*)malloc(url_length + 1);
    if (!url) return NULL;

    memcpy(url, method_end + 1, url_length);
    url[url_length] = '\0';
    return url;
}

char* extract_host(const char* request, size_t max_host_len) {
    char* url = extract_url((char*)request);
    if (!url) return NULL;

    const char* host_start = url;
    if (strncmp(url, "http://", 7) == 0) {
        host_start = url + 7;
    }

    const char* host_end = strpbrk(host_start, "/:");
    size_t host_len = host_end ? (size_t)(host_end - host_start) : strlen(host_start);

    if (host_len == 0 || host_len >= max_host_len) {
        free(url);
        return NULL;
    }

    char* host = (char*)malloc(host_len + 1);
    if (!host) {
        free(url);
        return NULL;
    }

    memcpy(host, host_start, host_len);
    host[host_len] = '\0';

    free(url);
    return host;
}

static char* extract_port(const char* request, size_t max_port_len) {
    char* url = extract_url((char*)request);
    if (!url) return NULL;

    const char* host_start = url;
    if (strncmp(url, "http://", 7) == 0) {
        host_start = url + 7;
    }

    const char* slash = strchr(host_start, '/');
    const char* colon = strchr(host_start, ':');

    if (!colon || (slash && colon > slash)) {
        free(url);
        return NULL;
    }

    const char* port_start = colon + 1;
    const char* port_end = slash ? slash : (port_start + strlen(port_start));
    size_t port_len = (size_t)(port_end - port_start);

    if (port_len == 0 || port_len >= max_port_len) {
        free(url);
        return NULL;
    }

    for (size_t i = 0; i < port_len; i++) {
        if (!isdigit((unsigned char)port_start[i])) {
            free(url);
            return NULL;
        }
    }

    char* port = (char*)malloc(port_len + 1);
    if (!port) {
        free(url);
        return NULL;
    }

    memcpy(port, port_start, port_len);
    port[port_len] = '\0';

    free(url);
    return port;
}

static void extract_status_line(const char* buffer, char* out, size_t out_len) {
    size_t n = strcspn(buffer, "\r\n");
    if (n >= out_len) n = out_len - 1;
    memcpy(out, buffer, n);
    out[n] = '\0';
}

//фиксация провала загрузки
static void mark_item_failed(Cache* cache, CacheItem* item, int no_memory) {
    pthread_mutex_lock(&item->elem_mutex);
    item->is_error = 1;
    if (no_memory) item->is_size_full = 1;   //если загрузка сорвалась из за недостатка памяти
    item->is_loading = 0;
    if (item->ref_count == 0) {
        cache_item_clear_data(cache, item);
        item->is_error = 0;
        item->is_size_full = 0;
    }
    pthread_cond_broadcast(&item->loading_cond);
    pthread_mutex_unlock(&item->elem_mutex);
}

//запись данных
static int append_to_item(Cache* cache, CacheItem* item, const char* data, size_t len) {
    while (len > 0) {
        CacheBlock* tail = item->tail;

        //если блок уже есть и заполнен не полностью
        if (tail != NULL && tail->used < CACHE_BLOCK_SIZE) {
            size_t n = CACHE_BLOCK_SIZE - tail->used;
            if (n > len) n = len;

            memcpy(tail->data + tail->used, data, n);
            tail->used += n;
            atomic_store_explicit(&tail->published_used, tail->used, memory_order_release);
            data += n;
            len -= n;

            pthread_mutex_lock(&item->elem_mutex);

            item->size += n;
            item->total_downloaded = item->size;

            pthread_cond_broadcast(&item->loading_cond);

            pthread_mutex_unlock(&item->elem_mutex);

            continue;
        }

        CacheBlock* block = cache_alloc_block(cache);
        if (block == NULL) {
            return -1;
        }

        size_t n = len;
        if (n > CACHE_BLOCK_SIZE) {
            n = CACHE_BLOCK_SIZE;
        }
    	memcpy(block->data, data, n);
        block->used = n;

        atomic_store_explicit(
            &block->published_used,
            n,
            memory_order_release
        );

        data += n;
        len -= n;

        pthread_mutex_lock(&item->elem_mutex);

        if (item->tail != NULL) {
            atomic_store_explicit(
                &item->tail->next,
                block,
                memory_order_release
            );
        } else {
            item->head = block;

            atomic_store_explicit(
                &item->published_head,
                block,
                memory_order_release
            );
        }

        item->tail = block;
        item->block_count++;

        item->size += n;
        item->total_downloaded = item->size;

        pthread_cond_broadcast(&item->loading_cond);

        pthread_mutex_unlock(&item->elem_mutex);
    }

    return 0;
}

//загрузка всех данных
void* fetch_and_cache_data(void* arg) {
    ThreadArgs* args = (ThreadArgs*)arg;
    char* request = args->request;
    CacheItem* item = args->item;
    Cache* cache = args->cache;
    unsigned long id = args->id;
    free(args);

    struct timespec t_start;
    clock_gettime(CLOCK_MONOTONIC, &t_start);

    char* port = extract_port(request, 16);
    char* host = extract_host(request, 256);
    char* url = extract_url(request);
    int dest_socket = -1;

    char buffer[BUFFER_SIZE + 1];
    char status_line[64] = "";
    char size_str[32];
    size_t downloaded = 0;
    ssize_t bytes_read = 0;
    int first_chunk = 1;
    int failed = 0;

    if (!host || !url) {
        log_error(id, "FAIL", "Не удалось определить хост или URL из запроса");
        mark_item_failed(cache, item, 0);
        goto out;
    }

    //открываем тисипи соединение
    dest_socket = connect_to_remote_port(host, port ? port : "http", id);
    if (dest_socket == -1) {
        mark_item_failed(cache, item, 0);
        goto out;
    }

    char* path = strstr(url, "://");
    if (path) {
        path = strchr(path + 3, '/');
    } else {
        path = strchr(url, '/');
    }
    char* request_path = path ? path : "/";

    //собираем запрос
    char modified_request[BUFFER_SIZE];
    int req_len = snprintf(modified_request, sizeof(modified_request),
                           "GET %s HTTP/1.0\r\n"
                           "Host: %s\r\n"
                           "User-Agent: Mozilla/5.0\r\n"
                           "Accept: */*\r\n"
                           "Connection: close\r\n\r\n",
                           request_path, host);
    if (req_len < 0 || (size_t)req_len >= sizeof(modified_request)) {
        log_error(id, "FAIL", "%.120s — слишком длинный запрос", url);
        mark_item_failed(cache, item, 0);
        goto out;
    }

    log_debug(id, "LOAD", "Запрос к серверу: GET %.120s (Host: %s)", request_path, host);

    if (send_to(dest_socket, modified_request, (unsigned int)req_len) == -1) {
        log_error(id, "FAIL", "%.120s — не удалось отправить запрос серверу %s: %s", url, host, strerror(errno));
        mark_item_failed(cache, item, 0);
        goto out;
    }

    //чтение ответа кусками
    while (1) {
        bytes_read = read(dest_socket, buffer, BUFFER_SIZE);
        if (bytes_read < 0) {
        if (errno == EINTR) {
            continue;
        }

        log_error(id, "FAIL", "%.120s — ошибка чтения ответа: %s", url, strerror(errno));

        failed = 1;
        mark_item_failed(cache, item, 0);
        break;
    }

    if (bytes_read == 0) {
        break;
    }

        if (first_chunk) {
            buffer[bytes_read] = '\0';
            extract_status_line(buffer, status_line, sizeof(status_line));

            if (!is_response_status_ok(buffer)) {
                log_warn(id, "FAIL", "%.120s — сервер ответил «%s», в кэш не сохраняю", url, status_line);
                mark_item_failed(cache, item, 0);
                failed = 1;
                break;
            }
            first_chunk = 0;
        }

        if (append_to_item(cache, item, buffer, (size_t)bytes_read) < 0) {
            format_size(cache->memory_limit, size_str, sizeof(size_str));
            log_warn(id, "FAIL", "%.120s — в кэше не хватило памяти (лимит %s, скачано %zu байт), в кэш не сохраняю",
                     url, size_str, downloaded);
            mark_item_failed(cache, item, 1);
            failed = 1;
            break;
        }
        downloaded += (size_t)bytes_read;
    }

    if (!failed && bytes_read >= 0 && downloaded == 0) {
        log_warn(id, "FAIL", "%.120s — сервер вернул пустой ответ (0 байт), в кэш не сохраняю", url);
        mark_item_failed(cache, item, 0);
        failed = 1;
    }

    if (!failed && bytes_read >= 0) {
        size_t content_length, body_offset;
        int length_mismatch = 0;

        pthread_mutex_lock(&item->elem_mutex);
        if (item->head != NULL && get_content_length(item->head->data, atomic_load_explicit(
            &item->head->published_used, memory_order_acquire),
            &content_length, &body_offset)) {
            size_t body_size = item->size >= body_offset ? item->size - body_offset : 0;
            if (body_size != content_length) {
                log_warn(id, "LEN", "%.120s — получено %zu из %zu байт (Content-Length), в кэш не сохраняю",
                         url, body_size, content_length);
                length_mismatch = 1;
            }
        } else {
            log_debug(id, "LEN", "%.120s — Content-Length в ответе не найден, полноту проверить нельзя", url);
        }
        pthread_mutex_unlock(&item->elem_mutex);

        if (length_mismatch) {
            mark_item_failed(cache, item, 0);
            failed = 1;
        }
    }

    if (!failed) {
        pthread_mutex_lock(&item->elem_mutex);
        size_t blocks = item->block_count;
        item->is_loading = 0;
        pthread_cond_broadcast(&item->loading_cond);
        pthread_mutex_unlock(&item->elem_mutex);

        format_size(downloaded, size_str, sizeof(size_str));
        log_info(id, "LOAD", "%.120s — %s, загружено %s (%zu блоков) за %.3f с, сохранено в кэше",
                 url, status_line, size_str, blocks, seconds_since(&t_start));
    }

out:
    if (dest_socket != -1) close(dest_socket);
    free(host);
    free(url);
    free(request);
    free(port);
	worker_finished();
    return NULL;
}

int get_content_length(const char* response, size_t response_size,
                       size_t* content_length, size_t* body_offset) {
    size_t header_end = 0;
    size_t sep_len = 4;
    int found = 0;

    for (size_t i = 0; i + 3 < response_size; i++) {
        if (memcmp(response + i, "\r\n\r\n", 4) == 0) {
            header_end = i;
            sep_len = 4;
            found = 1;
            break;
        }
    }
    if (!found) {
        for (size_t i = 0; i + 1 < response_size; i++) {
            if (memcmp(response + i, "\n\n", 2) == 0) {
                header_end = i;
                sep_len = 2;
                found = 1;
                break;
            }
        }
    }
    if (!found) return 0;
    *body_offset = header_end + sep_len;

    size_t pos = 0;
    while (pos < header_end) {
        size_t line_end = pos;
        size_t step = 0;
        while (line_end < header_end) {
            if (line_end + 1 < header_end && response[line_end] == '\r' && response[line_end + 1] == '\n') {
                step = 2;
                break;
            }
            if (response[line_end] == '\n') {
                step = 1;
                break;
            }
            line_end++;
        }
        if (line_end - pos >= 15 && strncasecmp(response + pos, "Content-Length:", 15) == 0) {
            size_t value_pos = pos + 15;
            while (value_pos < line_end && isspace((unsigned char)response[value_pos])) value_pos++;
            size_t value = 0;
            int has_digit = 0;
            while (value_pos < line_end && isdigit((unsigned char)response[value_pos])) {
                size_t digit = (size_t)(response[value_pos] - '0');
                if (value > (SIZE_MAX - digit) / 10) return 0;
                value = value * 10 + digit;
                has_digit = 1;
                value_pos++;
            }
            if (!has_digit) return 0;
            *content_length = value;
            return 1;
        }
        if (step == 0) break;
        pos = line_end + step;
    }
    return 0;
}

static void send_error_response(int client_socket, int code, const char* text) {
    char resp[256];
    int n = snprintf(resp, sizeof(resp),
                     "HTTP/1.0 %d %s\r\nConnection: close\r\nContent-Length: 0\r\n\r\n", code, text);
    if (n <= 0) return;
    size_t sent = 0;
    send_counted(client_socket, resp, (size_t)n, &sent);
}

//обработчик одного клиентского подключения
void* handle_client_request(void* args) {
    struct FuncArgs* arg = (struct FuncArgs*)args;
    int client_socket = arg->client_socket;
    Cache* cache = arg->cache;
    unsigned long id = arg->id;
    char client_addr[sizeof(arg->client_addr)];
    memcpy(client_addr, arg->client_addr, sizeof(client_addr));
    free(args);

    struct timespec t_start;
    clock_gettime(CLOCK_MONOTONIC, &t_start);

    char* buffer = NULL;
    char* url = NULL;
    CacheItem* item = NULL;
    int item_locked = 0;

    buffer = calloc(BUFFER_SIZE + 1, sizeof(char));
    if (buffer == NULL) {
        log_error(id, "REQ", "%s: не хватило памяти под буфер запроса", client_addr);
        goto exit_thread;
    }

    ssize_t bytes_read = recv(client_socket, buffer, BUFFER_SIZE, 0);
    if (bytes_read <= 0) {
        if (bytes_read == 0) {
            log_warn(id, "REQ", "%s закрыл соединение, не отправив запрос", client_addr);
        } else {
            log_error(id, "REQ", "%s: ошибка чтения запроса: %s", client_addr, strerror(errno));
        }
        goto exit_thread;
    }

    char method[16] = "?";
    if (sscanf(buffer, "%15s", method) != 1) strcpy(method, "?");

    url = extract_url(buffer);
    if (url == NULL) {
        log_warn(id, "REQ", "%s: не удалось разобрать запрос, соединение закрыто", client_addr);
        goto exit_thread;
    }

    if (strcmp(method, "CONNECT") == 0) {
        log_debug(id, "REQ", "%s: CONNECT %s не поддерживается, отвечаю 501", client_addr, url);
        send_error_response(client_socket, 501, "Not Implemented");
        goto exit_thread;
    }

    if (strcmp(method, "GET") != 0) {
        log_debug(id, "REQ", "%s: метод %s не поддерживается, отвечаю 405", client_addr, method);
        send_error_response(client_socket, 405, "Method Not Allowed");
        goto exit_thread;
    }

    item = atomic_find_or_add_url(cache, url);
    if (item == NULL) {
        log_warn(id, "FAIL", "%s %.120s от %s — в кэше нет места под запись, отвечаю 503", method, url, client_addr);
        send_error_response(client_socket, 503, "Service Unavailable");
        goto exit_thread;
    }

    pthread_mutex_lock(&item->elem_mutex);
    item_locked = 1;

    if (item->is_error && !item->is_loading) {
        cache_item_clear_data(cache, item);
        item->is_error = 0;
        item->is_size_full = 0;
    }

    if (item->is_error) {
        log_warn(id, "FAIL", "%s %.120s от %s — предыдущая загрузка не удалась, повторите запрос",
                 method, url, client_addr);
        pthread_mutex_unlock(&item->elem_mutex);
        item_locked = 0;
        send_error_response(client_socket, 503, "Service Unavailable");
        goto release_and_exit;
    }

    if (item->is_loading) {
		char size_str[32];
		format_size(item->size, size_str, sizeof(size_str));
        log_info(id, "WAIT", "%s %.120s от %s — загрузка уже идёт, в кэше накоплено %s, отдаю данные по мере поступления",
                 method, url, client_addr, size_str);
    } else if (item->head != NULL) {
        char size_str[32];
        format_size(item->size, size_str, sizeof(size_str));
        log_info(id, "HIT", "%s %.120s от %s — найдено в кэше, %s (%zu блоков)",
                 method, url, client_addr, size_str, item->block_count);
    } else {
        log_info(id, "MISS", "%s %.120s от %s — нет в кэше, запускаю загрузку", method, url, client_addr);

        item->is_loading = 1;
        pthread_mutex_unlock(&item->elem_mutex);
        item_locked = 0;

        ThreadArgs* thread_args = malloc(sizeof(ThreadArgs));
        char* req_copy = thread_args ? strdup(buffer) : NULL;
        if (!thread_args || !req_copy) {
            free(thread_args);
            free(req_copy);
            log_error(id, "FAIL", "%.120s — не хватило памяти под аргументы потока загрузки", url);
            mark_item_failed(cache, item, 0);
            send_error_response(client_socket, 503, "Service Unavailable");
            goto release_and_exit;
        }

        thread_args->cache = cache;
        thread_args->request = req_copy;
        thread_args->item = item;
        thread_args->id = id;

        pthread_t tid;
        worker_started();
        int err = pthread_create(&tid, NULL, &fetch_and_cache_data, thread_args);
        if (err != 0) {
            worker_finished();
            log_error(id, "FAIL", "%.120s — не удалось создать поток загрузки: %s", url, strerror(err));
            mark_item_failed(cache, item, 0);

            free(thread_args->request);
            free(thread_args);
            send_error_response(client_socket, 503, "Service Unavailable");
            goto release_and_exit;
        }
        pthread_detach(tid);

        pthread_mutex_lock(&item->elem_mutex);
        item_locked = 1;
    }

    CacheBlock* cur = NULL;
    size_t cur_off = 0;
    size_t sent_total = 0;
    int client_gone = 0;
    int load_failed = 0;
    int too_big = 0;

    while (server_is_on) {
        if (cur == NULL) {
            cur = atomic_load_explicit(&item->published_head, memory_order_acquire);
			cur_off = 0;
		}

        while (cur != NULL && server_is_on) {
			size_t available = atomic_load_explicit(&cur->published_used, memory_order_acquire);
            if (cur_off < available) {
                size_t chunk_to_send = available - cur_off;
                const char* send_ptr = cur->data + cur_off;

                pthread_mutex_unlock(&item->elem_mutex);
                item_locked = 0;

                size_t written = 0;
                int send_result = send_counted(client_socket, send_ptr, chunk_to_send, &written);

                pthread_mutex_lock(&item->elem_mutex);
                item_locked = 1;
                cur_off += written;
                sent_total += written;
                if (send_result < 0) {
                    client_gone = 1;
                    goto cleanup;
                }
            } else {
				CacheBlock* next = atomic_load_explicit(&cur->next, memory_order_acquire);
                if (next != NULL) {
        			cur = next;
        			cur_off = 0;
            	} else {
                	break;
            	}
        	}
        }

        if (!item->is_loading || !server_is_on) {
            break;
        }

        pthread_cond_wait(&item->loading_cond, &item->elem_mutex);

        if (item->is_error || !server_is_on) {
            break;
        }
    }

cleanup:
    load_failed = item->is_error;
    too_big = item->is_size_full;
    pthread_mutex_unlock(&item->elem_mutex);
    item_locked = 0;

    {
        char size_str[32];
        double elapsed = seconds_since(&t_start);
        format_size(sent_total, size_str, sizeof(size_str));

        if (!server_is_on) {
            log_warn(id, "STOP", "%.120s — остановка сервера, прервано после %s за %.3f с",
                     url, size_str, elapsed);
        } else if (client_gone) {
            log_warn(id, "CLOSE", "%.120s — клиент %s оборвал соединение, отправлено %s за %.3f с",
                     url, client_addr, size_str, elapsed);
        } else if (too_big) {
            log_warn(id, "FAIL", "%.120s — ответ не поместился в кэш, клиенту отправлено: %s", url, size_str);
        } else if (load_failed) {
            log_warn(id, "FAIL", "%.120s — загрузка не удалась, клиенту отправлено: %s", url, size_str);
        } else {
            log_info(id, "DONE", "%.120s — отправлено %s за %.3f с", url, size_str, elapsed);
        }
    }

release_and_exit:
    if (item_locked) {
        pthread_mutex_unlock(&item->elem_mutex);
        item_locked = 0;
    }
    if (item != NULL) {
        release_item(cache, item);
    }

exit_thread:
    if (item_locked) {
        pthread_mutex_unlock(&item->elem_mutex);
    }
    free(buffer);
    free(url);
    close(client_socket);
    worker_finished();
    return NULL;
}

int is_response_status_ok(char* buffer) {
    int code = 0;
    return sscanf(buffer, "HTTP/%*d.%*d %d", &code) == 1 && code == 200;
}
