#ifndef LOG_H
#define LOG_H

#include <stddef.h>

typedef enum {
    LOG_DEBUG = 0,
    LOG_INFO,        //штатные события
    LOG_WARN,        //некритичные события
    LOG_ERROR
} LogLevel;

void log_init(void);
void log_event(LogLevel level, unsigned long conn_id, const char* tag, const char* fmt, ...)
    __attribute__((format(printf, 4, 5)));

void format_size(size_t bytes, char* out, size_t out_len);

#define log_debug(id, tag, ...) log_event(LOG_DEBUG, (id), (tag), __VA_ARGS__)
#define log_info(id, tag, ...)  log_event(LOG_INFO,  (id), (tag), __VA_ARGS__)
#define log_warn(id, tag, ...)  log_event(LOG_WARN,  (id), (tag), __VA_ARGS__)
#define log_error(id, tag, ...) log_event(LOG_ERROR, (id), (tag), __VA_ARGS__)

#endif
