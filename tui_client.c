// tui_client.c
// Cross-platform ncurses/pdcurses two-pane TUI for existing TCP file-transfer client.
// UI only. Calls external networking API defined in ft_api.h.
//
// Key bindings:
//  Tab: switch pane, Enter: open dir, Backspace: up, q: quit
//  F2: Rename, F7: Mkdir, F8: Delete, F5: Upload, F6: Download
//
// Build examples in README.md

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <stdint.h>

#ifdef _WIN32
  #include <windows.h>
  #include <direct.h>
  #ifndef PATH_MAX
    #define PATH_MAX 4096
  #endif
  #define getcwd _getcwd
  #define PATH_SEP '\\'
#else
  #include <unistd.h>
  #include <sys/stat.h>
  #include <dirent.h>
  #include <limits.h>
  #define PATH_SEP '/'
#endif

#include <sys/types.h>

// Curses
#include <curses.h>   // <ncurses.h> on Linux. pdcurses provides <curses.h> too.

#include <pthread.h>

// Try to include user's recursive delete if available
#ifdef __has_include
#  if __has_include("delete_directory.h")
#    include "delete_directory.h"
#    define HAVE_DELETE_DIRECTORY_H 1
#  endif
#endif

#ifndef HAVE_DELETE_DIRECTORY_H
// Fallback local recursive delete for client-side only
#include <sys/stat.h>
#include <dirent.h>
static int rec_delete_local(const char* path) {
#ifdef _WIN32
    struct _stat st;
    if (_stat(path, &st) != 0) return -1;
    if ((st.st_mode & _S_IFDIR) == 0) return remove(path);
    // directory
    WIN32_FIND_DATAA ffd;
    char pattern[PATH_MAX];
    snprintf(pattern, sizeof(pattern), "%s\\*.*", path);
    HANDLE h = FindFirstFileA(pattern, &ffd);
    if (h == INVALID_HANDLE_VALUE) return -1;
    do {
        if (strcmp(ffd.cFileName, ".")==0 || strcmp(ffd.cFileName, "..")==0) continue;
        char child[PATH_MAX];
        snprintf(child, sizeof(child), "%s\\%s", path, ffd.cFileName);
        if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (rec_delete_local(child) != 0) { FindClose(h); return -1; }
        } else {
            if (remove(child) != 0) { FindClose(h); return -1; }
        }
    } while (FindNextFileA(h, &ffd));
    FindClose(h);
    return _rmdir(path);
#else
    struct stat st;
    if (lstat(path, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) return unlink(path);
    DIR* d = opendir(path);
    if (!d) return -1;
    struct dirent* e;
    char child[PATH_MAX];
    while ((e = readdir(d))) {
        if (strcmp(e->d_name, ".")==0 || strcmp(e->d_name, "..")==0) continue;
        snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
        struct stat st2;
        if (lstat(child, &st2) == 0 && S_ISDIR(st2.st_mode)) {
            if (rec_delete_local(child) != 0) { closedir(d); return -1; }
        } else {
            if (unlink(child) != 0) { closedir(d); return -1; }
        }
    }
    closedir(d);
    return rmdir(path);
#endif
}
#endif

// ---- External networking API ----
#include "ft_api.h"   // You must adapt ft_api.h to your project. See README.
// ---------------------------------

// --------- Utilities ---------
#ifndef MIN
#define MIN(a,b) ((a)<(b)?(a):(b))
#endif
#ifndef MAX
#define MAX(a,b) ((a)>(b)?(a):(b))
#endif

static void path_join(char* out, size_t outsz, const char* base, const char* name, int is_remote) {
    size_t len = snprintf(out, outsz, "%s", base);
    if (len>0 && len+1<outsz) {
        char sep = is_remote ? '/' : PATH_SEP;
        if (len==0 || base[len-1] != sep) {
            out[len++] = sep;
            out[len] = '\0';
        }
    }
    snprintf(out+strlen(out), outsz - strlen(out), "%s", name);
}

