#include "log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int use_color = 0;
static int debug_enabled = 0;

void log_init(void) {
    use_color = isatty(STDOUT_FILENO) && getenv("NO_COLOR") == NULL;

    const char* debug = getenv("PROXY_DEBUG");
    debug_enabled = (debug != NULL && debug[0] != '\0' && strcmp(debug, "0") != 0);
}

void format_size(size_t bytes, char* out, size_t out_len) {
    static const char* units[] = {"B", "KB", "MB", "GB"};
    double value = (double)bytes;
    int unit = 0;

    while (value >= 1024.0 && unit < 3) {
        value /= 1024.0;
        unit++;
    }

    if (unit == 0) {
        snprintf(out, out_len, "%zu B", bytes);
    } else {
        snprintf(out, out_len, "%.1f %s", value, units[unit]);
    }
}

void log_event(LogLevel level, unsigned long conn_id, const char* tag, const char* fmt, ...) {
    if (level == LOG_DEBUG && !debug_enabled) return;

    static const char* names[]  = {"DEBUG", "INFO", "WARN", "ERROR"};
    static const char* colors[] = {"\033[90m", "\033[32m", "\033[33m", "\033[31m"};

    struct timespec ts;
    struct tm tm_buf;
    clock_gettime(CLOCK_REALTIME, &ts);
    localtime_r(&ts.tv_sec, &tm_buf);

    char ctx[24];
    if (conn_id != 0) {
        snprintf(ctx, sizeof(ctx), "#%lu", conn_id);
    } else {
        snprintf(ctx, sizeof(ctx), "--");
    }

    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    char line[1280];
    if (use_color) {
        snprintf(line, sizeof(line), "%02d:%02d:%02d.%03ld %s%-5s\033[0m %-6s %-5s %s\n",
                 tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec, ts.tv_nsec / 1000000L,
                 colors[level], names[level], ctx, tag, msg);
    } else {
        snprintf(line, sizeof(line), "%02d:%02d:%02d.%03ld %-5s %-6s %-5s %s\n",
                 tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec, ts.tv_nsec / 1000000L,
                 names[level], ctx, tag, msg);
    }

    fputs(line, stdout);
    fflush(stdout);
}
