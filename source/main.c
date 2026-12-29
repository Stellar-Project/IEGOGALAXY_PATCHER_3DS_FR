#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <stdbool.h>
#include <sys/stat.h>
#include <time.h>

#include <3ds.h>

#include "network.h"
#include "patcher.h"
#include "versions.h"
#include "worker.h"
#include "config.h"

/* ── Configuration ────────────────────────────────────────────────────────── */

#ifndef APP_VERSION
#define APP_VERSION "dev"
#endif
#ifndef APP_TAG
#define APP_TAG "0.0.0"
#endif

#define VERSION              APP_VERSION
#define TITLE_ID_BIGBANG     "000400000010BA00"
#define TITLE_ID_SUPERNOVA   "000400000010BB00"
#define TEMP_ZIP_PATH        "sdmc:/iego_patch_temp.zip"
#define LOG_PATH             "sdmc:/3ds/iego_patcher/debug.log"
#define LUMA_TITLES_PATH     "sdmc:/luma/titles/"
#define PATCHER_SELF_PATH    "sdmc:/3ds/iego_patcher/iego_patcher.3dsx"
#define TEMP_UPDATE_PATH     "sdmc:/3ds/iego_patcher/iego_patcher.tmp"

#define MIN_FREE_BYTES       (1200ULL * 1024 * 1024)
#define VERSION_LIST_VISIBLE 4
#define PROGRESS_BAR_WIDTH   30

/* ── Consoles / log ───────────────────────────────────────────────────────── */

static PrintConsole s_top_console;
static PrintConsole s_bot_console;
static FILE        *s_logfile = NULL;

static void log_open(void)
{
    mkdir("sdmc:/3ds", 0777);
    mkdir("sdmc:/3ds/iego_patcher", 0777);
    s_logfile = fopen(LOG_PATH, "w");
}

static void log_close(void)
{
    if (s_logfile) { fclose(s_logfile); s_logfile = NULL; }
}

static void dbg(const char *fmt, ...)
{
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    char timebuf[32];

    if (t) strftime(timebuf, sizeof(timebuf), "[%H:%M:%S] ", t);
    else   snprintf(timebuf, sizeof(timebuf), "[--:--:--] ");

    if (s_logfile) {
        va_list args;
        fprintf(s_logfile, "%s", timebuf);
        va_start(args, fmt);
        vfprintf(s_logfile, fmt, args);
        va_end(args);
        fflush(s_logfile);
    }
}

/* ── Helpers ──────────────────────────────────────────────────────────────── */

static const char *_title_id_for(int selection)
{
    return (selection == 1) ? TITLE_ID_SUPERNOVA : TITLE_ID_BIGBANG;
}

static bool _check_backup(int selection)
{
    char bak[256];
    snprintf(bak, sizeof(bak), "%s%s/romfs.bak",
             LUMA_TITLES_PATH, _title_id_for(selection));
    struct stat st;
    return (stat(bak, &st) == 0);
}

static bool _restore_backup(int selection)
{
    const char *tid = _title_id_for(selection);
    char romfs[256], bak[256], old[256];

    snprintf(romfs, sizeof(romfs), "%s%s/romfs",     LUMA_TITLES_PATH, tid);
    snprintf(bak,   sizeof(bak),   "%s%s/romfs.bak", LUMA_TITLES_PATH, tid);
    snprintf(old,   sizeof(old),   "%s%s/romfs.old", LUMA_TITLES_PATH, tid);

    struct stat st;
    if (stat(bak, &st) != 0) return false;   /* rien à restaurer */

    bool had_romfs = (stat(romfs, &st) == 0);

    if (had_romfs) {
        patcher_delete_dir(old);
        if (rename(romfs, old) != 0) {
            dbg("Restauration: echec deplacement romfs -> old\n");
            return false;
        }
    }

    if (rename(bak, romfs) != 0) {
        dbg("Restauration: echec bak -> romfs, rollback\n");
        if (had_romfs) rename(old, romfs);
        return false;
    }

    patcher_delete_dir(old);
    return true;
}

static bool _check_disk_space(void)
{
    u64 free_bytes = 0;
    Result ret = FSUSER_GetFreeBytes(&free_bytes, ARCHIVE_SDMC);
    if (R_FAILED(ret) || free_bytes == 0) {
        dbg("AVERTISSEMENT: lecture espace SD impossible (0x%08lX)\n",
            (unsigned long)ret);
        return true;
    }
    return (free_bytes >= MIN_FREE_BYTES);
}

