#ifndef HTTP_REQUEST_H
#define HTTP_REQUEST_H

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

int connect_to_remote_port(const char* host, const char* port, unsigned long conn_id);

int connect_to_remote(const char* host, unsigned long conn_id);

#endif
