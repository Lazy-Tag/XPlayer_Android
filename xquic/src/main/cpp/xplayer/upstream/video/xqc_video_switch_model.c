#include "xqc_video_switch_model.h"
#include "xplayer_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <dirent.h>
#include <errno.h>

const char *xqc_switch_model_dir = NULL;

static inline double clip01(double x) {
    if (x < 0.0) return 0.0;
    if (x > 1.0) return 1.0;
    return x;
}

/* LCG: state = a*state + c (mod 2^32) */
static inline uint32_t lcg_next(uint32_t *st) {
    *st = (*st) * 1664525u + 1013904223u;
    return *st;
}

static inline int rand_int(uint32_t *st, int n) {
    if (n <= 0) return 0;
    uint32_t x = lcg_next(st);
    return (int)(x % (uint32_t)n);
}

static inline uint64_t rand_u64(uint32_t *st) {
    uint64_t hi = (uint64_t)lcg_next(st);
    uint64_t lo = (uint64_t)lcg_next(st);
    return (hi << 32) ^ lo;
}

static inline uint64_t rand_u64_bounded(uint32_t *st, uint64_t bound) {
    if (bound == 0) return 0;
    return rand_u64(st) % bound;
}

static char *xqc_strdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *p = (char*)malloc(n + 1);
    if (!p) return NULL;
    memcpy(p, s, n + 1);
    return p;
}

static int cmp_strptr(const void *a, const void *b) {
    const char * const *x = (const char * const *)a;
    const char * const *y = (const char * const *)b;
    return strcmp(*x, *y);
}

static int has_prefix(const char *s, const char *pre) {
    return strncmp(s, pre, strlen(pre)) == 0;
}

static int has_suffix(const char *s, const char *suf) {
    size_t ns = strlen(s), nf = strlen(suf);
    if (ns < nf) return 0;
    return strcmp(s + (ns - nf), suf) == 0;
}

static char *join_path(const char *dir, const char *fn) {
    size_t a = strlen(dir), b = strlen(fn);
    int need_slash = (a > 0 && dir[a - 1] != '/');
    size_t n = a + (need_slash ? 1 : 0) + b;
    char *p = (char*)malloc(n + 1);
    if (!p) return NULL;
    memcpy(p, dir, a);
    size_t off = a;
    if (need_slash) p[off++] = '/';
    memcpy(p + off, fn, b);
    p[n] = '\0';
    return p;
}

static char **list_video_files(const char *dir, int *out_n) {
    *out_n = 0;
    DIR *dp = opendir(dir);
    if (!dp) return NULL;

    int cap = 16;
    int n = 0;
    char **arr = (char**)malloc(sizeof(char*) * (size_t)cap);
    if (!arr) { closedir(dp); return NULL; }

    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        const char *name = de->d_name;
        if (!has_prefix(name, "video_")) continue;
        if (!has_suffix(name, ".txt")) continue;

        if (n == cap) {
            cap *= 2;
            char **tmp = (char**)realloc(arr, sizeof(char*) * (size_t)cap);
            if (!tmp) {
                for (int i = 0; i < n; ++i) free(arr[i]);
                free(arr);
                closedir(dp);
                return NULL;
            }
            arr = tmp;
        }
        arr[n++] = xqc_strdup(name);
    }
    closedir(dp);

    if (n == 0) {
        free(arr);
        return NULL;
    }

    qsort(arr, (size_t)n, sizeof(char*), cmp_strptr);
    *out_n = n;
    return arr;
}

typedef struct {
    double   t;
    uint32_t c;
} tcount_t;

static int cmp_tcount(const void *a, const void *b) {
    const tcount_t *x = (const tcount_t*)a;
    const tcount_t *y = (const tcount_t*)b;
    if (x->t < y->t) return -1;
    if (x->t > y->t) return 1;
    return 0;
}

static int model_id_from_path(const char *path)
{
    if (!path || path[0] == '\0') return -1;

    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;

    int id = -1;
    char tail = '\0';
    if (sscanf(base, "video_%d.txt%c", &id, &tail) == 1 && id >= 0) {
        return id;
    }
    return -1;
}

/* ---------- cache management ---------- */
static void free_grid_arrays(xqc_switch_model_t *m) {
    if (!m) return;
    free(m->grid_cdf);      m->grid_cdf = NULL;
    free(m->grid_int_surv); m->grid_int_surv = NULL;
    m->grid_n = 0;
    m->grid_dt = 0.0;
}

