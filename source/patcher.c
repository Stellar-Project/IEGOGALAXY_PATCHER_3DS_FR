#include "patcher.h"
#include "network.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdbool.h>
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <3ds.h>

#include "../lib/minizip/unzip.h"

#define EXTRACT_BUF_SIZE             (64 * 1024)

/* Espace minimal requis pour l'extraction du patch (1 Go).
 * Le ZIP fait ~300-500 Mo, l'extrait ~800 Mo - 1 Go. */
#define MIN_FREE_BYTES_FOR_EXTRACT   (1024ULL * 1024 * 1024)

/* ── Adaptateur réseau → patch ────────────────────────────────────────────── */

typedef struct {
    PatchProgressCb cb;
    void           *userdata;
} DlProgressAdaptor;

static void _dl_progress_adaptor(u32 downloaded, u32 total,
                                  int retries, u32 speed_kbs, void *userdata)
{
    DlProgressAdaptor *a = (DlProgressAdaptor *)userdata;
    if (!a->cb) return;

    if (total > 0)
        a->cb((double)downloaded / (double)total * 100.0,
              retries, speed_kbs, a->userdata);
    else
        a->cb(-1.0, retries, speed_kbs, a->userdata);
}

/* ── Utilitaires ──────────────────────────────────────────────────────────── */

static void _mkdir_recursive(const char *path)
{
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    if (len > 0 && tmp[len - 1] == '/') tmp[len - 1] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') { *p = '\0'; mkdir(tmp, 0777); *p = '/'; }
    }
    mkdir(tmp, 0777);
}

static void _get_parent_dir(const char *filepath, char *out, size_t out_size)
{
    snprintf(out, out_size, "%s", filepath);
    char *slash = strrchr(out, '/');
    if (slash) *slash = '\0'; else out[0] = '\0';
}

static bool _rmdir_recursive(const char *path)
{
    DIR *d = opendir(path);
    if (!d) return false;

    struct dirent *entry;
    bool success = true;

    while ((entry = readdir(d)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 ||
            strcmp(entry->d_name, "..") == 0)
            continue;

        char full_path[512];
        snprintf(full_path, sizeof(full_path), "%s/%s",
                 path, entry->d_name);

        struct stat st;
        if (stat(full_path, &st) != 0) { success = false; continue; }

        if (S_ISDIR(st.st_mode)) {
            if (!_rmdir_recursive(full_path)) success = false;
        } else {
            if (remove(full_path) != 0) success = false;
        }
    }
    closedir(d);

    if (rmdir(path) != 0) success = false;
    return success;
}

static bool _is_safe_path(const char *path)
{
    if (!path || path[0] == '\0') return false;
    if (path[0] == '/') return false;
    if (strchr(path, ':') != NULL) return false;

    const char *p = path;
    while (*p) {
        if (p[0] == '.' && p[1] == '.' &&
            (p[2] == '/' || p[2] == '\0'))
            return false;
        p++;
    }
    return true;
}

/* ── Vérifie l'espace disque disponible sur la SD ─────────────────────────── */

static bool _has_free_space(u64 required_bytes)
{
    u64 free_bytes = 0;
    Result ret = FSUSER_GetFreeBytes(&free_bytes, ARCHIVE_SDMC);

    if (R_FAILED(ret) || free_bytes == 0) {
        /* On ne peut pas lire l'espace → on laisse tenter,
         * l'écriture échouera d'elle-même si vraiment plein. */
        printf("[patcher] Impossible de lire l'espace SD (0x%08lX), "
               "on continue\n", (unsigned long)ret);
        return true;
    }

    printf("[patcher] Espace SD libre: %llu Mo, requis: %llu Mo\n",
           (unsigned long long)(free_bytes / (1024 * 1024)),
           (unsigned long long)(required_bytes / (1024 * 1024)));

    return (free_bytes >= required_bytes);
}

/* ── Nom de fichier seul, et fichiers que Luma3DS lit dans le dossier du titre ── */

/* Recopie dans dst le dernier composant d'un chemin (« a/b/c.ips » → « c.ips »). */
static const char *_nom_base(const char *path, char *dst, size_t dst_size)
{
    const char *dernier = path;
    const char *p = path;
    size_t i = 0;

    if (!path) { if (dst_size) dst[0] = '\0'; return dst; }
    while (*p) {
        if (*p == '/') dernier = p + 1;
        p++;
    }
    /* Copie bornée : le composant peut être bien plus long que dst. */
    while (dernier[i] && i + 1 < dst_size) {
        dst[i] = dernier[i];
        i++;
    }
    dst[i] = '\0';
    return dst;
}

