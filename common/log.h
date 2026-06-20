#ifndef MOBPROXY_LOG_H
#define MOBPROXY_LOG_H

#include <stdio.h>
#include <time.h>

#define MP_LOG(level, fmt, ...) do {                              \
    time_t _t = time(NULL);                                       \
    struct tm _tm; localtime_r(&_t, &_tm);                        \
    char _ts[20];                                                 \
    strftime(_ts, sizeof(_ts), "%Y-%m-%d %H:%M:%S", &_tm);        \
    fprintf(stderr, "%s [%s] " fmt "\n", _ts, level, ##__VA_ARGS__); \
} while (0)

#define LOGI(fmt, ...) MP_LOG("INFO", fmt, ##__VA_ARGS__)
#define LOGW(fmt, ...) MP_LOG("WARN", fmt, ##__VA_ARGS__)
#define LOGE(fmt, ...) MP_LOG("ERR ", fmt, ##__VA_ARGS__)
#define LOGD(fmt, ...) do { if (getenv("MP_DEBUG")) MP_LOG("DBG ", fmt, ##__VA_ARGS__); } while (0)

#endif