static void free_model_arrays(xqc_switch_model_t *m) {
    if (!m) return;
    free(m->switch_times);   m->switch_times = NULL;
    free(m->switch_counts);  m->switch_counts = NULL;
    free(m->prefix_counts);  m->prefix_counts = NULL;
    m->n_switch = 0;
    m->total_count = 0;
    free_grid_arrays(m);
}

/* exact CDF via binary search */
static double cdf_exact_bs(const xqc_switch_model_t *m, double t) {
    if (!m) return 0.0;
    double T = m->total_len_s;
    if (!(T > 0.0)) return 0.0;
    if (t <= 0.0) return 0.0;
    if (t >= T) return 1.0;

    int n = m->n_switch;
    if (n <= 0 || !m->switch_times || !m->prefix_counts || m->total_count == 0) {
        return 0.0;
    }

    int lo = 0, hi = n;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (m->switch_times[mid] <= t) lo = mid + 1;
        else hi = mid;
    }
    int idx = lo - 1;
    if (idx < 0) return 0.0;

    uint64_t cnt_le = m->prefix_counts[idx];
    return clip01((double)cnt_le / (double)m->total_count);
}

/* O(1) grid interp */
static inline double grid_cdf_interp(const xqc_switch_model_t *m, double t) {
    double T = m->total_len_s;
    if (!(T > 0.0) || !m->grid_cdf || m->grid_n < 2) return 0.0;

    if (t <= 0.0) return 0.0;
    if (t >= T) return 1.0;

    double dt = m->grid_dt;
    int nbin = m->grid_n - 1;
    int idx = (int)floor(t / dt);
    if (idx < 0) idx = 0;
    if (idx >= nbin) idx = nbin - 1;

    double t0 = (double)idx * dt;
    double t1 = (double)(idx + 1) * dt;
    if (t1 > T) t1 = T;
    double h = t1 - t0;
    if (h <= 1e-12) return m->grid_cdf[idx];

    double f0 = m->grid_cdf[idx];
    double f1 = m->grid_cdf[idx + 1];
    double a = (t - t0) / h;
    return clip01(f0 + a * (f1 - f0));
}

static inline double grid_int_surv_interp(const xqc_switch_model_t *m, double t) {
    double T = m->total_len_s;
    if (!(T > 0.0) || !m->grid_int_surv || !m->grid_cdf || m->grid_n < 2) return 0.0;

    if (t <= 0.0) return 0.0;
    if (t >= T) return m->grid_int_surv[m->grid_n - 1];

    double dt = m->grid_dt;
    int nbin = m->grid_n - 1;
    int idx = (int)floor(t / dt);
    if (idx < 0) idx = 0;
    if (idx >= nbin) idx = nbin - 1;

    double t0 = (double)idx * dt;
    double t1 = (double)(idx + 1) * dt;
    if (t1 > T) t1 = T;
    double h = t1 - t0;
    if (h <= 1e-12) return m->grid_int_surv[idx];

    double I0 = m->grid_int_surv[idx];
    double F0 = m->grid_cdf[idx];
    double F1 = m->grid_cdf[idx + 1];
    double S0 = 1.0 - F0;
    double S1 = 1.0 - F1;

    double a = (t - t0) / h;
    double St = S0 + a * (S1 - S0);

    double d = t - t0;
    return I0 + 0.5 * (S0 + St) * d;
}