static void path_parent(char* path, int is_remote) {
    char sep = is_remote ? '/' : PATH_SEP;
    size_t n = strlen(path);
    if (n==0) return;
    if (n>1 && path[n-1]==sep) { path[n-1]='\0'; n--; }
    char* p = strrchr(path, sep);
    if (!p) { // Windows drive or top
        if (is_remote) strcpy(path, "/");
        return;
    }
    if (p==path) { p[1]='\0'; return; } // keep root "/"
#ifdef _WIN32
    if (!is_remote && p==path+2 && path[1]==':') { path[3]='\0'; return; } // "C:\"
#endif
    *p = '\0';
}

static const char* human_size(unsigned long long bytes, char* buf, size_t bufsz) {
    const char* units[] = {"B","KB","MB","GB","TB"};
    double b = (double)bytes;
    int u=0;
    while (b>=1024.0 && u<4) { b/=1024.0; u++; }
    snprintf(buf, bufsz, (u==0)?"%llu %s":"%.1f %s", (unsigned long long)((u==0)?bytes:(unsigned long long)b), units[u]);
    return buf;
}

static void fmt_time(time_t t, char* buf, size_t n) {
    struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    strftime(buf, n, "%Y-%m-%d %H:%M", &tmv);
}

// --------- Data Model ---------
typedef struct {
    char name[PATH_MAX];
    unsigned long long size;
    time_t mtime;
    int is_dir;
} FileEntry;

typedef struct {
    FileEntry* v;
    size_t len, cap;
} Vec;

static void vec_init(Vec* x){ x->v=NULL; x->len=0; x->cap=0; }
static void vec_clear(Vec* x){ free(x->v); x->v=NULL; x->len=x->cap=0; }
static void vec_push(Vec* x, const FileEntry* fe){
    if (x->len==x->cap){
        size_t nc = x->cap? x->cap*2 : 64;
        FileEntry* nv = (FileEntry*)realloc(x->v, nc*sizeof(FileEntry));
        if (!nv) return;
        x->v = nv; x->cap = nc;
    }
    x->v[x->len++] = *fe;
}

static int cmp_entry(const void* a, const void* b){
    const FileEntry* x=(const FileEntry*)a, *y=(const FileEntry*)b;
    if (x->is_dir != y->is_dir) return y->is_dir - x->is_dir; // dirs first
    return strcasecmp(x->name, y->name);
}

// Pane state
typedef struct {
    int is_remote;              // 0=local, 1=remote
    char path[PATH_MAX];
    Vec items;
    size_t cursor;              // index
    size_t scroll;              // top visible index
} Pane;

// App state
typedef struct {
    Pane left, right;
    int focus;                  // 0=left, 1=right
    WINDOW* hdr;
    WINDOW* st;
    WINDOW* lw;
    WINDOW* rw;
    int screen_w, screen_h;

    // async job
    pthread_t worker;
    int worker_active;
    int worker_ok;
    char worker_msg[256];

    // progress
    pthread_mutex_t prog_mu;
    unsigned long long prog_total;
    unsigned long long prog_done;
    int prog_known_total;
    int prog_running;

} App;

static App app;

// ---- Progress callback for transfers ----
static void tui_progress_cb(unsigned long long done, unsigned long long total, void* user){
    (void)user;
    pthread_mutex_lock(&app.prog_mu);
    app.prog_done = done;
    app.prog_total = total;
    app.prog_known_total = (total>0);
    pthread_mutex_unlock(&app.prog_mu);
}

