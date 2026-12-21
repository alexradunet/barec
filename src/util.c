/* Strings, files, hashes, JSON as Python writes it, and subprocesses. */
#include "barec.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <regex.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

volatile sig_atomic_t g_cancel = 0;

void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) {
        fputs("barec: out of memory\n", stderr);
        abort();
    }
    return p;
}

void *xrealloc(void *p, size_t n) {
    void *grown = realloc(p, n ? n : 1);
    if (!grown) {
        fputs("barec: out of memory\n", stderr);
        abort();
    }
    return grown;
}

void *xreallocarray(void *p, size_t n, size_t size) {
    if (size && n > SIZE_MAX / size) {
        fputs("barec: out of memory\n", stderr);
        abort();
    }
    return xrealloc(p, n * size);
}

char *xstrndup(const char *s, size_t n) {
    if (n == SIZE_MAX) {
        fputs("barec: out of memory\n", stderr);
        abort();
    }
    char *out = xmalloc(n + 1);
    memcpy(out, s, n);
    out[n] = 0;
    return out;
}

char *xstrdup(const char *s) {
    return xstrndup(s ? s : "", s ? strlen(s) : 0);
}

void sb_init(sb *b) {
    b->s = xmalloc(16);
    b->s[0] = 0;
    b->len = 0;
    b->cap = 16;
}

void sb_free(sb *b) {
    free(b->s);
    b->s = NULL;
    b->len = b->cap = 0;
}

void sb_add(sb *b, const char *data, size_t n) {
    if (!b->s) sb_init(b);
    if (b->len + n + 1 > b->cap) {
        while (b->len + n + 1 > b->cap) b->cap *= 2;
        b->s = xrealloc(b->s, b->cap);
    }
    if (n) memcpy(b->s + b->len, data, n);
    b->len += n;
    b->s[b->len] = 0;
}

void sb_adds(sb *b, const char *text) {
    if (text) sb_add(b, text, strlen(text));
}

void sb_addc(sb *b, char c) {
    sb_add(b, &c, 1);
}

__attribute__((format(printf, 1, 0))) char *vfmt(const char *format, va_list ap) {
    char small[256];
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(small, sizeof small, format, copy);
    va_end(copy);
    if (n < 0) return xstrdup("");
    if ((size_t)n < sizeof small) return xstrdup(small);
    char *out = xmalloc((size_t)n + 1);
    vsnprintf(out, (size_t)n + 1, format, ap);
    return out;
}

void sb_addf(sb *b, const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    char *text = vfmt(format, ap);
    va_end(ap);
    sb_adds(b, text);
    free(text);
}

char *fmt(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    char *text = vfmt(format, ap);
    va_end(ap);
    return text;
}

char *sb_take(sb *b) {
    if (!b->s) sb_init(b);
    char *out = b->s;
    b->s = NULL;
    b->len = b->cap = 0;
    return out;
}

void sl_take(strlist *l, char *s) {
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 8;
        l->v = xrealloc(l->v, l->cap * sizeof(char *));
    }
    l->v[l->n++] = s;
}

void sl_add(strlist *l, const char *s) {
    sl_take(l, xstrdup(s));
}

void sl_free(strlist *l) {
    for (size_t i = 0; i < l->n; i++) free(l->v[i]);
    free(l->v);
    l->v = NULL;
    l->n = l->cap = 0;
}

char *sl_join(const strlist *l, const char *sep) {
    sb b;
    sb_init(&b);
    for (size_t i = 0; i < l->n; i++) {
        if (i) sb_adds(&b, sep);
        sb_adds(&b, l->v[i]);
    }
    return sb_take(&b);
}

bool sl_has(const strlist *l, const char *s) {
    for (size_t i = 0; i < l->n; i++)
        if (!strcmp(l->v[i], s)) return true;
    return false;
}