static void _safe_copy(char *dst, size_t dst_size, const char *src)
{
    if (!dst || dst_size == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    snprintf(dst, dst_size, "%s", src);
}

/* ── État ─────────────────────────────────────────────────────────────────── */

typedef enum {
    SCREEN_LOADING,
    SCREEN_MENU,
    SCREEN_VERSION,
    SCREEN_CONFIRM,
    SCREEN_RESTORE_CONFIRM,
    SCREEN_PROGRESS,
    SCREEN_RESULT,
} Screen;

typedef struct {
    Screen screen;
    int    selection;
    int    version_sel;
    bool   install_success;
    bool   cancelled;
    bool   update_alert;
    char   latest_ver[32];
    bool   has_backup[2];
    /* Mise à jour du patcher lui-même. */
    bool   self_update;
    char   patcher_url[512];
    char   patcher_sha256[65];
} AppState;

static WorkerShared s_worker;
static AppState     s_state;

/* ── UI ───────────────────────────────────────────────────────────────────── */

static const char *_game_name(int s)       { return (s == 0) ? "Big Bang"  : "Supernova"; }
static const char *_game_name_upper(int s) { return (s == 0) ? "BIG BANG"  : "SUPERNOVA"; }

static void _print_progress_bar(double progress)
{
    int filled = (progress > 0.0)
        ? (int)((progress / 100.0) * PROGRESS_BAR_WIDTH) : 0;
    if (filled > PROGRESS_BAR_WIDTH) filled = PROGRESS_BAR_WIDTH;

    printf(" Prog   : [");
    for (int i = 0; i < PROGRESS_BAR_WIDTH; i++) {
        if      (i < filled)  printf("=");
        else if (i == filled) printf(">");
        else                  printf(" ");
    }
    printf("] %.1f%%\n\n", progress < 0 ? 0.0 : progress);
}

static void _print_speed(u32 speed_kbs)
{
    if (speed_kbs >= 1024)
        printf(" Vitesse: %.2f Mo/s\n", (float)speed_kbs / 1024.0f);
    else
        printf(" Vitesse: %lu Ko/s\n", (unsigned long)speed_kbs);
}

/* ── Écran du haut ────────────────────────────────────────────────────────── */

static void _draw_top_loading(void)
{
    printf(" Initialisation et verification des versions...\n");
    printf(" Connexion a download.iegogalaxy.fr en cours.\n");
}

static void _draw_top_menu(void)
{
    printf(" Selectionnez votre cartouche ou jeu numerique.\n\n");
    printf(" Jeu selectionne : %s\n", _game_name_upper(s_state.selection));

    if (s_state.has_backup[s_state.selection]) {
        printf(" Sauvegarde romfs.bak detectee pour ce jeu.\n");
        printf(" Appuyez sur [X] pour la restaurer.\n");
    }
}

static void _draw_top_version(void)
{
    printf(" Selection de la version pour %s :\n",
           _game_name(s_state.selection));
}

static void _draw_top_confirm(void)
{
    if (s_state.self_update) {
        printf(" Mise a jour du patcher :\n\n");
        printf("  - Vers : v%s\n", s_state.latest_ver);
        printf("  - Fichier: %s\n", PATCHER_SELF_PATH);
        printf("  - Empreinte SHA-256 attendue :\n    %.64s\n",
               s_state.patcher_sha256[0] ? s_state.patcher_sha256 : "(absente)");
        printf("\n  Le binaire est verifie avant tout remplacement.\n");
        printf("  Une empreinte absente entraine l'annulation.\n");
        return;
    }

    printf(" Resume de l'installation :\n\n");
    printf("  - Jeu  : %s\n", _game_name(s_state.selection));

    LightLock_Lock(&s_worker.lock);
    if (s_worker.versions.count > 0 &&
        s_state.version_sel < s_worker.versions.count) {
        PatchVersion *v = &s_worker.versions.versions[s_state.version_sel];
        printf("  - Vers : v%s (%s)\n", v->version, v->date);
        if (v->notes[0]) printf("  - Info : %.40s\n", v->notes);
    }
    LightLock_Unlock(&s_worker.lock);

    printf("  - Cible: %s.../romfs/\n", LUMA_TITLES_PATH);
}

static void _draw_top_restore_confirm(void)
{
    printf(" Restauration de la sauvegarde\n\n");
    printf(" Cette operation va :\n");
    printf("  - Supprimer le patch actuel (%s)\n",
           _game_name(s_state.selection));
    printf("  - Restaurer romfs.bak en romfs\n\n");
    printf(" Action irreversible !\n");
}

static void _draw_top_progress(void)
{
    LightLock_Lock(&s_worker.lock);
    char   status[128];
    double progress = s_worker.progress;
    u32    speed    = s_worker.speed_kbs;
    _safe_copy(status, sizeof(status), s_worker.status);
    LightLock_Unlock(&s_worker.lock);

    printf(" Statut : %s\n\n", status);
    _print_progress_bar(progress);
    _print_speed(speed);

    printf("\n Ne fermez pas la console et ne retirez pas la SD.\n");
}

static void _draw_top_result(void)
{
    if (s_state.cancelled) {
        printf(" [ANNULE] L'operation a ete interrompue.\n");
        printf(" Les fichiers temporaires ont ete nettoyes.\n");
        return;
    }

    if (s_state.install_success) {
        printf(" [SUCCES] Le patch a ete installe avec succes !\n\n");
        printf(" Pensez a activer 'Enable game patching' dans Luma3DS\n");
        printf(" (Maintenir SELECT au demarrage de la console).\n");
        return;
    }

    LightLock_Lock(&s_worker.lock);
    char err[128];
    _safe_copy(err, sizeof(err), s_worker.status);
    LightLock_Unlock(&s_worker.lock);

    printf(" [ERREUR] L'installation a echoue :\n");
    printf(" -> %s\n\n", err);
    printf(" Consultez le fichier : %s\n", LOG_PATH);
}

static void _draw_top_screen(void)
{
    consoleSelect(&s_top_console);
    printf("\x1b[1;1H");
    printf("==================================================\n");
    printf("        IEGO GALAXY FR - PATCHER (v%s)           \n", VERSION);
    printf("==================================================\n\n");

    if (s_state.update_alert) {
        printf(" [!] Mise a jour du patcher dispo : v%s !\n\n",
               s_state.latest_ver);
    }

    switch (s_state.screen) {
    case SCREEN_LOADING:          _draw_top_loading();          break;
    case SCREEN_MENU:             _draw_top_menu();             break;
    case SCREEN_VERSION:          _draw_top_version();          break;
    case SCREEN_CONFIRM:          _draw_top_confirm();          break;
    case SCREEN_RESTORE_CONFIRM:  _draw_top_restore_confirm();  break;
    case SCREEN_PROGRESS:         _draw_top_progress();         break;
    case SCREEN_RESULT:           _draw_top_result();           break;
    }
}

/* ── Écran du bas ─────────────────────────────────────────────────────────── */

static void _draw_bottom_loading(void)
{
    printf(" Veuillez patienter...\n");
}

static void _draw_bottom_menu(void)
{
    printf(" %s [1] Inazuma Eleven GO Galaxy Big Bang\n",
           s_state.selection == 0 ? "->" : "  ");
    printf(" %s [2] Inazuma Eleven GO Galaxy Supernova\n\n",
           s_state.selection == 1 ? "->" : "  ");

    printf(" [HAUT/BAS] Naviguer\n");
    printf(" [A]        Valider le jeu\n");

    if (s_state.update_alert) {
        printf(" [Y]        Mettre a jour le patcher (v%s)\n", s_state.latest_ver);
    }
    if (s_state.has_backup[s_state.selection]) {
        printf(" [X]        Restaurer la sauvegarde romfs\n");
    }
    printf(" [START]    Quitter\n");
}

static void _draw_bottom_version(void)
{
    LightLock_Lock(&s_worker.lock);
    int  count = s_worker.versions.count;
    bool ok    = s_worker.versions_ok;

    if (!ok || count == 0) {
        LightLock_Unlock(&s_worker.lock);
        printf(" Erreur de recuperation des versions.\n\n");
        printf(" [B] Retour\n");
        return;
    }

    int visible = (count < VERSION_LIST_VISIBLE) ? count : VERSION_LIST_VISIBLE;

    int first = s_state.version_sel - (visible / 2);
    if (first < 0) first = 0;
    if (first > count - visible) first = count - visible;

    for (int i = 0; i < visible; i++) {
        int idx = first + i;
        PatchVersion *v = &s_worker.versions.versions[idx];
        bool sel = (idx == s_state.version_sel);

        printf(" %s v%-10s %s%s\n",
               sel ? "->" : "  ",
               v->version,
               v->coming_soon ? "[BIENTOT] " : "",
               idx == 0 ? "(Derniere)" : "");
    }
    LightLock_Unlock(&s_worker.lock);

    if (count > visible) {
        printf("\n %s %s\n",
               first > 0 ? "  ^ Plus de versions" : "",
               (first + visible) < count ? "  v Plus de versions" : "");
    }

    printf("\n [HAUT/BAS] Naviguer\n");
    printf(" [A]        Continuer\n");
    printf(" [B]        Retour\n");
}

static void _draw_bottom_confirm(void)
{
    printf(" Lancer le telechargement et le patch ?\n\n");
    printf(" [A] Confirmer et installer\n");
    printf(" [B] Retour\n");
}

static void _draw_bottom_restore_confirm(void)
{
    printf(" ATTENTION : operation destructive\n\n");
    printf(" [A] Confirmer la restauration\n");
    printf(" [B] Annuler\n");
}

static void _draw_bottom_progress(void)
{
    printf(" Telechargement et installation...\n\n");
    printf(" [B] Annuler\n");
}

static void _draw_bottom_result(void)
{
    printf(" [A]     Retour au menu principal\n");
    printf(" [START] Quitter le patcher\n");
}

static void _draw_bottom_screen(void)
{
    consoleSelect(&s_bot_console);
    printf("\x1b[1;1H");
    printf("----------------------------------------\n");
    printf("             COMMANDES                  \n");
    printf("----------------------------------------\n\n");

    switch (s_state.screen) {
    case SCREEN_LOADING:          _draw_bottom_loading();          break;
    case SCREEN_MENU:             _draw_bottom_menu();             break;
    case SCREEN_VERSION:          _draw_bottom_version();          break;
    case SCREEN_CONFIRM:          _draw_bottom_confirm();          break;
    case SCREEN_RESTORE_CONFIRM:  _draw_bottom_restore_confirm();  break;
    case SCREEN_PROGRESS:         _draw_bottom_progress();         break;
    case SCREEN_RESULT:           _draw_bottom_result();           break;
    }
}

/* ── Construction des paramètres worker ───────────────────────────────────── */

static void _build_worker_params(WorkerParams *params)
{
    memset(params, 0, sizeof(*params));

    _safe_copy(params->temp_zip, sizeof(params->temp_zip), TEMP_ZIP_PATH);
    _safe_copy(params->dest,     sizeof(params->dest),     LUMA_TITLES_PATH);
    params->selection = s_state.selection;

    /* Mise à jour du patcher : binaire unique, empreinte obligatoire. */
    if (s_state.self_update) {
        _safe_copy(params->temp_zip, sizeof(params->temp_zip), TEMP_UPDATE_PATH);
        _safe_copy(params->dest,     sizeof(params->dest),     PATCHER_SELF_PATH);
        _safe_copy(params->url,      sizeof(params->url),      s_state.patcher_url);
        _safe_copy(params->version,  sizeof(params->version),  s_state.latest_ver);
        _safe_copy(params->expected_sha256, sizeof(params->expected_sha256),
                   s_state.patcher_sha256);
        params->self_update = true;
        return;
    }

    LightLock_Lock(&s_worker.lock);
    int count = s_worker.versions.count;

    if (count > 0 && s_state.version_sel < count) {
        PatchVersion *v = &s_worker.versions.versions[s_state.version_sel];
        const char *url = (s_state.selection == 0)
            ? v->bigbang_url : v->supernova_url;
        const char *sha = (s_state.selection == 0)
            ? v->bigbang_sha256 : v->supernova_sha256;
        u64 size = (s_state.selection == 0)
            ? v->bigbang_size : v->supernova_size;

        _safe_copy(params->url,             sizeof(params->url),             url);
        _safe_copy(params->version,         sizeof(params->version),         v->version);
        _safe_copy(params->expected_sha256, sizeof(params->expected_sha256), sha);
        params->expected_size = size;
    } else {
        const char *fallback = (s_state.selection == 0)
            ? "https://download.iegogalaxy.fr/latest/patch/patch_bigbang_fr.zip"
            : "https://download.iegogalaxy.fr/latest/patch/patch_supernova_fr.zip";
        _safe_copy(params->url,     sizeof(params->url),     fallback);
        _safe_copy(params->version, sizeof(params->version), "latest");
        params->expected_sha256[0] = '\0';
        params->expected_size      = 0;
    }
    LightLock_Unlock(&s_worker.lock);
}

/* ── Transitions worker → UI ──────────────────────────────────────────────── */

static void _handle_loading_transition(WorkerState wstate)
{
    if (wstate != WORKER_DONE && wstate != WORKER_ERROR) return;

    LightLock_Lock(&s_worker.lock);
    s_state.update_alert = s_worker.versions.update_available;
    _safe_copy(s_state.latest_ver, sizeof(s_state.latest_ver),
               s_worker.versions.patcher_latest);
    _safe_copy(s_state.patcher_url, sizeof(s_state.patcher_url),
               s_worker.versions.patcher_download);
    _safe_copy(s_state.patcher_sha256, sizeof(s_state.patcher_sha256),
               s_worker.versions.patcher_sha256);
    LightLock_Unlock(&s_worker.lock);

    worker_join(&s_worker);
    s_state.screen = SCREEN_MENU;
}

static void _handle_progress_transition(WorkerState wstate)
{
    if (wstate != WORKER_DONE &&
        wstate != WORKER_ERROR &&
        wstate != WORKER_CANCELLED) return;

    worker_join(&s_worker);
    s_state.install_success = (wstate == WORKER_DONE);
    s_state.cancelled       = (wstate == WORKER_CANCELLED);
    s_state.screen          = SCREEN_RESULT;

    aptSetSleepAllowed(true);

    dbg("Installation terminee (state=%d)\n", (int)wstate);
}

/* ── Inputs ───────────────────────────────────────────────────────────────── */

static bool _input_menu(u32 keys)
{
    if (keys & (KEY_UP | KEY_DOWN)) {
        s_state.selection = !s_state.selection;
    } else if (keys & KEY_A) {
        s_state.self_update = false;
        s_state.version_sel = 0;
        s_state.screen = SCREEN_VERSION;
    } else if (keys & KEY_X) {
        if (s_state.has_backup[s_state.selection]) {
            s_state.screen = SCREEN_RESTORE_CONFIRM;
        }
    } else if ((keys & KEY_Y) && s_state.update_alert) {
        s_state.self_update = true;
        s_state.screen = SCREEN_CONFIRM;
    } else if (keys & KEY_START) {
        return true;
    }
    return false;
}

static bool _input_version(u32 keys)
{
    LightLock_Lock(&s_worker.lock);
    int  count  = s_worker.versions.count;
    bool coming = (count > 0 && s_state.version_sel < count)
        ? s_worker.versions.versions[s_state.version_sel].coming_soon : false;
    LightLock_Unlock(&s_worker.lock);

    if (count <= 0) {
        if (keys & KEY_B) s_state.screen = SCREEN_MENU;
        return false;
    }

    if ((keys & KEY_UP) && s_state.version_sel > 0) {
        s_state.version_sel--;
    } else if ((keys & KEY_DOWN) && s_state.version_sel < count - 1) {
        s_state.version_sel++;
    } else if ((keys & KEY_A) && !coming) {
        s_state.screen = SCREEN_CONFIRM;
    } else if (keys & KEY_B) {
        s_state.screen = SCREEN_MENU;
    }
    return false;
}

static void _input_confirm(u32 keys)
{
    if (keys & KEY_A) {
        if (!_check_disk_space()) {
            LightLock_Lock(&s_worker.lock);
            _safe_copy(s_worker.status, sizeof(s_worker.status),
                       "Espace SD insuffisant (< 1.2 Go)");
            LightLock_Unlock(&s_worker.lock);

            s_state.install_success = false;
            s_state.cancelled       = false;
            s_state.screen          = SCREEN_RESULT;
            return;
        }

        WorkerParams params;
        _build_worker_params(&params);

        aptSetSleepAllowed(false);
        worker_start_install(&s_worker, &params);
        s_state.screen    = SCREEN_PROGRESS;
        s_state.cancelled = false;
    } else if (keys & KEY_B) {
        s_state.screen = SCREEN_VERSION;
    }
}

static void _input_restore_confirm(u32 keys)
{
    if (keys & KEY_A) {
        bool ok = _restore_backup(s_state.selection);
        dbg("Restauration: %s\n", ok ? "OK" : "ECHEC");

        s_state.has_backup[s_state.selection] =
            _check_backup(s_state.selection);
        s_state.install_success = ok;
        s_state.cancelled       = false;
        s_state.screen          = SCREEN_RESULT;

        if (!ok) {
            LightLock_Lock(&s_worker.lock);
            _safe_copy(s_worker.status, sizeof(s_worker.status),
                       "Echec de la restauration de la sauvegarde");
            LightLock_Unlock(&s_worker.lock);
        } else {
            LightLock_Lock(&s_worker.lock);
            _safe_copy(s_worker.status, sizeof(s_worker.status),
                       "Sauvegarde restauree avec succes");
            LightLock_Unlock(&s_worker.lock);
        }
    } else if (keys & KEY_B) {
        s_state.screen = SCREEN_MENU;
    }
}

static void _input_progress(u32 keys)
{
    if (keys & KEY_B) {
        dbg("Annulation demandee\n");
        worker_cancel(&s_worker);
    }
}

static bool _input_result(u32 keys)
{
    if (keys & KEY_A) {
        s_state.screen = SCREEN_MENU;
    } else if (keys & KEY_START) {
        return true;
    }
    return false;
}

static bool _handle_input(u32 keys)
{
    switch (s_state.screen) {
    case SCREEN_LOADING:         break;
    case SCREEN_MENU:            return _input_menu(keys);
    case SCREEN_VERSION:         return _input_version(keys);
    case SCREEN_CONFIRM:         _input_confirm(keys);         break;
    case SCREEN_RESTORE_CONFIRM: _input_restore_confirm(keys); break;
    case SCREEN_PROGRESS:        _input_progress(keys);        break;
    case SCREEN_RESULT:          return _input_result(keys);
    }
    return false;
}

/* ── Point d'entrée ───────────────────────────────────────────────────────── */

static void _fatal_error(const char *msg)
{
    dbg("ERREUR FATALE: %s\n", msg);
    consoleSelect(&s_top_console);
    printf("\n[ERREUR FATALE] %s\n", msg);
    printf("Appuyez sur START pour quitter.\n");

    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) break;
        gspWaitForVBlank();
    }
}

