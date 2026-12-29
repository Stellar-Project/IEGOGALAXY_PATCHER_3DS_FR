#pragma once

#include <stdbool.h>
#include <3ds.h>
#include "versions.h"

/* ── États du worker ──────────────────────────────────────────────────────── */

typedef enum {
    WORKER_IDLE,
    WORKER_FETCHING_VERSIONS,
    WORKER_DOWNLOADING,
    WORKER_EXTRACTING,
    WORKER_INSTALLING,
    WORKER_DONE,
    WORKER_ERROR,
    WORKER_CANCELLED,
} WorkerState;

/* ── Données partagées thread principal ↔ worker ──────────────────────────── */

typedef struct {
    WorkerState state;
    double      progress;
    u32         speed_kbs;
    int         retries;
    char        status[128];

    VersionList versions;
    bool        versions_ok;

    volatile bool cancel_requested;

    LightLock lock;
} WorkerShared;

typedef struct {
    char url[512];
    char dest[256];
    char temp_zip[256];
    char version[32];
    char expected_sha256[65];
    u64  expected_size;
    int  selection;
    /** Mise à jour du patcher lui-même : copie du binaire au lieu d'une archive. */
    bool self_update;
} WorkerParams;

/* ── API publique ─────────────────────────────────────────────────────────── */

void worker_init(WorkerShared *shared);
void worker_start_fetch_versions(WorkerShared *shared);
void worker_start_install(WorkerShared *shared, const WorkerParams *params);
void worker_cancel(WorkerShared *shared);
void worker_join(WorkerShared *shared);
WorkerState worker_get_state(WorkerShared *shared);
bool worker_is_running(WorkerShared *shared);