static int cmp_str(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

void sl_sort(strlist *l) {
    if (l->n) qsort(l->v, l->n, sizeof(char *), cmp_str);
}

double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

double mono_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

void sleep_s(double seconds) {
    if (seconds <= 0) return;
    struct timespec ts = {(time_t)seconds, (long)((seconds - floor(seconds)) * 1e9)};
    nanosleep(&ts, NULL);
}

bool starts_with(const char *s, const char *prefix) {
    return s && strncmp(s, prefix, strlen(prefix)) == 0;
}

bool ends_with(const char *s, const char *suffix) {
    size_t a = s ? strlen(s) : 0, b = strlen(suffix);
    return a >= b && memcmp(s + a - b, suffix, b) == 0;
}

char *str_replace(const char *s, const char *what, const char *with) {
    sb b;
    sb_init(&b);
    size_t n = strlen(what);
    const char *at;
    while (n && (at = strstr(s, what))) {
        sb_add(&b, s, (size_t)(at - s));
        sb_adds(&b, with);
        s = at + n;
    }
    sb_adds(&b, s);
    return sb_take(&b);
}

char *str_strip(const char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1])) n--;
    return xstrndup(s, n);
}

char *str_lower(const char *s) {
    char *out = xstrdup(s);
    for (char *p = out; *p; p++) *p = (char)tolower((unsigned char)*p);
    return out;
}

const char *ci_find(const char *hay, const char *needle) {
    size_t n = strlen(needle);
    for (; *hay; hay++)
        if (strncasecmp(hay, needle, n) == 0) return hay;
    return NULL;
}

bool re_search(const char *pattern, const char *text) {
    regex_t re;
    if (regcomp(&re, pattern, REG_EXTENDED | REG_ICASE | REG_NOSUB)) return false;
    bool found = regexec(&re, text ? text : "", 0, NULL, 0) == 0;
    regfree(&re);
    return found;
}

static bool word_char(int c) {
    return isalnum(c) || c == '_';
}

bool has_word(const char *text, const char *word) {
    size_t n = strlen(word);
    for (const char *at = text; (at = ci_find(at, word)); at++)
        if ((at == text || !word_char((unsigned char)at[-1])) && !word_char((unsigned char)at[n])) return true;
    return false;
}

char *group_digits(long long n) {
    char raw[32];
    snprintf(raw, sizeof raw, "%lld", n < 0 ? -n : n);
    sb b;
    sb_init(&b);
    if (n < 0) sb_addc(&b, '-');
    size_t len = strlen(raw);
    for (size_t i = 0; i < len; i++) {
        if (i && (len - i) % 3 == 0) sb_addc(&b, ',');
        sb_addc(&b, raw[i]);
    }
    return sb_take(&b);
}

char *shell_quote(const char *s) {
    bool plain = *s != 0;
    for (const char *p = s; *p; p++)
        if (!isalnum((unsigned char)*p) && !strchr("@%+=:,./-_", *p)) plain = false;
    if (plain) return xstrdup(s);
    sb b;
    sb_init(&b);
    sb_addc(&b, '\'');
    for (const char *p = s; *p; p++) {
        if (*p == '\'') sb_adds(&b, "'\"'\"'");
        else sb_addc(&b, *p);
    }
    sb_addc(&b, '\'');
    return sb_take(&b);
}

/* ---- UTF-8 ----------------------------------------------------------------------------------------------------- */
size_t utf8_nlen(const char *s, size_t n) {
    size_t cols = 0;
    for (size_t i = 0; i < n; i++)
        if (((unsigned char)s[i] & 0xC0) != 0x80) cols++;
    return cols;
}

size_t utf8_len(const char *s) {
    return utf8_nlen(s, strlen(s));
}

size_t utf8_noffset(const char *s, size_t n, size_t chars) {
    size_t at = 0;
    while (at < n && chars) {
        at++;
        while (at < n && ((unsigned char)s[at] & 0xC0) == 0x80) at++;
        chars--;
    }
    return at;
}

size_t utf8_offset(const char *s, size_t chars) {
    return utf8_noffset(s, strlen(s), chars);
}

size_t utf8_wrap(const char *s, size_t n, size_t cols, size_t *consumed) {
    size_t fit = utf8_noffset(s, n, cols), cut = fit;
    if (!fit) fit = utf8_noffset(s, n, 1), cut = fit;
    if (fit < n && s[fit] != ' ')
        for (size_t i = fit; i > 0; i--)
            if (s[i - 1] == ' ') {
                cut = i - 1;
                break;
            }
    if (!cut) cut = fit;
    size_t at = cut;
    while (at < n && s[at] == ' ') at++;
    *consumed = at;
    return cut;
}

