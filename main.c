#include <stdckdint.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <locale.h>

#ifdef _WIN32
#define NOMINMAX
#include <conio.h>
#include <io.h>
#include <fcntl.h>
#include <windows.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#endif

#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"

#define SEEK_STEP_SECONDS 5

typedef struct {
    char *path;
    char *label;
} track;

typedef struct {
    track *items;
    size_t len;
    size_t cap;
} track_vec;

typedef enum {
    KEY_NONE,
    KEY_SPACE,
    KEY_LEFT,
    KEY_RIGHT,
    KEY_UP,
    KEY_DOWN,
    KEY_SEEK_LEFT,
    KEY_SEEK_RIGHT,
    KEY_ENTER,
    KEY_QUIT
} key_event;

typedef struct {
    ma_engine engine;
    ma_sound sound;
    bool sound_ready;
    bool paused;

    track_vec queue;
    size_t index;
    size_t selected;
    size_t scroll;

    char prev_frame[65536];
    char prev_lines[256][2048];
    size_t prev_line_count;
} app;

#ifndef _WIN32
static struct termios g_old_term;
static bool g_term_is_raw;
#endif

static char *xstrdup(const char *s)
{
    size_t n = strlen(s);
    char *out = malloc(n + 1);
    if (!out) {
        return NULL;
    }
    memcpy(out, s, n + 1);
    return out;
}

static bool is_valid_utf8(const unsigned char *s)
{
    while (*s) {
        if (*s < 0x80) {
            s += 1;
            continue;
        }

        int need = 0;
        if ((*s & 0xE0) == 0xC0) {
            if (*s < 0xC2) {
                return false;
            }
            need = 1;
        } else if ((*s & 0xF0) == 0xE0) {
            need = 2;
        } else if ((*s & 0xF8) == 0xF0) {
            if (*s > 0xF4) {
                return false;
            }
            need = 3;
        } else {
            return false;
        }

        unsigned char first = *s;
        s += 1;
        for (int i = 0; i < need; ++i) {
            if ((s[i] & 0xC0) != 0x80) {
                return false;
            }
        }

        if (need == 2) {
            unsigned char b1 = s[0];
            if (first == 0xE0 && b1 < 0xA0) {
                return false;
            }
            if (first == 0xED && b1 >= 0xA0) {
                return false;
            }
        }
        if (need == 3) {
            unsigned char b1 = s[0];
            if (first == 0xF0 && b1 < 0x90) {
                return false;
            }
            if (first == 0xF4 && b1 >= 0x90) {
                return false;
            }
        }

        s += need;
    }
    return true;
}

static size_t utf8_char_len(unsigned char c)
{
    if ((c & 0x80) == 0x00) {
        return 1;
    }
    if ((c & 0xE0) == 0xC0) {
        return 2;
    }
    if ((c & 0xF0) == 0xE0) {
        return 3;
    }
    if ((c & 0xF8) == 0xF0) {
        return 4;
    }
    return 1;
}

