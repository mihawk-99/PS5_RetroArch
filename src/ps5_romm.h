/* Copyright (C) 2026 Mihawk. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef PS5_ROMM_H
#define PS5_ROMM_H

#include <stdbool.h>
#include <stddef.h>

#define PS5_ROMM_PREFIX "romm://"
#define PS5_ROMM_ROOT PS5_ROMM_PREFIX "roms/"

#ifdef __cplusplus
extern "C"
{
#endif

    bool ps5_romm_configured(void);
    int ps5_romm_stat(const char *path);
    void *ps5_romm_opendir(const char *path);
    bool ps5_romm_readdir(void *directory);
    const char *ps5_romm_dirent_name(void *directory);
    bool ps5_romm_dirent_is_dir(void *directory);
    void ps5_romm_closedir(void *directory);
    bool ps5_romm_stage(const char *virtual_path, char *local_path, size_t size);
    bool ps5_romm_is_cached(const char *path);
    bool ps5_romm_remove_cached(const char *path);

#ifdef __cplusplus
}
#endif

#endif