static int build_grid_cache(xqc_switch_model_t *m) {
    if (!m) return 0;
    free_grid_arrays(m);

    double T = m->total_len_s;
    if (!(T > 0.0)) return 0;

    double dt = (m->dt > 0.0) ? m->dt : 0.05;
    if (dt <= 1e-9) dt = 0.05;

    int nbin = (int)ceil(T / dt);
    if (nbin < 1) nbin = 1;
    int gn = nbin + 1;

    double *gcdf = (double*)malloc(sizeof(double) * (size_t)gn);
    double *gint = (double*)malloc(sizeof(double) * (size_t)gn);
    if (!gcdf || !gint) {
        free(gcdf); free(gint);
        return 0;
    }

    if (m->n_switch <= 0 || !m->switch_times || !m->switch_counts || m->total_count == 0) {
        for (int i = 0; i < gn; ++i) {
            double ti = (double)i * dt;
            gcdf[i] = (ti >= T) ? 1.0 : 0.0;
        }
        gint[0] = 0.0;
        for (int i = 1; i < gn; ++i) {
            double t0 = (double)(i - 1) * dt;
            double t1 = (double)i * dt;
            if (t0 > T) t0 = T;
            if (t1 > T) t1 = T;
            double h = t1 - t0;
            double S0 = 1.0 - gcdf[i - 1];
            double S1 = 1.0 - gcdf[i];
            gint[i] = gint[i - 1] + 0.5 * (S0 + S1) * h;
        }
        m->grid_dt = dt;
        m->grid_n = gn;
        m->grid_cdf = gcdf;
        m->grid_int_surv = gint;
        return 1;
    }

    uint64_t cum = 0;
    int p = 0;

    gcdf[0] = 0.0;
    for (int i = 1; i < gn; ++i) {
        double ti = (double)i * dt;
        if (ti > T) ti = T;

        while (p < m->n_switch && m->switch_times[p] <= ti) {
            cum += (uint64_t)m->switch_counts[p];
            p++;
        }

        gcdf[i] = clip01((double)cum / (double)m->total_count);
    }
    gcdf[gn - 1] = 1.0;

    gint[0] = 0.0;
    for (int i = 1; i < gn; ++i) {
        double t0 = (double)(i - 1) * dt;
        double t1 = (double)i * dt;
        if (t0 > T) t0 = T;
        if (t1 > T) t1 = T;
        double h = t1 - t0;
        double S0 = 1.0 - gcdf[i - 1];
        double S1 = 1.0 - gcdf[i];
        gint[i] = gint[i - 1] + 0.5 * (S0 + S1) * h;
    }

    m->grid_dt = dt;
    m->grid_n = gn;
    m->grid_cdf = gcdf;
    m->grid_int_surv = gint;
    return 1;
}

static int load_one_file(xqc_switch_model_t *m, const char *filepath) {
    FILE *fp = fopen(filepath, "r");
    if (!fp) return 0;

    char line[512];

    if (!fgets(line, sizeof(line), fp)) {
        fclose(fp);
        return 0;
    }
    char *endp = NULL;
    double total = strtod(line, &endp);
    if (!(total > 0.0)) {
        fclose(fp);
        return 0;
    }

    int cap = 128;
    int n = 0;
    tcount_t *arr = (tcount_t*)malloc(sizeof(tcount_t) * (size_t)cap);
    if (!arr) { fclose(fp); return 0; }

    while (fgets(line, sizeof(line), fp)) {
        char *p = line;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
        if (*p == '\0' || *p == '#') continue;

        double t = -1.0;
        long long cnt_ll = 1;
        int k = sscanf(p, "%lf %lld", &t, &cnt_ll);
        if (k <= 0) continue;
        if (!(t >= 0.0)) continue;
        if (t >= total) continue;
        if (k == 1) cnt_ll = 1;
        if (cnt_ll <= 0) continue;

        if (n == cap) {
            cap *= 2;
            tcount_t *tmp = (tcount_t*)realloc(arr, sizeof(tcount_t) * (size_t)cap);
            if (!tmp) { free(arr); fclose(fp); return 0; }
            arr = tmp;
        }
        arr[n].t = t;
        arr[n].c = (uint32_t)((cnt_ll > (long long)UINT32_MAX) ? UINT32_MAX : cnt_ll);
        n++;
    }
    fclose(fp);

    if (n <= 0) {
        free(arr);
        free_model_arrays(m);
        m->total_len_s = total;
        free(m->loaded_file);
        m->loaded_file = xqc_strdup(filepath);
        (void)build_grid_cache(m);
        return 1;
    }

    qsort(arr, (size_t)n, sizeof(tcount_t), cmp_tcount);

    double   *times  = (double*)malloc(sizeof(double) * (size_t)n);
    uint32_t *counts = (uint32_t*)malloc(sizeof(uint32_t) * (size_t)n);
    uint64_t *prefix = (uint64_t*)malloc(sizeof(uint64_t) * (size_t)n);
    if (!times || !counts || !prefix) {
        free(arr);
        free(times); free(counts); free(prefix);
        return 0;
    }

    int msz = 0;
    for (int i = 0; i < n; ) {
        double t0 = arr[i].t;
        uint64_t sumc = 0;
        int j = i;
        while (j < n && arr[j].t == t0) {
            sumc += (uint64_t)arr[j].c;
            j++;
        }
        times[msz]  = t0;
        counts[msz] = (uint32_t)((sumc > (uint64_t)UINT32_MAX) ? UINT32_MAX : sumc);
        msz++;
        i = j;
    }
    free(arr);

    uint64_t tot = 0;
    for (int i = 0; i < msz; ++i) {
        tot += (uint64_t)counts[i];
        prefix[i] = tot;
    }

    free_model_arrays(m);
    m->switch_times  = times;
    m->switch_counts = counts;
    m->prefix_counts = prefix;
    m->n_switch      = msz;
    m->total_count   = tot;
    m->total_len_s   = total;

    free(m->loaded_file);
    m->loaded_file = xqc_strdup(filepath);

    (void)build_grid_cache(m);
    return 1;
}

