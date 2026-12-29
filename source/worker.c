#include "worker.h"
#include "network.h"
#include "patcher.h"
#include "versions.h"
#include "sha256.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <3ds.h>

#define WORKER_STACK_SIZE (256 * 1024)

/* ── Contexte interne ─────────────────────────────────────────────────────── */

typedef struct {
    WorkerShared *shared;
    WorkerParams  params;
    bool          is_install;
} WorkerCtx;

static Thread    s_thread  = NULL;
static WorkerCtx *s_ctx    = NULL;   /* alloué par thread, libéré au join */

/* ── Helpers thread-safe ──────────────────────────────────────────────────── */

static void _set_state(WorkerShared *s, WorkerState state)
{
    LightLock_Lock(&s->lock);
    s->state = state;
    LightLock_Unlock(&s->lock);
}

static void _set_status(WorkerShared *s, const char *msg)
{
    LightLock_Lock(&s->lock);
    snprintf(s->status, sizeof(s->status), "%s", msg);
    LightLock_Unlock(&s->lock);
}

static void _set_progress(WorkerShared *s, double pct, u32 speed, int retries)
{
    LightLock_Lock(&s->lock);
    s->progress  = pct;
    s->speed_kbs = speed;
    s->retries   = retries;
    LightLock_Unlock(&s->lock);
}

static bool _is_cancelled(WorkerShared *s)
{
    return s->cancel_requested;
}

/* ── Callbacks ────────────────────────────────────────────────────────────── */

typedef struct {
    WorkerShared *shared;
} ProgressCtx;

static void _status_cb(const char *msg, void *userdata)
{
    ProgressCtx *ctx = (ProgressCtx *)userdata;
    _set_status(ctx->shared, msg);
}

static void _patcher_progress_cb(double value, int retries,
                                  u32 speed_kbs, void *userdata)
{
    ProgressCtx *ctx = (ProgressCtx *)userdata;
    _set_progress(ctx->shared, value, speed_kbs, retries);
}

/* ── Vérification SHA256 ──────────────────────────────────────────────────── */

static bool _verify_sha256(const char *path, const char *expected_hex)
{
    if (!expected_hex || expected_hex[0] == '\0') {
        return true;   /* pas de hash attendu → on accepte */
    }

    uint8_t hash[32];
    if (!sha256_file(path, hash)) {
        return false;
    }

    char hex[65];
    sha256_to_hex(hash, hex);

    return (strcasecmp(hex, expected_hex) == 0);
}

/* ── Mise à jour du patcher : copie du binaire déjà vérifié ───────────────── */

static bool _install_self_update(const char *src, const char *dst)
{
    FILE *in = fopen(src, "rb");
    if (!in) return false;

    char tmp[320];
    snprintf(tmp, sizeof(tmp), "%s.new", dst);

    FILE *out = fopen(tmp, "wb");
    if (!out) {
        fclose(in);
        return false;
    }

    char   buf[8192];
    size_t n;
    bool   ok = true;

    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            ok = false;
            break;
        }
    }
    if (ferror(in)) ok = false;

    fclose(in);
    if (fclose(out) != 0) ok = false;

    if (!ok) {
        remove(tmp);
        return false;
    }

    /* L'ancien binaire n'est remplacé qu'une fois la copie complète et vérifiée. */
    remove(dst);
    if (rename(tmp, dst) != 0) {
        remove(tmp);
        return false;
    }
    return true;
}

/* ── Fonctions worker ─────────────────────────────────────────────────────── */

static void _worker_fetch_versions(WorkerShared *s)
{
    _set_state(s, WORKER_FETCHING_VERSIONS);
    _set_status(s, "Chargement des versions...");
    _set_progress(s, -1.0, 0, 0);

    VersionList tmp;
    memset(&tmp, 0, sizeof(tmp));
    bool ok = versions_fetch(&tmp);

    LightLock_Lock(&s->lock);
    s->versions    = tmp;
    s->versions_ok = ok;
    LightLock_Unlock(&s->lock);

    if (_is_cancelled(s)) {
        _set_state(s, WORKER_CANCELLED);
        return;
    }

    if (ok) {
        _set_status(s, "Versions chargées");
        _set_state(s, WORKER_DONE);
    } else {
        _set_status(s, "Erreur chargement versions");
        _set_state(s, WORKER_ERROR);
    }
}

