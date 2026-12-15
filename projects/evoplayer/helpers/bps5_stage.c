/*
 * bps5_stage.c - root-side copier for the Web section's BrowserPS5 files.
 *
 * A PS5 payload, not part of the app. BrowserPS5's browser.elf reads its
 * engine from fixed /user/homebrew paths, and EVO's title may not write
 * there (EACCES, even with the sandbox open). So EVO copies what is missing
 * from /app0/assets/bps5 to STAGE (it may write /data), writes STAGE/list.txt
 * ("<o|s> <bytes> <absolute path>" per file) and sends this program to the
 * ELF loader; it runs as root, moves each file to its place and writes
 * STAGE/done.txt ("ok <copied> <failed>"). Built by tools/gen_bps5_stage.sh.
 *
 * o: BrowserPS5's own file, replaced. s: shared with other homebrew (Mesa's
 * libraries, certificates, fonts): written only when none is there.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define STAGE "/data/evoplayer/bps5/stage"
#define NO_UPDATES "/user/homebrew/browserps5-rn/data/no-updates"

static int mkdirs_for(const char *path)
{
    char p[1024];
    snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 1; *s; ++s) {
        if (*s != '/') continue;
        *s = 0;
        if (mkdir(p, 0777) != 0 && errno != EEXIST) {
            *s = '/';
            return -1;
        }
        *s = '/';
    }
    return 0;
}

static int copy_file(const char *from, const char *to)
{
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s.evo-tmp", to);
    if (mkdirs_for(to) != 0) return -1;
    if (rename(from, to) == 0) return 0; /* same filesystem: nothing to copy */
    FILE *in = fopen(from, "rb"); /* NOSONAR: single-user console staging dir */
    if (!in) return -1;
    FILE *out = fopen(tmp, "wb");
    if (!out) {
        fclose(in);
        return -1;
    }
    static unsigned char buf[1 << 20];
    size_t n;
    int bad = 0;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0)
        if (fwrite(buf, 1, n, out) != n) {
            bad = 1;
            break;
        }
    if (ferror(in)) bad = 1;
    fclose(in);
    if (fclose(out) != 0) bad = 1;
    if (bad || rename(tmp, to) != 0) {
        unlink(tmp);
        return -1;
    }
    unlink(from);
    return 0;
}

int main(void)
{
    FILE *log = fopen(STAGE "/stage-log.txt", "w");
    FILE *list = fopen(STAGE "/list.txt", "r");
    int copied = 0, failed = 0, kept = 0;
    if (list) {
        char line[1100];
        while (fgets(line, sizeof line, list)) {
            char mode = 0;
            long long size = 0;
            char path[1024];
            if (sscanf(line, "%c %lld %1023s", &mode, &size, path) != 3 || path[0] != '/') continue;
            struct stat st;
            if (mode == 's' && stat(path, &st) == 0) {
                ++kept;
                continue;
            }
            char from[1100];
            snprintf(from, sizeof from, "%s%s", STAGE, path);
            if (copy_file(from, path) == 0) {
                ++copied;
            } else {
                ++failed;
                if (log) fprintf(log, "failed %s: errno %d\n", path, errno);
            }
        }
        fclose(list);
    } else {
        failed = -1;
    }
    if (mkdirs_for(NO_UPDATES) == 0) {
        FILE *f = fopen(NO_UPDATES, "w");
        if (f) fclose(f);
    }
    if (log) {
        fprintf(log, "copied %d, kept %d, failed %d\n", copied, kept, failed);
        fclose(log);
    }
    FILE *done = fopen(STAGE "/done.tmp", "w");
    if (done) {
        fprintf(done, "ok %d %d\n", copied, failed);
        fclose(done);
        rename(STAGE "/done.tmp", STAGE "/done.txt");
    }
    return 0;
}