int main(void)
{
    gfxInitDefault();
    log_open();
    dbg("=== IEGO Patcher v%s ===\n", VERSION);

    consoleInit(GFX_TOP,    &s_top_console);
    consoleInit(GFX_BOTTOM, &s_bot_console);

    worker_init(&s_worker);
    network_set_logfile(s_logfile);

    memset(&s_state, 0, sizeof(s_state));
    s_state.screen        = SCREEN_LOADING;
    s_state.selection     = 0;
    s_state.has_backup[0] = _check_backup(0);
    s_state.has_backup[1] = _check_backup(1);

    _draw_top_screen();
    _draw_bottom_screen();

    if (!network_init()) {
        _fatal_error("Wi-Fi indisponible ou service non charge.");
    } else {
        dbg("httpcInit OK\n");
        worker_start_fetch_versions(&s_worker);

        /* ── Boucle principale ────────────────────────────────────────────── */
        while (aptMainLoop()) {
            hidScanInput();
            u32 keys = hidKeysDown();
            WorkerState wstate = worker_get_state(&s_worker);

            if (s_state.screen == SCREEN_LOADING) {
                _handle_loading_transition(wstate);
            }
            if (s_state.screen == SCREEN_PROGRESS) {
                _handle_progress_transition(wstate);
            }

            if (_handle_input(keys)) {
                break;
            }

            _draw_top_screen();
            _draw_bottom_screen();

            gfxFlushBuffers();
            gfxSwapBuffers();
            gspWaitForVBlank();
        }
    }

    dbg("=== Fin ===\n");
    worker_cancel(&s_worker);
    worker_join(&s_worker);
    log_close();
    aptSetSleepAllowed(true);
    network_exit();
    gfxExit();
    return 0;
}