// ---- Local listing ----
static int list_local_dir(const char* path, Vec* out){
    vec_clear(out);
#ifdef _WIN32
    WIN32_FIND_DATAA ffd;
    char pattern[PATH_MAX];
    snprintf(pattern, sizeof(pattern), "%s\\*.*", path);
    HANDLE h = FindFirstFileA(pattern, &ffd);
    if (h == INVALID_HANDLE_VALUE) return -1;
    do{
        if (strcmp(ffd.cFileName,".")==0 || strcmp(ffd.cFileName,"..")==0) continue;
        FileEntry fe; memset(&fe,0,sizeof(fe));
        snprintf(fe.name, sizeof(fe.name), "%s", ffd.cFileName);
        fe.is_dir = (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)!=0;
        if (!fe.is_dir){
            ULARGE_INTEGER sz;
            sz.LowPart = ffd.nFileSizeLow;
            sz.HighPart = ffd.nFileSizeHigh;
            fe.size = (unsigned long long)sz.QuadPart;
        }
        // Filetime to time_t
        FILETIME ft = ffd.ftLastWriteTime;
        ULARGE_INTEGER ull;
        ull.LowPart = ft.dwLowDateTime;
        ull.HighPart = ft.dwHighDateTime;
        // Windows epoch to Unix
        fe.mtime = (time_t)((ull.QuadPart - 116444736000000000ULL) / 10000000ULL);
        vec_push(out, &fe);
    } while (FindNextFileA(h, &ffd));
    FindClose(h);
#else
    DIR* d = opendir(path);
    if (!d) return -1;
    struct dirent* e;
    while ((e = readdir(d))){
        if (strcmp(e->d_name,".")==0 || strcmp(e->d_name,"..")==0) continue;
        FileEntry fe; memset(&fe,0,sizeof(fe));
        snprintf(fe.name, sizeof(fe.name), "%s", e->d_name);
        char full[PATH_MAX]; snprintf(full, sizeof(full), "%s/%s", path, e->d_name);
        struct stat st;
        if (lstat(full, &st)==0){
            fe.is_dir = S_ISDIR(st.st_mode);
            fe.size = fe.is_dir? 0 : (unsigned long long)st.st_size;
            fe.mtime = st.st_mtime;
        }
        vec_push(out, &fe);
    }
    closedir(d);
#endif
    if (out->len) qsort(out->v, out->len, sizeof(FileEntry), cmp_entry);
    return 0;
}

// ---- Remote listing via callback API ----
typedef struct { Vec* out; } ListAcc;

static void remote_list_acc_cb(const char* name, unsigned long long size, int is_dir, long long mtime_sec, void* user){
    ListAcc* acc = (ListAcc*)user;
    FileEntry fe; memset(&fe,0,sizeof(fe));
    snprintf(fe.name, sizeof(fe.name), "%s", name);
    fe.size = size;
    fe.is_dir = is_dir!=0;
    fe.mtime = (time_t)mtime_sec;
    vec_push(acc->out, &fe);
}

static int list_remote_dir(const char* remote_path, Vec* out){
    vec_clear(out);
    ListAcc acc = { .out = out };
    int rc = remote_list_cb(remote_path, remote_list_acc_cb, &acc);
    if (rc != 0) return -1;
    if (out->len) qsort(out->v, out->len, sizeof(FileEntry), cmp_entry);
    return 0;
}

// ---- Drawing ----
static void draw_header(){
    werase(app.hdr);
    mvwprintw(app.hdr, 0, 1, "File Transfer TUI  |  F5 Upload  F6 Download  F2 Rename  F7 Mkdir  F8 Delete  Tab Switch  Enter Open  Backspace Up  q Quit");
    wclrtoeol(app.hdr);
    wrefresh(app.hdr);
}

