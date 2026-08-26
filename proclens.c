#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <ncurses.h>
#include <signal.h>

#define NAME_MAX_LEN 15
#define FILTER_MAX 64
#define VERSION "1.0.0"

typedef struct {
    int pid;
    float cpu_pct;
    unsigned long rss_kb;
    unsigned long cpu_ticks;
    char name[NAME_MAX_LEN + 1];
} Process;

typedef struct {
    char filter[FILTER_MAX];
    int sort_mode;
    int filter_len;
    int filter_active;
    int selected;
    int interval_idx;
    int show_help;
} UIState;

enum { SORT_RSS, SORT_PID, SORT_NAME, SORT_CPU, SORT_COUNT };

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define likely(x)   __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)

enum {
    KEY_ESC = 27,
    KEY_BS1 = 127,
    KEY_BS2 = 8,
    MIN_COLS = 50,
    MIN_ROWS = 5,
    RSS_GIB = 1048576,
    RSS_MIB = 1024,
    ASCII_MIN = 32,
    ASCII_MAX = 126
};

enum {
    CP_GREEN = 1,
    CP_CYAN,
    CP_YELLOW,
    CP_RED,
    CP_WHITE,
    CP_HIGHLIGHT
};

static volatile sig_atomic_t running = 1;

static void handle_signal(int sig) {
    (void)sig;
    running = 0;
}

static const double intervals[] = {0.5, 1.0, 2.0, 5.0};

static unsigned long kb_per_page = 4;
static long hz = 100;

typedef struct {
    int pid;
    unsigned long ticks;
} TickSample;

static TickSample *prev_samples;
static int prev_count, prev_cap;
static double last_scan_time;

static int cmp_sample_pid(const void *a, const void *b) {
    int pa = ((const TickSample *)a)->pid;
    int pb = ((const TickSample *)b)->pid;
    return (pa > pb) - (pa < pb);
}

/* /proc/<pid>/stat: "pid (comm) state ... utime stime ... rss" */
__attribute__((always_inline))
static inline int parse_proc(int pid, Process *restrict p) {
    char path[24], buf[1024];
    memcpy(path, "/proc/", 6);
    char *w = path + 6;
    unsigned u = (unsigned)pid;
    char digits[8];
    int nd = 0;
    do {
        digits[nd++] = (char)('0' + (u % 10u));
        u /= 10u;
    } while (u != 0);
    while (nd > 0)
        *w++ = digits[--nd];
    memcpy(w, "/stat", 6);

    int fd = open(path, O_RDONLY);
    if (unlikely(fd < 0)) return -1;
    ssize_t len = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (unlikely(len <= 0)) return -1;
    buf[len] = '\0';

    char *lp = strchr(buf, '(');
    char *rp = lp ? strrchr(lp + 1, ')') : NULL;
    if (unlikely(!lp || !rp)) return -1;

    const char *v = lp + 1;
    size_t name_len = (size_t)(rp - v);
    if (unlikely(name_len == 0)) return -1;
    if (name_len > NAME_MAX_LEN) name_len = NAME_MAX_LEN;
    memcpy(p->name, v, name_len);
    p->name[name_len] = '\0';

    const char *q = rp + 1;
    unsigned long utime = 0, stime = 0;
    char *end;
    for (int f = 1; f <= 22; f++) {
        while (*q == ' ') q++;
        if (unlikely(*q == '\0')) return -1;
        if (f == 12) { utime = strtoul(q, &end, 10); q = end; }
        else if (f == 13) { stime = strtoul(q, &end, 10); q = end; }
        else if (f == 22) { p->rss_kb = strtoul(q, NULL, 10) * kb_per_page; break; }
        else { q += strcspn(q, " \0"); }
    }
    p->cpu_ticks = utime + stime;
    return 0;
}

static int cmp_rss_desc(const void *a, const void *b) {
    unsigned long ra = (*(const Process *const * __restrict__)a)->rss_kb;
    unsigned long rb = (*(const Process *const * __restrict__)b)->rss_kb;
    return (rb > ra) - (rb < ra);
}

static int cmp_pid_asc(const void *a, const void *b) {
    int pa = (*(const Process *const * __restrict__)a)->pid;
    int pb = (*(const Process *const * __restrict__)b)->pid;
    return (pa > pb) - (pa < pb);
}