char *utf8_clip(const char *s, size_t chars) {
    return xstrndup(s, utf8_offset(s, chars));
}

/* The length of the well-formed UTF-8 sequence at p (at most avail bytes), and its code point; 0 if there is none. */
static size_t utf8_seq(const unsigned char *p, size_t avail, unsigned *cp) {
    size_t need = *p < 0x80 ? 1 : (*p & 0xE0) == 0xC0 ? 2 : (*p & 0xF0) == 0xE0 ? 3 : (*p & 0xF8) == 0xF0 ? 4 : 0;
    if (!need || need > avail) return 0;
    unsigned c = need == 1 ? *p : *p & (0x7Fu >> need);
    for (size_t i = 1; i < need; i++) {
        if ((p[i] & 0xC0) != 0x80) return 0;
        c = (c << 6) | (p[i] & 0x3Fu);
    }
    static const unsigned least[] = {0, 0, 0x80, 0x800, 0x10000};
    if (c < least[need] || (c >= 0xD800 && c <= 0xDFFF) || c > 0x10FFFF) return 0;
    *cp = c;
    return need;
}

char *utf8_clean(const char *data, size_t n) {
    sb b;
    sb_init(&b);
    const unsigned char *p = (const unsigned char *)data, *end = p + n;
    while (p < end) {
        unsigned cp;
        size_t len = utf8_seq(p, (size_t)(end - p), &cp);
        if (len && cp) {
            sb_add(&b, (const char *)p, len);
            p += len;
        } else {
            sb_adds(&b, "\xEF\xBF\xBD");
            p++;
        }
    }
    return sb_take(&b);
}

/* ---- SHA-256 and randomness ------------------------------------------------------------------------------------ */
static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98,
    0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8,
    0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
    0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
    0xc67178f2};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(uint32_t h[8], const unsigned char *p) {
    uint32_t w[64], s[8];
    for (size_t i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[4 * i] << 24) | ((uint32_t)p[4 * i + 1] << 16) | ((uint32_t)p[4 * i + 2] << 8)
               | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    memcpy(s, h, sizeof s);
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = s[7] + (ROR(s[4], 6) ^ ROR(s[4], 11) ^ ROR(s[4], 25)) + ((s[4] & s[5]) ^ (~s[4] & s[6]))
                      + K256[i] + w[i];
        uint32_t t2 = (ROR(s[0], 2) ^ ROR(s[0], 13) ^ ROR(s[0], 22)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
        memmove(s + 1, s, 7 * sizeof(uint32_t));
        s[4] += t1;
        s[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++) h[i] += s[i];
}

void sha256_hex(const void *data, size_t n, char out[65]) {
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    const unsigned char *p = data;
    size_t left = n;
    for (; left >= 64; left -= 64, p += 64) sha256_block(h, p);
    unsigned char tail[128] = {0};
    if (left) memcpy(tail, p, left);
    tail[left] = 0x80;
    size_t total = left < 56 ? 64 : 128;
    uint64_t bits = (uint64_t)n * 8;
    for (int i = 0; i < 8; i++) tail[total - 1 - (size_t)i] = (unsigned char)(bits >> (8 * i));
    sha256_block(h, tail);
    if (total == 128) sha256_block(h, tail + 64);
    for (size_t i = 0; i < 8; i++) snprintf(out + 8 * i, 9, "%08x", h[i]);
}

void random_hex(char *out, size_t hex_chars) {
    unsigned char raw[64] = {0};
    if (hex_chars > 2 * sizeof raw) hex_chars = 2 * sizeof raw;
    size_t need = (hex_chars + 1) / 2;
    int fd = open("/dev/urandom", O_RDONLY);
    size_t got = 0;
    if (fd >= 0) {
        ssize_t r = read(fd, raw, need);
        got = r > 0 ? (size_t)r : 0;
        close(fd);
    }
    for (size_t i = got; i < need; i++) raw[i] = (unsigned char)(rand() ^ (int)(now_s() * 1e6));
    for (size_t i = 0; i < hex_chars; i++) {
        unsigned v = i % 2 ? raw[i / 2] & 15u : raw[i / 2] >> 4;
        out[i] = "0123456789abcdef"[v];
    }
    out[hex_chars] = 0;
}

/* ---- files ----------------------------------------------------------------------------------------------------- */
char *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    sb b;
    sb_init(&b);
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) sb_add(&b, buf, n);
    bool failed = ferror(f);
    fclose(f);
    if (failed) {
        sb_free(&b);
        return NULL;
    }
    if (len) *len = b.len;
    return sb_take(&b);
}