static size_t utf8_decode_one(const unsigned char *s, uint32_t *cp)
{
    if (!s || s[0] == 0) {
        return 0;
    }

    if ((s[0] & 0x80) == 0) {
        *cp = s[0];
        return 1;
    }
    if ((s[0] & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
        *cp = ((uint32_t)(s[0] & 0x1F) << 6) | (uint32_t)(s[1] & 0x3F);
        return 2;
    }
    if ((s[0] & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        *cp = ((uint32_t)(s[0] & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) | (uint32_t)(s[2] & 0x3F);
        return 3;
    }
    if ((s[0] & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) {
        *cp = ((uint32_t)(s[0] & 0x07) << 18) | ((uint32_t)(s[1] & 0x3F) << 12) | ((uint32_t)(s[2] & 0x3F) << 6) | (uint32_t)(s[3] & 0x3F);
        return 4;
    }

    *cp = s[0];
    return 1;
}

static int utf8_cell_width(uint32_t cp)
{
    if (cp < 0x80) {
        return 1;
    }

    /* Practical approximation for CJK/Cyrillic-heavy names in terminal UIs. */
    return 2;
}

static void utf8_truncate_copy(char *dst, size_t dst_sz, const char *src, int max_chars)
{
    if (dst_sz == 0) {
        return;
    }

    size_t di = 0;
    int used = 0;
    const unsigned char *s = (const unsigned char *)src;

    while (*s != 0 && used < max_chars) {
        size_t n = utf8_char_len(*s);
        if (n == 0 || n > 4) {
            n = 1;
        }

        bool ok = true;
        for (size_t i = 1; i < n; ++i) {
            if (s[i] == 0 || (s[i] & 0xC0) != 0x80) {
                ok = false;
                break;
            }
        }

        if (!ok) {
            n = 1;
        }

        if (di + n >= dst_sz) {
            break;
        }

        for (size_t i = 0; i < n; ++i) {
            dst[di++] = (char)s[i];
        }

        s += n;
        used += 1;
    }

    dst[di] = '\0';
}

#ifdef _WIN32
static char *acp_to_utf8_dup(const char *s)
{
    int wneed = MultiByteToWideChar(CP_ACP, 0, s, -1, NULL, 0);
    if (wneed <= 0) {
        return NULL;
    }

    wchar_t *w = malloc((size_t)wneed * sizeof(*w));
    if (!w) {
        return NULL;
    }

    if (!MultiByteToWideChar(CP_ACP, 0, s, -1, w, wneed)) {
        free(w);
        return NULL;
    }

    int need = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (need <= 0) {
        free(w);
        return NULL;
    }

    char *out = malloc((size_t)need);
    if (!out) {
        free(w);
        return NULL;
    }

    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, need, NULL, NULL)) {
        free(w);
        free(out);
        return NULL;
    }

    free(w);
    return out;
}
#endif

static char *normalize_path_utf8_dup(const char *s)
{
    if (!s) {
        return NULL;
    }

    if (is_valid_utf8((const unsigned char *)s)) {
        return xstrdup(s);
    }

#ifdef _WIN32
    char *converted = acp_to_utf8_dup(s);
    if (converted) {
        return converted;
    }
#endif

    return xstrdup(s);
}

static const char *path_base_name(const char *path)
{
    const char *s1 = strrchr(path, '/');
    const char *s2 = strrchr(path, '\\');
    const char *base = s1;
    if (s2 && (!base || s2 > base)) {
        base = s2;
    }
    return base ? base + 1 : path;
}

static void trim_ascii(char *s)
{
    size_t n = strlen(s);
    while (n > 0 && (unsigned char)s[n - 1] <= ' ') {
        s[--n] = '\0';
    }

    size_t start = 0;
    while (s[start] != '\0' && (unsigned char)s[start] <= ' ') {
        start += 1;
    }

    if (start > 0) {
        memmove(s, s + start, strlen(s + start) + 1);
    }
}

static bool has_ext(const char *path, const char *ext)
{
    size_t pn = strlen(path);
    size_t en = strlen(ext);
    if (pn < en) {
        return false;
    }

    const char *tail = path + (pn - en);
    for (size_t i = 0; i < en; ++i) {
        char a = tail[i];
        char b = ext[i];
        if (a >= 'A' && a <= 'Z') {
            a = (char)(a + ('a' - 'A'));
        }
        if (b >= 'A' && b <= 'Z') {
            b = (char)(b + ('a' - 'A'));
        }
        if (a != b) {
            return false;
        }
    }

    return true;
}

static bool is_audio_file(const char *path)
{
    return has_ext(path, ".mp3") || has_ext(path, ".m4a") || has_ext(path, ".mp4") || has_ext(path, ".wav") || has_ext(path, ".flac") || has_ext(path, ".ogg");
}

static void file_stem_from_path(const char *path, char *out, size_t out_sz)
{
    const char *base = path_base_name(path);
    snprintf(out, out_sz, "%s", base);

    char *dot = strrchr(out, '.');
    if (dot && dot != out) {
        *dot = '\0';
    }
    trim_ascii(out);
}

static bool read_mp3_id3v1_label(const char *path, char *out, size_t out_sz)
{
    if (!has_ext(path, ".mp3")) {
        return false;
    }

    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }

    if (fseek(f, -128, SEEK_END) != 0) {
        fclose(f);
        return false;
    }

    unsigned char tag[128];
    if (fread(tag, 1, sizeof(tag), f) != sizeof(tag)) {
        fclose(f);
        return false;
    }
    fclose(f);

    if (!(tag[0] == 'T' && tag[1] == 'A' && tag[2] == 'G')) {
        return false;
    }

    char title[31] = {0};
    char artist[31] = {0};
    memcpy(title, &tag[3], 30);
    memcpy(artist, &tag[33], 30);
    trim_ascii(title);
    trim_ascii(artist);

    if (artist[0] != '\0' && title[0] != '\0') {
        snprintf(out, out_sz, "%s - %s", artist, title);
        return true;
    }
    if (title[0] != '\0') {
        snprintf(out, out_sz, "%s", title);
        return true;
    }
    return false;
}

static char *make_track_label(const char *path)
{
    char temp[512];
    if (!read_mp3_id3v1_label(path, temp, sizeof(temp))) {
        file_stem_from_path(path, temp, sizeof(temp));
    }
    return xstrdup(temp);
}

static bool vec_push(track_vec *v, const char *path)
{
    if (v->len == v->cap) {
        size_t new_cap = (v->cap == 0) ? 64 : v->cap * 2;
        track *new_items = realloc(v->items, new_cap * sizeof(*new_items));
        if (!new_items) {
            return false;
        }
        v->items = new_items;
        v->cap = new_cap;
    }

    track t = {0};
    t.path = normalize_path_utf8_dup(path);
    if (!t.path) {
        return false;
    }

    t.label = make_track_label(path);
    if (!t.label) {
        free(t.path);
        return false;
    }

    v->items[v->len++] = t;
    return true;
}

static void vec_free(track_vec *v)
{
    for (size_t i = 0; i < v->len; ++i) {
        free(v->items[i].path);
        free(v->items[i].label);
    }
    free(v->items);
    v->items = NULL;
    v->len = 0;
    v->cap = 0;
}

static bool path_is_abs(const char *p)
{
#ifdef _WIN32
    return (strlen(p) > 2 && p[1] == ':') || (p[0] == '\\' && p[1] == '\\');
#else
    return p[0] == '/';
#endif
}

static void path_dirname(const char *path, char *out, size_t out_sz)
{
    const char *base = path_base_name(path);
    size_t n = (size_t)(base - path);
    if (n == 0) {
        snprintf(out, out_sz, ".");
        return;
    }
    if (n >= out_sz) {
        n = out_sz - 1;
    }
    memcpy(out, path, n);
    out[n] = '\0';
}

static void path_join(char *out, size_t out_sz, const char *a, const char *b)
{
#ifdef _WIN32
    const char sep = '\\';
#else
    const char sep = '/';
#endif

    size_t an = strlen(a);
    bool need_sep = an > 0 && a[an - 1] != '/' && a[an - 1] != '\\';
    snprintf(out, out_sz, "%s%s%s", a, need_sep ? (char[2]){sep, '\0'} : "", b);
}

static bool parse_m3u(const char *path, track_vec *queue)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }

    char base[1024];
    path_dirname(path, base, sizeof(base));

    char line[4096];
    while (fgets(line, sizeof(line), f)) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r' || line[n - 1] == ' ' || line[n - 1] == '\t')) {
            line[--n] = '\0';
        }

        char *s = line;
        while (*s == ' ' || *s == '\t') {
            ++s;
        }

        if (*s == '\0' || *s == '#') {
            continue;
        }

        char full[4096];
        if (path_is_abs(s)) {
            snprintf(full, sizeof(full), "%s", s);
        } else {
            path_join(full, sizeof(full), base, s);
        }

        if (is_audio_file(full) && !vec_push(queue, full)) {
            fclose(f);
            return false;
        }
    }

    fclose(f);
    return true;
}

