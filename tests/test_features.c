#include "dl.h"
#include "fs.h"
#include "hash.h"
#include "json.h"
#include "resolver.h"
#include "settings.h"
#include "util.h"

#include <archive.h>
#include <archive_entry.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_checks, g_fails;

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        g_checks++;                                                                \
        if (!(cond)) {                                                             \
            g_fails++;                                                             \
            printf("FAIL: %s (line %d)\n", (msg), __LINE__);                       \
        }                                                                          \
    } while (0)

static void wait_job(void)
{
    for (int i = 0; i < 200 && fs_job_running(); i++) sleep_ms(20);
}

static void make_test_zip(const char *zip_path)
{
    struct archive *a = archive_write_new();
    archive_write_set_format_zip(a);
    archive_write_open_filename(a, zip_path);

    /* Normal file in subfolder */
    struct archive_entry *e = archive_entry_new();
    archive_entry_set_pathname(e, "game/hello.txt");
    archive_entry_set_size(e, 11);
    archive_entry_set_filetype(e, AE_IFREG);
    archive_entry_set_perm(e, 0644);
    archive_write_header(a, e);
    archive_write_data(a, "hello ps5!\n", 11);
    archive_entry_free(e);

    /* UTF-8 accented Portuguese filename */
    e = archive_entry_new();
    archive_entry_set_pathname(e, "game/tradução.txt");
    archive_entry_set_size(e, 5);
    archive_entry_set_filetype(e, AE_IFREG);
    archive_entry_set_perm(e, 0644);
    archive_write_header(a, e);
    archive_write_data(a, "pt-br", 5);
    archive_entry_free(e);

    /* Path traversal attempt: must be skipped safely */
    e = archive_entry_new();
    archive_entry_set_pathname(e, "../escape.txt");
    archive_entry_set_size(e, 4);
    archive_entry_set_filetype(e, AE_IFREG);
    archive_entry_set_perm(e, 0644);
    archive_write_header(a, e);
    archive_write_data(a, "evil", 4);
    archive_entry_free(e);

    archive_write_close(a);
    archive_write_free(a);
}