int write_file(const char *path, const void *data, size_t n) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t wrote = n ? fwrite(data, 1, n, f) : 0;
    return (fclose(f) != 0 || wrote != n) ? -1 : 0;
}

static bool write_all(int fd, const void *data, size_t n) {
    for (const char *p = data; n;) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        p += w;
        n -= (size_t)w;
    }
    return true;
}

/* Replaces what path names, not the name: a link keeps pointing at the file, which keeps its mode. The data is on
   disk before the rename, so a crash leaves the old file or the new one, never an empty one. */
int write_file_atomic(const char *path, const void *data, size_t n) {
    char *target = real_path(path), *tmp = fmt("%s.%d.tmp", target, (int)getpid());
    struct stat st;
    bool had = stat(target, &st) == 0;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666), rc = -1;
    if (fd >= 0) {
        rc = write_all(fd, data, n) && (!had || fchmod(fd, st.st_mode & 07777) == 0) && fsync(fd) == 0 ? 0 : -1;
        if (close(fd) != 0) rc = -1;
    }
    if (rc == 0) rc = rename(tmp, target);
    int saved = errno;              /* the cause the caller reports, not the clean-up's */
    if (rc != 0) unlink(tmp);
    free(tmp);
    free(target);
    errno = saved;
    return rc;
}

int mkdir_p(const char *path, mode_t mode) {
    if (!*path) {
        errno = ENOENT;
        return -1;
    }
    char *copy = xstrdup(path);
    for (char *p = copy + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        mkdir(copy, 0777);
        *p = '/';
    }
    int rc = mkdir(copy, mode);
    free(copy);
    return rc == 0 || errno == EEXIST ? 0 : -1;
}

bool path_exists(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0;
}

bool is_dir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

bool is_file(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

double file_mtime(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return (double)st.st_mtime;
}

long long file_size(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 ? (long long)st.st_size : -1;
}

char *path_join(const char *a, const char *b) {
    if (*b == '/') return xstrdup(b);
    return ends_with(a, "/") ? fmt("%s%s", a, b) : fmt("%s/%s", a, b);
}

char *path_dir(const char *path) {
    const char *slash = strrchr(path, '/');
    if (!slash) return xstrdup(".");
    return slash == path ? xstrdup("/") : xstrndup(path, (size_t)(slash - path));
}

const char *path_base(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

char *real_path(const char *path) {
    char buf[PATH_MAX];
    return realpath(path, buf) ? xstrdup(buf) : xstrdup(path);
}

int list_dir(const char *path, strlist *names) {
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *e;
    while ((e = readdir(d)))
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) sl_add(names, e->d_name);
    closedir(d);
    sl_sort(names);
    return 0;
}

/* Links are removed, never followed: what they point to is not ours to delete. */
int rm_rf(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode)) return unlink(path);
    strlist names = {0};
    int rc = list_dir(path, &names);
    for (size_t i = 0; i < names.n; i++) {
        char *child = path_join(path, names.v[i]);
        if (rm_rf(child) != 0) rc = -1;
        free(child);
    }
    sl_free(&names);
    return rmdir(path) != 0 ? -1 : rc;
}

long long dir_bytes(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    if (!S_ISDIR(st.st_mode)) return S_ISREG(st.st_mode) ? (long long)st.st_size : 0;
    strlist names = {0};
    long long total = 0;
    list_dir(path, &names);
    for (size_t i = 0; i < names.n; i++) {
        char *child = path_join(path, names.v[i]);
        total += dir_bytes(child);
        free(child);
    }
    sl_free(&names);
    return total;
}

int copy_file(const char *from, const char *to) {
    size_t n;
    char *data = read_file(from, &n);
    if (!data) return -1;
    int rc = write_file(to, data, n);
    struct stat st;
    if (rc == 0 && stat(from, &st) == 0) chmod(to, st.st_mode & 0777);
    free(data);
    return rc;
}