#ifndef _WIN32
static bool scan_dir_posix(const char *dir, track_vec *queue, int depth, int max_depth)
{
    if (depth > max_depth) {
        return true;
    }

    DIR *d = opendir(dir);
    if (!d) {
        return true;
    }

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }

        char full[4096];
        path_join(full, sizeof(full), dir, ent->d_name);

        struct stat st;
        if (stat(full, &st) != 0) {
            continue;
        }

        if (S_ISDIR(st.st_mode)) {
            if (!scan_dir_posix(full, queue, depth + 1, max_depth)) {
                closedir(d);
                return false;
            }
        } else if (S_ISREG(st.st_mode) && is_audio_file(full)) {
            if (!vec_push(queue, full)) {
                closedir(d);
                return false;
            }
        }
    }

    closedir(d);
    return true;
}
#else
static wchar_t *utf8_to_wide(const char *s)
{
    int need = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (need <= 0) {
        return NULL;
    }
    wchar_t *w = malloc((size_t)need * sizeof(*w));
    if (!w) {
        return NULL;
    }
    if (!MultiByteToWideChar(CP_UTF8, 0, s, -1, w, need)) {
        free(w);
        return NULL;
    }
    return w;
}

static char *wide_to_utf8(const wchar_t *w)
{
    int need = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (need <= 0) {
        return NULL;
    }
    char *s = malloc((size_t)need);
    if (!s) {
        return NULL;
    }
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, s, need, NULL, NULL)) {
        free(s);
        return NULL;
    }
    return s;
}

