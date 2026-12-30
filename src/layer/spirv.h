#pragma once
#include "common.h"

// ---- SPIR-V names ----
typedef struct {
    char name[44];
    uint32_t set, binding;
    int ubo;
} RB;
typedef struct {
    char name[32];
    uint32_t off;
} Mem;
typedef struct {
    RB rb[40];
    int nrb;
    Mem mem[40];
    int nmem;
    int has_cb;
    int fsr, accum, v2, v3;
    int fsr4; // F4_*: FSR 4 passes are recognized apart from FSR 2/3
} Mod;
enum { F4_NONE, F4_PRE, F4_MODEL, F4_POST, F4_RCAS, F4_SPD };

Mod *parse_spv(const uint32_t *w, size_t n);
const RB *mod_rb(const Mod *m, const char *name);
int mod_mem(const Mod *m, const char *name);
