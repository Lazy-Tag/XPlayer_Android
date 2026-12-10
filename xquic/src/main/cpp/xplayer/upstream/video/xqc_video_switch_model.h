#ifndef XQC_VIDEO_SWITCH_MODEL_H
#define XQC_VIDEO_SWITCH_MODEL_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct xqc_switch_model_s {
    /* data */
    double    total_len_s;
    double   *switch_times;
    uint32_t *switch_counts;
    uint64_t *prefix_counts;
    int       n_switch;
    uint64_t  total_count;

    /* sampled */
    double    t_switch;

    /* rng */
    uint32_t  rng_state;

    /* grid cache */
    double    dt;
    double    grid_dt;
    int       grid_n;
    double   *grid_cdf;
    double   *grid_int_surv;

    /* meta */
    char     *loaded_file;

    /* option: if >0 use Uniform([0, min(k, T)]) */
    double    uniform_k_s;
} xqc_switch_model_t;

extern const char *xqc_switch_model_dir;

xqc_switch_model_t *xqc_switch_model_create(const char *dir,
                                            unsigned int seed,
                                            double k_uniform_s,
                                            const char *global_dir);
xqc_switch_model_t *xqc_switch_model_create_from_file(const char *filepath);
int xqc_switch_model_loaded_id(const xqc_switch_model_t *m);

bool   xqc_switch_model_rebuild(xqc_switch_model_t *m);
void   xqc_switch_model_destroy(xqc_switch_model_t *m);

double xqc_switch_model_cdf(const xqc_switch_model_t *m, double t);
double xqc_switch_model_cond_cdf(const xqc_switch_model_t *m, double t, double t_start);
double xqc_switch_model_cond_survival(const xqc_switch_model_t *m, double t, double t_start);

double xqc_switch_model_expect_interval(const xqc_switch_model_t *m, double t0, double L);


static inline bool xqc_switch_model_should_switch(const xqc_switch_model_t *m,
                                                  double t_video) {
    return (m && t_video >= m->t_switch);
}

#endif /* XQC_VIDEO_SWITCH_MODEL_H */