static const char *env_nonempty(const char *name) {
    const char *v = getenv(name);
    return v && *v ? v : NULL;
}

const char *tmp_dir(void) {
    const char *dir = env_nonempty("TMPDIR");
    return dir ? dir : "/tmp";
}

const char *editor_command(const char *fallback) {
    const char *editor = env_nonempty("VISUAL");
    if (!editor) editor = env_nonempty("EDITOR");
    return editor ? editor : fallback;
}

char *which(const char *name) {
    if (strchr(name, '/')) return access(name, X_OK) == 0 ? xstrdup(name) : NULL;
    const char *path = getenv("PATH");
    if (!path) path = "/usr/local/bin:/usr/bin:/bin";
    while (*path) {
        size_t n = strcspn(path, ":");
        char *dir = xstrndup(path, n), *full = path_join(n ? dir : ".", name);
        free(dir);
        if (access(full, X_OK) == 0 && is_file(full)) return full;
        free(full);
        path += n;
        if (*path == ':') path++;
    }
    return NULL;
}

/* ---- JSON ------------------------------------------------------------------------------------------------------ */
static void dump_string(sb *b, const char *s, int flags) {
    sb_addc(b, '"');
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
        case '"': sb_adds(b, "\\\""); break;
        case '\\': sb_adds(b, "\\\\"); break;
        case '\n': sb_adds(b, "\\n"); break;
        case '\r': sb_adds(b, "\\r"); break;
        case '\t': sb_adds(b, "\\t"); break;
        case '\b': sb_adds(b, "\\b"); break;
        case '\f': sb_adds(b, "\\f"); break;
        default:
            if (*p < 0x20) {
                sb_addf(b, "\\u%04x", *p);
            } else if (*p >= 0x80 && (flags & JF_ASCII)) {
                unsigned cp = 0xFFFD;
                size_t len = utf8_seq(p, strnlen((const char *)p, 4), &cp);
                if (len) p += len - 1;
                if (cp >= 0x10000) {
                    cp -= 0x10000;
                    sb_addf(b, "\\u%04x\\u%04x", 0xD800 + (cp >> 10), 0xDC00 + (cp & 0x3FF));
                } else {
                    sb_addf(b, "\\u%04x", cp);
                }
            } else {
                sb_addc(b, (char)*p);
            }
        }
    }
    sb_addc(b, '"');
}

static void dump_number(sb *b, double d) {
    if (isnan(d) || isinf(d)) {
        sb_adds(b, "null");
    } else if (d == floor(d) && fabs(d) < 1e16) {
        sb_addf(b, "%lld", (long long)d);
    } else {
        char buf[40];
        for (int prec = 1; prec <= 17; prec++) {
            snprintf(buf, sizeof buf, "%.*g", prec, d);
            if (strtod(buf, NULL) == d) break;
        }
        sb_adds(b, buf);
    }
}

static void dump_value(sb *b, const cJSON *v, int flags, int depth) {
    if (!v || cJSON_IsNull(v) || cJSON_IsInvalid(v)) {
        sb_adds(b, "null");
    } else if (cJSON_IsBool(v)) {
        sb_adds(b, cJSON_IsTrue(v) ? "true" : "false");
    } else if (cJSON_IsNumber(v)) {
        dump_number(b, v->valuedouble);
    } else if (cJSON_IsString(v)) {
        if (v->valuestring) dump_string(b, v->valuestring, flags);
        else sb_adds(b, "\"\"");
    } else if (cJSON_IsRaw(v)) {
        sb_adds(b, v->valuestring);
    } else {
        bool object = cJSON_IsObject(v);
        if (!v->child) {
            sb_adds(b, object ? "{}" : "[]");
            return;
        }
        sb_addc(b, object ? '{' : '[');
        for (const cJSON *c = v->child; c; c = c->next) {
            if (c != v->child) sb_adds(b, (flags & (JF_INDENT | JF_TIGHT)) ? "," : ", ");
            if (flags & JF_INDENT) {
                sb_addc(b, '\n');
                for (int i = 0; i <= depth; i++) sb_addc(b, ' ');
            }
            if (object) {
                dump_string(b, c->string ? c->string : "", flags);
                sb_adds(b, (flags & JF_TIGHT) ? ":" : ": ");
            }
            dump_value(b, c, flags, depth + 1);
        }
        if (flags & JF_INDENT) {
            sb_addc(b, '\n');
            for (int i = 0; i < depth; i++) sb_addc(b, ' ');
        }
        sb_addc(b, object ? '}' : ']');
    }
}