/* Luma3DS n'accepte que ces fichiers-là, en plus du dossier « romfs/ ». */
static bool _est_fichier_luma(const char *nom)
{
    return nom &&
           (strcasecmp(nom, "code.ips")     == 0 ||
            strcasecmp(nom, "code.bps")     == 0 ||
            strcasecmp(nom, "code.bin")     == 0 ||
            strcasecmp(nom, "exheader.bin") == 0 ||
            strcasecmp(nom, "locale.txt")   == 0);
}

/* ── Cherche un segment de dossier dans un chemin, sans tenir compte de la casse ── *//* Renvoie un pointeur sur ce qui suit « segment/ », ou NULL si absent.
 * La correspondance n'est acceptée qu'en début de chemin ou juste après un
 * « / », pour ne pas réagir à un nom de fichier qui contiendrait le mot. */
static const char *_path_after_segment(const char *path, const char *segment)
{
    size_t seg_len = strlen(segment);
    const char *p = path;

    if (!path || !segment) return NULL;

    while (*p) {
        if ((p == path || p[-1] == '/') &&
            strncasecmp(p, segment, seg_len) == 0 &&
            p[seg_len] == '/') {
            return p + seg_len + 1;
        }
        p++;
    }
    return NULL;
}

/* ── API publique ─────────────────────────────────────────────────────────── */

/*
 * Extrait le ZIP du patch dans deux dossiers distincts :
 *
 *   romfs_dir  →  sdmc:/luma/titles/<TID>/romfs/
 *   exefs_dir  →  sdmc:/luma/titles/<TID>/   (le fichier code.ips y est posé
 *                 directement, c'est là que Luma3DS le cherche)
 *
 * L'archive publiée a cette forme :
 *
 *   patch_supernova_fr/luma/titles/000400000010BB00/Romfs/ie6_a.fa
 *   patch_supernova_fr/luma/titles/000400000010BB00/Romfs/ie6_b.fa
 *   patch_supernova_fr/luma/titles/000400000010BB00/Romfs/gds_pack.pck
 *   patch_supernova_fr/luma/titles/000400000010BB00/code.ips
 *   patch_supernova_fr/Veuillez me lire svp.txt
 *
 * On ne se fie donc PAS au début du chemin : on cherche le segment « Romfs/ »
 * ou « Exefs/ » où qu'il soit, et on écrit ce qui suit dans le dossier voulu.
 * Les autres entrées (le fichier « Veuillez me lire svp.txt », les dossiers de
 * titre…) sont ignorées.
 *
 * L'ancienne version ne cherchait « romfs/ » qu'en TÊTE de chemin : elle ne
 * trouvait rien, et écrivait l'arborescence complète du ZIP à l'intérieur du
 * dossier romfs — le patch ne s'appliquait donc pas.
 */