static int cmp_name_asc(const void *a, const void *b) {
    return strcmp((*(const Process *const * __restrict__)a)->name,
                  (*(const Process *const * __restrict__)b)->name);
}

static int cmp_cpu_desc(const void *a, const void *b) {
    float fa = (*(const Process *const * __restrict__)a)->cpu_pct;
    float fb = (*(const Process *const * __restrict__)b)->cpu_pct;
    return (fa > fb) - (fa < fb);
}

static int (* const cmp_funcs[])(const void *, const void *) = {
    cmp_rss_desc, cmp_pid_asc, cmp_name_asc, cmp_cpu_desc
};
static const char * const sort_labels[] = {"RSS", "PID", "Name", "CPU"};

static double mem_total_kb;
static double load_avg;

__attribute__((always_inline))
static inline void read_file_num(const char *path, const char *key, double *out) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return;
    char buf[256];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return;
    buf[n] = '\0';
    const char *p = buf;
    if (key != NULL) {
        p = strstr(buf, key);
        if (p == NULL) return;
        while (*p && *p != ':') p++;
        if (*p == ':') p++;
        while (*p == ' ') p++;
    }
    *out = strtod(p, NULL);
}

__attribute__((always_inline))
static inline void fmt_mem(char *buf, size_t sz, unsigned long kb) {
    if (kb >= RSS_GIB) {
        unsigned int whole = (unsigned int)(kb / RSS_GIB);
        unsigned int frac = (unsigned int)((kb % RSS_GIB) * 100u / RSS_GIB);
        snprintf(buf, sz, "%u.%02u GiB", whole, frac);
    } else if (kb >= RSS_MIB) {
        unsigned int whole = (unsigned int)(kb / RSS_MIB);
        unsigned int frac = (unsigned int)((kb % RSS_MIB) * 10u / RSS_MIB);
        snprintf(buf, sz, "%u.%u MiB", whole, frac);
    } else
        snprintf(buf, sz, "%lu KiB", kb);
}

static void init_ncurses(void) {
    initscr();
    cbreak();
    noecho();
    curs_set(0);
    keypad(stdscr, TRUE);
    set_escdelay(25);

    if (!has_colors()) {
        endwin();
        fprintf(stderr, "Terminal does not support colors\n");
        exit(1);
    }
    start_color();
    use_default_colors();
    static const struct { int fg, bg; } cpairs[] = {
        {COLOR_GREEN, -1}, {COLOR_CYAN, -1}, {COLOR_YELLOW, -1},
        {COLOR_RED, -1}, {COLOR_WHITE, -1}, {COLOR_BLACK, COLOR_CYAN}
    };
    for (int i = 0; i < (int)ARRAY_SIZE(cpairs); i++)
        init_pair((short)(i + 1), (short)cpairs[i].fg, (short)cpairs[i].bg);
}

typedef struct {
    int count;
    unsigned long total_ram;
    int changed;
    unsigned long long process_hash;
} ScanResult;