static void test_hash_vectors(void)
{
    /* arrange */
    md5_ctx_t m;
    sha256_ctx_t s;
    char mh[33], sh[65];

    /* act & assert: empty string */
    md5_init(&m);
    md5_final_hex(&m, mh);
    sha256_init(&s);
    sha256_final_hex(&s, sh);
    CHECK(strcmp(mh, "d41d8cd98f00b204e9800998ecf8427e") == 0, "md5 empty");
    CHECK(strcmp(sh, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0, "sha256 empty");

    /* act & assert: "abc" */
    md5_init(&m);
    md5_update(&m, "abc", 3);
    md5_final_hex(&m, mh);
    sha256_init(&s);
    sha256_update(&s, "abc", 3);
    sha256_final_hex(&s, sh);
    CHECK(strcmp(mh, "900150983cd24fb0d6963f7d28e17f72") == 0, "md5 abc");
    CHECK(strcmp(sh, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0, "sha256 abc");
}

static void test_resolver_parsers(void)
{
    char out[1024];

    CHECK(resolver_rewrite_static("https://pixeldrain.com/u/AbC123xy", out, sizeof(out)) == 1, "pixeldrain rewrite");
    CHECK(strcmp(out, "https://pixeldrain.com/api/file/AbC123xy?download") == 0, "pixeldrain url");

    CHECK(resolver_rewrite_static("https://www.dropbox.com/s/xyz/file.pkg?dl=0", out, sizeof(out)) == 1,
          "dropbox rewrite");
    CHECK(strcmp(out, "https://www.dropbox.com/s/xyz/file.pkg?dl=1") == 0, "dropbox url");

    CHECK(resolver_rewrite_static("https://github.com/u/r/blob/main/a.bin", out, sizeof(out)) == 1, "github rewrite");
    CHECK(strcmp(out, "https://raw.githubusercontent.com/u/r/main/a.bin") == 0, "github url");

    const char *mf_html = "<a class=\"input\" id=\"downloadButton\" href=\"https://download1234.mediafire.com/abc/game.zip\">Download</a>";
    CHECK(resolver_parse_mediafire_html(mf_html, out, sizeof(out)) == 1, "mediafire parse");
    CHECK(strcmp(out, "https://download1234.mediafire.com/abc/game.zip") == 0, "mediafire url");

    const char *gd_html = "<form><input type=\"hidden\" name=\"confirm\" value=\"t\"><input type=\"hidden\" name=\"uuid\" value=\"u-123\"></form>";
    CHECK(resolver_parse_gdrive_html(gd_html, "FILEID123456", out, sizeof(out)) == 1, "gdrive parse");
    CHECK(strstr(out, "id=FILEID123456") != NULL && strstr(out, "uuid=u-123") != NULL, "gdrive url");
}

static void test_fs_extract_and_hash(void)
{
    /* arrange */
    char root[] = "/tmp/ps5dm_feat_XXXXXX";
    CHECK(mkdtemp(root) != NULL, "mkdtemp");
    const char *roots[] = { root };
    fs_set_roots(roots, 1);

    char sub[512], zip_path[512], extracted[512], escaped[512], err[192] = "";
    snprintf(sub, sizeof(sub), "%s/out", root);
    mkdir(sub, 0755);
    snprintf(zip_path, sizeof(zip_path), "%s/sample.zip", sub);
    make_test_zip(zip_path);

    CHECK(fs_is_archive("game.zip") == 1, "is_archive zip");
    CHECK(fs_is_archive("game.RAR") == 1, "is_archive rar");
    CHECK(fs_is_archive("game.7z") == 1, "is_archive 7z");
    CHECK(fs_is_archive("game.exfat") == 0, "is_archive exfat false");
    CHECK(fs_is_pkg("app.pkg") == 1, "is_pkg pkg");
    CHECK(fs_is_pkg("game.FPKG") == 1, "is_pkg fpkg");
    CHECK(fs_is_pkg("game.zip") == 0, "is_pkg zip false");
    CHECK(fs_is_external("/mnt/usb0/a.pkg") == 1, "is_external usb0");
    CHECK(fs_is_external("/mnt/ext0/a.pkg") == 1, "is_external ext0");
    CHECK(fs_is_external("/data/pkg/a.pkg") == 0, "is_external data false");

    /* act: extract with delete_after = 1 */
    CHECK(fs_extract(zip_path, sub, 1, err, sizeof(err)) == 1, "fs_extract start");
    wait_job();

    /* assert */
    snprintf(extracted, sizeof(extracted), "%s/game/hello.txt", sub);
    snprintf(escaped, sizeof(escaped), "%s/escape.txt", root);
    char accented[512];
    snprintf(accented, sizeof(accented), "%s/game/tradução.txt", sub);
    struct stat st;
    CHECK(stat(extracted, &st) == 0 && st.st_size == 11, "extracted file exists with exact size");
    CHECK(stat(accented, &st) == 0 && st.st_size == 5, "utf-8 accented filename extracted");
    CHECK(stat(escaped, &st) != 0, "path traversal blocked");
    CHECK(stat(zip_path, &st) != 0, "archive deleted after extract");

    /* act: hash extracted file */
    CHECK(fs_hash(extracted, err, sizeof(err)) == 1, "fs_hash start");
    wait_job();

    jb_t b;
    jb_init(&b);
    jb_printf(&b, "{");
    fs_job_json(&b);
    jb_printf(&b, "}");
    const char *job = json_get(b.buf, "job");
    char md5[64] = "", sha[80] = "", state[32] = "";
    CHECK(job != NULL, "job json present");
    json_str(job, "state", state, sizeof(state));
    json_str(job, "md5", md5, sizeof(md5));
    json_str(job, "sha256", sha, sizeof(sha));
    CHECK(strcmp(state, "done") == 0, "hash job done");
    CHECK(strlen(md5) == 32 && strlen(sha) == 64, "md5 and sha256 hex lengths");
    jb_free(&b);

    /* test PKG install: internal PKG deleted, USB/external PKG kept */
    char int_pkg[512], usb_dir[512], usb_pkg[512];
    snprintf(int_pkg, sizeof(int_pkg), "%s/internal_test.pkg", sub);
    FILE *pf = fopen(int_pkg, "wb");
    CHECK(pf != NULL, "create internal pkg");
    if (pf) { fwrite("\x7f""CNT1234", 1, 8, pf); fclose(pf); }
    CHECK(fs_install_pkg(int_pkg, err, sizeof(err)) == 1, "fs_install_pkg internal start");
    wait_job();
    CHECK(stat(int_pkg, &st) != 0, "internal pkg deleted after install");

    snprintf(usb_dir, sizeof(usb_dir), "%s/usb0", sub);
    mkdir(usb_dir, 0755);
    snprintf(usb_pkg, sizeof(usb_pkg), "%s/external_test.pkg", usb_dir);
    pf = fopen(usb_pkg, "wb");
    CHECK(pf != NULL, "create usb pkg");
    if (pf) { fwrite("\x7f""CNT1234", 1, 8, pf); fclose(pf); }
    CHECK(fs_install_pkg(usb_pkg, err, sizeof(err)) == 1, "fs_install_pkg usb start");
    wait_job();
    CHECK(stat(usb_pkg, &st) == 0, "external usb pkg preserved after install");

    /* test settings & favorites */
    settings_init(root);
    char body[256];
    snprintf(body, sizeof(body), "{\"default_dir\":\"%s\",\"default_conns\":16,\"speed_limit\":5242880,\"keep_awake\":true,\"rest_on_done\":true,\"auto_extract\":true}", sub);
    CHECK(settings_update_json(body, err, sizeof(err)) == 1, "settings_update_json");
    settings_t *cfg = malloc(sizeof(*cfg));
    CHECK(cfg != NULL, "alloc cfg");
    if (cfg) {
        settings_get(cfg);
        CHECK(cfg->default_conns == 16 && cfg->speed_limit == 5242880 && cfg->rest_on_done == 1 && cfg->auto_extract == 1,
              "settings updated values");
        free(cfg);
    }
    int added = 0;
    CHECK(settings_toggle_favorite(sub, &added, err, sizeof(err)) == 1 && added == 1, "favorite added");
    CHECK(settings_toggle_favorite(sub, &added, err, sizeof(err)) == 1 && added == 0, "favorite removed");

    /* cleanup */
    fs_stop();
    const char *del_list[] = { sub };
    fs_delete(del_list, 1, err, sizeof(err));
    wait_job();
    fs_stop();
    char cfg_file[512];
    snprintf(cfg_file, sizeof(cfg_file), "%s/settings.json", root);
    unlink(cfg_file);
    rmdir(root);
}

int main(void)
{
    test_hash_vectors();
    test_resolver_parsers();
    test_fs_extract_and_hash();
    printf("test_features: %d checks, %d failures\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
