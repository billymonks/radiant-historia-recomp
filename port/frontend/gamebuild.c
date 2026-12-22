/* Builds the game module from the player's ROM on a thread (RH_GAME_MODULE,
 * docs/build_from_rom.md): translates the code to C (port/translate) and compiles it with the
 * TinyCC in game_build/tcc, or the compiler RH_CC names. */
#include "frontend.h"

#ifdef RH_GAME_MODULE

#include <SDL.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RT_MODULE_HOST /* the program's side of rt_module.h */
#include "../rt/rt_module.h"
#include "../translate/translate.h"

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#define SEP "\\"
#define MODULE_NAME "rh_game.dll"
#define TCC_NAME "tcc.exe"
#else
#include <dirent.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#define SEP "/"
#define MODULE_NAME "rh_game.so"
#define TCC_NAME "tcc"
#endif

#define MAX_JOBS 32
#define MAX_ARGS 160

static BOOL FileExists(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (f != NULL) fclose(f);
    return f != NULL;
}

/* The release's game_build folder: beside the program, or RH_GAME_BUILD_DIR */
static const char *BuildDir(void)
{
    static char dir[1024];
    if (dir[0] == '\0') {
        const char *env = getenv("RH_GAME_BUILD_DIR");
        if (env != NULL && env[0] != '\0') {
            snprintf(dir, sizeof(dir), "%s", env);
        } else {
            char *base = SDL_GetBasePath(); /* ends with a separator */
            snprintf(dir, sizeof(dir), "%sgame_build", base != NULL ? base : "");
            SDL_free(base);
        }
    }
    return dir;
}

/* The first word of a file, such as a hash */
static BOOL FileWord(const char *path, char *out, size_t n)
{
    char word[128] = "";
    FILE *f = fopen(path, "r");
    BOOL ok = f != NULL && fscanf(f, "%127s", word) == 1;
    if (f != NULL) fclose(f);
    if (ok) snprintf(out, n, "%s", word);
    return ok;
}

BOOL Frontend_GameModulePath(const char *rom, char *out, size_t n, char *why, size_t wn)
{
    char hex[41], stamp[64] = "", path[1100];
    const char *user = Frontend_UserDir();
    if (user == NULL) {
        snprintf(why, wn, "%s", Frontend_Text("There is no folder to keep the game's translated code in."));
        return FALSE;
    }
    if (!rt_module_code_hash(rom, hex)) {
        snprintf(why, wn, Frontend_Text("The ROM cannot be read: %s"), rom);
        return FALSE;
    }
    /* the release's stamp: a module is made by, and for, one version of the translator and
     * the runtime's headers */
    snprintf(path, sizeof(path), "%s" SEP "stamp.txt", BuildDir());
    if (!FileWord(path, stamp, sizeof(stamp))) {
        snprintf(why, wn, Frontend_Text("The game_build folder that comes with this program is missing (%s). "
                                        "Unzip the release again, with all of its files."), BuildDir());
        return FALSE;
    }
    snprintf(out, n, "%s" SEP "game" SEP "%.16s-%.12s" SEP MODULE_NAME, user, hex, stamp);
    return TRUE;
}

BOOL Frontend_GameModuleReady(const char *modulePath) { return FileExists(modulePath); }

void Frontend_ErrorBox(const char *text)
{
    fprintf(stderr, "%s\n", text);
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Radiant Historia", text, NULL);
}

/* ---- Folders ---- */

static void MakeDirs(const char *path)
{
    char part[1200];
    size_t i, len = strlen(path);
    for (i = 1; i <= len && i < sizeof(part); i++) {
        if (i != len && path[i] != '/' && path[i] != '\\') continue;
        memcpy(part, path, i);
        part[i] = '\0';
#ifdef _WIN32
        _mkdir(part);
#else
        mkdir(part, 0755);
#endif
    }
}

/* The names in a folder (not "." and ".."), each to fn */
typedef void (*EntryFn)(const char *dir, const char *name, BOOL isDir, void *user);

