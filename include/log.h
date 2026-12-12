#ifndef LOG_H
#define LOG_H

#include <stdio.h>

#include "pico/time.h"

#define LOG(tag, fmt, ...) \
    printf("[%7lu ms] [%-8s] " fmt "\n", (unsigned long)to_ms_since_boot(get_absolute_time()), tag, ##__VA_ARGS__)

#endif
