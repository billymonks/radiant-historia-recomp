/* The launcher's ROM: the file dialog, the check that it is Radiant Historia (USA), and the copy
 * in the app's folder (%LOCALAPPDATA%\RadiantHistoria). */
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L /* popen, execv */
#include <sys/stat.h>
#include <unistd.h>
#endif
#include "frontend.h"

#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commdlg.h>
#endif

/* ---- SHA-1 (FIPS 180-1) ---- */

typedef struct {
    u32 h[5];
    u64 len;
    u8 buf[64];
    u32 used;
} Sha1;

#define ROL(x, n) (((x) << (n)) | ((x) >> (32 - (n))))

static void sha1_block(Sha1 *s, const u8 *p) {
    u32 w[80], a, b, c, d, e, t;
    int i;
    for (i = 0; i < 16; i++) w[i] = ((u32)p[i * 4] << 24) | ((u32)p[i * 4 + 1] << 16) | ((u32)p[i * 4 + 2] << 8) | p[i * 4 + 3];
    for (; i < 80; i++) w[i] = ROL(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4];
    for (i = 0; i < 80; i++) {
        u32 f, k;
        if (i < 20) f = (b & c) | (~b & d), k = 0x5A827999;
        else if (i < 40) f = b ^ c ^ d, k = 0x6ED9EBA1;
        else if (i < 60) f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDC;
        else f = b ^ c ^ d, k = 0xCA62C1D6;
        t = ROL(a, 5) + f + e + k + w[i];
        e = d, d = c, c = ROL(b, 30), b = a, a = t;
    }
    s->h[0] += a, s->h[1] += b, s->h[2] += c, s->h[3] += d, s->h[4] += e;
}

static void sha1_init(Sha1 *s) {
    static const u32 h0[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    memcpy(s->h, h0, sizeof(h0));
    s->len = 0;
    s->used = 0;
}

static void sha1_update(Sha1 *s, const u8 *p, size_t n) {
    s->len += n;
    if (s->used) {
        while (n && s->used < 64) s->buf[s->used++] = *p++, n--;
        if (s->used < 64) return;
        sha1_block(s, s->buf);
        s->used = 0;
    }
    for (; n >= 64; n -= 64, p += 64) sha1_block(s, p);
    memcpy(s->buf, p, n);
    s->used = (u32)n;
}

static void sha1_final(Sha1 *s, char hex[41]) {
    u64 bits = s->len * 8;
    u8 pad = 0x80, len[8];
    int i;
    sha1_update(s, &pad, 1);
    pad = 0;
    while (s->used != 56) sha1_update(s, &pad, 1);
    for (i = 0; i < 8; i++) len[i] = (u8)(bits >> (56 - 8 * i));
    sha1_update(s, len, 8);
    for (i = 0; i < 20; i++) sprintf(hex + i * 2, "%02x", (s->h[i / 4] >> (24 - 8 * (i % 4))) & 0xFF);
    hex[40] = '\0';
}

/* ---- The app's folder ---- */

#ifdef _WIN32
#define SEP "\\"
#else
#define SEP "/"
#endif
#define ROM_COPY_NAME "baserom.nds"

static BOOL MakeDir(const char *path) {
#ifdef _WIN32
    /* the process's code page is UTF-8 (rh_pc.manifest): the A functions take UTF-8 */
    return CreateDirectoryA(path, NULL) || GetLastError() == ERROR_ALREADY_EXISTS;
#else
    return mkdir(path, 0755) == 0 || access(path, F_OK) == 0;
#endif
}

const char *Frontend_UserDir(void) {
    static char dir[1024];
    static int state; /* 0 not looked, 1 there, -1 none */
    const char *base;
    if (state) return state > 0 ? dir : NULL;
    state = -1;
#ifdef _WIN32
    base = getenv("LOCALAPPDATA");
    if (base == NULL || base[0] == '\0') return NULL;
    snprintf(dir, sizeof(dir), "%s" SEP "RadiantHistoria", base);
#else
    base = getenv("XDG_DATA_HOME");
    if (base != NULL && base[0] != '\0') {
        snprintf(dir, sizeof(dir), "%s/RadiantHistoria", base);
    } else {
        char tmp[1024];
        base = getenv("HOME");
        if (base == NULL || base[0] == '\0') return NULL;
        snprintf(tmp, sizeof(tmp), "%s/.local", base);
        MakeDir(tmp);
        snprintf(tmp, sizeof(tmp), "%s/.local/share", base);
        MakeDir(tmp);
        snprintf(dir, sizeof(dir), "%s/.local/share/RadiantHistoria", base);
    }
#endif
    if (!MakeDir(dir)) return NULL;
    state = 1;
    return dir;
}

/* The ROM's copy in the app's folder, or NULL if there is no folder */
static const char *RomCopyPath(void) {
    static char path[1100];
    const char *dir = Frontend_UserDir();
    if (dir == NULL) return NULL;
    snprintf(path, sizeof(path), "%s" SEP ROM_COPY_NAME, dir);
    return path;
}

static BOOL SamePath(const char *a, const char *b) {
#ifdef _WIN32
    for (; *a && *b; a++, b++) {
        char x = *a == '/' ? '\\' : *a, y = *b == '/' ? '\\' : *b;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return FALSE;
    }
    return *a == *b;
#else
    return strcmp(a, b) == 0;
#endif
}

static BOOL ReplaceFile_(const char *from, const char *to) {
#ifdef _WIN32
    return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED) != 0;
#else
    return rename(from, to) == 0;
#endif
}