static void ForEntries(const char *dir, EntryFn fn, void *user)
{
#ifdef _WIN32
    char pattern[1300];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    snprintf(pattern, sizeof(pattern), "%s\\*", dir);
    h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (strcmp(fd.cFileName, ".") != 0 && strcmp(fd.cFileName, "..") != 0)
            fn(dir, fd.cFileName, (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0, user);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(dir);
    struct dirent *e;
    if (d == NULL) return;
    while ((e = readdir(d)) != NULL) {
        char path[1300];
        struct stat st;
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        fn(dir, e->d_name, lstat(path, &st) == 0 && S_ISDIR(st.st_mode), user);
    }
    closedir(d);
#endif
}

static void RemoveTree(const char *path);

static void RemoveEntry(const char *dir, const char *name, BOOL isDir, void *user)
{
    char path[1300];
    (void)user;
    snprintf(path, sizeof(path), "%s" SEP "%s", dir, name);
    if (isDir) RemoveTree(path);
    else remove(path);
}

static void RemoveTree(const char *path)
{
    ForEntries(path, RemoveEntry, NULL);
#ifdef _WIN32
    _rmdir(path);
#else
    rmdir(path);
#endif
}

static BOOL EndsWith(const char *s, const char *end)
{
    size_t a = strlen(s), b = strlen(end);
    return a >= b && strcmp(s + a - b, end) == 0;
}

/* ---- The build, on a thread of its own ---- */

static struct {
    SDL_Thread *thread;
    SDL_atomic_t done, cancel, permille;
    SDL_mutex *lock; /* text, msg, log, procs */
    char rom[1024], outDir[1100], module[1100];
    char text[200], msg[700];
    BOOL ok;
    FILE *log;
    int split; /* the bar's permille where the translation ends and the compiling starts */
#ifdef _WIN32
    HANDLE procs[MAX_JOBS];
#else
    pid_t procs[MAX_JOBS];
#endif
} sBuild;

static void BuildSay(int permille, const char *fmt, ...)
{
    va_list ap;
    SDL_AtomicSet(&sBuild.permille, permille);
    SDL_LockMutex(sBuild.lock);
    va_start(ap, fmt);
    vsnprintf(sBuild.text, sizeof(sBuild.text), Frontend_Text(fmt), ap);
    va_end(ap);
    SDL_UnlockMutex(sBuild.lock);
}

/* Why the build stopped (the first reason given stays) */
static void BuildFail(const char *fmt, ...)
{
    va_list ap;
    SDL_LockMutex(sBuild.lock);
    if (sBuild.msg[0] == '\0') {
        va_start(ap, fmt);
        vsnprintf(sBuild.msg, sizeof(sBuild.msg), Frontend_Text(fmt), ap);
        va_end(ap);
    }
    SDL_UnlockMutex(sBuild.lock);
}

static void BuildLog(const char *fmt, ...)
{
    va_list ap;
    SDL_LockMutex(sBuild.lock);
    if (sBuild.log != NULL) {
        va_start(ap, fmt);
        vfprintf(sBuild.log, fmt, ap);
        va_end(ap);
        fflush(sBuild.log);
    }
    SDL_UnlockMutex(sBuild.lock);
}

/* A command's output, kept whole for the log */
typedef struct {
    char *data;
    size_t len, cap;
} Output;

static void OutputAdd(Output *o, const char *buf, size_t n)
{
    if (o->len + n + 1 > o->cap) {
        size_t cap = (o->len + n + 1) * 2;
        char *data = (char *)realloc(o->data, cap);
        if (data == NULL) return;
        o->data = data;
        o->cap = cap;
    }
    memcpy(o->data + o->len, buf, n);
    o->len += n;
    o->data[o->len] = '\0';
}

/* Its last line that says something, for the reason a compiler stopped */
static void OutputLast(const Output *o, char *out, size_t n)
{
    size_t end = o->len, start;
    snprintf(out, n, "no message");
    while (end > 0 && (o->data[end - 1] == '\n' || o->data[end - 1] == '\r' || o->data[end - 1] == ' ')) end--;
    if (end == 0) return;
    start = end;
    while (start > 0 && o->data[start - 1] != '\n') start--;
    snprintf(out, n, "%.*s", (int)(end - start), o->data + start);
}

/* A command (argv, ended by NULL) run with no window, in job's slot: its exit code, or -1 if
 * it cannot start. Its output goes to the log, its last line to last. */
static int RunCommand(char **argv, int job, char *last, size_t lastSize)
{
    Output out = {NULL, 0, 0};
    char shown[4000] = "";
    size_t used = 0;
    int code = -1, i;
    for (i = 0; argv[i] != NULL && used + 1 < sizeof(shown); i++)
        used += (size_t)snprintf(shown + used, sizeof(shown) - used, "%s%s", i ? " " : "", argv[i]);
#ifdef _WIN32
    {
        size_t need = 1, at = 0;
        char *cmd, buf[4096];
        SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, TRUE};
        STARTUPINFOA si;
        PROCESS_INFORMATION pi;
        HANDLE rd = NULL, wr = NULL, nul;
        DWORD got, exitCode = 1;
        for (i = 0; argv[i] != NULL; i++) need += strlen(argv[i]) + 3;
        cmd = (char *)malloc(need);
        if (cmd == NULL) return -1;
        for (i = 0; argv[i] != NULL; i++) /* (no argument here has a quote in it, or ends with a backslash) */
            at += (size_t)snprintf(cmd + at, need - at, strchr(argv[i], ' ') != NULL ? "%s\"%s\"" : "%s%s", i ? " " : "", argv[i]);
        memset(&si, 0, sizeof(si));
        si.cb = sizeof(si);
        if (!CreatePipe(&rd, &wr, &sa, 0)) {
            free(cmd);
            return -1;
        }
        SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
        nul = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = si.hStdError = wr;
        si.hStdInput = nul;
        /* (the process's code page is UTF-8: rh_pc.manifest) */
        if (CreateProcessA(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
            CloseHandle(wr);
            wr = NULL;
            CloseHandle(pi.hThread);
            SDL_LockMutex(sBuild.lock);
            sBuild.procs[job] = pi.hProcess;
            SDL_UnlockMutex(sBuild.lock);
            while (ReadFile(rd, buf, sizeof(buf), &got, NULL) && got > 0) {
                OutputAdd(&out, buf, got);
                if (SDL_AtomicGet(&sBuild.cancel)) TerminateProcess(pi.hProcess, 1);
            }
            WaitForSingleObject(pi.hProcess, INFINITE);
            GetExitCodeProcess(pi.hProcess, &exitCode);
            SDL_LockMutex(sBuild.lock);
            sBuild.procs[job] = NULL;
            SDL_UnlockMutex(sBuild.lock);
            CloseHandle(pi.hProcess);
            code = (int)exitCode;
        }
        if (wr != NULL) CloseHandle(wr);
        CloseHandle(rd);
        if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
        free(cmd);
    }
#else
    {
        char buf[4096];
        int fd[2], status = 0;
        ssize_t got;
        pid_t pid;
        if (pipe(fd) != 0) return -1;
        pid = fork();
        if (pid < 0) {
            close(fd[0]);
            close(fd[1]);
            return -1;
        }
        if (pid == 0) {
            dup2(fd[1], 1);
            dup2(fd[1], 2);
            close(fd[0]);
            close(fd[1]);
            execvp(argv[0], argv);
            _exit(127);
        }
        close(fd[1]);
        SDL_LockMutex(sBuild.lock);
        sBuild.procs[job] = pid;
        SDL_UnlockMutex(sBuild.lock);
        while ((got = read(fd[0], buf, sizeof(buf))) > 0) {
            OutputAdd(&out, buf, (size_t)got);
            if (SDL_AtomicGet(&sBuild.cancel)) kill(pid, SIGTERM);
        }
        close(fd[0]);
        waitpid(pid, &status, 0);
        SDL_LockMutex(sBuild.lock);
        sBuild.procs[job] = 0;
        SDL_UnlockMutex(sBuild.lock);
        code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
        if (code == 127) code = -1;
    }
#endif
    BuildLog("$ %s\n%s\n", shown, out.data != NULL ? out.data : "");
    if (last != NULL) OutputLast(&out, last, lastSize);
    free(out.data);
    return code;
}

/* ---- The compiler ---- */

typedef struct {
    char *cc[16]; /* the compiler's command, in words */
    int ccWords;
    BOOL tcc;
    char ccText[1100], cdir[1200], inc[4][1300], incArg[4][1310];
    char **sources; /* full paths; the last is the release's rt_module.c */
    int count;
    SDL_atomic_t next, finished, failed;
} Compile;

/* The compiler: RH_CC if set (a command, such as "clang" or "python -m ziglang cc"), else
 * the release's TinyCC, else (not on Windows) the system's cc */
static BOOL CompilerFind(Compile *c)
{
    const char *env = getenv("RH_CC");
    char *p;
    if (env != NULL && env[0] != '\0') {
        snprintf(c->ccText, sizeof(c->ccText), "%s", env);
        for (p = strtok(c->ccText, " "); p != NULL && c->ccWords < 12; p = strtok(NULL, " ")) c->cc[c->ccWords++] = p;
        p = c->ccWords ? strrchr(c->cc[0], SEP[0]) : NULL;
        p = p != NULL ? p + 1 : c->ccWords ? c->cc[0] : "";
        c->tcc = strncmp(p, "tcc", 3) == 0 && (p[3] == '\0' || p[3] == '.');
        return c->ccWords > 0;
    }
    snprintf(c->ccText, sizeof(c->ccText), "%s" SEP "tcc" SEP TCC_NAME, BuildDir());
    c->cc[c->ccWords++] = c->ccText;
    c->tcc = TRUE;
    if (FileExists(c->ccText)) return TRUE;
#ifdef _WIN32
    BuildFail("This copy has no compiler (%s). Unzip the release again, with all of its files, or name a C compiler in RH_CC.",
              c->ccText);
    return FALSE;
#else
    snprintf(c->ccText, sizeof(c->ccText), "cc");
    c->tcc = FALSE;
    return TRUE;
#endif
}

static int CompileArgs(Compile *c, char **argv)
{
    int n = 0, i;
    for (i = 0; i < c->ccWords; i++) argv[n++] = c->cc[i];
    argv[n++] = "-w";
    argv[n++] = "-DNDEBUG";
    argv[n++] = "-DRT_GAME_MODULE";
    for (i = 0; i < 4; i++) argv[n++] = c->incArg[i];
    return n;
}

static void ObjectName(const Compile *c, int i, char *out, size_t n) { snprintf(out, n, "%s" SEP "o%03d.o", c->cdir, i); }

typedef struct {
    Compile *c;
    int job;
} Worker;

/* One of an optimising compiler's jobs: a file after another until none is left */
static int CompileJob(void *arg)
{
    Worker *w = (Worker *)arg;
    Compile *c = w->c;
    for (;;) {
        char *argv[MAX_ARGS], obj[1300], last[500];
        int i = SDL_AtomicAdd(&c->next, 1), n, done;
        if (i >= c->count || SDL_AtomicGet(&c->failed) || SDL_AtomicGet(&sBuild.cancel)) break;
        n = CompileArgs(c, argv);
        ObjectName(c, i, obj, sizeof(obj));
        argv[n++] = "-O2";
#ifndef _WIN32
        argv[n++] = "-fPIC";
#endif
        argv[n++] = "-c";
        argv[n++] = c->sources[i];
        argv[n++] = "-o";
        argv[n++] = obj;
        argv[n] = NULL;
        if (RunCommand(argv, w->job, last, sizeof(last)) != 0) {
            if (!SDL_AtomicGet(&sBuild.cancel)) BuildFail("The compiler stopped: %s", last);
            SDL_AtomicSet(&c->failed, 1);
            break;
        }
        done = SDL_AtomicAdd(&c->finished, 1) + 1;
        BuildSay(sBuild.split + (990 - sBuild.split) * done / (c->count + 1), "Compiling the game's code (%d of %d)", done,
                 c->count);
    }
    return 0;
}

/* The module from the translated C in cdir: FALSE with why in sBuild.msg */
static BOOL CompileAll(const char *cdir, const char *target)
{
    static Compile c; /* (one build at a time) */
    char path[1300], line[300], last[500], *argv[MAX_ARGS];
    char **objs = NULL;
    FILE *f;
    int n, i, cap = 0;
    BOOL ok = FALSE;
    memset(&c, 0, sizeof(c));
    if (!CompilerFind(&c)) return FALSE;
    snprintf(c.cdir, sizeof(c.cdir), "%s", cdir);
    snprintf(c.inc[0], sizeof(c.inc[0]), "%s" SEP "src" SEP "rt", BuildDir());
    snprintf(c.inc[1], sizeof(c.inc[1]), "%s" SEP "src" SEP "hw", BuildDir());
    snprintf(c.inc[2], sizeof(c.inc[2]), "%s" SEP "src" SEP "include", BuildDir());
    snprintf(c.inc[3], sizeof(c.inc[3]), "%s", cdir);
    for (i = 0; i < 4; i++) snprintf(c.incArg[i], sizeof(c.incArg[i]), "-I%s", c.inc[i]);
    snprintf(path, sizeof(path), "%s" SEP "sources.txt", cdir);
    f = fopen(path, "r");
    while (f != NULL && fscanf(f, "%299s", line) == 1) {
        if (c.count + 2 > cap) {
            cap = cap ? cap * 2 : 64;
            c.sources = (char **)realloc(c.sources, (size_t)cap * sizeof(char *));
        }
        c.sources[c.count] = (char *)malloc(strlen(cdir) + strlen(line) + 2);
        sprintf(c.sources[c.count++], "%s" SEP "%s", cdir, line);
    }
    if (f != NULL) fclose(f);
    if (c.count == 0) {
        BuildFail("The translation left no list of its files.");
        return FALSE;
    }
    snprintf(path, sizeof(path), "%s" SEP "rt_module.c", c.inc[0]);
    c.sources[c.count] = (char *)malloc(strlen(path) + 1);
    strcpy(c.sources[c.count++], path);
    BuildLog("compiler %s%s\n", c.cc[0], c.tcc ? " (TinyCC)" : "");
    BuildSay(sBuild.split, "Compiling the game's code");
    if (c.tcc) {
        /* all of it in one go: a second or two */
        n = CompileArgs(&c, argv);
        argv[n++] = "-shared";
        argv[n++] = "-o";
        argv[n++] = (char *)target;
        for (i = 0; i < c.count && n < MAX_ARGS - 1; i++) argv[n++] = c.sources[i];
        argv[n] = NULL;
        i = RunCommand(argv, 0, last, sizeof(last));
        if (i < 0) BuildFail("The compiler could not be started: %s", c.cc[0]);
        else if (i != 0) BuildFail("The compiler stopped: %s", last);
        ok = i == 0;
    } else {
        SDL_Thread *threads[MAX_JOBS];
        Worker workers[MAX_JOBS];
        int jobs = SDL_GetCPUCount();
        jobs = jobs < 1 ? 1 : jobs > MAX_JOBS ? MAX_JOBS : jobs;
        for (i = 0; i < jobs; i++) {
            workers[i].c = &c;
            workers[i].job = i;
            threads[i] = SDL_CreateThread(CompileJob, "game compile", &workers[i]);
        }
        for (i = 0; i < jobs; i++)
            if (threads[i] != NULL) SDL_WaitThread(threads[i], NULL);
        if (!SDL_AtomicGet(&c.failed) && SDL_AtomicGet(&c.finished) == c.count) {
            objs = (char **)calloc((size_t)c.count, sizeof(char *));
            n = 0;
            for (i = 0; i < c.ccWords; i++) argv[n++] = c.cc[i];
            argv[n++] = "-O2";
            argv[n++] = "-shared";
            argv[n++] = "-o";
            argv[n++] = (char *)target;
            for (i = 0; i < c.count && n < MAX_ARGS - 1; i++) {
                objs[i] = (char *)malloc(1300);
                ObjectName(&c, i, objs[i], 1300);
                argv[n++] = objs[i];
            }
            argv[n] = NULL;
            i = RunCommand(argv, 0, last, sizeof(last));
            if (i != 0) BuildFail("The linker stopped: %s", last);
            ok = i == 0;
            for (i = 0; i < c.count; i++) free(objs[i]);
            free(objs);
        } else if (!SDL_AtomicGet(&sBuild.cancel)) {
            BuildFail("The compiler could not be started: %s", c.cc[0]);
        }
    }
    for (i = 0; i < c.count; i++) free(c.sources[i]);
    free(c.sources);
    return ok;
}

/* ---- The whole build ---- */

static void TranslateProgress(void *user, int permille, const char *text)
{
    (void)user;
    BuildSay(10 + (sBuild.split - 10) * permille / 1000, "%s", Frontend_Text(text));
}

static void RemoveStray(const char *dir, const char *name, BOOL isDir, void *user)
{
    char path[1300];
    (void)user;
    /* what a linker leaves beside the module */
    if (isDir || !(EndsWith(name, ".def") || EndsWith(name, ".lib") || EndsWith(name, ".pdb") || EndsWith(name, ".exp"))) return;
    snprintf(path, sizeof(path), "%s" SEP "%s", dir, name);
    remove(path);
}

/* The modules of this ROM that older releases made (<code>-<release>) are of no more use */
static void RemoveOlder(const char *dir, const char *name, BOOL isDir, void *user)
{
    const char *mine = (const char *)user;
    char path[1400];
    if (!isDir || strcmp(name, mine) == 0 || strlen(mine) < 17 || mine[16] != '-' || strncmp(name, mine, 17) != 0) return;
    snprintf(path, sizeof(path), "%s" SEP "%s" SEP "manifest.txt", dir, name);
    if (!FileExists(path)) return;
    snprintf(path, sizeof(path), "%s" SEP "%s", dir, name);
    RemoveTree(path);
}

/* Two hex hashes, either case */
static BOOL SameHash(const char *a, const char *b)
{
    for (; *a != '\0' && *b != '\0'; a++, b++) {
        char x = *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a, y = *b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b;
        if (x != y) return FALSE;
    }
    return *a == *b;
}

/* data/variants.txt: the patched images the translator covers besides the USA dump, by their
 * program code. TRUE if `code` is one of them; `name` is what that block calls it. */
static BOOL VariantCode(const char *data, const char *code, char *name, size_t nn)
{
    char path[1200], line[300];
    FILE *f;
    BOOL mine = FALSE, found = FALSE;
    snprintf(path, sizeof(path), "%s" SEP "variants.txt", data);
    f = fopen(path, "r");
    if (f == NULL) return FALSE;
    while (fgets(line, sizeof(line), f) != NULL) {
        char key[16] = "", arg[200] = "", *rem = strchr(line, '#');
        size_t len;
        if (rem != NULL) *rem = '\0';
        if (sscanf(line, "%15s %199[^\r\n]", key, arg) < 1) continue;
        len = strlen(arg);
        while (len > 0 && (arg[len - 1] == ' ' || arg[len - 1] == '\t')) arg[--len] = '\0';
        if (strcmp(key, "code") == 0) {
            mine = SameHash(arg, code);
            found = found || mine;
        } else if (strcmp(key, "name") == 0 && mine && name != NULL) {
            snprintf(name, nn, "%s", arg);
        }
    }
    fclose(f);
    return found;
}

/* data/expected_c.sha1: the SHA-1 of the translator's output for an image, by its program code,
 * one "CODE TRANSLATION" line each. TRUE if this release recorded one for `code`. */
static BOOL ExpectedC(const char *data, const char *code, char *out, size_t n)
{
    char path[1200], line[300];
    FILE *f;
    BOOL found = FALSE;
    snprintf(path, sizeof(path), "%s" SEP "expected_c.sha1", data);
    f = fopen(path, "r");
    if (f == NULL) return FALSE;
    while (!found && fgets(line, sizeof(line), f) != NULL) {
        char which[64] = "", got[64] = "";
        if (sscanf(line, "%63s %63s", which, got) != 2) continue;
        if (SameHash(which, code)) {
            snprintf(out, n, "%s", got);
            found = TRUE;
        }
    }
    fclose(f);
    return found;
}

static int BuildRun(void *unused)
{
    char path[1300], cdir[1200], data[1100], part[1200], code[41], hash[41], want[64], err[500], parent[1100];
    char variant[160] = "";
    const char *env = getenv("RH_CC");
    Uint32 t0 = SDL_GetTicks();
    char *slash;
    FILE *f;
    (void)unused;
    BuildSay(0, "Checking the ROM");
    if (!rt_module_code_hash(sBuild.rom, code)) {
        BuildFail("The ROM cannot be read: %s", sBuild.rom);
        goto stopped;
    }
    snprintf(data, sizeof(data), "%s" SEP "data", BuildDir());
    if (strcmp(code, RT_MODULE_CODE_SHA1) != 0 && !VariantCode(data, code, variant, sizeof(variant))) {
        BuildFail("This ROM's program code is not that of Radiant Historia (USA), nor of a translation of it that "
                  "this version covers (code SHA-1 %s): it cannot be translated.", code);
        goto stopped;
    }
    snprintf(cdir, sizeof(cdir), "%s" SEP "c", sBuild.outDir);
    snprintf(part, sizeof(part), "%s.part", sBuild.module);
    RemoveTree(cdir);
    MakeDirs(cdir);
    snprintf(path, sizeof(path), "%s" SEP "build.log", sBuild.outDir);
    sBuild.log = fopen(path, "w");
    BuildLog("rom code %s%s%s\n", code, variant[0] != '\0' ? " " : "", variant);
    /* the translation: most of the time with TinyCC, little of it with an optimising compiler */
    sBuild.split = env != NULL && env[0] != '\0' ? 120 : 800;
    if (!rh_translate(sBuild.rom, data, cdir, TranslateProgress, NULL, (volatile int *)&sBuild.cancel.value, hash, err,
                      sizeof(err))) {
        BuildFail("The translation stopped: %s", err);
        goto stopped;
    }
    BuildLog("translation %s, %.1f s\n", hash, (SDL_GetTicks() - t0) / 1000.0);
    if (ExpectedC(data, code, want, sizeof(want)) && strcmp(want, hash) != 0) {
        BuildFail("The translation of this ROM is not the one this version was made with (%.12s).", hash);
        goto stopped;
    }
    remove(part);
    if (!CompileAll(cdir, part)) goto stopped;
    if (SDL_AtomicGet(&sBuild.cancel)) goto stopped;
    if (!FileExists(part)) {
        BuildFail("The compiler made no module.");
        goto stopped;
    }
    remove(sBuild.module);
    if (rename(part, sBuild.module) != 0) {
        BuildFail("The module could not be put in place: %s", sBuild.module);
        goto stopped;
    }
    snprintf(path, sizeof(path), "%s" SEP "stamp.txt", BuildDir());
    if (!FileWord(path, want, sizeof(want))) snprintf(want, sizeof(want), "-");
    snprintf(path, sizeof(path), "%s" SEP "manifest.txt", sBuild.outDir);
    f = fopen(path, "w");
    if (f != NULL) {
        fprintf(f, "code %s\nbundle %s\ncompiler %s\nseconds %.1f\n", code, want, env != NULL && env[0] != '\0' ? env : "tcc",
                (SDL_GetTicks() - t0) / 1000.0);
        fclose(f);
    }
    BuildLog("done in %.1f s\n", (SDL_GetTicks() - t0) / 1000.0);
    if (getenv("RH_KEEP_C") == NULL) RemoveTree(cdir);
    ForEntries(sBuild.outDir, RemoveStray, NULL);
    snprintf(parent, sizeof(parent), "%s", sBuild.outDir);
    slash = strrchr(parent, SEP[0]);
    if (slash != NULL) {
        *slash = '\0';
        ForEntries(parent, RemoveOlder, slash + 1);
    }
    sBuild.ok = TRUE;
    BuildSay(1000, "Done");
stopped:
    if (!sBuild.ok) BuildFail(SDL_AtomicGet(&sBuild.cancel) ? "Cancelled." : "The build stopped without saying why.");
    SDL_LockMutex(sBuild.lock);
    if (sBuild.log != NULL) fclose(sBuild.log);
    sBuild.log = NULL;
    SDL_UnlockMutex(sBuild.lock);
    SDL_AtomicSet(&sBuild.done, 1);
    return 0;
}

void Frontend_GameBuildFinish(void)
{
    int i;
    if (sBuild.thread == NULL) return;
    if (!SDL_AtomicGet(&sBuild.done)) {
        SDL_AtomicSet(&sBuild.cancel, 1);
        /* a compiler waited on is seen to be cancelled only with its next output */
        SDL_LockMutex(sBuild.lock);
        for (i = 0; i < MAX_JOBS; i++) {
#ifdef _WIN32
            if (sBuild.procs[i] != NULL) TerminateProcess(sBuild.procs[i], 1);
#else
            if (sBuild.procs[i] > 0) kill(sBuild.procs[i], SIGTERM);
#endif
        }
        SDL_UnlockMutex(sBuild.lock);
    }
    SDL_WaitThread(sBuild.thread, NULL);
    sBuild.thread = NULL;
}

void Frontend_GameBuildStart(const char *rom, const char *modulePath)
{
    char *slash;
    Frontend_GameBuildFinish();
    if (sBuild.lock == NULL) sBuild.lock = SDL_CreateMutex();
    snprintf(sBuild.rom, sizeof(sBuild.rom), "%s", rom);
    snprintf(sBuild.module, sizeof(sBuild.module), "%s", modulePath);
    snprintf(sBuild.outDir, sizeof(sBuild.outDir), "%s", modulePath);
    slash = strrchr(sBuild.outDir, SEP[0]);
    if (slash != NULL) *slash = '\0';
    snprintf(sBuild.text, sizeof(sBuild.text), "%s", Frontend_Text("Starting"));
    sBuild.msg[0] = '\0';
    sBuild.ok = FALSE;
    SDL_AtomicSet(&sBuild.done, 0);
    SDL_AtomicSet(&sBuild.cancel, 0);
    SDL_AtomicSet(&sBuild.permille, 0);
    sBuild.thread = SDL_CreateThread(BuildRun, "game build", NULL);
    if (sBuild.thread == NULL) {
        snprintf(sBuild.msg, sizeof(sBuild.msg), "%s", Frontend_Text("The build could not be started."));
        SDL_AtomicSet(&sBuild.done, 1);
    }
}

int Frontend_GameBuildPoll(float *progress, char *text, size_t n)
{
    int done = SDL_AtomicGet(&sBuild.done);
    if (progress != NULL) *progress = (float)SDL_AtomicGet(&sBuild.permille) / 1000.0f;
    if (text != NULL && n > 0 && sBuild.lock != NULL) {
        SDL_LockMutex(sBuild.lock);
        if (!done) snprintf(text, n, "%s", sBuild.text);
        else if (sBuild.ok) snprintf(text, n, "%s", Frontend_Text("Done"));
        else {
            char log[1200];
            snprintf(log, sizeof(log), "%s" SEP "build.log", sBuild.outDir);
            snprintf(text, n, Frontend_Text("%s (the build's log: %s)"), sBuild.msg, log);
        }
        SDL_UnlockMutex(sBuild.lock);
    }
    if (!done) return -1;
    return sBuild.ok ? 1 : 0;
}

#endif /* RH_GAME_MODULE */