bool patcher_extract_zip(const char *zip_path,
                         const char *romfs_dir,
                         const char *exefs_dir,
                         PatchStatusCb   status_cb,
                         PatchProgressCb progress_cb,
                         void *userdata)
{
    if (!zip_path || !romfs_dir) return false;

    if (status_cb) status_cb("Ouverture du ZIP...", userdata);

    unzFile zf = unzOpen(zip_path);
    if (!zf) {
        printf("[patcher] ZIP introuvable: %s\n", zip_path);
        return false;
    }

    unz_global_info gi;
    if (unzGetGlobalInfo(zf, &gi) != UNZ_OK) {
        unzClose(zf);
        return false;
    }

    if (status_cb)   status_cb("Extraction...", userdata);
    if (progress_cb) progress_cb(0.0, 0, 0, userdata);

    char *buf = malloc(EXTRACT_BUF_SIZE);
    if (!buf) { unzClose(zf); return false; }

    uLong files_done = 0;
    bool  success    = true;

    /* Détection du préfixe racine du ZIP */
    char zip_prefix[256] = {0};
    {
        unz_file_info fi_tmp;
        char fname_tmp[512];
        if (unzGetCurrentFileInfo(zf, &fi_tmp, fname_tmp,
                                  sizeof(fname_tmp),
                                  NULL, 0, NULL, 0) == UNZ_OK) {
            char *slash = strchr(fname_tmp, '/');
            if (slash) {
                size_t len = (size_t)(slash - fname_tmp) + 1;
                if (len < sizeof(zip_prefix)) {
                    strncpy(zip_prefix, fname_tmp, len);
                    zip_prefix[len] = '\0';
                    printf("[patcher] Prefixe ZIP detecte: '%s'\n",
                           zip_prefix);
                }
            }
        }
    }
    size_t prefix_len = strlen(zip_prefix);

    do {
        unz_file_info fi;
        char filename[512];
        if (unzGetCurrentFileInfo(zf, &fi, filename, sizeof(filename),
                                  NULL, 0, NULL, 0) != UNZ_OK) {
            success = false;
            break;
        }

        const char *rel = filename;
        if (prefix_len > 0 &&
            strncmp(filename, zip_prefix, prefix_len) == 0)
            rel = filename + prefix_len;

        /* Classe l'entrée : d'après le segment « Romfs/ » ou « Exefs/ » qu'elle
         * contient, où qu'il soit dans le chemin — sinon d'après son nom, pour
         * les fichiers que Luma3DS pose directement dans le dossier du titre
         * (code.ips, code.bin, exheader.bin, locale.txt). */
        const char *romfs_rel = _path_after_segment(rel, "Romfs");
        const char *exefs_rel = _path_after_segment(rel, "Exefs");
        const char *out_rel   = NULL;
        const char *dest_dir  = NULL;
        char nom_seul[64];

        if (romfs_rel) {
            out_rel  = romfs_rel;
            dest_dir = romfs_dir;
        } else if (exefs_rel && exefs_dir) {
            out_rel  = exefs_rel;
            dest_dir = exefs_dir;
        } else if (exefs_dir && _est_fichier_luma(_nom_base(rel, nom_seul, sizeof(nom_seul)))) {
            out_rel  = nom_seul;
            dest_dir = exefs_dir;
        } else {
            /* Ni Romfs ni Exefs ni fichier Luma : lisez-moi, dossiers de
             * titre… on ignore. */
            if (unzGoToNextFile(zf) != UNZ_OK) break;
            continue;
        }

        if (out_rel[0] == '\0') {
            if (unzGoToNextFile(zf) != UNZ_OK) break;
            continue;
        }

        if (!_is_safe_path(out_rel)) {
            printf("[patcher] Chemin refuse (securite): %s\n", out_rel);
            if (unzGoToNextFile(zf) != UNZ_OK) break;
            continue;
        }

        char out_path[640];
        snprintf(out_path, sizeof(out_path), "%s%s", dest_dir, out_rel);
        bool is_dir = (out_rel[strlen(out_rel) - 1] == '/');

        if (is_dir) {
            _mkdir_recursive(out_path);
        } else {
            char parent[640];
            _get_parent_dir(out_path, parent, sizeof(parent));
            if (parent[0]) _mkdir_recursive(parent);

            if (unzOpenCurrentFile(zf) != UNZ_OK) {
                success = false;
                break;
            }

            FILE *fp = fopen(out_path, "wb");
            if (!fp) {
                printf("[patcher] Impossible de creer: %s\n", out_path);
                unzCloseCurrentFile(zf);
                success = false;
                break;
            }

            int n;
            while ((n = unzReadCurrentFile(zf, buf, EXTRACT_BUF_SIZE)) > 0) {
                if (fwrite(buf, 1, (size_t)n, fp) != (size_t)n) {
                    success = false;
                    break;
                }
            }
            fclose(fp);

            int crc = unzCloseCurrentFile(zf);
            if (crc != UNZ_OK) {
                printf("[patcher] CRC error sur: %s\n", out_path);
                success = false;
                break;
            }
        }

        files_done++;
        if (progress_cb && gi.number_entry > 0)
            progress_cb((double)files_done / (double)gi.number_entry * 100.0,
                        0, 0, userdata);

    } while (unzGoToNextFile(zf) == UNZ_OK);

    free(buf);
    unzClose(zf);

    if (success && progress_cb) progress_cb(100.0, 0, 0, userdata);
    return success;
}

bool patcher_cleanup(const char *zip_path)
{
    if (!zip_path) return true;
    if (remove(zip_path) == 0 || errno == ENOENT) return true;
    return false;
}

bool patcher_delete_dir(const char *path)
{
    if (!path) return true;
    struct stat st;
    if (stat(path, &st) != 0) return true;
    if (!S_ISDIR(st.st_mode)) return (remove(path) == 0);
    return _rmdir_recursive(path);
}