/* NAME in the app's folder; the first time, ./NAME (a build before kept it in the current
 * directory) copied there, the original left where it was. NULL if there is no folder. */
static const char *UserFile(const char *name, char *path, size_t n) {
    const char *dir = Frontend_UserDir();
    FILE *f;
    if (dir == NULL) return NULL;
    snprintf(path, n, "%s" SEP "%s", dir, name);
    f = fopen(path, "rb");
    if (f != NULL) {
        fclose(f);
    } else if ((f = fopen(name, "rb")) != NULL) {
        char buf[4096], part[1200];
        size_t got;
        BOOL ok;
        FILE *o;
        snprintf(part, sizeof(part), "%s.part", path);
        o = fopen(part, "wb");
        ok = o != NULL;
        while (ok && (got = fread(buf, 1, sizeof(buf), f)) > 0) ok = fwrite(buf, 1, got, o) == got;
        ok = ok && !ferror(f);
        if (o != NULL && fclose(o) != 0) ok = FALSE;
        fclose(f);
        if (!ok || !ReplaceFile_(part, path)) {
            remove(part);
            return NULL; /* not taken over: the old one stays in use */
        }
    }
    return path;
}

const char *Frontend_SettingsPath(void) {
    static char path[1100];
    return UserFile("rh_port.ini", path, sizeof(path));
}

const char *Frontend_SavePath(void) {
    static char path[1100];
    return UserFile("rh.sav", path, sizeof(path));
}

const char *Frontend_StatePath(void) {
    static char path[1100];
    return UserFile("rh.state", path, sizeof(path));
}

const char *Frontend_ScreenshotDir(void) {
    static char path[1100];
    const char *dir = Frontend_UserDir();
    if (dir == NULL) return NULL;
    snprintf(path, sizeof(path), "%s" SEP "screenshots", dir);
    return MakeDir(path) ? path : NULL;
}

/* ---- The check ---- */

/* The images the port knows, by the SHA-1 of the whole file: the USA cartridge, then the patched
 * ones it covers (game_data/variants.txt, which lists them by their program code instead). */
static const struct {
    const char *sha1, *what;
} kImages[] = {
    {"fa6d2b0e786ed196a911e9036e86d55027cf0fe2", "Radiant Historia (USA)"},
    {"5fb22563ee2b1f0f8b88458cb52c0efa6e3a7528", "Radiant Historia (USA), Spanish (Tales-Tra 1.1)"},
    {"bb3d0f3ff4cd28474df98322ebd33a099d9471fb",
     "Radiant Historia (USA), Spanish (Tales-Tra 1.1, antipiracy fix)"},
};

/* What kImages calls the file with that SHA-1, or NULL */
static const char *KnownImage(const char *hex) {
    size_t i;
    for (i = 0; i < sizeof(kImages) / sizeof(kImages[0]); i++)
        if (strcmp(kImages[i].sha1, hex) == 0) return kImages[i].what;
    return NULL;
}

static void SetMsg(FrontendMsg *m, const char *fmt, const char *arg) {
    m->fmt = fmt;
    snprintf(m->arg, sizeof(m->arg), "%s", arg);
}

void Frontend_MsgText(const FrontendMsg *m, char *out, size_t n) {
    snprintf(out, n, Frontend_Text(m->fmt != NULL ? m->fmt : ""), Frontend_Text(m->arg));
}