static void draw_status(const char* msg){
    werase(app.st);
    if (msg) mvwprintw(app.st, 0, 1, "%s", msg);
    // Progress if running
    pthread_mutex_lock(&app.prog_mu);
    int running = app.prog_running;
    unsigned long long done = app.prog_done;
    unsigned long long total = app.prog_total;
    int known = app.prog_known_total;
    pthread_mutex_unlock(&app.prog_mu);
    int x = 2;
    int w = app.screen_w - 4;
    if (running){
        // Simple progress bar
        int barw = MIN(40, w-20);
        int filled = 0;
        if (known && total>0) filled = (int)((done * barw) / (total? total:1));
        mvwprintw(app.st, 0, x, "[");
        for (int i=0;i<barw;i++) mvwaddch(app.st, 0, x+1+i, i < filled ? ACS_CKBOARD : ' ');
        mvwprintw(app.st, 0, x+1+barw, "]");
        x += barw+3;
        char sbuf[64]; char tbuf[64];
        human_size(done, sbuf, sizeof(sbuf));
        if (known && total>0){
            human_size(total, tbuf, sizeof(tbuf));
            mvwprintw(app.st, 0, x, " %s / %s", sbuf, tbuf);
        } else {
            mvwprintw(app.st, 0, x, " %s / ?", sbuf);
        }
    }
    wrefresh(app.st);
}

static void draw_pane(WINDOW* w, const Pane* p, int focused){
    box(w, 0, 0);
    int wh, ww;
    getmaxyx(w, wh, ww);
    // Title line shows path
    char title[PATH_MAX+32];
    snprintf(title, sizeof(title), "%s: %s", p->is_remote? "Server":"Client", p->path);
    mvwprintw(w, 0, 2, " %s ", title);
    // Columns
    int y=1;
    int list_h = wh - 2;
    int name_w = ww - 2 - 10 - 7 - 17; // borders and other cols
    if (name_w < 10) name_w = ww - 2;
    mvwprintw(w, y, 1, "%-*s %7s %6s %16s", name_w, "Name", "Size", "Type", "Modified");
    y++;
    // List items
    size_t start = p->scroll;
    size_t end = MIN(p->items.len, start + (size_t)(list_h - 2));
    for (size_t i=start; i<end; i++){
        const FileEntry* fe = &p->items.v[i];
        int line = y + (int)(i-start);
        // Selection highlight
        if (focused && i == p->cursor) wattron(w, A_REVERSE);
        char ssz[64], mt[32];
        if (fe->is_dir) strcpy(ssz, "-");
        else human_size(fe->size, ssz, sizeof(ssz));
        fmt_time(fe->mtime, mt, sizeof(mt));
        mvwprintw(w, line, 1, "%-*.*s %7s %6s %16s", name_w, name_w, fe->name, ssz, fe->is_dir? "DIR":"FILE", mt);
        if (focused && i == p->cursor) wattroff(w, A_REVERSE);
    }
    // Clear remainder
    for (int i = (int)(y + (end-start)); i < wh-1; i++){
        wmove(w, i, 1); wclrtoeol(w);
    }
    // Focus marker
    if (focused) mvwaddch(w, 0, ww-2, ACS_DIAMOND);
    wrefresh(w);
}

static void refresh_lists(){
    list_local_dir(app.left.path, &app.left.items);
    list_remote_dir(app.right.path, &app.right.items);
}

static void ensure_visible(Pane* p){
    int wh, ww; (void)ww;
    if (p->is_remote) getmaxyx(app.rw, wh, ww);
    else getmaxyx(app.lw, wh, ww);
    int list_h = wh - 4; // header and borders + header row
    if ((int)p->cursor < 0) p->cursor = 0;
    if (p->cursor >= p->items.len && p->items.len>0) p->cursor = p->items.len-1;
    if (p->cursor < p->scroll) p->scroll = p->cursor;
    if (p->cursor >= p->scroll + (size_t)list_h) p->scroll = p->cursor - (size_t)list_h + 1;
}

static Pane* curpane(){ return app.focus==0? &app.left : &app.right; }
static Pane* otherpane(){ return app.focus==0? &app.right : &app.left; }

// ---- Prompts ----
static int prompt_input(const char* title, char* buf, size_t bufsz){
    echo();
    curs_set(1);
    draw_status(title);
    wmove(app.st, 0, (int)strlen(title)+2);
    wgetnstr(app.st, buf, (int)bufsz-1);
    noecho();
    curs_set(0);
    return (int)strlen(buf);
}

