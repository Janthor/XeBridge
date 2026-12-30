#pragma once
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>
#include "xess/xess.h"
#include "xess/xess_vk.h"
#include <math.h>
#include <sys/stat.h>
#include <time.h>
#include "../native/fg_proto.h"

// ---- a small handle map ----
typedef struct {
    uint64_t k;
    void *v;
} Ent;
typedef struct {
    Ent *e;
    size_t cap, n;
    pthread_mutex_t mu;
} Map;
#define MAP_INIT {0, 0, 0, PTHREAD_MUTEX_INITIALIZER}

void LOG(const char *f, ...);
void map_put(Map *m, uint64_t k, void *v);
void *map_get(Map *m, uint64_t k);
void *key(void *h);
const char *home(void);
int env_on(const char *n, int def);
double now_ms(void);