int Frontend_CheckRom(const char *path, BOOL full, FrontendMsg *msg) {
    static u8 chunk[1 << 20];
    u8 header[0x10];
    FILE *f;
    Sha1 s;
    char hex[41];
    size_t got;

    if (path == NULL || path[0] == '\0') {
        SetMsg(msg, "No ROM selected.", "");
        return FRONTEND_ROM_BAD;
    }
    f = fopen(path, "rb");
    if (f == NULL) {
        SetMsg(msg, "Cannot open the file.", "");
        return FRONTEND_ROM_BAD;
    }
    if (fread(header, 1, sizeof(header), f) != sizeof(header) || memcmp(header + 0x0C, "BRJE", 4) != 0) {
        fclose(f);
        SetMsg(msg, "Not Radiant Historia (USA): its game code is not BRJE.", "");
        return FRONTEND_ROM_BAD;
    }
    if (!full) {
        fclose(f);
        SetMsg(msg, "Radiant Historia (USA).", "");
        return FRONTEND_ROM_HEADER;
    }
    sha1_init(&s);
    sha1_update(&s, header, sizeof(header));
    while ((got = fread(chunk, 1, sizeof(chunk), f)) > 0) sha1_update(&s, chunk, got);
    fclose(f);
    sha1_final(&s, hex);
    if (KnownImage(hex) != NULL) {
        SetMsg(msg, "%s, verified.", KnownImage(hex));
        return FRONTEND_ROM_VERIFIED;
    }
    SetMsg(msg, "Radiant Historia (USA) by its header, but not the expected dump (SHA-1 %s). "
                "It may not run correctly.", hex);
    return FRONTEND_ROM_HEADER;
}

/* ---- The check and the copy, on a thread of their own ---- */

/* One read of the file: hashed, and written to the copy's .part beside it as it goes */
static struct {
    SDL_Thread *thread;
    BOOL active; /* started and not finished */
    char path[1024], copyTo[1100], part[1110];
    BOOL copy, copyOk;
    SDL_atomic_t done, cancel;
    volatile u64 pos, size;
    int result;
    FrontendMsg msg;
} sJob;

static int RomJobRun(void *unused) {
    static u8 chunk[1 << 20];
    u8 header[0x10];
    FILE *f, *o = NULL;
    Sha1 s;
    char hex[41];
    size_t got;
    (void)unused;
    sJob.result = FRONTEND_ROM_BAD;
    f = fopen(sJob.path, "rb");
    if (f == NULL) {
        SetMsg(&sJob.msg, "Cannot open the file.", "");
        goto out;
    }
    if (fseek(f, 0, SEEK_END) == 0) sJob.size = (u64)ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fread(header, 1, sizeof(header), f) != sizeof(header) || memcmp(header + 0x0C, "BRJE", 4) != 0) {
        SetMsg(&sJob.msg, "Not Radiant Historia (USA): its game code is not BRJE.", "");
        goto out;
    }
    if (sJob.copy) {
        o = fopen(sJob.part, "wb");
        sJob.copyOk = o != NULL && fwrite(header, 1, sizeof(header), o) == sizeof(header);
    }
    sha1_init(&s);
    sha1_update(&s, header, sizeof(header));
    sJob.pos = sizeof(header);
    while ((got = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        if (SDL_AtomicGet(&sJob.cancel)) goto out;
        sha1_update(&s, chunk, got);
        if (sJob.copyOk && fwrite(chunk, 1, got, o) != got) sJob.copyOk = FALSE;
        sJob.pos += got;
    }
    if (ferror(f)) {
        SetMsg(&sJob.msg, "The file could not be read to its end.", "");
        goto out;
    }
    sha1_final(&s, hex);
    if (KnownImage(hex) != NULL) {
        SetMsg(&sJob.msg, "%s, verified.", KnownImage(hex));
        sJob.result = FRONTEND_ROM_VERIFIED;
    } else {
        SetMsg(&sJob.msg, "Radiant Historia (USA) by its header, but not the expected dump (SHA-1 %s). "
                          "It may not run correctly.", hex);
        sJob.result = FRONTEND_ROM_HEADER;
    }
out:
    if (o != NULL && fclose(o) != 0) sJob.copyOk = FALSE;
    if (f != NULL) fclose(f);
    SDL_AtomicSet(&sJob.done, 1);
    return 0;
}

void Frontend_RomJobFinish(BOOL keep, char *use, size_t n) {
    if (!sJob.active) return;
    sJob.active = FALSE;
    if (!keep) SDL_AtomicSet(&sJob.cancel, 1);
    if (sJob.thread != NULL) SDL_WaitThread(sJob.thread, NULL);
    sJob.thread = NULL;
    if (use != NULL) snprintf(use, n, "%s", sJob.path);
    if (!sJob.copy) return;
    if (keep && sJob.copyOk && ReplaceFile_(sJob.part, sJob.copyTo)) {
        if (use != NULL) snprintf(use, n, "%s", sJob.copyTo);
        return;
    }
    remove(sJob.part);
}

void Frontend_RomJobStart(const char *path) {
    const char *copyTo = RomCopyPath();
    Frontend_RomJobFinish(FALSE, NULL, 0);
    memset(&sJob, 0, sizeof(sJob));
    snprintf(sJob.path, sizeof(sJob.path), "%s", path);
    /* the copy is made unless this is it */
    sJob.copy = copyTo != NULL && !SamePath(path, copyTo);
    if (sJob.copy) {
        snprintf(sJob.copyTo, sizeof(sJob.copyTo), "%s", copyTo);
        snprintf(sJob.part, sizeof(sJob.part), "%s.part", copyTo);
    }
    sJob.active = TRUE;
    sJob.thread = SDL_CreateThread(RomJobRun, "rom check", NULL);
    if (sJob.thread == NULL) RomJobRun(NULL); /* no thread: here, all at once */
}

