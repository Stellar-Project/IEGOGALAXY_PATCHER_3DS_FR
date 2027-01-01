#pragma once

#include <stdbool.h>
#include <3ds.h>

typedef void (*PatchStatusCb)(const char *message, void *userdata);

/*
 * value     : 0.0–100.0 (pourcentage), négatif = indéterminé
 * retries   : nombre de reconnexions
 * speed_kbs : débit en Ko/s (0 si inconnu)
 */
typedef void (*PatchProgressCb)(double value, int retries,
                                u32 speed_kbs, void *userdata);

/*
 * Extrait le ZIP du patch : le contenu de « Romfs/ » va dans romfs_dir, celui
 * de « Exefs/ » (le fichier code.ips) va dans exefs_dir. Les entrées qui
 * n'appartiennent ni à l'un ni à l'autre sont ignorées.
 */
bool patcher_extract_zip(const char *zip_path,
                         const char *romfs_dir,
                         const char *exefs_dir,
                         PatchStatusCb   status_cb,
                         PatchProgressCb progress_cb,
                         void *userdata);

bool patcher_cleanup(const char *zip_path);

bool patcher_delete_dir(const char *path);

bool patcher_install(const char *url,
                     const char *temp_zip,
                     const char *dest_dir,
                     const char *version,
                     int selection,
                     PatchStatusCb   status_cb,
                     PatchProgressCb progress_cb,
                     void *userdata);