__attribute__((hot))
static ScanResult scan_processes(Process **procs, const Process ***view,
                                 int *cap, int *vcap, const UIState *ui) {
    ScanResult result = {0, 0, 0, 0};
    read_file_num("/proc/loadavg", NULL, &load_avg);
    DIR *dp = opendir("/proc");
    if (unlikely(!dp)) return result;

    Process *arr = *procs;
    struct dirent *entry;
    while ((entry = readdir(dp))) {
        const char *d = entry->d_name;
        if (d[0] < '1' || d[0] > '9') continue;
        int pid = 0;
        const char *s = d;
        while (*s >= '0' && *s <= '9') pid = pid * 10 + (*s++ - '0');
        if (pid <= 0) continue;
        if (result.count >= *cap) {
            *cap = *cap ? *cap * 2 : 64;
            Process *tmp = realloc(arr, (size_t)*cap * sizeof(Process));
            if (unlikely(!tmp)) break;
            arr = tmp;
        }
        Process *p = &arr[result.count];
        if (parse_proc(pid, p) == 0 && p->rss_kb != 0) {
            p->pid = pid;
            result.total_ram += p->rss_kb;
            result.process_hash ^= (unsigned long long)pid;
            result.process_hash *= 1099511628211ull;
            result.process_hash ^= p->rss_kb;
            result.count++;
        }
    }
    closedir(dp);
    *procs = arr;

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    double now = (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
    double dt = (last_scan_time > 0.0) ? now - last_scan_time : 0.0;

    for (int i = 0; i < result.count; i++) {
        Process *p = &arr[i];
        double pct = 0.0;
        if (dt > 0.0) {
            int lo = 0, hi = prev_count;
            while (lo < hi) {
                int mid = (lo + hi) >> 1;
                if (prev_samples[mid].pid < p->pid) lo = mid + 1;
                else hi = mid;
            }
            if (lo < prev_count && prev_samples[lo].pid == p->pid) {
                unsigned long d = p->cpu_ticks - prev_samples[lo].ticks;
                pct = (double)d / (dt * (double)hz) * 100.0;
            }
        }
        if (pct < 0.0) pct = 0.0;
        if (pct > 999.9) pct = 999.9;
        p->cpu_pct = (float)pct;
    }

    if (result.count > prev_cap) {
        TickSample *tmps = realloc(prev_samples, (size_t)result.count * sizeof(*tmps));
        if (tmps != NULL) {
            prev_samples = tmps;
            prev_cap = result.count;
        }
    }
    if (prev_samples != NULL && result.count <= prev_cap) {
        for (int i = 0; i < result.count; i++) {
            prev_samples[i].pid = arr[i].pid;
            prev_samples[i].ticks = arr[i].cpu_ticks;
        }
        prev_count = result.count;
        qsort(prev_samples, (size_t)prev_count, sizeof(*prev_samples), cmp_sample_pid);
    } else {
        prev_count = 0;
    }
    last_scan_time = now;

    if (result.count > *vcap) {
        const Process **tmpv = realloc(*view, (size_t)result.count * sizeof(*tmpv));
        if (unlikely(!tmpv)) {
            result.count = 0;
            return result;
        }
        *view = tmpv;
        *vcap = result.count;
    }

    const Process **vp = *view;
    for (int i = 0; i < result.count; i++)
        vp[i] = &arr[i];

    qsort(vp, (size_t)result.count, sizeof(*vp), cmp_funcs[ui->sort_mode]);

    int display_n = 0;
    int filter_active = ui->filter[0] != '\0';
    for (int i = 0; i < result.count; i++) {
        if (filter_active && !strcasestr(vp[i]->name, ui->filter)) continue;
        if (display_n != i)
            vp[display_n] = vp[i];
        display_n++;
    }
    result.count = display_n;

    static int prev_display_n = -1;
    static unsigned long prev_total = 0;
    result.changed = (result.count != prev_display_n || result.total_ram != prev_total);
    prev_display_n = result.count;
    prev_total = result.total_ram;

    return result;
}

enum { INPUT_NONE, INPUT_BREAK, INPUT_CONTINUE, INPUT_QUIT, INPUT_REDRAW };

static unsigned long long snap_hash(unsigned long long process_hash, int n,
                                    unsigned long total, const UIState *ui) {
    unsigned long long h = 1469598103934665603ull;
#define SNAP_MIX(x) do { h ^= (unsigned long long)(x); h *= 1099511628211ull; } while (0)
    SNAP_MIX(total);
    SNAP_MIX((unsigned)n);
    SNAP_MIX((unsigned)ui->selected);
    SNAP_MIX((unsigned)ui->sort_mode);
    SNAP_MIX(process_hash);
#undef SNAP_MIX
    return h;
}

typedef struct {
    char txt[96];
    int attr;
    unsigned char used;
} RowCache;

#define ROW_CACHE_MAX 256
static RowCache row_cache[ROW_CACHE_MAX];
static int cache_cols = -1, cache_rows = -1;
static int cache_help = -1, cache_filter = -1;

static int handle_input(UIState *ui, const Process **procs, int display_n, int maxy) {
    int ch = 0;
    while (1) {
        ch = getch();
        if (likely(ch == ERR)) return INPUT_CONTINUE;

        if (ui->filter_active) {
            if (ch == KEY_ESC) {
                ui->filter_active = 0;
                ui->filter[0] = '\0';
                ui->filter_len = 0;
            } else if (ch == '\n' || ch == KEY_ENTER) {
                ui->filter_active = 0;
            } else if (ch == KEY_BACKSPACE || ch == KEY_BS1 || ch == KEY_BS2) {
                if (ui->filter_len > 0)
                    ui->filter[--ui->filter_len] = '\0';
            } else if (ch >= ASCII_MIN && ch <= ASCII_MAX &&
                       ui->filter_len < (int)sizeof(ui->filter) - 1) {
                ui->filter[ui->filter_len++] = (char)ch;
                ui->filter[ui->filter_len] = '\0';
            }
            return INPUT_REDRAW;
        }

        switch (ch) {
        case 'q':
            return INPUT_QUIT;
        case KEY_UP:
            if (ui->selected > 0) ui->selected--;
            return INPUT_REDRAW;
        case KEY_DOWN:
        case 'j':
            if (ui->selected < display_n - 1) ui->selected++;
            return INPUT_REDRAW;
        case KEY_NPAGE: {
            int page = maxy - 6;
            if (page < 1) page = 1;
            ui->selected += page;
            if (ui->selected > display_n - 1)
                ui->selected = display_n ? display_n - 1 : 0;
            return INPUT_REDRAW;
        }
        case KEY_PPAGE: {
            int page = maxy - 6;
            if (page < 1) page = 1;
            ui->selected -= page;
            if (ui->selected < 0) ui->selected = 0;
            return INPUT_REDRAW;
        }
        case 'g':
        case KEY_HOME:
            ui->selected = 0;
            return INPUT_REDRAW;
        case 'G':
        case KEY_END:
            ui->selected = display_n ? display_n - 1 : 0;
            return INPUT_REDRAW;
        case 's':
            ui->sort_mode = (ui->sort_mode + 1) % SORT_COUNT;
            return INPUT_BREAK;
        case '/':
            ui->filter_active = 1;
            ui->filter[0] = '\0';
            ui->filter_len = 0;
            curs_set(1);
            return INPUT_REDRAW;
        case 'k':
            if (display_n > 0) {
                int target = procs[ui->selected]->pid;
                curs_set(1);
                mvprintw(maxy - 1, 0, " Kill PID %d? (y/N): ", target);
                clrtoeol();
                refresh();
                int ans = getch();
                curs_set(0);
                if (ans == 'y' || ans == 'Y')
                    kill(target, SIGTERM);
            }
            return INPUT_BREAK;
        case '+':
        case '=':
            if (ui->interval_idx < (int)ARRAY_SIZE(intervals) - 1)
                ui->interval_idx++;
            return INPUT_REDRAW;
        case '-':
            if (ui->interval_idx > 0) ui->interval_idx--;
            return INPUT_REDRAW;
        case KEY_RESIZE:
            if (ui->filter_active) curs_set(0);
            return INPUT_BREAK;
        case '?':
            ui->show_help = !ui->show_help;
            return INPUT_REDRAW;
        }
    }
}

static void render_ui(const Process **procs, int display_n, unsigned long total_ram,
                      const UIState *ui, int maxy, int maxx) {
    if (maxx != cache_cols || maxy != cache_rows ||
        ui->show_help != cache_help ||
        (ui->filter_active != 0) != (cache_filter != 0)) {
        memset(row_cache, 0, sizeof(row_cache));
        cache_cols = maxx;
        cache_rows = maxy;
        cache_help = ui->show_help;
        cache_filter = ui->filter_active;
    }

    char mem[24];
    fmt_mem(mem, sizeof(mem), total_ram);

    attrset(COLOR_PAIR(CP_GREEN) | A_BOLD);
    mvaddch(0, 0, ACS_ULCORNER);
    char hdr[128];
    int hdr_len = snprintf(hdr, sizeof(hdr),
                           " ProcLens v%s Procs: %d Total: %s L:%.2f Sort: %s %.1fs",
                           VERSION, display_n, mem, load_avg,
                           sort_labels[ui->sort_mode], intervals[ui->interval_idx]);
    if (hdr_len > maxx - 13) hdr_len = maxx - 13;
    if (hdr_len < 0) hdr_len = 0;
    mvprintw(0, 1, "%.*s", hdr_len, hdr);
    attrset(COLOR_PAIR(CP_YELLOW));
    mvprintw(0, maxx - 11, "[q] quit");
    attrset(A_NORMAL);

    mvhline(1, 0, ACS_HLINE, maxx);
    mvaddch(1, 0, ACS_LTEE);
    mvaddch(1, maxx - 1, ACS_RTEE);

    attrset(COLOR_PAIR(CP_CYAN) | A_BOLD);
    mvprintw(1, 2, "%-7s %5s %4s %11s  %s", "PID", "CPU%", "MEM", "RSS", "NAME");
    attrset(A_NORMAL);

    mvhline(2, 0, ACS_HLINE, maxx);
    mvaddch(2, 0, ACS_LTEE);
    mvaddch(2, maxx - 1, ACS_RTEE);

    int row = 3;
    int avail_rows = maxy - 1;
    if (avail_rows > ROW_CACHE_MAX + 3)
        avail_rows = ROW_CACHE_MAX + 3;
    for (int i = 0; i < display_n && row < avail_rows; i++) {
        const Process *p = procs[i];
        int attr;
        static const int alt_colors[] = {CP_WHITE, CP_YELLOW};
        if (i == ui->selected)
            attr = COLOR_PAIR(CP_HIGHLIGHT);
        else if (p->rss_kb > RSS_GIB)
            attr = COLOR_PAIR(CP_RED) | A_BOLD;
        else
            attr = COLOR_PAIR(alt_colors[i & 1]);

        fmt_mem(mem, sizeof(mem), p->rss_kb);
        double mem_pct = (mem_total_kb != 0)
                             ? (double)p->rss_kb * 100.0 / (double)mem_total_kb
                             : 0.0;

        RowCache *c = &row_cache[row];
        if (!c->used || c->attr != attr) {
            char line[96];
            snprintf(line, sizeof(line), "%-7d %5.1f %4.1f %11s  %s",
                     p->pid, (double)p->cpu_pct, mem_pct, mem, p->name);
            if (!c->used || strcmp(c->txt, line) != 0) {
                attrset(attr);
                mvprintw(row, 2, "%s", line);
                clrtoeol();
                attrset(A_NORMAL);
                memcpy(c->txt, line, sizeof(c->txt));
                c->attr = attr;
            }
            c->used = 1;
        }
        row++;
    }

    for (; row < avail_rows; row++) {
        RowCache *c = &row_cache[row];
        if (c->used) {
            move(row, 2);
            clrtoeol();
            c->used = 0;
        }
    }

    attrset(A_NORMAL);
    mvhline(avail_rows, 0, ACS_HLINE, maxx);
    mvaddch(avail_rows, 0, ACS_LLCORNER);
    mvaddch(avail_rows, maxx - 1, ACS_LRCORNER);
    if (avail_rows > 1) {
        mvvline(1, 0, ACS_VLINE, avail_rows - 1);
        mvvline(1, maxx - 1, ACS_VLINE, avail_rows - 1);
    }
    mvaddch(0, 0, ACS_ULCORNER);
    mvaddch(0, maxx - 1, ACS_URCORNER);

    if (ui->filter_active) {
        curs_set(1);
        mvprintw(avail_rows, 0, " Filter: %s", ui->filter);
        clrtoeol();
    }

    if (ui->show_help) {
        static const char * const help_lines[] = {
            " [?] Toggle help",  " [j/Down] Move down",
            " [Up]     Move up", " [PgUp/Dn] Page",
            " [g/G]   Top/End",  " [s]      Cycle sort",
            " [/]      Filter",  " [+/-]    Interval",
            " [k]      Kill process", " [q]      Quit"
        };
        enum { HELP_COUNT = 10 };
        int hy = maxy / 2 - HELP_COUNT / 2;
        if (hy < 1) hy = 1;
        int hx = maxx / 2 - 18;
        if (hx < 2) hx = 2;
        attrset(COLOR_PAIR(CP_HIGHLIGHT));
        for (int r = hy; r < hy + HELP_COUNT + 1 && r < avail_rows; r++)
            mvhline(r, hx, ' ', 36);
        for (int i = 0; i < HELP_COUNT; i++)
            mvprintw(hy + i, hx, "%s", help_lines[i]);
        attrset(A_NORMAL);
    }

    refresh();
}

__attribute__((const, always_inline))
static inline double absd(double d) {
    return d < 0 ? -d : d;
}

int main(int argc, char **argv) {
    long ps = sysconf(_SC_PAGESIZE);
    if (ps > 0) kb_per_page = (unsigned long)ps / 1024ul;
    long clk = sysconf(_SC_CLK_TCK);
    if (clk > 0) hz = clk;
    read_file_num("/proc/meminfo", "MemTotal:", &mem_total_kb);

    int opt;
    double want_interval = -1.0;
    const char *sort_arg = NULL;
    const char *filter_arg = NULL;
    while ((opt = getopt(argc, argv, "d:s:f:vh")) != -1) {
        switch (opt) {
        case 'd':
            want_interval = strtod(optarg, NULL);
            break;
        case 's':
            sort_arg = optarg;
            break;
        case 'f':
            filter_arg = optarg;
            break;
        case 'v':
            printf("ProcLens v%s\n", VERSION);
            return 0;
        default:
            fprintf(stderr,
                    "Usage: proclens [-d sec] [-s rss|pid|name|cpu] [-f str] [-v]\n");
            return 1;
        }
    }

    struct sigaction sa = { .sa_handler = handle_signal };
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    init_ncurses();

    Process *procs = NULL;
    const Process **view = NULL;
    int cap = 0, vcap = 0;

    UIState ui = {
        .sort_mode = SORT_RSS,
        .interval_idx = 1
    };

    if (want_interval >= 0.0) {
        int bi = 0;
        for (int i = 1; i < (int)ARRAY_SIZE(intervals); i++)
            if (absd(intervals[i] - want_interval) < absd(intervals[bi] - want_interval))
                bi = i;
        ui.interval_idx = bi;
    }
    if (sort_arg != NULL) {
        static const struct { const char *n; int m; } sm[] = {
            {"rss", SORT_RSS}, {"pid", SORT_PID},
            {"name", SORT_NAME}, {"cpu", SORT_CPU}
        };
        for (int i = 0; i < (int)ARRAY_SIZE(sm); i++)
            if (strcmp(sort_arg, sm[i].n) == 0)
                ui.sort_mode = sm[i].m;
    }
    if (filter_arg != NULL) {
        size_t fl = strlen(filter_arg);
        if (fl >= sizeof(ui.filter)) fl = sizeof(ui.filter) - 1;
        memcpy(ui.filter, filter_arg, fl);
        ui.filter[fl] = '\0';
        ui.filter_len = (int)fl;
    }

    unsigned long long last_hash = 0;
    unsigned long long last_process_hash = 0;
    int need_scan = 1;
    int display_n = 0;
    unsigned long total_ram = 0;

    while (running) {
        int maxy, maxx;
        getmaxyx(stdscr, maxy, maxx);
        static int last_maxy = -1, last_maxx = -1;
        int resized = (maxy != last_maxy || maxx != last_maxx);
        last_maxy = maxy;
        last_maxx = maxx;
        if (unlikely(maxx < MIN_COLS || maxy < MIN_ROWS)) {
            erase();
            mvprintw(0, 0, "Terminal too small (%dx%d), need at least %dx%d", maxx, maxy, MIN_COLS, MIN_ROWS);
            refresh();
            if (getch() == 'q') break;
            continue;
        }

        if (need_scan) {
            ScanResult scan = scan_processes(&procs, &view, &cap, &vcap, &ui);
            display_n = scan.count;
            total_ram = scan.total_ram;
            last_process_hash = scan.process_hash;
            if (ui.selected >= display_n)
                ui.selected = display_n ? display_n - 1 : 0;
            if (ui.selected < 0) ui.selected = 0;
            need_scan = 0;
            if (!resized && !scan.changed) continue;
        }

        static int last_interval = -1;
        unsigned long long h = snap_hash(last_process_hash, display_n, total_ram, &ui);
        if (resized || h != last_hash) {
            last_hash = h;
            if (ui.interval_idx != last_interval) {
                last_interval = ui.interval_idx;
                timeout((int)(intervals[ui.interval_idx] * 1000));
            }
            render_ui(view, display_n, total_ram, &ui, maxy, maxx);
        }

        int action = handle_input(&ui, view, display_n, maxy);

        if (action == INPUT_QUIT) break;
        if (action == INPUT_REDRAW) continue;
        need_scan = 1;
    }

    free(procs);
    free(view);
    endwin();
    return 0;
}