static void _worker_install(WorkerShared *s, const WorkerParams *p)
{
    _set_state(s, WORKER_DOWNLOADING);
    _set_status(s, "Préparation...");
    _set_progress(s, -1.0, 0, 0);

    ProgressCtx ctx = { s };

    /* 1. Téléchargement */
    bool ok = network_download_file(p->url, p->temp_zip,
                                    0,  /* taille inconnue a priori */
                                    NULL, NULL);

    if (_is_cancelled(s)) {
        _set_state(s, WORKER_CANCELLED);
        patcher_cleanup(p->temp_zip);
        return;
    }

    if (!ok) {
        _set_status(s, "Échec du téléchargement");
        _set_state(s, WORKER_ERROR);
        patcher_cleanup(p->temp_zip);
        return;
    }

    /* 2. Vérification SHA256 */
    if (p->self_update && p->expected_sha256[0] == '\0') {
        /* Une mise à jour remplace le binaire en cours d'exécution : sans
           empreinte attendue, il n'y a aucun moyen de savoir si le fichier
           téléchargé est authentique. On refuse. */
        _set_status(s, "Mise a jour sans empreinte : refusee");
        _set_state(s, WORKER_ERROR);
        patcher_cleanup(p->temp_zip);
        return;
    }

    if (p->expected_sha256[0] != '\0') {
        _set_status(s, "Vérification de l'intégrité...");
        if (!_verify_sha256(p->temp_zip, p->expected_sha256)) {
            _set_status(s, "Fichier corrompu (SHA256)");
            _set_state(s, WORKER_ERROR);
            patcher_cleanup(p->temp_zip);
            return;
        }
    }

    /* 3. Installation (extraction + déplacement) */
    _set_state(s, WORKER_INSTALLING);
    _set_status(s, p->self_update ? "Installation de la mise a jour..."
                                 : "Installation...");

    if (p->self_update) {
        ok = _install_self_update(p->temp_zip, p->dest);
    } else {
        ok = patcher_install(p->url, p->temp_zip, p->dest, p->version,
                             p->selection,
                             _status_cb, _patcher_progress_cb, &ctx);
    }

    if (_is_cancelled(s)) {
        _set_state(s, WORKER_CANCELLED);
        patcher_cleanup(p->temp_zip);
        return;
    }

    if (ok) {
        _set_status(s, "Installation terminée !");
        _set_progress(s, 100.0, 0, 0);
        _set_state(s, WORKER_DONE);
    } else {
        LightLock_Lock(&s->lock);
        bool status_empty = (s->status[0] == '\0');
        LightLock_Unlock(&s->lock);
        if (status_empty) {
            _set_status(s, "Échec de l'installation");
        }
        _set_state(s, WORKER_ERROR);
    }
}

/* ── Point d'entrée du thread ─────────────────────────────────────────────── */

static void _worker_entrypoint(void *arg)
{
    WorkerCtx *ctx = (WorkerCtx *)arg;
    WorkerShared *s = ctx->shared;

    if (ctx->is_install) {
        _worker_install(s, &ctx->params);
    } else {
        _worker_fetch_versions(s);
    }

    threadExit(0);
}

/* ── API publique ─────────────────────────────────────────────────────────── */

void worker_init(WorkerShared *shared)
{
    memset(shared, 0, sizeof(WorkerShared));
    LightLock_Init(&shared->lock);
    shared->state    = WORKER_IDLE;
    shared->progress = -1.0;
}

static void _start_thread(WorkerShared *shared, bool is_install,
                           const WorkerParams *params)
{
    /* Important : joindre le thread précédent AVANT d'écraser s_ctx */
    worker_join(shared);

    shared->cancel_requested = false;

    LightLock_Lock(&shared->lock);
    shared->state     = WORKER_IDLE;
    shared->progress  = -1.0;
    shared->retries   = 0;
    shared->speed_kbs = 0;
    shared->status[0] = '\0';
    LightLock_Unlock(&shared->lock);

    /* Allocation d'un contexte par thread */
    WorkerCtx *ctx = (WorkerCtx *)calloc(1, sizeof(WorkerCtx));
    if (!ctx) {
        _set_state(shared, WORKER_ERROR);
        _set_status(shared, "Mémoire insuffisante");
        return;
    }

    ctx->shared     = shared;
    ctx->is_install = is_install;
    if (params) {
        ctx->params = *params;
    }

    s32 prio = 0;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    s32 worker_prio = prio + 1;
    if (worker_prio > 0x3F) worker_prio = 0x3F;

    s_thread = threadCreate(_worker_entrypoint, ctx,
                            WORKER_STACK_SIZE,
                            worker_prio,
                            -2,
                            false);

    if (s_thread == NULL) {
        free(ctx);
        _set_state(shared, WORKER_ERROR);
        _set_status(shared, "Impossible de lancer le worker");
        return;
    }

    s_ctx = ctx;   /* garde une référence pour le free au join */
}

void worker_start_fetch_versions(WorkerShared *shared)
{
    _start_thread(shared, false, NULL);
}

void worker_start_install(WorkerShared *shared, const WorkerParams *params)
{
    _start_thread(shared, true, params);
}

void worker_cancel(WorkerShared *shared)
{
    shared->cancel_requested = true;
    network_cancel();
}

void worker_join(WorkerShared *shared)
{
    (void)shared;
    if (s_thread != NULL) {
        threadJoin(s_thread, U64_MAX);
        threadFree(s_thread);
        s_thread = NULL;
    }
    if (s_ctx != NULL) {
        free(s_ctx);
        s_ctx = NULL;
    }
}

WorkerState worker_get_state(WorkerShared *shared)
{
    LightLock_Lock(&shared->lock);
    WorkerState s = shared->state;
    LightLock_Unlock(&shared->lock);
    return s;
}

bool worker_is_running(WorkerShared *shared)
{
    WorkerState s = worker_get_state(shared);
    return s == WORKER_FETCHING_VERSIONS
        || s == WORKER_DOWNLOADING
        || s == WORKER_INSTALLING
        || s == WORKER_EXTRACTING;
}