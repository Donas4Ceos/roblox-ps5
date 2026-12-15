#pragma once
#include <stdint.h>
#include <stddef.h>
#include <sys/stat.h>

void rbx_cache_start(void);
void rbx_cache_tick(void);
void rbx_cache_forget(const char *path);
int rbx_cache_stat(const char *path, struct stat *st);
int rbx_cache_fd(const char *path, uint64_t *ticket);
void rbx_cache_fill(const char *path, int fd, uint64_t ticket);
void rbx_cache_written(const char *path, const void *data, size_t bytes);
