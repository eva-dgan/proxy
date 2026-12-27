#include "request.h"

#include <errno.h>

#include "log.h"

int connect_to_remote_port(const char* host, const char* port, unsigned long conn_id) {
    const char* service = (port && port[0] != '\0') ? port : "http";

    struct addrinfo hints, *res0, *res;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;            //любое семейство адресов
    hints.ai_socktype = SOCK_STREAM;

    int status = getaddrinfo(host, service, &hints, &res0);
    if (status != 0) {
        log_error(conn_id, "NET", "не удалось определить адрес %s:%s: %s", host, service, gai_strerror(status));
        return -1;
    }

    int dest_socket = -1;            //файловый дескриптор сокета
    int last_errno = 0;              //копия кода ошибки
    char ip[NI_MAXHOST] = "?";       //буфер под строковое представление айпи

    for (res = res0; res != NULL; res = res->ai_next) {
        dest_socket = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
        if (dest_socket == -1) {
            last_errno = errno;
            continue;
        }

        if (connect(dest_socket, res->ai_addr, res->ai_addrlen) == 0) {
            if (getnameinfo(res->ai_addr, res->ai_addrlen, ip, sizeof ip, NULL, 0, NI_NUMERICHOST) != 0) {
                strcpy(ip, "?");
            }
            break;
        }

        last_errno = errno;
        close(dest_socket);
        dest_socket = -1;
    }

    freeaddrinfo(res0);

    if (dest_socket == -1) {
        log_error(conn_id, "NET", "не удалось подключиться к %s:%s: %s", host, service, strerror(last_errno));
        return -1;
    }

    log_info(conn_id, "NET", "соединение с %s (%s:%s) установлено", host, ip, service);
    return dest_socket;
}

int connect_to_remote(const char* host, unsigned long conn_id) {
    return connect_to_remote_port(host, "http", conn_id);
}