char *json_dump(const cJSON *v, int flags) {
    sb b;
    sb_init(&b);
    dump_value(&b, v, flags, 0);
    return sb_take(&b);
}

cJSON *json_load_file(const char *path) {
    char *text = read_file(path, NULL);
    if (!text) return NULL;
    cJSON *v = cJSON_Parse(text);
    free(text);
    return v;
}

int json_save(const char *path, const cJSON *v, int flags) {
    sb b;
    sb_init(&b);
    dump_value(&b, v, flags, 0);
    sb_addc(&b, '\n');
    int rc = write_file_atomic(path, b.s, b.len);
    sb_free(&b);
    return rc;
}

const char *jstr(const cJSON *obj, const char *key) {
    const cJSON *v = cJSON_IsObject(obj) ? cJSON_GetObjectItemCaseSensitive(obj, key) : NULL;
    return v && cJSON_IsString(v) ? v->valuestring : NULL;
}

double jnum(const cJSON *obj, const char *key, double fallback) {
    const cJSON *v = cJSON_IsObject(obj) ? cJSON_GetObjectItemCaseSensitive(obj, key) : NULL;
    return v && cJSON_IsNumber(v) ? v->valuedouble : fallback;
}

bool jtruthy(const cJSON *v) {
    if (!v || cJSON_IsNull(v) || cJSON_IsFalse(v)) return false;
    if (cJSON_IsNumber(v)) return v->valuedouble != 0;
    if (cJSON_IsString(v)) return v->valuestring && v->valuestring[0];
    if (cJSON_IsArray(v) || cJSON_IsObject(v)) return v->child != NULL;
    return true;
}

cJSON *jobj(const cJSON *obj, const char *key) {
    return cJSON_IsObject(obj) ? cJSON_GetObjectItemCaseSensitive(obj, key) : NULL;
}

bool jget_truthy(const cJSON *obj, const char *key) {
    return jtruthy(jobj(obj, key));
}

void jset(cJSON *obj, const char *key, cJSON *value) {
    if (cJSON_GetObjectItemCaseSensitive(obj, key)) cJSON_ReplaceItemInObjectCaseSensitive(obj, key, value);
    else cJSON_AddItemToObject(obj, key, value);
}

void jset_str(cJSON *obj, const char *key, const char *value) {
    jset(obj, key, value ? cJSON_CreateString(value) : cJSON_CreateNull());
}

void jset_num(cJSON *obj, const char *key, double value) {
    jset(obj, key, cJSON_CreateNumber(value));
}

void jset_bool(cJSON *obj, const char *key, bool value) {
    jset(obj, key, cJSON_CreateBool(value));
}

/* ---- subprocesses ---------------------------------------------------------------------------------------------- */
static void drain(int *fd, sb *into) {
    char buf[65536];
    ssize_t n = read(*fd, buf, sizeof buf);
    if (n > 0) {
        if (into) sb_add(into, buf, (size_t)n);
    } else if (n == 0 || (errno != EINTR && errno != EAGAIN)) {
        close(*fd);
        *fd = -1;
    }
}

void close_from(int lowfd, int keep) {
    long top = sysconf(_SC_OPEN_MAX);
    if (top < 0 || top > 65536) top = 65536;   /* "unlimited" must not mean billions of calls */
    for (int fd = lowfd; fd < top; fd++)
        if (fd != keep) close(fd);
}

/* Everything between fork and exec uses only async-signal-safe calls, so the environment and the path are prepared by
   the parent. A close-on-exec pipe carries a failed chdir or exec back as an errno; on success it just closes. */
