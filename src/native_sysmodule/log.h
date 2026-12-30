#pragma once

#include <stdbool.h>

void sys_log_init(void);
void sys_log_set_streaming(bool active);
void sys_log_flush(void);
void sys_log_maybe_flush(void);
void sys_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