static int load_global_model_file(xqc_switch_model_t *m, const char *dir) {
    if (!dir || dir[0] == '\0') return 1;

    int nfiles = 0;
    char **files = list_video_files(dir, &nfiles);
    if (!files || nfiles <= 0) return 0;

    int pick = 0;
    for (int i = 0; i < nfiles; ++i) {
        if (strcmp(files[i], "video_global.txt") == 0) {
            pick = i;
            break;
        }
    }

    char *full = join_path(dir, files[pick]);

    for (int i = 0; i < nfiles; ++i) free(files[i]);
    free(files);

    if (!full) return 0;
    int ok = load_one_file(m, full);
    free(full);
    return ok;
}

/* ---------- sampling ---------- */
static void xqc_switch_model_sample_switch_time(xqc_switch_model_t *m) {
    if (!m) return;

    double T = m->total_len_s;
    if (!(T > 0.0)) { m->t_switch = 0.0; return; }

    double k = m->uniform_k_s;
    if (fabs(k) > 1e-6) {
        double upper = (k < T) ? k : T;
        uint32_t r = lcg_next(&m->rng_state);
        double u = (double)r / 4294967296.0; /* [0,1) */
        double t = u * upper;
        if (t < 0.0) t = 0.0;
        if (t > T) t = T;
        m->t_switch = t;
        return;
    }

    if (m->n_switch <= 0 || !m->switch_times || !m->prefix_counts || m->total_count == 0) {
        m->t_switch = T; /* original no-sample semantics */
        return;
    }

    uint64_t r = rand_u64_bounded(&m->rng_state, m->total_count);

    int lo = 0, hi = m->n_switch;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (m->prefix_counts[mid] > r) hi = mid;
        else lo = mid + 1;
    }
    int idx = lo;
    if (idx < 0) idx = 0;
    if (idx >= m->n_switch) idx = m->n_switch - 1;

    double t = m->switch_times[idx];
    if (t < 0.0) t = 0.0;
    if (t > T) t = T;
    m->t_switch = t;
}

/* ---------- create / rebuild / destroy ---------- */
xqc_switch_model_t *xqc_switch_model_create(const char *dir,
                                            unsigned int seed,
                                            double k_uniform_s,
                                            const char *global_dir)
{
    if (!dir || dir[0] == '\0') dir = getenv("XQC_SWITCH_MODEL_DIR");
    if (!dir || dir[0] == '\0') return NULL;
    if (global_dir && global_dir[0] == '\0') global_dir = NULL;

    xqc_switch_model_t *m = (xqc_switch_model_t*)calloc(1, sizeof(*m));
    if (!m) return NULL;

    if (seed == 0) seed = 1u;
    m->rng_state = (uint32_t)seed;

    m->dt = XQC_CDF_DT;
    m->uniform_k_s = (k_uniform_s > 0.0) ? k_uniform_s : 0.0;

    int nfiles = 0;
    char **files = list_video_files(dir, &nfiles);
    if (!files || nfiles <= 0) {
        xqc_switch_model_destroy(m);
        return NULL;
    }

    int pick = rand_int(&m->rng_state, nfiles);
    char *full = join_path(dir, files[pick]);

    for (int i = 0; i < nfiles; ++i) free(files[i]);
    free(files);

    if (!full) {
        xqc_switch_model_destroy(m);
        return NULL;
    }

    if (!load_one_file(m, full)) {
        free(full);
        xqc_switch_model_destroy(m);
        return NULL;
    }
    free(full);

    xqc_switch_model_sample_switch_time(m);

    if (global_dir && global_dir[0] != '\0') {
        if (!load_global_model_file(m, global_dir)) {
            xqc_switch_model_destroy(m);
            return NULL;
        }
    }

    return m;
}