// ---- Actions ----
typedef enum { ACT_NONE, ACT_UPLOAD, ACT_DOWNLOAD, ACT_R_RENAME, ACT_R_MKDIR, ACT_R_DELETE, ACT_L_RENAME, ACT_L_MKDIR, ACT_L_DELETE } Action;

typedef struct {
    Action type;
    char a[PATH_MAX]; // src or path
    char b[PATH_MAX]; // dst or new name
} Job;

static void* worker_main(void* arg){
    Job* j = (Job*)arg;
    app.worker_ok = 0;
    pthread_mutex_lock(&app.prog_mu);
    app.prog_running = 1;
    app.prog_done = 0;
    app.prog_total = 0;
    app.prog_known_total = 0;
    pthread_mutex_unlock(&app.prog_mu);

    int rc = -1;
    switch (j->type){
        case ACT_UPLOAD:
            rc = upload_file(j->a, j->b, tui_progress_cb, NULL);
            break;
        case ACT_DOWNLOAD:
            rc = download_file(j->a, j->b, tui_progress_cb, NULL);
            break;
        case ACT_R_RENAME: {
            // j->a holds remote dir path, j->b = "old|new"
            char oldn[PATH_MAX], newn[PATH_MAX];
            const char* bar = strchr(j->b, '|');
            if (bar){ size_t k = (size_t)(bar - j->b); strncpy(oldn, j->b, k); oldn[k]='\0'; snprintf(newn, sizeof(newn), "%s", bar+1); }
            else { snprintf(oldn,sizeof(oldn),"%s",j->b); snprintf(newn,sizeof(newn),"%s",j->b); }
            rc = remote_rename(j->a, oldn, newn);
            break;
        }
        case ACT_R_MKDIR:
            rc = remote_mkdir(j->a, j->b);
            break;
        case ACT_R_DELETE:
            rc = remote_delete_recursive(j->a, j->b);
            break;
        case ACT_L_RENAME:
            rc = rename(j->a, j->b);
            break;
        case ACT_L_MKDIR:
#ifdef _WIN32
            rc = _mkdir(j->a);
#else
            rc = mkdir(j->a, 0775);
#endif
            break;
        case ACT_L_DELETE:
#ifdef HAVE_DELETE_DIRECTORY_H
            rc = delete_directory(j->a);
#else
            rc = rec_delete_local(j->a);
#endif
            break;
        default: rc = -1; break;
    }

    pthread_mutex_lock(&app.prog_mu);
    app.prog_running = 0;
    pthread_mutex_unlock(&app.prog_mu);
    app.worker_ok = (rc==0);
    snprintf(app.worker_msg, sizeof(app.worker_msg), "%s", (rc==0)?"OK":"Error");
    free(j);
    app.worker_active = 0;
    return NULL;
}

static void start_job(Action a, const char* p1, const char* p2){
    if (app.worker_active) return;
    Job* j = (Job*)calloc(1, sizeof(Job));
    j->type = a;
    if (p1) snprintf(j->a, sizeof(j->a), "%s", p1);
    if (p2) snprintf(j->b, sizeof(j->b), "%s", p2);
    app.worker_active = 1;
    pthread_create(&app.worker, NULL, worker_main, j);
    pthread_detach(app.worker);
}

// ---- Navigation helpers ----
static void open_on_pane(Pane* p){
    if (p->items.len==0) return;
    FileEntry* fe = &p->items.v[p->cursor];
    if (!fe->is_dir) return;
    char np[PATH_MAX];
    path_join(np, sizeof(np), p->path, fe->name, p->is_remote);
    snprintf(p->path, sizeof(p->path), "%s", np);
    if (p->is_remote) list_remote_dir(p->path, &p->items);
    else list_local_dir(p->path, &p->items);
    p->cursor = p->scroll = 0;
}

