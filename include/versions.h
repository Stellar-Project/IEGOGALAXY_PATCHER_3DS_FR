#pragma once

#include <stdbool.h>
#include <3ds.h>

#include "config.h"

#ifndef VERSIONS_MAX
#define VERSIONS_MAX 16
#endif

typedef struct {
    char version[32];
    char date[16];
    char notes[128];
    char bigbang_url[512];
    char supernova_url[512];
    char bigbang_sha256[65];
    char supernova_sha256[65];
    u64  bigbang_size;
    u64  supernova_size;
    bool coming_soon;
} PatchVersion;

typedef struct {
    PatchVersion versions[VERSIONS_MAX];
    int          count;
    char         patcher_latest[32];
    char         patcher_download[512];
    char         patcher_sha256[65];
    bool         update_available;
} VersionList;

bool versions_fetch(VersionList *out);
int  versions_compare(const char *a, const char *b);