bool xqc_switch_model_rebuild(xqc_switch_model_t *m) {
    if (!m) return false;
    xqc_switch_model_sample_switch_time(m);
    return true;
}

xqc_switch_model_t *
xqc_switch_model_create_from_file(const char *filepath)
{
    if (!filepath || filepath[0] == '\0') return NULL;

    xqc_switch_model_t *m = (xqc_switch_model_t*)calloc(1, sizeof(*m));
    if (!m) return NULL;

    m->rng_state = 1u;
    m->dt = XQC_CDF_DT;

    if (!load_one_file(m, filepath)) {
        xqc_switch_model_destroy(m);
        return NULL;
    }

    xqc_switch_model_sample_switch_time(m);
    return m;
}

int
xqc_switch_model_loaded_id(const xqc_switch_model_t *m)
{
    return m ? model_id_from_path(m->loaded_file) : -1;
}

void xqc_switch_model_destroy(xqc_switch_model_t *m) {
    if (!m) return;
    free_model_arrays(m);
    free(m->loaded_file);
    free(m);
}

/* ---------- CDF / conditional / expectation ---------- */
double xqc_switch_model_cdf(const xqc_switch_model_t *m, double t) {
    if (!m) return 0.0;
    double T = m->total_len_s;
    if (!(T > 0.0)) return 0.0;

    if (t <= 0.0) return 0.0;
    if (t >= T) return 1.0;

    double F = 0.0;
    if (m->grid_cdf && m->grid_n >= 2) F = grid_cdf_interp(m, t);
    else F = cdf_exact_bs(m, t);

    return clip01(F);
}

double xqc_switch_model_cond_cdf(const xqc_switch_model_t *m,
                                 double t, double t_start)
{
    if (!m) return 0.0;
    double T = m->total_len_s;
    if (!(T > 0.0)) return 0.0;

    if (t_start < 0.0) t_start = 0.0;
    if (t_start > T) t_start = T;
    if (t <= t_start) return 0.0;

    double Ft = xqc_switch_model_cdf(m, t);
    if (t_start <= 0.0) return Ft;

    double Fs = xqc_switch_model_cdf(m, t_start);
    if (Fs >= 1.0 - 1e-12) return 1.0;

    double denom = 1.0 - Fs;
    if (denom <= 1e-12) return 1.0;

    return clip01((Ft - Fs) / denom);
}

double xqc_switch_model_cond_survival(const xqc_switch_model_t *m,
                                      double t, double t_start)
{
    return 1.0 - xqc_switch_model_cond_cdf(m, t, t_start);
}

double xqc_switch_model_expect_interval(const xqc_switch_model_t *m,
                                        double t0, double L)
{
    if (!m) return 0.0;

    double T = m->total_len_s;
    if (!(T > 0.0)) return 0.0;

    if (t0 < 0.0) t0 = 0.0;
    if (L > T) L = T;
    if (L <= t0) return 0.0;

    if (m->grid_int_surv && m->grid_cdf && m->grid_n >= 2) {
        double Ft0 = grid_cdf_interp(m, t0);
        double S0 = 1.0 - Ft0;
        if (S0 <= 1e-12) return 0.0;

        double IL  = grid_int_surv_interp(m, L);
        double It0 = grid_int_surv_interp(m, t0);
        double numer = IL - It0;
        if (numer < 0.0) numer = 0.0;
        return numer / S0;
    }

    double dt_base = (m->dt > 0.0) ? m->dt : 0.05;

    double F_t0 = xqc_switch_model_cdf(m, t0);
    double denom = 1.0 - F_t0;
    if (denom <= 1e-12) return 0.0;

    double val = 0.0;
    double t = t0;
    while (t < L) {
        double dt = dt_base;
        if (t + dt > L) dt = L - t;

        double t_mid = t + 0.5 * dt;
        double F_mid = xqc_switch_model_cdf(m, t_mid);
        val += ((1.0 - F_mid) / denom) * dt;
        t += dt;
    }
    return val;
}