pid_t spawn_child(const char *file, char *const argv[], const spawn_opts *opts, int *stage) {
    static const spawn_opts none = SPAWN_OPTS;
    if (!opts) opts = &none;
    char *path = which(file);
    if (!path) {
        errno = ENOENT;
        if (stage) *stage = SPAWN_EXEC;
        return -1;
    }
    char *const *envp = opts->envp ? opts->envp : environ;
    int ep[2];
    if (pipe(ep) != 0 || fcntl(ep[0], F_SETFD, FD_CLOEXEC) != 0 || fcntl(ep[1], F_SETFD, FD_CLOEXEC) != 0) {
        free(path);
        return -1;
    }
    fflush(NULL);                                   /* buffered output must not be written twice */
    pid_t pid = fork();
    if (pid < 0) {
        int saved = errno;
        close(ep[0]);
        close(ep[1]);
        free(path);
        errno = saved;
        return -1;
    }
    if (pid == 0) {
        int failed[2] = {SPAWN_EXEC, 0};
        if (opts->new_group) setsid();              /* its own group: all of it can be killed, and Ctrl-C is ours */
        int in = opts->in == SPAWN_NULL ? open("/dev/null", O_RDONLY) : opts->in;
        if (in >= 0 && in != 0) dup2(in, 0);
        if (opts->out >= 0 && opts->out != 1) dup2(opts->out, 1);
        if (opts->err >= 0 && opts->err != 2) dup2(opts->err, 2);
        close_from(3, ep[1]);
        signal(SIGINT, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        if (opts->cwd && chdir(opts->cwd) != 0) {
            failed[0] = SPAWN_CHDIR;
        } else {
            execve(path, argv, envp);
        }
        failed[1] = errno;
        if (write(ep[1], failed, sizeof failed) < 0) {}
        _exit(failed[0] == SPAWN_CHDIR ? 126 : 127);
    }
    free(path);
    close(ep[1]);
    int failed[2];
    ssize_t n;
    while ((n = read(ep[0], failed, sizeof failed)) < 0 && errno == EINTR) {}
    close(ep[0]);
    if (n != (ssize_t)sizeof failed) return pid;
    int status;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (stage) *stage = failed[0];
    errno = failed[1];
    return -1;
}

int run_capture(char *const argv[], const run_opts *opts, sb *out, sb *err) {
    static const run_opts none;
    if (!opts) opts = &none;
    int po[2], pe[2];
    if (pipe(po) != 0) return -1;
    if (pipe(pe) != 0) {
        close(po[0]);
        close(po[1]);
        return -1;
    }
    spawn_opts so = SPAWN_OPTS;
    so.cwd = opts->cwd;
    so.new_group = opts->new_group;
    so.in = SPAWN_NULL;
    so.out = po[1];
    so.err = pe[1];
    pid_t pid = spawn_child(argv[0], argv, &so, NULL);
    close(po[1]);
    close(pe[1]);
    if (pid < 0) {
        close(po[0]);
        close(pe[0]);
        return -1;
    }
    int fds[2] = {po[0], pe[0]};
    double deadline = opts->timeout_s > 0 ? mono_s() + opts->timeout_s : 0;
    bool timed_out = false, cancelled = false;
    while (fds[0] >= 0 || fds[1] >= 0) {
        struct pollfd p[2];
        int n = 0, at_out = -1, at_err = -1;
        if (fds[0] >= 0) p[at_out = n++] = (struct pollfd){fds[0], POLLIN, 0};
        if (fds[1] >= 0) p[at_err = n++] = (struct pollfd){fds[1], POLLIN, 0};
        int wait_ms = 200;
        if (opts->cancellable && g_cancel) {
            timed_out = cancelled = true;
            break;
        }
        if (deadline) {
            double left = deadline - mono_s();
            if (left <= 0) {
                timed_out = true;
                break;
            }
            if (left * 1000 < wait_ms) wait_ms = (int)(left * 1000) + 1;
        }
        if (poll(p, (nfds_t)n, wait_ms) < 0 && errno != EINTR) break;
        if (at_out >= 0 && p[at_out].revents) drain(&fds[0], out);
        if (at_err >= 0 && p[at_err].revents) drain(&fds[1], err);
    }
    for (int i = 0; i < 2; i++)
        if (fds[i] >= 0) close(fds[i]);
    if (timed_out) kill(opts->new_group ? -pid : pid, SIGKILL);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (cancelled) return -3;
    if (timed_out) return -2;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
}