int Frontend_RomJobPoll(float *progress, FrontendMsg *msg) {
    if (!sJob.active) return FRONTEND_ROM_BAD;
    if (!SDL_AtomicGet(&sJob.done)) {
        if (progress != NULL) *progress = sJob.size ? (float)((double)sJob.pos / (double)sJob.size) : 0.0f;
        return -1;
    }
    if (progress != NULL) *progress = 1.0f;
    if (msg != NULL) *msg = sJob.msg;
    return sJob.result;
}

/* ---- The file dialog ---- */

#ifdef _WIN32
static int Wide(const char *text, wchar_t *out, int n) {
    int len = MultiByteToWideChar(CP_UTF8, 0, text, -1, out, n);
    return len > 0 ? len : 1; /* with its NUL */
}

int Frontend_PickRomFile(char *out, size_t n) {
    wchar_t file[MAX_PATH * 4] = L"", filter[200] = L"", title[100] = L"";
    char text[80];
    int at = 0;
    OPENFILENAMEW ofn;
    memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = GetActiveWindow();
    snprintf(text, sizeof(text), "%s (*.nds)", Frontend_Text("Nintendo DS ROM"));
    at += Wide(text, filter + at, 80);
    at += Wide("*.nds", filter + at, 8);
    snprintf(text, sizeof(text), "%s (*.*)", Frontend_Text("All files"));
    at += Wide(text, filter + at, 80);
    Wide("*.*", filter + at, 8); /* a second NUL ends the list */
    Wide(Frontend_Text("Select your Radiant Historia (USA) ROM"), title, 100);
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = file;
    ofn.nMaxFile = (DWORD)(sizeof(file) / sizeof(file[0]));
    ofn.lpstrTitle = title;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return 0;
    /* UTF-8: the process's code page (rh_pc.manifest), so fopen takes it */
    if (WideCharToMultiByte(CP_UTF8, 0, file, -1, out, (int)n, NULL, NULL) == 0) return 0;
    return 1;
}
#else
static int RunPicker(const char *cmd, char *out, size_t n) {
    FILE *p = popen(cmd, "r");
    size_t len;
    if (p == NULL) return 0;
    if (fgets(out, (int)n, p) == NULL) out[0] = '\0';
    if (pclose(p) != 0) return out[0] != '\0' ? 1 : 0;
    len = strlen(out);
    while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r')) out[--len] = '\0';
    return len > 0;
}

int Frontend_PickRomFile(char *out, size_t n) {
    /* zenity (GNOME), then kdialog (KDE); -1: neither is there, the launcher asks for a path */
    const char *title = Frontend_Text("Select your Radiant Historia (USA) ROM"), *rom = Frontend_Text("Nintendo DS ROM");
    char cmd[400];
    if (system("command -v zenity >/dev/null 2>&1") == 0) {
        snprintf(cmd, sizeof(cmd), "zenity --file-selection --title='%s' --file-filter='%s | *.nds' --file-filter='%s | *' 2>/dev/null",
                 title, rom, Frontend_Text("All files"));
        return RunPicker(cmd, out, n);
    }
    if (system("command -v kdialog >/dev/null 2>&1") == 0) {
        snprintf(cmd, sizeof(cmd), "kdialog --title '%s' --getopenfilename . '*.nds|%s' 2>/dev/null", title, rom);
        return RunPicker(cmd, out, n);
    }
    return -1;
}
#endif

/* ---- Back to the launcher: the program started again ---- */

void Frontend_Relaunch(const char *configPath) {
#ifdef _WIN32
    wchar_t exe[MAX_PATH * 4], cmd[MAX_PATH * 10], cfgW[MAX_PATH * 4];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    if (GetModuleFileNameW(NULL, exe, MAX_PATH * 4) == 0) return;
    if (configPath != NULL && MultiByteToWideChar(CP_UTF8, 0, configPath, -1, cfgW, MAX_PATH * 4) > 0)
        _snwprintf(cmd, MAX_PATH * 10, L"\"%ls\" --config \"%ls\"", exe, cfgW);
    else
        _snwprintf(cmd, MAX_PATH * 10, L"\"%ls\"", exe);
    cmd[MAX_PATH * 10 - 1] = 0;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    if (CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
#else
    char *args[4];
    int k = 0;
    args[k++] = (char *)"rh_pc";
    if (configPath != NULL) {
        args[k++] = (char *)"--config";
        args[k++] = (char *)configPath;
    }
    args[k] = NULL;
    execv("/proc/self/exe", args);
#endif
}