static void go_up_pane(Pane* p){
    char old[PATH_MAX]; snprintf(old, sizeof(old), "%s", p->path);
    path_parent(p->path, p->is_remote);
    if (strcmp(old, p->path)==0) return;
    if (p->is_remote) list_remote_dir(p->path, &p->items);
    else list_local_dir(p->path, &p->items);
    p->cursor = p->scroll = 0;
}

static void do_rename(Pane* p){
    if (p->items.len==0) return;
    FileEntry* fe = &p->items.v[p->cursor];
    char newname[PATH_MAX] = {0};
    char prompt[256]; snprintf(prompt, sizeof(prompt), "Rename '%s' to: ", fe->name);
    if (!prompt_input(prompt, newname, sizeof(newname))) return;

    if (p->is_remote){
        // Worker will call remote_rename(path, old, new)
        char oldnew[PATH_MAX*2+4];
        snprintf(oldnew, sizeof(oldnew), "%s|%s", fe->name, newname);
        start_job(ACT_R_RENAME, p->path, oldnew);
    } else {
        char oldfull[PATH_MAX], newfull[PATH_MAX];
        path_join(oldfull, sizeof(oldfull), p->path, fe->name, 0);
        path_join(newfull, sizeof(newfull), p->path, newname, 0);
        start_job(ACT_L_RENAME, oldfull, newfull);
    }
}

static void do_mkdir(Pane* p){
    char name[PATH_MAX] = {0};
    if (!prompt_input("New folder name: ", name, sizeof(name))) return;
    if (p->is_remote){
        start_job(ACT_R_MKDIR, p->path, name);
    } else {
        char full[PATH_MAX];
        path_join(full, sizeof(full), p->path, name, 0);
        start_job(ACT_L_MKDIR, full, NULL);
    }
}

static int confirm(const char* q){
    draw_status(q);
    int ch = wgetch(app.st);
    return ch=='y' || ch=='Y';
}

static void do_delete(Pane* p){
    if (p->items.len==0) return;
    FileEntry* fe = &p->items.v[p->cursor];
    char q[PATH_MAX+64];
    snprintf(q, sizeof(q), "Delete '%s' recursively? [y/N]: ", fe->name);
    if (!confirm(q)) return;
    if (p->is_remote){
        start_job(ACT_R_DELETE, p->path, fe->name);
    } else {
        char full[PATH_MAX]; path_join(full, sizeof(full), p->path, fe->name, 0);
        start_job(ACT_L_DELETE, full, NULL);
    }
}

static void do_upload(){
    Pane* src = &app.left;
    Pane* dst = &app.right;
    if (src->items.len==0) return;
    FileEntry* fe = &src->items.v[src->cursor];
    if (fe->is_dir) { draw_status("Upload of directories is not supported via single-file API"); return; }
    char full[PATH_MAX];
    path_join(full, sizeof(full), src->path, fe->name, 0);         // local file path
    start_job(ACT_UPLOAD, full, dst->path);                        // remote dir path
}

static void do_download(){
    Pane* src = &app.right;
    Pane* dst = &app.left;
    if (src->items.len==0) return;
    FileEntry* fe = &src->items.v[src->cursor];
    if (fe->is_dir) { draw_status("Download of directories is not supported via single-file API"); return; }
    char rfull[PATH_MAX];
    path_join(rfull, sizeof(rfull), src->path, fe->name, 1);       // remote full path to file
    start_job(ACT_DOWNLOAD, rfull, dst->path);                     // local dir path
}

// ---- Init / Layout ----
static void layout_windows(){
    if (app.hdr) delwin(app.hdr);
    if (app.st) delwin(app.st);
    if (app.lw) delwin(app.lw);
    if (app.rw) delwin(app.rw);
    getmaxyx(stdscr, app.screen_h, app.screen_w);
    app.hdr = newwin(1, app.screen_w, 0, 0);
    app.st  = newwin(1, app.screen_w, app.screen_h-1, 0);
    int mid_h = app.screen_h - 2;
    int half_w = app.screen_w / 2;
    app.lw  = newwin(mid_h, half_w, 1, 0);
    app.rw  = newwin(mid_h, app.screen_w - half_w, 1, half_w);
    keypad(app.lw, TRUE);
    keypad(app.rw, TRUE);
}

