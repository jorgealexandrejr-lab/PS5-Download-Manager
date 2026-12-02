#include "ui_text.h"

#ifdef __PROSPERO__
int sceSystemServiceParamGetInt(int param_id, int *value);
#define SYSTEM_PARAM_LANG 1
#endif

enum { LANG_EN, LANG_PT, LANG_COUNT };

static const char *const k_codes[LANG_COUNT] = { "en", "pt" };

static const char *const k_text[LANG_COUNT][UI_COUNT] = {
    [LANG_EN] = {
        [UI_RUNNING] = "PS5 Download Manager %s running. Open it in the Media tab",
        [UI_RUNNING_IP] = "PS5 Download Manager %s running. Media tab, or http://%s:%d on your phone or PC",
        [UI_DL_STARTED] = "Downloading %s",
        [UI_DL_DONE] = "Download finished: %s",
        [UI_DL_FAILED] = "Download failed: %s. See why on the page",
        [UI_EXTRACT_DONE] = "Extraction finished: %s",
        [UI_EXTRACT_FAIL] = "Extraction failed: %s. See why on the page",
        [UI_PKG_STARTED] = "Installing PKG: %s",
        [UI_PKG_DONE] = "PKG installed: %s",
        [UI_PKG_FAIL] = "PKG install failed: %s. See why on the page",
        [UI_REST_SOON] = "All downloads finished. Entering Rest Mode in 10 seconds",
        [UI_STOPPED] = "PS5 Download Manager stopped",
        [UI_CRASH] = "PS5 Download Manager stopped by an error (signal %d). Log: /data/ps5dm/ps5dm.txt",
    },
    [LANG_PT] = {
        [UI_RUNNING] = "PS5 Download Manager %s ativo. Abra pela aba Midia",
        [UI_RUNNING_IP] = "PS5 Download Manager %s ativo. Aba Midia, ou http://%s:%d no celular ou PC",
        [UI_DL_STARTED] = "Baixando %s",
        [UI_DL_DONE] = "Download concluido: %s",
        [UI_DL_FAILED] = "Download falhou: %s. Veja o motivo na pagina",
        [UI_EXTRACT_DONE] = "Extracao concluida: %s",
        [UI_EXTRACT_FAIL] = "Extracao falhou: %s. Veja o motivo na pagina",
        [UI_PKG_STARTED] = "Instalando PKG: %s",
        [UI_PKG_DONE] = "PKG instalado: %s",
        [UI_PKG_FAIL] = "Falha ao instalar PKG: %s. Veja o motivo na pagina",
        [UI_REST_SOON] = "Fila concluida. Entrando em Modo de Repouso em 10 segundos",
        [UI_STOPPED] = "PS5 Download Manager parou",
        [UI_CRASH] = "PS5 Download Manager parou por um erro (sinal %d). Log: /data/ps5dm/ps5dm.txt",
    },
};

static int console_lang(void)
{
    static int lang = -1;
#ifdef __PROSPERO__
    int system_lang;
    /* Portugal (7) and Brazil (17) */
    if (lang < 0)
        lang = sceSystemServiceParamGetInt(SYSTEM_PARAM_LANG, &system_lang) == 0 && (system_lang == 7 || system_lang == 17)
                   ? LANG_PT : LANG_EN;
#else
    if (lang < 0) lang = LANG_EN;
#endif
    return lang;
}

const char *ui_text(ui_msg_t msg)
{
    return k_text[console_lang()][msg];
}

const char *ui_lang_code(void)
{
    return k_codes[console_lang()];
}
