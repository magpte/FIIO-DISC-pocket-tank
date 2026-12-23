/* advisor_llm.c - the local 4-bit LLM advisor on the DISC (pthread version,
 * after sim/advisor_llm.c; the inference engine is common/llm/advisor_core.c).
 * A worker thread runs one decision at a time; the tank asks need-based.
 * Every decision is logged (DEBUG: fish, goal, urgency, confidence, ms). */
#define _GNU_SOURCE
#include "advisor.h"
#include "advisor_core.h"
#include "app.h"
#include "log.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *TAG = "llm";
static bool        g_loaded = false;
static uint8_t    *g_model_bytes = NULL;
static size_t      g_model_len, g_tok_len;

static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cv = PTHREAD_COND_INITIALIZER;
static char   g_req_state[400];
static int    g_req_fish = -1;
static goal_t g_resp_goal;
static int    g_resp_fish = -1;
static bool   g_busy = false;
static bool   g_pending[N_FISH_SLOTS];
static int    g_next = 0;
static uint8_t g_gen, g_req_gen, g_resp_gen;
bool advisor_llm_narrate = false;

/* stats for the status log */
static unsigned long g_decisions;
static int64_t g_us_sum, g_us_max, g_us_last, g_wait_sum;
static double  g_conf_sum;

static int64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

unsigned long advisor_llm_decisions(void) { return g_decisions; }
int64_t advisor_llm_avg_us(void) { return g_decisions ? g_us_sum / (int64_t)g_decisions : 0; }
int64_t advisor_llm_max_us(void) { return g_us_max; }
int64_t advisor_llm_last_us(void) { return g_us_last; }
double  advisor_llm_avg_conf(void) { return g_decisions ? g_conf_sum / (double)g_decisions : 0.0; }

static void *worker(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_mx);
        while (g_req_fish < 0) pthread_cond_wait(&g_cv, &g_mx);
        int fish = g_req_fish; uint8_t gen = g_req_gen;
        char state[400];
        strcpy(state, g_req_state);
        g_req_fish = -1;
        g_busy = true;
        pthread_mutex_unlock(&g_mx);

        /* DISC port (perf survey): where one decision's microseconds go, reset per decision */
        int ntok = 0;
        for (int i = 0; i < 6; i++) q4_prof_us[i] = 0;
        int64_t t0 = now_us();
        goal_t g = advisor_core_infer(state, &ntok);
        int64_t dt = now_us() - t0;
        const int64_t pf[6] = { q4_prof_us[0], q4_prof_us[1], q4_prof_us[2], q4_prof_us[3], q4_prof_us[4], q4_prof_us[5] };
        const int64_t pf_sum = pf[0] + pf[1] + pf[2] + pf[3] + pf[4] + pf[5];
        const int prompt_tok = advisor_core_last_prompt_tok();

        pthread_mutex_lock(&g_mx);
        g_resp_goal = g;
        g_resp_fish = fish; g_resp_gen = gen;
        g_busy = false;
        g_decisions++;
        g_us_sum += dt; g_us_last = dt;
        if (dt > g_us_max) g_us_max = dt;
        g_conf_sum += g.confidence;
        pthread_mutex_unlock(&g_mx);

        LOGD(TAG, "decision #%lu: slot %d gen %u -> %s urgency %.1f p=%.2f runner %s in %lld ms", g_decisions, fish, gen,
             g.id < GOAL_COUNT ? GOAL_NAMES[g.id] : "<none>", g.urgency, g.confidence,
             g.runner_up < GOAL_COUNT ? GOAL_NAMES[g.runner_up] : "-", (long long)(dt / 1000));
        /* TEMPORARY (perf survey): q4_prof_us stages (upstream q4_model.c): 0 matmuls, 1 attention,
           2 rmsnorm+quantize, 3 RoPE, 4 swiglu, 5 single-token forward(); other = embeddings, logits,
           softmax, tokenizer + driver overhead. Remove once the decision is made. */
        LOGI(TAG, "prof: prompt %d tok, out %d tok, %lld ms | matmul %.1f attn %.1f rmsq %.1f rope %.1f swiglu %.1f fw %.1f other %.1f",
             prompt_tok, ntok - prompt_tok, (long long)(dt / 1000),
             pf[0] / 1e3, pf[1] / 1e3, pf[2] / 1e3, pf[3] / 1e3, pf[4] / 1e3, pf[5] / 1e3, (dt - pf_sum) / 1e3);
        if (dt > 600000) LOGW(TAG, "slow inference: %lld ms (slot %d)", (long long)(dt / 1000), fish);
    }
    return NULL;
}

static uint8_t *slurp(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return NULL; }
    *n = (size_t)sz;
    uint8_t *b = malloc(*n);
    if (b && fread(b, 1, *n, f) != *n) { free(b); b = NULL; }
    fclose(f);
    return b;
}
static void *host_alloc(size_t n) { return calloc(1, n); }