bool patcher_install(const char *url,
                     const char *temp_zip,
                     const char *dest_dir,
                     const char *version,
                     int selection,
                     PatchStatusCb   status_cb,
                     PatchProgressCb progress_cb,
                     void *userdata)
{
    if (status_cb) status_cb("Téléchargement...", userdata);
    if (progress_cb) progress_cb(-1.0, 0, 0, userdata);

    DlProgressAdaptor adaptor = { progress_cb, userdata };

    if (!network_download_file(url, temp_zip, 0,
                               _dl_progress_adaptor, &adaptor)) {
        printf("[patcher] Echec telechargement\n");
        patcher_cleanup(temp_zip);
        return false;
    }

    const char *tid = (selection == 1)
        ? "000400000010BB00" : "000400000010BA00";

    char romfs_path[256];
    char romfs_tmp[256];
    char romfs_bak[256];
    char romfs_old[256];
    char exefs_dir[256];

    snprintf(romfs_path, sizeof(romfs_path), "sdmc:/luma/titles/%s/romfs",     tid);
    snprintf(romfs_tmp,  sizeof(romfs_tmp),  "sdmc:/luma/titles/%s/romfs.tmp", tid);
    snprintf(romfs_bak,  sizeof(romfs_bak),  "sdmc:/luma/titles/%s/romfs.bak", tid);
    snprintf(romfs_old,  sizeof(romfs_old),  "sdmc:/luma/titles/%s/romfs.old", tid);

    /* Luma3DS applique « /luma/titles/<TID>/code.ips » : le fichier se pose
     * directement dans le dossier du titre, à côté de « romfs ». */
    snprintf(exefs_dir, sizeof(exefs_dir), "sdmc:/luma/titles/%s/", tid);

    /* Nettoie romfs.tmp existant */
    struct stat st_tmp;
    if (stat(romfs_tmp, &st_tmp) == 0) {
        printf("[patcher] Nettoyage romfs.tmp existant\n");
        _rmdir_recursive(romfs_tmp);
    }

    /* ── Vérification de l'espace disque AVANT extraction ─────────────────── */
    /* Le ZIP est déjà sur la SD (téléchargé ci-dessus). L'extraction va
     * créer un dossier romfs.tmp de ~1 Go. On vérifie qu'il reste la place. */
    if (status_cb) status_cb("Vérification de l'espace...", userdata);

    if (!_has_free_space(MIN_FREE_BYTES_FOR_EXTRACT)) {
        printf("[patcher] Espace SD insuffisant pour l'extraction\n");
        if (status_cb) status_cb("Espace SD insuffisant", userdata);
        patcher_cleanup(temp_zip);
        return false;
    }

    _mkdir_recursive(romfs_tmp);

    /* Extrait dans romfs.tmp */
    if (status_cb) status_cb("Extraction...", userdata);

    if (!patcher_extract_zip(temp_zip, romfs_tmp, exefs_dir,
                             status_cb, progress_cb, userdata)) {
        printf("[patcher] Echec extraction\n");
        _rmdir_recursive(romfs_tmp);
        patcher_cleanup(temp_zip);
        return false;
    }

    /* Installation atomique */
    if (status_cb) status_cb("Installation...", userdata);

    struct stat st_romfs, st_bak, st_old;
    bool romfs_exists = (stat(romfs_path, &st_romfs) == 0);
    bool bak_exists   = (stat(romfs_bak,  &st_bak)   == 0);

    if (romfs_exists && !bak_exists) {
        printf("[patcher] Sauvegarde originale: romfs -> romfs.bak\n");
        if (rename(romfs_path, romfs_bak) != 0) {
            printf("[patcher] Echec sauvegarde: %s\n", strerror(errno));
            _rmdir_recursive(romfs_tmp);
            patcher_cleanup(temp_zip);
            return false;
        }
    } else if (romfs_exists) {
        printf("[patcher] Deplacement ancien patch: romfs -> romfs.old\n");
        _rmdir_recursive(romfs_old);
        if (rename(romfs_path, romfs_old) != 0) {
            printf("[patcher] Echec deplacement ancien: %s\n", strerror(errno));
            _rmdir_recursive(romfs_tmp);
            patcher_cleanup(temp_zip);
            return false;
        }
    }

    /* romfs.tmp -> romfs */
    printf("[patcher] Installation: romfs.tmp -> romfs\n");
    if (rename(romfs_tmp, romfs_path) != 0) {
        printf("[patcher] Echec installation: %s\n", strerror(errno));
        /* Rollback */
        if (bak_exists && !romfs_exists) {
            printf("[patcher] Restauration de la sauvegarde\n");
            rename(romfs_bak, romfs_path);
        } else if (stat(romfs_old, &st_old) == 0) {
            printf("[patcher] Restauration de l'ancien patch\n");
            rename(romfs_old, romfs_path);
        }
        _rmdir_recursive(romfs_tmp);
        patcher_cleanup(temp_zip);
        return false;
    }

    /* Fichier de version */
    if (version && version[0]) {
        char ver_path[256];
        snprintf(ver_path, sizeof(ver_path),
                 "sdmc:/luma/titles/%s/patch_version.txt", tid);
        FILE *vf = fopen(ver_path, "w");
        if (vf) {
            fprintf(vf, "%s\n", version);
            fclose(vf);
        }
    }

    _rmdir_recursive(romfs_old);

    if (status_cb) status_cb("Nettoyage...", userdata);
    patcher_cleanup(temp_zip);

    if (status_cb)   status_cb("Terminé !", userdata);
    if (progress_cb) progress_cb(100.0, 0, 0, userdata);
    return true;
}