static bool scan_dir_win(const wchar_t *dir, track_vec *queue, int depth, int max_depth)
{
    if (depth > max_depth) {
        return true;
    }

    wchar_t pattern[4096];
    swprintf(pattern, sizeof(pattern) / sizeof(pattern[0]), L"%ls\\*", dir);

    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        return true;
    }

    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) {
            continue;
        }

        wchar_t child[4096];
        swprintf(child, sizeof(child) / sizeof(child[0]), L"%ls\\%ls", dir, fd.cFileName);

        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!scan_dir_win(child, queue, depth + 1, max_depth)) {
                FindClose(h);
                return false;
            }
            continue;
        }

        char *utf8 = wide_to_utf8(child);
        if (!utf8) {
            continue;
        }

        if (is_audio_file(utf8) && !vec_push(queue, utf8)) {
            free(utf8);
            FindClose(h);
            return false;
        }
        free(utf8);
    } while (FindNextFileW(h, &fd));

    FindClose(h);
    return true;
}
#endif

static bool scan_input(const char *arg, track_vec *queue)
{
    if (has_ext(arg, ".m3u") || has_ext(arg, ".m3u8")) {
        return parse_m3u(arg, queue);
    }

#ifdef _WIN32
    wchar_t *wpath = utf8_to_wide(arg);
    if (!wpath) {
        return false;
    }

    DWORD attr = GetFileAttributesW(wpath);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        free(wpath);
        return false;
    }

    bool ok = true;
    if (attr & FILE_ATTRIBUTE_DIRECTORY) {
        ok = scan_dir_win(wpath, queue, 0, 64);
    } else if (is_audio_file(arg)) {
        ok = vec_push(queue, arg);
    }

    free(wpath);
    return ok;
#else
    struct stat st;
    if (stat(arg, &st) != 0) {
        return false;
    }

    if (S_ISDIR(st.st_mode)) {
        return scan_dir_posix(arg, queue, 0, 64);
    }

    if (S_ISREG(st.st_mode) && is_audio_file(arg)) {
        return vec_push(queue, arg);
    }

    return true;
#endif
}

static void shuffle_queue(track_vec *v)
{
    if (v->len < 2) {
        return;
    }

    srand((unsigned)time(NULL));
    for (size_t i = v->len - 1; i > 0; --i) {
        size_t j = (size_t)(rand() % (int)(i + 1));
        track tmp = v->items[i];
        v->items[i] = v->items[j];
        v->items[j] = tmp;
    }
}

static bool load_track(app *a, size_t idx)
{
    if (idx >= a->queue.len) {
        return false;
    }

    if (a->sound_ready) {
        ma_sound_uninit(&a->sound);
        a->sound_ready = false;
    }

#ifdef _WIN32
    wchar_t *wpath = utf8_to_wide(a->queue.items[idx].path);
    ma_result r = MA_ERROR;
    if (wpath) {
        r = ma_sound_init_from_file_w(&a->engine, wpath, MA_SOUND_FLAG_STREAM, NULL, NULL, &a->sound);
        free(wpath);
    }
#else
    ma_result r = ma_sound_init_from_file(&a->engine, a->queue.items[idx].path, MA_SOUND_FLAG_STREAM, NULL, NULL, &a->sound);
#endif
    if (r != MA_SUCCESS) {
        return false;
    }

    a->index = idx;
    a->selected = idx;
    a->sound_ready = true;
    a->paused = false;
    ma_sound_start(&a->sound);
    return true;
}

