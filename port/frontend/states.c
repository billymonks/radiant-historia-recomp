/*
 * Save state files, in the app's folder (Frontend_StatesDir), each with a picture of the same name.
 *
 *   slot_01.state ... slot_10.state   the slots; F5 and F7 use the quick slot (state_slot)
 *   auto_000123_battle.state          autosaves, in the order they were made. Past
 *   auto_000124_area.state            autosave_max the oldest of the running ROM's are deleted.
 *
 * The quick save of older versions (rh.state) becomes slot 1.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <direct.h>
#include <windows.h>
#define SEP "\\"
#else
#include <dirent.h>
#include <unistd.h>
#define SEP "/"
#endif

#include "frontend.h"
#include "port/port.h"

static char sDir[1100];
static int sDirState; /* 0 not looked, 1 there, -1 none */

static BOOL MakeDir(const char *path) {
    struct stat st;
    if (stat(path, &st) == 0) return (st.st_mode & S_IFDIR) != 0;
#ifdef _WIN32
    return _mkdir(path) == 0;
#else
    return mkdir(path, 0755) == 0;
#endif
}

static BOOL Exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

void Frontend_SetStatesDir(const char *dir) {
    snprintf(sDir, sizeof(sDir), "%s", dir);
    sDirState = MakeDir(sDir) ? 1 : -1;
}

const char *Frontend_StatesDir(void) {
    const char *base, *old;
    char slot1[1200];
    if (sDirState) return sDirState > 0 ? sDir : NULL;
    sDirState = -1;
    base = Frontend_UserDir();
    if (base == NULL) return NULL;
    snprintf(sDir, sizeof(sDir), "%s" SEP "states", base);
    if (!MakeDir(sDir)) return NULL;
    sDirState = 1;
    /* the quick save state of a build before: slot 1, the quick slot by default */
    old = Frontend_StatePath();
    snprintf(slot1, sizeof(slot1), "%s" SEP "slot_01.state", sDir);
    if (old != NULL && Exists(old) && !Exists(slot1)) rename(old, slot1);
    return sDir;
}

BOOL Frontend_SlotPath(int slot, char *out, size_t n) {
    const char *dir = Frontend_StatesDir();
    if (dir == NULL || slot < 1 || slot > PORT_STATE_SLOTS) return FALSE;
    snprintf(out, n, "%s" SEP "slot_%02d.state", dir, slot);
    return TRUE;
}

void Frontend_ThumbPath(const char *statePath, char *out, size_t n) {
    size_t len = strlen(statePath);
    if (len > 6 && strcmp(statePath + len - 6, ".state") == 0) len -= 6;
    snprintf(out, n, "%.*s.png", (int)len, statePath);
}

/* An autosave's area name: the state's name with .txt */
static void AreaPath(const char *statePath, char *out, size_t n) {
    size_t len = strlen(statePath);
    if (len > 6 && strcmp(statePath + len - 6, ".state") == 0) len -= 6;
    snprintf(out, n, "%.*s.txt", (int)len, statePath);
}

void Frontend_AutosaveSetArea(const char *statePath, const char *area) {
    char path[1200];
    FILE *f;
    AreaPath(statePath, path, sizeof(path));
    if (area == NULL || area[0] == 0) {
        remove(path);
        return;
    }
    f = fopen(path, "wb");
    if (f == NULL) return;
    fputs(area, f);
    fclose(f);
}

static void ReadArea(const char *statePath, char *out, size_t n) {
    char path[1200];
    FILE *f;
    size_t got = 0, i;
    AreaPath(statePath, path, sizeof(path));
    out[0] = 0;
    f = fopen(path, "rb");
    if (f == NULL) return;
    got = fread(out, 1, n - 1, f);
    fclose(f);
    out[got] = 0;
    for (i = 0; i < got; i++)
        if ((unsigned char)out[i] < 32 || out[i] == 127) out[i] = 0; /* one line of UTF-8 */
}

long long Frontend_FileTime(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return (long long)st.st_mtime;
}

static unsigned sGameRom;

void Frontend_SetGameRom(unsigned rom) { sGameRom = rom; }

/* From the header's copy at the end of main RAM, in the state's memory block (rt/savestate.c) */
static unsigned ReadStateRom(const char *path) {
    unsigned char b[12], h[4];
    unsigned rom = 0;
    long pos = 8;
    FILE *f = fopen(path, "rb");
    if (f == NULL) return 0;
    while (fseek(f, pos, SEEK_SET) == 0 && fread(b, 1, 12, f) == 12) {
        unsigned len = b[8] | b[9] << 8 | b[10] << 16 | (unsigned)b[11] << 24;
        if (memcmp(b, "memory\0", 8) == 0) {
            pos += 12 + 0x3FFE00;
            if (len >= 0x400000 && fseek(f, pos + 0xC, SEEK_SET) == 0 && fread(h, 1, 4, f) == 4 &&
                memcmp(h, "BRJE", 4) == 0 && fseek(f, pos + 0x15E, SEEK_SET) == 0 && fread(h, 1, 2, f) == 2)
                rom = h[0] | h[1] << 8;
            break;
        }
        if (len > 0x4000000) break;
        pos += 12 + (long)len;
    }
    fclose(f);
    return rom;
}

