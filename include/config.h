#pragma once

/*
 * Centralise les URLs et les options de compilation.
 *
 * Build normal (console réelle) : HTTPS
 * Build émulateur (Azahar/Citra) : make EMU=1  -> HTTP (les stubs SSL crashent)
 */

#ifdef IEGO_EMU
  #define IEGO_BASE_URL "http://download.iegogalaxy.fr"
#else
  #define IEGO_BASE_URL "https://download.iegogalaxy.fr"
#endif

#define VERSIONS_URL         IEGO_BASE_URL "/latest/versions.json"
#define URL_BIGBANG_LATEST   IEGO_BASE_URL "/latest/patch/patch_bigbang_fr.zip"
#define URL_SUPERNOVA_LATEST IEGO_BASE_URL "/latest/patch/patch_supernova_fr.zip"