static void next_track(app *a, int dir)
{
    if (a->queue.len == 0) {
        return;
    }

    size_t tries = 0;
    size_t idx = a->index;

    do {
        idx = (size_t)((idx + a->queue.len + dir) % a->queue.len);
        if (load_track(a, idx)) {
            return;
        }
        tries += 1;
    } while (tries < a->queue.len);
}

static void toggle_pause(app *a)
{
    if (!a->sound_ready) {
        return;
    }

    if (a->paused) {
        ma_sound_start(&a->sound);
        a->paused = false;
    } else {
        ma_sound_stop(&a->sound);
        a->paused = true;
    }
}

static void seek_seconds(app *a, int delta)
{
    if (!a->sound_ready) {
        return;
    }

    ma_uint64 cur = 0;
    if (ma_sound_get_cursor_in_pcm_frames(&a->sound, &cur) != MA_SUCCESS) {
        return;
    }

    ma_uint32 sample_rate = ma_engine_get_sample_rate(&a->engine);

    int64_t target = (int64_t)cur + (int64_t)sample_rate * delta;

    if (target < 0) {
        target = 0;
    }

    ma_uint64 len = 0;
    if (ma_sound_get_length_in_pcm_frames(&a->sound, &len) == MA_SUCCESS && (ma_uint64)target > len) {
        target = (int64_t)len;
    }

    ma_sound_seek_to_pcm_frame(&a->sound, (ma_uint64)target);
}

static int term_width(void)
{
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO info;
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!GetConsoleScreenBufferInfo(h, &info)) {
        return 80;
    }
    return (int)(info.srWindow.Right - info.srWindow.Left + 1);
#else
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0 || ws.ws_col <= 0) {
        return 80;
    }
    return ws.ws_col;
#endif
}

static int term_height(void)
{
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO info;
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!GetConsoleScreenBufferInfo(h, &info)) {
        return 24;
    }
    return (int)(info.srWindow.Bottom - info.srWindow.Top + 1);
#else
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0 || ws.ws_row <= 0) {
        return 24;
    }
    return ws.ws_row;
#endif
}

static void format_mmss(char *out, size_t out_sz, uint64_t sec)
{
    uint64_t mm = sec / 60;
    uint64_t ss = sec % 60;
    if (mm > 9999) {
        mm = 9999;
    }
    snprintf(out, out_sz, "%02llu:%02llu", (unsigned long long)mm, (unsigned long long)ss);
}

static void make_fit_line(char *out, size_t out_sz, const char *text, int width)
{
    if (width < 1) {
        width = 1;
    }

    char temp[2048];
    utf8_truncate_copy(temp, sizeof(temp), text, width);

    size_t di = 0;
    int cols = 0;
    const unsigned char *s = (const unsigned char *)text;
    while (*s != 0 && di + 1 < out_sz) {
        uint32_t cp = 0;
        size_t n = utf8_decode_one(s, &cp);
        if (n == 0) {
            break;
        }

        int cw = utf8_cell_width(cp);
        if (cols + cw > width) {
            break;
        }
        if (di + n >= out_sz) {
            break;
        }

        for (size_t i = 0; i < n; ++i) {
            out[di++] = (char)s[i];
        }
        s += n;
        cols += cw;
    }

    while (cols < width && di + 1 < out_sz) {
        out[di++] = ' ';
        cols += 1;
    }
    out[di] = '\0';
}

#ifdef _WIN32
static void console_write_utf8(const char *text)
{
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h == INVALID_HANDLE_VALUE || !text) {
        return;
    }

    int wneed = MultiByteToWideChar(CP_UTF8, 0, text, -1, NULL, 0);
    if (wneed <= 0) {
        fputs(text, stdout);
        return;
    }

    wchar_t *w = malloc((size_t)wneed * sizeof(*w));
    if (!w) {
        fputs(text, stdout);
        return;
    }

    if (!MultiByteToWideChar(CP_UTF8, 0, text, -1, w, wneed)) {
        free(w);
        fputs(text, stdout);
        return;
    }

    DWORD written = 0;
    WriteConsoleW(h, w, (DWORD)(wneed - 1), &written, NULL);
    free(w);
}
#endif