bool advisor_llm_init(const char *model_path, const char *tok_path) {
    int64_t t0 = now_us();
    /* try next to the executable first, then the given path (an absolute path is used as it is: app_path() already
       hands one in, and joining it to app_dir() produced a useless "/a//a/..." probe that logged a warning) */
    char full[600];
    snprintf(full, sizeof full, "%s/%s", app_dir(), model_path);
    g_model_bytes = model_path[0] == '/' ? slurp(model_path, &g_model_len) : slurp(full, &g_model_len);
    if (!g_model_bytes) { LOGW(TAG, "model not at %s, trying %s", full, model_path); g_model_bytes = slurp(model_path, &g_model_len); }
    snprintf(full, sizeof full, "%s/%s", app_dir(), tok_path);
    uint8_t *tb = tok_path[0] == '/' ? slurp(tok_path, &g_tok_len) : slurp(full, &g_tok_len);
    if (!tb) { LOGW(TAG, "tokenizer not at %s, trying %s", full, tok_path); tb = slurp(tok_path, &g_tok_len); }
    if (!g_model_bytes || !tb) {
        LOGE(TAG, "model/tokenizer missing (%s, %s): rules advisor only", model_path, tok_path);
        return false;
    }
    if (!advisor_core_init(g_model_bytes, g_model_len, tb, g_tok_len, host_alloc, 0x1234567u)) {
        LOGE(TAG, "advisor_core_init refused model (%u B) / tokenizer (%u B)", (unsigned)g_model_len, (unsigned)g_tok_len);
        free(tb);
        return false;
    }
    free(tb);
    q4_clock_us = now_us;          /* TEMPORARY (perf survey): fills q4_prof_us per stage; NULL turns it off */
    pthread_t th;
    if (pthread_create(&th, NULL, worker, NULL) != 0) { LOGE(TAG, "pthread_create(llm worker) failed"); return false; }
    pthread_detach(th);
    g_loaded = true;
    LOGI(TAG, "LLM advisor up: model %u KB, tokenizer %u B, schema v%d, %s decoding, init %lld ms", (unsigned)(g_model_len / 1024),
         (unsigned)g_tok_len, advisor_core_schema(), advisor_core_sample ? "sampled" : "greedy", (long long)((now_us() - t0) / 1000));
    return true;
}

void advisor_llm_debug(const tank_t *t, int fish_idx) {
    if (!g_loaded) return;
    char s[400];
    advisor_core_encode(t, fish_idx, s, sizeof s);
    LOGI(TAG, "state: %s", s);
    int64_t t0 = now_us();
    goal_t g = advisor_core_infer(s, NULL);
    const float *p = advisor_core_last_probs();
    LOGI(TAG, "decision: %s urgency %.0f (p=%.2f, runner-up %s) in %lld ms", g.id < GOAL_COUNT ? GOAL_NAMES[g.id] : "<no change>", g.urgency, g.confidence,
         g.runner_up < GOAL_COUNT ? GOAL_NAMES[g.runner_up] : "-", (long long)((now_us() - t0) / 1000));
    char dist[240]; int o = 0;
    for (int i = 0; i < GOAL_COUNT && o < (int)sizeof dist - 16; i++) o += snprintf(dist + o, sizeof dist - (size_t)o, " %s=%.2f", GOAL_NAMES[i], p[i]);
    LOGI(TAG, "dist:%s", dist);
}

static int pick_next(const tank_t *t) {
    for (int k = 0; k < N_FISH_SLOTS; k++) {
        int i = (g_next + k) % N_FISH_SLOTS;
        if (g_pending[i] && !tank_swims(t, i)) g_pending[i] = false;
        if (!g_pending[i]) continue;
        const fish_t *f = &t->fish[i];
        bool urgent = f->hunger > 8.0f && f->goal.id != GOAL_SEEK_FOOD;
        if (urgent) return i;
    }
    for (int k = 0; k < N_FISH_SLOTS; k++) {
        int i = (g_next + k) % N_FISH_SLOTS;
        if (g_pending[i]) return i;
    }
    return -1;
}

goal_t advisor_llm(const tank_t *t, int fish_idx, bool request) {
    const fish_t *f = &t->fish[fish_idx];
    goal_t out = f->goal;
    if (!g_loaded) return out;

    pthread_mutex_lock(&g_mx);
    if (t->roster_shift != g_gen) {
        g_gen = t->roster_shift;
        memset(g_pending, 0, sizeof g_pending);
        if (g_resp_gen != g_gen) g_resp_fish = -1;
    }
    if (g_resp_fish == fish_idx && g_resp_gen != g_gen) g_resp_fish = -1;
    if (g_resp_fish == fish_idx) {
        if (g_resp_goal.id < GOAL_COUNT) out = g_resp_goal;
        g_resp_fish = -1;
    }
    if (request) g_pending[fish_idx] = true;
    if (!g_busy && g_req_fish < 0 && g_pending[fish_idx] && pick_next(t) == fish_idx) {
        g_pending[fish_idx] = false;
        g_next = (fish_idx + 1) % N_FISH_SLOTS;
        advisor_core_encode(t, fish_idx, g_req_state, sizeof g_req_state);
        g_req_fish = fish_idx; g_req_gen = g_gen;
        LOGD(TAG, "ask slot %d (%s): %s", fish_idx, t->fish[fish_idx].name, g_req_state);
        pthread_cond_signal(&g_cv);
    }
    pthread_mutex_unlock(&g_mx);
    return out;
}