static void redraw_all(const char* status){
    draw_header();
    draw_pane(app.lw, &app.left, app.focus==0);
    draw_pane(app.rw, &app.right, app.focus==1);
    draw_status(status);
}

static void init_app(const char* remote_start){
    memset(&app, 0, sizeof(app));
    pthread_mutex_init(&app.prog_mu, NULL);

    app.left.is_remote = 0;
    app.right.is_remote = 1;
    vec_init(&app.left.items);
    vec_init(&app.right.items);
    app.focus = 0;

    // Local path
    if (!getcwd(app.left.path, sizeof(app.left.path))) snprintf(app.left.path, sizeof(app.left.path), ".");
#ifdef _WIN32
    // Normalize backslashes for display only
    for (char* p=app.left.path; *p; ++p) if (*p=='/') *p='\\';
#endif
    // Remote path
    snprintf(app.right.path, sizeof(app.right.path), "%s", remote_start? remote_start : "/");

    // Initial listing
    list_local_dir(app.left.path, &app.left.items);
    list_remote_dir(app.right.path, &app.right.items);

    layout_windows();
    redraw_all("Ready");
}

// ---- Main ----
int main(int argc, char** argv){
    const char* remote_start = "/";
    if (argc >= 2) remote_start = argv[1];

    // Init curses
    initscr();
    cbreak();
    noecho();
    curs_set(0);
    keypad(stdscr, TRUE);
#ifdef NCURSES_VERSION
    if (has_colors()){ start_color(); use_default_colors(); init_pair(1, COLOR_CYAN, -1); }
#endif

    init_app(remote_start);

    int ch;
    const char* status = NULL;
    while (1){
        redraw_all(status);
        status = NULL;

        Pane* p = curpane();
        int wh, ww; getmaxyx(app.focus? app.rw:app.lw, wh, ww);
        int list_h = wh - 4;

        ch = getch();
        if (ch == 'q' || ch == 'Q') break;
        else if (ch == '\t') { app.focus ^= 1; }
        else if (ch == KEY_UP){ if (p->cursor>0) p->cursor--; ensure_visible(p); }
        else if (ch == KEY_DOWN){ if (p->cursor+1 < p->items.len) p->cursor++; ensure_visible(p); }
        else if (ch == KEY_PPAGE){ if (p->cursor > (size_t)list_h) p->cursor -= (size_t)list_h; else p->cursor=0; ensure_visible(p); }
        else if (ch == KEY_NPAGE){ p->cursor = MIN(p->cursor + (size_t)list_h, p->items.len? p->items.len-1:0); ensure_visible(p); }
        else if (ch == '\n' || ch == KEY_ENTER){ open_on_pane(p); }
        else if (ch == KEY_BACKSPACE || ch == 127 || ch == 8){ go_up_pane(p); }
        else if (ch == KEY_F(2)) { do_rename(p); }
        else if (ch == KEY_F(7)) { do_mkdir(p); }
        else if (ch == KEY_F(8)) { do_delete(p); }
        else if (ch == KEY_F(5)) { do_upload(); }
        else if (ch == KEY_F(6)) { do_download(); }

        // After any job finishes, refresh lists
        if (!app.worker_active && app.worker_msg[0]){
            status = app.worker_msg;
            app.worker_msg[0] = '\0';
            // Update listings on both sides
            list_local_dir(app.left.path, &app.left.items);
            list_remote_dir(app.right.path, &app.right.items);
        }
    }

    endwin();
    vec_clear(&app.left.items);
    vec_clear(&app.right.items);
    return 0;
}