static void out_utf8(const char *text)
{
#ifdef _WIN32
    console_write_utf8(text);
#else
    fputs(text, stdout);
#endif
}

static void ensure_selection_visible(app *a, int visible_rows)
{
    if (visible_rows <= 0) {
        a->scroll = 0;
        return;
    }

    if (a->selected < a->scroll) {
        a->scroll = a->selected;
    }
    if (a->selected >= a->scroll + (size_t)visible_rows) {
        a->scroll = a->selected - (size_t)visible_rows + 1;
    }
}

static void draw_ui(app *a)
{
    int w = term_width();
    int h = term_height();
    if (w < 40) {
        w = 40;
    }
    if (h < 10) {
        h = 10;
    }

    /* Keep one column free to avoid terminal auto-wrap artifacts. */
    int render_w = w - 1;
    if (render_w < 20) {
        render_w = 20;
    }

    ma_uint64 cur = 0;
    ma_uint64 len = 0;
    double ratio = 0.0;
    if (a->sound_ready) {
        ma_sound_get_cursor_in_pcm_frames(&a->sound, &cur);
        ma_sound_get_length_in_pcm_frames(&a->sound, &len);
        if (len > 0) {
            ratio = (double)cur / (double)len;
            if (ratio < 0.0) {
                ratio = 0.0;
            }
            if (ratio > 1.0) {
                ratio = 1.0;
            }
        }
    }

    uint32_t sample_rate = ma_engine_get_sample_rate(&a->engine);
    uint64_t cur_sec = (sample_rate > 0) ? (cur / sample_rate) : 0;
    uint64_t len_sec = (sample_rate > 0) ? (len / sample_rate) : 0;
    char t1[16], t2[16];
    format_mmss(t1, sizeof(t1), cur_sec);
    format_mmss(t2, sizeof(t2), len_sec);

    char right[96];
    snprintf(right, sizeof(right), " %6.2f%% %s/%s", ratio * 100.0, t1, t2);

    int bar_w = render_w - 2 - (int)strlen(right);
    if (bar_w < 8) {
        bar_w = 8;
    }

    size_t filled = 0;
    if (len > 0) {
        uintmax_t scaled = 0;
        if (!ckd_mul(&scaled, (uintmax_t)bar_w, (uintmax_t)cur)) {
            filled = (size_t)(scaled / len);
        }
    }
    if ((int)filled > bar_w) {
        filled = (size_t)bar_w;
    }

    int header_lines = 5;
    int playlist_rows = h - header_lines;
    if (playlist_rows < 1) {
        playlist_rows = 1;
    }
    ensure_selection_visible(a, playlist_rows);

    char lines[256][2048];
    size_t line_count = 0;
    char blank_line[2048];
    make_fit_line(blank_line, sizeof(blank_line), "", render_w);

    char raw[4096];
    snprintf(raw, sizeof(raw), "hackplayer v1.23.0");
    make_fit_line(lines[line_count], sizeof(lines[line_count]), raw, render_w);
    line_count += 1;

    snprintf(raw, sizeof(raw), "Now: %s", a->queue.len ? a->queue.items[a->index].label : "(no track)");
    make_fit_line(lines[line_count], sizeof(lines[line_count]), raw, render_w);
    line_count += 1;

    int pos = 0;
    raw[pos++] = '[';
    for (int i = 0; i < bar_w && pos < (int)sizeof(raw) - 2; ++i) {
        raw[pos++] = (i < (int)filled) ? '#' : '-';
    }
    raw[pos++] = ']';
    raw[pos] = '\0';
    strncat(raw, right, sizeof(raw) - strlen(raw) - 1);
    make_fit_line(lines[line_count], sizeof(lines[line_count]), raw, render_w);
    line_count += 1;

    make_fit_line(lines[line_count], sizeof(lines[line_count]), "Keys: up/down select  enter play  space pause  left/right prev/next  ,/. seek q quit", render_w);
    line_count += 1;

    make_fit_line(lines[line_count], sizeof(lines[line_count]), "Playlist:", render_w);
    line_count += 1;

    for (int row = 0; row < playlist_rows; ++row) {
        size_t i = a->scroll + (size_t)row;
        if (i >= a->queue.len) {
            memcpy(lines[line_count], blank_line, strlen(blank_line) + 1);
            line_count += 1;
            continue;
        }

        const char *sel = (i == a->selected) ? ">" : " ";
        const char *play = (a->sound_ready && i == a->index) ? "*" : " ";
        snprintf(raw, sizeof(raw), "%s%s %s", sel, play, a->queue.items[i].label);
        make_fit_line(lines[line_count], sizeof(lines[line_count]), raw, render_w);
        line_count += 1;
        if (line_count >= 256) {
            break;
        }
    }

    size_t max_lines = (line_count > a->prev_line_count) ? line_count : a->prev_line_count;
    for (size_t i = 0; i < max_lines; ++i) {
        const char *new_line = (i < line_count) ? lines[i] : blank_line;
        const char *old_line = (i < a->prev_line_count) ? a->prev_lines[i] : "";
        if (strcmp(new_line, old_line) != 0) {
            char esc[64];
            snprintf(esc, sizeof(esc), "\x1b[%zu;1H", i + 1);
            out_utf8(esc);
            out_utf8(new_line);
        }
    }

    if (line_count > 0) {
        char esc[64];
        snprintf(esc, sizeof(esc), "\x1b[%zu;1H", line_count);
        out_utf8(esc);
    }

    fflush(stdout);

    a->prev_line_count = line_count;
    for (size_t i = 0; i < line_count && i < 256; ++i) {
        size_t n = strlen(lines[i]);
        if (n >= sizeof(a->prev_lines[i])) {
            n = sizeof(a->prev_lines[i]) - 1;
        }
        memcpy(a->prev_lines[i], lines[i], n);
        a->prev_lines[i][n] = '\0';
    }
}