unsigned Frontend_StateRom(const char *path) {
    static struct {
        char path[1100];
        long long time;
        unsigned rom;
    } seen[256]; /* the menu asks every frame */
    unsigned at = 0;
    const char *p;
    long long t = Frontend_FileTime(path);
    if (t == 0) return 0;
    for (p = path; *p; p++) at = at * 31 + (unsigned char)*p;
    at %= 256;
    if (seen[at].time != t || strcmp(seen[at].path, path) != 0) {
        snprintf(seen[at].path, sizeof(seen[at].path), "%s", path);
        seen[at].time = t;
        seen[at].rom = ReadStateRom(path);
    }
    return seen[at].rom;
}

const char *Frontend_OtherRom(const char *path) {
    unsigned rom = Frontend_StateRom(path);
    if (rom == 0 || sGameRom == 0 || rom == sGameRom) return NULL;
    return rom == 0x56A6 ? "English" : rom == 0x9D5E ? "Spanish" : "other";
}

void Frontend_DeleteState(const char *path) {
    char thumb[1200];
    size_t n;
    Frontend_ThumbPath(path, thumb, sizeof(thumb));
    remove(path);
    remove(thumb);
    AreaPath(path, thumb, sizeof(thumb));
    remove(thumb);
    Frontend_ThumbPath(path, thumb, sizeof(thumb));
    n = strlen(thumb); /* a build before's picture */
    if (n > 4) {
        memcpy(thumb + n - 4, ".bmp", 4);
        remove(thumb);
    }
}

static const char *const kReason[] = {"", "battle", "area"};

/* An autosave's file name: its number and reason, FALSE if it is not one */
static BOOL ParseAuto(const char *name, unsigned *seq, int *reason) {
    char why[16], rest[16];
    int r;
    if (sscanf(name, "auto_%u_%15[a-z]%15s", seq, why, rest) != 3 || strcmp(rest, ".state") != 0) return FALSE;
    for (r = 1; r < 3; r++)
        if (strcmp(why, kReason[r]) == 0) {
            *reason = r;
            return TRUE;
        }
    return FALSE;
}

static int CompareNewest(const void *a, const void *b) {
    unsigned x = ((const FrontendAutosave *)a)->seq, y = ((const FrontendAutosave *)b)->seq;
    return x < y ? 1 : x > y ? -1 : 0;
}

/* Every autosave there, newest first; n is how many there are (only max are kept in out) */
static int ListAll(FrontendAutosave *out, int max, unsigned *highest) {
    const char *dir = Frontend_StatesDir();
    int n = 0;
    *highest = 0;
    if (dir == NULL) return 0;
#ifdef _WIN32
    {
        char pattern[1200];
        WIN32_FIND_DATAA fd;
        HANDLE h;
        snprintf(pattern, sizeof(pattern), "%s" SEP "auto_*.state", dir);
        h = FindFirstFileA(pattern, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                unsigned seq;
                int reason;
                if (!ParseAuto(fd.cFileName, &seq, &reason)) continue;
                if (seq > *highest) *highest = seq;
                if (n < max) {
                    snprintf(out[n].path, sizeof(out[n].path), "%s" SEP "%s", dir, fd.cFileName);
                    out[n].seq = seq;
                    out[n].reason = reason;
                    out[n].time = Frontend_FileTime(out[n].path);
                    ReadArea(out[n].path, out[n].area, sizeof(out[n].area));
                }
                n++;
            } while (FindNextFileA(h, &fd));
            FindClose(h);
        }
    }
#else
    {
        DIR *d = opendir(dir);
        struct dirent *e;
        while (d != NULL && (e = readdir(d)) != NULL) {
            unsigned seq;
            int reason;
            if (!ParseAuto(e->d_name, &seq, &reason)) continue;
            if (seq > *highest) *highest = seq;
            if (n < max) {
                snprintf(out[n].path, sizeof(out[n].path), "%s" SEP "%s", dir, e->d_name);
                out[n].seq = seq;
                out[n].reason = reason;
                out[n].time = Frontend_FileTime(out[n].path);
                ReadArea(out[n].path, out[n].area, sizeof(out[n].area));
            }
            n++;
        }
        if (d != NULL) closedir(d);
    }
#endif
    if (n > max) n = max;
    qsort(out, (size_t)n, sizeof(*out), CompareNewest);
    return n;
}

#define LIST_MAX 512 /* more than autosave_max allows, in case the folder holds others' */

int Frontend_ListAutosaves(FrontendAutosave *out, int max) {
    static FrontendAutosave all[LIST_MAX];
    unsigned highest;
    int n = ListAll(all, LIST_MAX, &highest);
    if (n > max) n = max;
    memcpy(out, all, sizeof(*out) * (size_t)n);
    return n;
}

BOOL Frontend_AutosaveNextPath(int reason, char *out, size_t n) {
    static FrontendAutosave all[LIST_MAX];
    const char *dir = Frontend_StatesDir();
    unsigned highest;
    if (dir == NULL || reason < 1 || reason > 2) return FALSE;
    ListAll(all, LIST_MAX, &highest);
    snprintf(out, n, "%s" SEP "auto_%06u_%s.state", dir, highest + 1, kReason[reason]);
    return TRUE;
}

void Frontend_PruneAutosaves(int keep) {
    static FrontendAutosave all[LIST_MAX];
    unsigned highest;
    int n = ListAll(all, LIST_MAX, &highest), i;
    for (i = 0; i < n; i++)
        if (Frontend_OtherRom(all[i].path) == NULL && keep-- <= 0) Frontend_DeleteState(all[i].path);
}