#ifndef _WIN32
static bool term_raw_enable(void)
{
    if (tcgetattr(STDIN_FILENO, &g_old_term) != 0) {
        return false;
    }

    struct termios t = g_old_term;
    t.c_lflag &= (tcflag_t) ~(ICANON | ECHO);
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &t) != 0) {
        return false;
    }

    int fl = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (fl >= 0) {
        fcntl(STDIN_FILENO, F_SETFL, fl | O_NONBLOCK);
    }

    g_term_is_raw = true;
    return true;
}

static void term_raw_disable(void)
{
    if (g_term_is_raw) {
        tcsetattr(STDIN_FILENO, TCSANOW, &g_old_term);
        g_term_is_raw = false;
    }
}
#endif

static bool terminal_setup(void)
{
#ifdef _WIN32
    HANDLE hout = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    if (GetConsoleMode(hout, &mode)) {
        mode |= ENABLE_VIRTUAL_TERMINAL_PROCESSING;
        mode |= DISABLE_NEWLINE_AUTO_RETURN;
        SetConsoleMode(hout, mode);
    }
    return true;
#else
    return term_raw_enable();
#endif
}

static void terminal_teardown(void)
{
#ifndef _WIN32
    term_raw_disable();
#endif
    out_utf8("\x1b[0m\x1b[?25h\x1b[?1049l\n");
    fflush(stdout);
}

static key_event poll_key(void)
{
#ifdef _WIN32
    if (!_kbhit()) {
        return KEY_NONE;
    }

    int c = _getch();
    if (c == 'q' || c == 'Q' || c == 27) {
        return KEY_QUIT;
    }
    if (c == ' ') {
        return KEY_SPACE;
    }
    if (c == 13) {
        return KEY_ENTER;
    }
    if (c == ',') {
        return KEY_SEEK_LEFT;
    }
    if (c == '.') {
        return KEY_SEEK_RIGHT;
    }

    if (c == 0 || c == 224) {
        c = _getch();
        if (c == 72) {
            return KEY_UP;
        }
        if (c == 80) {
            return KEY_DOWN;
        }
        if (c == 75) {
            return KEY_LEFT;
        }
        if (c == 77) {
            return KEY_RIGHT;
        }
    }

    return KEY_NONE;
#else
    char c = 0;
    ssize_t n = read(STDIN_FILENO, &c, 1);
    if (n <= 0) {
        return KEY_NONE;
    }

    if (c == 'q' || c == 'Q') {
        return KEY_QUIT;
    }
    if (c == ' ') {
        return KEY_SPACE;
    }
    if (c == '\n' || c == '\r') {
        return KEY_ENTER;
    }
    if (c == ',') {
        return KEY_SEEK_LEFT;
    }
    if (c == '.') {
        return KEY_SEEK_RIGHT;
    }
    if (c == 27) {
        char seq[2] = {0};
        if (read(STDIN_FILENO, &seq[0], 1) <= 0) {
            return KEY_QUIT;
        }
        if (read(STDIN_FILENO, &seq[1], 1) <= 0) {
            return KEY_QUIT;
        }

        if (seq[0] == '[' && seq[1] == 'A') {
            return KEY_UP;
        }
        if (seq[0] == '[' && seq[1] == 'B') {
            return KEY_DOWN;
        }
        if (seq[0] == '[' && seq[1] == 'D') {
            return KEY_LEFT;
        }
        if (seq[0] == '[' && seq[1] == 'C') {
            return KEY_RIGHT;
        }
        return KEY_NONE;
    }

    return KEY_NONE;
#endif
}

static void tiny_sleep_100ms(void)
{
#ifdef _WIN32
    Sleep(100);
#else
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 100000000L};
    nanosleep(&ts, NULL);
#endif
}

static void usage(const char *argv0)
{
    fprintf(stderr, "usage: %s [--shuffle|-r] <file|dir|playlist.m3u> [...more]\n", argv0);
}

int main(int argc, char **argv)
{
    setlocale(LC_ALL, "");

    if (argc < 2) {
        usage(argv[0]);
        return 1;
    }

    app a = {0};
    bool shuffle = false;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--shuffle") == 0 || strcmp(argv[i], "-r") == 0) {
            shuffle = true;
            continue;
        }

        if (!scan_input(argv[i], &a.queue)) {
            fprintf(stderr, "warning: could not scan '%s'\n", argv[i]);
        }
    }

    if (a.queue.len == 0) {
        fprintf(stderr, "no audio files found\n");
        vec_free(&a.queue);
        return 1;
    }

    if (shuffle) {
        shuffle_queue(&a.queue);
    }

    a.selected = 0;
    a.scroll = 0;

    ma_engine_config cfg = ma_engine_config_init();
    if (ma_engine_init(&cfg, &a.engine) != MA_SUCCESS) {
        fprintf(stderr, "audio engine init failed\n");
        vec_free(&a.queue);
        return 1;
    }

    if (!terminal_setup()) {
        fprintf(stderr, "terminal init failed\n");
        ma_engine_uninit(&a.engine);
        vec_free(&a.queue);
        return 1;
    }

    out_utf8("\x1b[?1049h\x1b[?25l\x1b[2J\x1b[H");
    a.prev_frame[0] = '\0';
    a.prev_line_count = 0;

    if (!load_track(&a, 0)) {
        next_track(&a, +1);
    }

    while (1) {
        draw_ui(&a);

        key_event k = poll_key();
        if (k == KEY_QUIT) {
            break;
        }
        if (k == KEY_SPACE) {
            toggle_pause(&a);
        } else if (k == KEY_LEFT) {
            next_track(&a, -1);
        } else if (k == KEY_RIGHT) {
            next_track(&a, 1);
        } else if (k == KEY_UP) {
            if (a.selected > 0) {
                a.selected -= 1;
            }
        } else if (k == KEY_DOWN) {
            if (a.selected + 1 < a.queue.len) {
                a.selected += 1;
            }
        } else if (k == KEY_SEEK_RIGHT) {
            seek_seconds(&a, SEEK_STEP_SECONDS);
        } else if (k == KEY_SEEK_LEFT) {
            seek_seconds(&a, -SEEK_STEP_SECONDS);
        } else if (k == KEY_ENTER) {
            load_track(&a, a.selected);
        }

        if (a.sound_ready && !a.paused && !ma_sound_is_playing(&a.sound)) {
            next_track(&a, +1);
        }

        tiny_sleep_100ms();
    }

    terminal_teardown();

    if (a.sound_ready) {
        ma_sound_uninit(&a.sound);
    }
    ma_engine_uninit(&a.engine);
    vec_free(&a.queue);
    return 0;
}
