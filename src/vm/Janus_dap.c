#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <limits.h>
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>

#include "vm_types.h"
#include "vm_debug.h"
#include "vm_panic.h"
#include "Kairos_core.h"

/*
 * Janus_dap.c: API del debugger (libvm_dap.so, dap.so)
 *
 * Ogni thread del programma ha il suo stato e il suo comando (vm_dbgthr.h,
 * gancio in vm_debug.h). Qui ci sono i comandi:
 *
 *   - passo avanti e passo indietro di UN thread (gli altri restano dove
 *     sono): un passo indietro su ssend/srecv disfa il rendez-vous in tutti e
 *     due i thread insieme, e viene rifiutato se il partner e' gia' andato
 *     oltre (il messaggio dice che cosa va disfatto prima);
 *   - continua (tutti i thread, fino a un breakpoint: allora si fermano tutti);
 *   - undo causale: data un'azione (thread e indice nella sua storia, o riga),
 *     se ne calcola la chiusura causale (le azioni successive dello stesso
 *     thread, i partner dei rendez-vous, i rami lanciati da un par, e cosi'
 *     via transitivamente) e la si disfa tutta, in un ordine valido; ogni
 *     altro thread resta dov'e'.
 *
 * I comandi si danno solo quando nessun thread sta eseguendo (ctl_wait_quiet)
 * e aspettano che tutti si siano fermati di nuovo.
 */

void invert_op_to_line(VM *vm, const char *frame_name, char *buffer,
                       uint start, uint stop, int honor_if_line_skip);
void vm_dbg_set_self(DbgThr *t);   /* Janus.c */
void vm_debug_start(const char *bytecode, VMDebugState *dbg);
void vm_debug_stop(VMDebugState *dbg);
int vm_debug_step(VMDebugState *dbg);
int vm_debug_continue(VMDebugState *dbg);
int vm_debug_step_thread(VMDebugState *dbg, int tid);
int vm_debug_step_back_thread(VMDebugState *dbg, int tid);
int vm_debug_undo_causal(VMDebugState *dbg, int tid, int idx);
int vm_debug_undo_causal_line(VMDebugState *dbg, int tid, int line);
int vm_debug_find_action(VMDebugState *dbg, int tid, int line);
int vm_debug_find_action_thread(VMDebugState *dbg, int tid, int line);
int vm_debug_causal_preview_json_ext(VMDebugState *dbg, int tid, int idx, char *out, int outsz);
int vm_debug_threads_json_ext(VMDebugState *dbg, char *out, int outsz);
int vm_debug_history_json_ext(VMDebugState *dbg, int tid, char *out, int outsz);
int vm_debug_vars_json_thread_ext(VMDebugState *dbg, int tid, char *out, int outsz);
int vm_debug_report_ext(VMDebugState *dbg, char *out, int outsz);
int vm_debug_focus_thread(VMDebugState *dbg);

/* Stato globale del debugger (usato dall'API esterna). */
static VM       *g_debug_vm       = NULL;
VMDebugState    *g_debug_dbg      = NULL;
static char     *g_debug_buf      = NULL;
static pthread_t g_debug_tid;

static void *debug_exec_thread(void *arg)
{
    FILE *f = fopen("/tmp/kairos-vm.log", "a");
    if (f) { fprintf(f, "debug_exec_thread started\n"); fclose(f); }

    DbgThr *main_thr = (DbgThr *)arg;
    vm_dbg_set_self(main_thr);
    vm_exec(g_debug_vm, g_debug_buf);
    vm_dump(g_debug_vm);
    vm_dbg_set_self(NULL);

    if (g_debug_dbg) {
        pthread_mutex_lock(&g_debug_dbg->pause_mtx);
        main_thr->state = DBG_T_DONE;
        g_debug_dbg->mode = VM_MODE_DONE;
        pthread_cond_broadcast(&g_debug_dbg->pause_cond);
        pthread_mutex_unlock(&g_debug_dbg->pause_mtx);

        if (!g_debug_dbg->shutting_down) {
            pthread_mutex_lock(&g_debug_dbg->pause_mtx);
            /* Si esce anche allo spegnimento: vm_debug_stop rimette DONE e
               questo thread, se non si e' ancora risvegliato, lo rivedrebbe. */
            while (g_debug_dbg->mode == VM_MODE_DONE && !g_debug_dbg->shutting_down)
                pthread_cond_wait(&g_debug_dbg->pause_cond, &g_debug_dbg->pause_mtx);
            pthread_mutex_unlock(&g_debug_dbg->pause_mtx);
        }

        if (g_debug_dbg->on_pause)
            g_debug_dbg->on_pause(-1, "done", g_debug_dbg->userdata);
    }
    return NULL;
}

/* ======================================================================
 *  Testo che cresce (messaggi e resoconti)
 * ====================================================================== */

typedef struct { char *p; size_t n, cap; } Sb;

static void sb_printf(Sb *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (k <= 0) return;
    if (b->n + (size_t)k + 1 > b->cap) {
        size_t nc = b->cap ? b->cap : 128;
        while (nc < b->n + (size_t)k + 1) nc *= 2;
        char *np = (char *)realloc(b->p, nc);
        if (!np) return;
        b->p = np;
        b->cap = nc;
    }
    va_start(ap, fmt);
    vsnprintf(b->p + b->n, (size_t)k + 1, fmt, ap);
    va_end(ap);
    b->n += (size_t)k;
}

static const char *sb_str(Sb *b) { return b->p ? b->p : ""; }

/* Le righe sorgente delle azioni [from, to] di un thread, senza ripetere
 * righe uguali consecutive ("12, 13, 12"). */
static void sb_lines(Sb *b, DbgThr *t, int from, int to)
{
    int last = -1, first = 1;
    for (int k = from; k <= to && k <= t->hist_top; k++) {
        if (k < 0) continue;
        int l = t->hist[k].line;
        if (l == last) continue;
        sb_printf(b, first ? "%d" : ", %d", l);
        first = 0;
        last = l;
    }
}

static void ctl_set_report(VMDebugState *d, const char *s)
{
    free(d->report);
    d->report = (s && *s) ? strdup(s) : NULL;
}

/* ======================================================================
 *  Comandi ai thread (sotto pause_mtx)
 * ====================================================================== */

static int ctl_live(DbgThr *t) { return t && !t->dead && t->state != DBG_T_DONE; }

/* Nessun thread sta eseguendo: ognuno e' fermo prima di un'istruzione, in
 * attesa (partner, rami del par, canale), in fondo al suo ramo o finito. */
static int ctl_quiet(VMDebugState *d)
{
    if (d->mode == VM_MODE_DONE) return 1;
    for (int i = 0; i < d->nthr; i++) {
        DbgThr *t = d->thr[i];
        if (!t->dead && t->state == DBG_T_RUN) return 0;
    }
    return 1;
}

static void ctl_wait_quiet(VMDebugState *d)
{
    while (!ctl_quiet(d))
        pthread_cond_wait(&d->pause_cond, &d->pause_mtx);
}

static void ctl_set_focus(VMDebugState *d, DbgThr *t)
{
    if (!t) return;
    d->focus = t;
    d->current_line = t->line;
    vm_name_set(&d->current_frame, &d->current_frame_cap, vm_name_get(t->frame));
}

/* Il thread da mostrare: quello indicato se e' fermo, altrimenti chi si e'
 * fermato su un breakpoint, il focus di prima, il primo thread fermo. */
static void ctl_refocus(VMDebugState *d, DbgThr *pref)
{
    DbgThr *c = NULL;
    if (ctl_live(pref) && pref->state == DBG_T_PAUSE) c = pref;
    if (!c && ctl_live(d->stop_thr) && d->stop_thr->state == DBG_T_PAUSE) c = d->stop_thr;
    if (!c && ctl_live(d->focus) && d->focus->state == DBG_T_PAUSE) c = d->focus;
    for (int i = 0; !c && i < d->nthr; i++)
        if (ctl_live(d->thr[i]) && d->thr[i]->state == DBG_T_PAUSE) c = d->thr[i];
    if (!c && ctl_live(pref)) c = pref;
    for (int i = 0; !c && i < d->nthr; i++)
        if (ctl_live(d->thr[i])) c = d->thr[i];
    if (c) ctl_set_focus(d, c);
}

static void ctl_issue(DbgThr *t, DbgCmd c)
{
    t->cmd = c;
    t->go = 1;
    if (t->state == DBG_T_PAUSE || t->state == DBG_T_WAITCOMM || t->state == DBG_T_END)
        t->state = DBG_T_RUN;
}

static int ctl_result(VMDebugState *d)
{
    if (d->mode == VM_MODE_DONE) return -1;
    if (d->nthr > 0 && d->thr[0]->state == DBG_T_DONE) return -1;   /* programma finito */
    return d->current_line;
}

/* ======================================================================
 *  Unita' di undo e chiusura causale
 * ====================================================================== */

/* Il punto della storia (<= target) a cui il thread arriva disfacendo unita'
 * intere a partire dalla cima: un'azione nel frame corrente; una call (o un
 * par) completata, intera; l'uscita all'indietro dalla procedura in cui il
 * thread si trova, quando non vi ha fatto nulla. Un target dentro una call
 * completata si arrotonda alla sua CALL. */
static int ctl_unit_start(DbgThr *t, int target)
{
    int cd = t->depth, idx = t->hist_top, s = idx + 1;
    while (idx >= 0 && idx >= target) {
        ExecRecord *r = &t->hist[idx];
        if (r->depth < cd) {            /* uscita dalla call: toglie la CALL */
            s = idx;
            cd = r->depth;
            idx--;
            continue;
        }
        if (r->depth > cd) {            /* dentro una call completata */
            int j = idx;
            while (j > 0 && t->hist[j].depth != cd) j--;
            s = j;
            idx = j - 1;
            continue;
        }
        s = idx;
        idx--;
    }
    return s;
}

/* Chiusura causale. tgt[i] (per il thread di id i+1) e' il primo indice
 * della sua storia da disfare (INT_MAX: niente). Si abbassa finche' non
 * contiene tutto cio' che dipende da quel che contiene gia':
 *   - le azioni successive dello stesso thread (tgt e' un suffisso), ad
 *     unita' intere (ctl_unit_start);
 *   - per ogni rendez-vous fra le azioni da disfare, l'azione del partner;
 *   - per ogni par lanciato fra le azioni da disfare, tutti i suoi rami;
 *   - per un'azione dentro un par gia' completato, il par intero nel padre
 *     (il join dipende dall'ultima azione di ogni ramo). */
static void ctl_closure(VMDebugState *d, int *tgt)
{
    int changed = 1;
#define LOWER(th, v) do { \
        int _i = (th)->id - 1; \
        if ((v) < tgt[_i]) { tgt[_i] = (v); changed = 1; } \
    } while (0)
    while (changed) {
        changed = 0;
        for (int i = 0; i < d->nthr; i++) {
            DbgThr *t = d->thr[i];
            if (t->dead || tgt[i] == INT_MAX || tgt[i] > t->hist_top) continue;
            if (t->state == DBG_T_DONE) {
                DbgParGroup *g = t->group;
                if (g && g->parent) {
                    LOWER(g->parent, g->rec);
                    for (int k = 0; k < g->nkids; k++) LOWER(g->kids[k], 0);
                }
            } else {
                int b = ctl_unit_start(t, tgt[i]);
                if (b < tgt[i]) { tgt[i] = b; changed = 1; }
            }
            for (int k = tgt[i]; k <= t->hist_top; k++)
                if (t->hist[k].kind == DBG_REC_PAR && t->hist[k].par)
                    for (int j = 0; j < t->hist[k].par->nkids; j++)
                        LOWER(t->hist[k].par->kids[j], 0);
            for (int e = 0; e < d->nsync; e++) {
                DbgSync *y = &d->sync[e];
                if (!y->live) continue;
                if (y->s == t && y->si >= tgt[i]) LOWER(y->r, y->ri);
                if (y->r == t && y->ri >= tgt[i]) LOWER(y->s, y->si);
            }
        }
    }
#undef LOWER
}

static int *ctl_cut_new(VMDebugState *d)
{
    int *tgt = (int *)malloc(sizeof(int) * (size_t)(d->nthr ? d->nthr : 1));
    for (int i = 0; i < d->nthr; i++) tgt[i] = INT_MAX;
    return tgt;
}

/* Un thread della chiusura con azioni da disfare: vivo e da disfare. */
static int ctl_in_cut(VMDebugState *d, int *tgt, int i)
{
    DbgThr *t = d->thr[i];
    return !t->dead && tgt[i] != INT_MAX && tgt[i] <= t->hist_top;
}

/* Si puo' disfare? Ogni thread vivo da toccare dev'essere fermo prima di
 * un'istruzione (o in fondo al ramo, o ad aspettare i rami del suo par), non
 * dentro un'inversione o un'operazione su canale. */
static int ctl_check_cut(VMDebugState *d, int *tgt, Sb *why)
{
    for (int i = 0; i < d->nthr; i++) {
        if (!ctl_in_cut(d, tgt, i)) continue;
        DbgThr *t = d->thr[i];
        if (t->state == DBG_T_DONE) continue;   /* ramo di un par completato */
        if (t->opaque_pause && t->state == DBG_T_PAUSE) {
            sb_printf(why, "thread %s is stopped inside an uncall in progress (line %d): "
                           "step it forward out of the uncall first", t->name, t->line);
            return 0;
        }
        if (t->state == DBG_T_BLOCKED) {
            sb_printf(why, "thread %s is inside a channel operation (line %d)", t->name, t->line);
            return 0;
        }
        if (t->state == DBG_T_RUN) {
            sb_printf(why, "thread %s is running", t->name);
            return 0;
        }
    }
    return 1;
}

/* Disfa la chiusura: a giri, ogni thread fermo con azioni da disfare riceve
 * UNDO fino al suo target; un thread che aspetta i rami di un par disfa il
 * fork quando tutti i rami sono tornati al loro inizio (escono senza
 * eseguire). Dentro un giro i thread disfano in parallelo, ciascuno in
 * ordine inverso: i rendez-vous all'indietro si accoppiano come in avanti
 * (il partner esegue l'inversa della sua meta' nello stesso momento). */
static int ctl_run_cut(VMDebugState *d, int *tgt, Sb *why)
{
    for (;;) {
        if (d->mode == VM_MODE_DONE) {
            sb_printf(why, "the program stopped during the undo");
            if (d->last_error) sb_printf(why, ": %s", d->last_error);
            return 0;
        }
        int pending = 0, issued = 0;
        for (int i = 0; i < d->nthr; i++) {
            if (!ctl_in_cut(d, tgt, i)) continue;
            DbgThr *t = d->thr[i];
            if (t->state == DBG_T_DONE) continue;   /* lo disfa il par nel padre */
            pending++;
            if (t->state == DBG_T_PAUSE || t->state == DBG_T_WAITCOMM || t->state == DBG_T_END) {
                t->undo_target = tgt[i];
                ctl_issue(t, DBG_C_UNDO);
                issued++;
            } else if (t->state == DBG_T_JOIN) {
                DbgParGroup *g = (t->hist_top >= 0) ? t->hist[t->hist_top].par : NULL;
                if (!g || g->done) continue;
                int ready = 1;
                for (int k = 0; k < g->nkids && ready; k++) {
                    DbgThr *kid = g->kids[k];
                    if (kid->dead) continue;
                    if (kid->hist_top >= 0 ||
                        !(kid->state == DBG_T_PAUSE || kid->state == DBG_T_WAITCOMM ||
                          kid->state == DBG_T_END))
                        ready = 0;
                }
                if (!ready) continue;
                g->cancel = 1;
                for (int k = 0; k < g->nkids; k++)
                    if (!g->kids[k]->dead) ctl_issue(g->kids[k], DBG_C_ABORT);
                t->undo_target = tgt[i];
                t->cmd = DBG_C_UNDO;
                issued++;
            }
        }
        if (!pending) return 1;
        if (!issued) {
            sb_printf(why, "undo stopped: ");
            for (int i = 0; i < d->nthr; i++)
                if (ctl_in_cut(d, tgt, i) && d->thr[i]->state != DBG_T_DONE)
                    sb_printf(why, "thread %s (%s, line %d) ", d->thr[i]->name,
                              dbg_state_name(d->thr[i]->state), d->thr[i]->line);
            sb_printf(why, "cannot go further back");
            return 0;
        }
        d->stop_thr = NULL;
        pthread_cond_broadcast(&d->pause_cond);
        ctl_wait_quiet(d);
    }
}

/* Resoconto di una chiusura: per thread, le righe delle azioni da disfare;
 * poi i thread che non si toccano. */
static void ctl_describe_cut(VMDebugState *d, int *tgt, Sb *b)
{
    int any = 0;
    for (int i = 0; i < d->nthr; i++) {
        if (!ctl_in_cut(d, tgt, i)) continue;
        DbgThr *t = d->thr[i];
        int n = t->hist_top - tgt[i] + 1;
        sb_printf(b, "%s%s: %d action%s (line%s ", any ? "; " : "", t->name, n, n == 1 ? "" : "s",
                  n == 1 ? "" : "s");
        sb_lines(b, t, tgt[i], t->hist_top);
        sb_printf(b, ")");
        any = 1;
    }
    int first = 1;
    for (int i = 0; i < d->nthr; i++) {
        DbgThr *t = d->thr[i];
        if (!ctl_live(t) || ctl_in_cut(d, tgt, i)) continue;
        /* i rami di un par in corso che si disfa escono, non restano */
        if (t->group && t->group->parent && tgt[t->group->parent->id - 1] <= t->group->rec) continue;
        sb_printf(b, first ? "; unchanged: %s" : ", %s", t->name);
        first = 0;
    }
}

/* ======================================================================
 *  Avvio e arresto
 * ====================================================================== */

VMDebugState *vm_debug_new(void)
{
    VMDebugState *dbg = calloc(1, sizeof(VMDebugState));
    dbg_init(dbg);
    return dbg;
}

void vm_debug_free(VMDebugState *dbg)
{
    if (!dbg) return;
    dbg_destroy(dbg);
    free(dbg);
}

void vm_debug_start(const char *bytecode, VMDebugState *dbg)
{
    if (g_debug_vm) {
        if (g_debug_dbg) {
            pthread_mutex_lock(&g_debug_dbg->pause_mtx);
            g_debug_dbg->shutting_down = 1;
            g_debug_dbg->mode = VM_MODE_DONE;
            pthread_cond_broadcast(&g_debug_dbg->pause_cond);
            pthread_mutex_unlock(&g_debug_dbg->pause_mtx);
        }
        pthread_join(g_debug_tid, NULL);
        free(g_debug_buf);
        vm_free(g_debug_vm);
        free(g_debug_vm);
        g_debug_vm  = NULL;
        g_debug_buf = NULL;
    }

    g_debug_dbg = dbg;
    g_debug_vm  = calloc(1, sizeof(VM));
    g_debug_vm->dbg = dbg;

    if (!(dbg->output_pipe_rd > 0 && dbg->output_pipe_fd > 0)) {
        int fds[2];
        if (pipe(fds) == 0) {
            dbg->output_pipe_rd = fds[0];
            dbg->output_pipe_fd = fds[1];
            (void)fcntl(fds[1], F_SETFL, O_NONBLOCK);
            /* Pipe kernel default ~64 KiB: con migliaia di SHOW si riempie, write()
             * non bloccanti falliscono e l'output resta solo in out_buf fino alla pausa.
             * Su Linux alziamo il buffer (es. loop 10k × ~8 B ≈ 80 KiB). */
#if defined(__linux__) && defined(F_SETPIPE_SZ)
            (void)fcntl(fds[1], F_SETPIPE_SZ, 1024 * 1024);
#endif
        } else {
            dbg->output_pipe_rd = -1;
            dbg->output_pipe_fd = -1;
        }
    }

    char *normalized = normalize_bytecode_physical_lines(bytecode);
    if (!normalized) {
        vm_debug_panic("[DAP] normalizzazione bytecode failed\n");
        return;
    }

    size_t blen = strlen(normalized) + 1;
    g_debug_buf = malloc(blen);
    memcpy(g_debug_buf, normalized, blen);
    free(normalized);

    pthread_mutex_lock(&dbg->pause_mtx);
    dbg_registry_free(dbg);
    DbgThr *main_thr = dbg_thr_new(dbg, NULL, "main");
    main_thr->cmd = DBG_C_STEP;           /* si ferma alla prima istruzione */
    dbg->focus = main_thr;
    dbg->mode = VM_MODE_RUN;
    dbg->first_pause_reached = 0;
    dbg->shutting_down = 0;
    dbg->ignore_breakpoint_once_line = -1;
    pthread_mutex_unlock(&dbg->pause_mtx);

    pthread_create(&g_debug_tid, NULL, debug_exec_thread, main_thr);
    pthread_mutex_lock(&dbg->pause_mtx);
    ctl_wait_quiet(dbg);
    dbg->first_pause_reached = 1;
    ctl_refocus(dbg, main_thr);
    pthread_mutex_unlock(&dbg->pause_mtx);
}

/* ======================================================================
 *  Passi avanti
 * ====================================================================== */

/* Un passo del thread t: esegue la sua istruzione corrente e si ferma alla
 * successiva. Gli altri thread restano fermi; quelli fermi prima di un
 * rendez-vous con t lo completano insieme a lui. */
static void ctl_step(VMDebugState *d, DbgThr *t)
{
    if (!ctl_live(t)) {
        dbg_set_error(d, "step: no such thread");
        return;
    }
    switch (t->state) {
    case DBG_T_END: {
        Sb b = { 0 };
        sb_printf(&b, "step: thread %s has finished its branch and waits for the other "
                      "branches of its par", t->name);
        dbg_set_error(d, sb_str(&b));
        free(b.p);
        return;
    }
    case DBG_T_JOIN: {
        Sb b = { 0 };
        sb_printf(&b, "step: thread %s waits for the branches of its par (line %d): "
                      "step one of its branches", t->name, t->line);
        dbg_set_error(d, sb_str(&b));
        free(b.p);
        return;
    }
    case DBG_T_BLOCKED: {
        Sb b = { 0 };
        sb_printf(&b, "step: thread %s is inside a channel operation", t->name);
        dbg_set_error(d, sb_str(&b));
        free(b.p);
        return;
    }
    default: break;
    }
    d->stop_thr = NULL;
    ctl_issue(t, DBG_C_STEP);
    pthread_cond_broadcast(&d->pause_cond);
    ctl_wait_quiet(d);
    if (ctl_live(t) && t->state == DBG_T_WAITCOMM) {
        Sb b = { 0 };
        sb_printf(&b, "thread %s waits for its partner on the channel (line %d): step the "
                      "partner thread", t->name, t->line);
        ctl_set_report(d, sb_str(&b));
        free(b.p);
    }
    ctl_refocus(d, t);
}

int vm_debug_step_thread(VMDebugState *dbg, int tid)
{
    if (!dbg || dbg->mode == VM_MODE_DONE) return -1;
    pthread_mutex_lock(&dbg->pause_mtx);
    ctl_wait_quiet(dbg);
    dbg_set_error(dbg, NULL);
    ctl_set_report(dbg, NULL);
    if (dbg->mode != VM_MODE_DONE) ctl_step(dbg, dbg_thr_find(dbg, tid));
    int r = ctl_result(dbg);
    pthread_mutex_unlock(&dbg->pause_mtx);
    return r;
}

/* Passo del thread mostrato (API senza id): se non puo' avanzare (aspetta un
 * partner, i rami del suo par, o ha finito il suo ramo) avanza il primo
 * thread fermo. */
int vm_debug_step(VMDebugState *dbg)
{
    if (!dbg || dbg->mode == VM_MODE_DONE) return -1;
    pthread_mutex_lock(&dbg->pause_mtx);
    ctl_wait_quiet(dbg);
    dbg_set_error(dbg, NULL);
    ctl_set_report(dbg, NULL);
    if (dbg->mode != VM_MODE_DONE) {
        DbgThr *t = NULL;
        if (ctl_live(dbg->focus) && dbg->focus->state == DBG_T_PAUSE) t = dbg->focus;
        for (int i = 0; !t && i < dbg->nthr; i++)
            if (ctl_live(dbg->thr[i]) && dbg->thr[i]->state == DBG_T_PAUSE) t = dbg->thr[i];
        if (t) ctl_step(dbg, t);
        else dbg_set_error(dbg, "step: no thread can go on: every thread waits for a partner "
                                "or for the branches of its par");
    }
    int r = ctl_result(dbg);
    pthread_mutex_unlock(&dbg->pause_mtx);
    return r;
}

int vm_debug_continue(VMDebugState *dbg)
{
    if (!dbg || dbg->mode == VM_MODE_DONE) return -1;
    if (dbg->nthr > 0 && dbg->thr[0]->state == DBG_T_DONE) return -1;
    pthread_mutex_lock(&dbg->pause_mtx);
    ctl_wait_quiet(dbg);
    dbg_set_error(dbg, NULL);
    ctl_set_report(dbg, NULL);
    /* Ogni thread riparte dall'istruzione su cui e' fermo (anche se ha un
     * breakpoint): non serve piu' ignorarlo una volta. */
    dbg->ignore_breakpoint_once_line = -1;
    dbg->stop_thr = NULL;
    for (int i = 0; i < dbg->nthr; i++) {
        DbgThr *t = dbg->thr[i];
        if (!ctl_live(t)) continue;
        if (t->state == DBG_T_PAUSE || t->state == DBG_T_WAITCOMM) ctl_issue(t, DBG_C_CONT);
        else if (t->state != DBG_T_END) t->cmd = DBG_C_CONT;   /* ripartira' continuando */
    }
    pthread_cond_broadcast(&dbg->pause_cond);
    ctl_wait_quiet(dbg);

    int result = ctl_result(dbg);
    if (dbg->mode == VM_MODE_DONE) {
        dbg->mode = VM_MODE_IDLE;
        pthread_cond_broadcast(&dbg->pause_cond);
    } else {
        if (!dbg->stop_thr) {
            int paused = 0;
            for (int i = 0; i < dbg->nthr; i++)
                if (ctl_live(dbg->thr[i]) && dbg->thr[i]->state == DBG_T_PAUSE) paused = 1;
            if (!paused)
                dbg_set_error(dbg, "continue: no thread can go on: every thread waits for a "
                                   "partner or for the branches of its par (deadlock)");
        }
        ctl_refocus(dbg, dbg->stop_thr);
        result = ctl_result(dbg);
    }
    pthread_mutex_unlock(&dbg->pause_mtx);
    return result;
}

/* ======================================================================
 *  Passo indietro di un thread
 * ====================================================================== */

/* Passo indietro del thread t: disfa la sua ultima azione (un'unita':
 * un'istruzione, una call o un par completati, l'uscita all'indietro dalla
 * procedura). Se l'azione e' un rendez-vous si disfa insieme alla meta' del
 * partner, purche' questa sia l'ultima azione del partner; altrimenti il
 * passo viene rifiutato e il messaggio dice che cosa va disfatto prima. */
static void ctl_step_back(VMDebugState *d, DbgThr *t)
{
    Sb why = { 0 };
    if (!ctl_live(t)) { dbg_set_error(d, "step back: no such thread"); return; }
    if (t->state == DBG_T_JOIN) {
        sb_printf(&why, "step back: thread %s waits for the branches of its par (line %d): "
                        "step back inside a branch, or use causal undo on the par line",
                  t->name, t->line);
        goto refuse;
    }
    if (t->state == DBG_T_BLOCKED) {
        sb_printf(&why, "step back: thread %s is inside a channel operation", t->name);
        goto refuse;
    }
    if (t->opaque_pause) {
        sb_printf(&why, "step back not available here: thread %s is stopped inside an "
                        "uncall in progress", t->name);
        goto refuse;
    }
    if (t->hist_top < 0) {
        if (!t->parent)
            sb_printf(&why, "step back: no previous instruction to undo");
        else
            sb_printf(&why, "step back: thread %s is at the start of its branch; to undo "
                            "the par itself, use causal undo on line %d of thread %s",
                      t->name, t->group ? t->parent->line : t->line, t->parent->name);
        goto refuse;
    }

    int s = ctl_unit_start(t, t->hist_top);
    int *tgt = ctl_cut_new(d);
    tgt[t->id - 1] = s;
    ctl_closure(d, tgt);

    /* Un passo solo: ogni altro thread toccato disfa esattamente la sua ultima
     * azione (la sua meta' del rendez-vous). */
    for (int i = 0; i < d->nthr; i++) {
        DbgThr *u = d->thr[i];
        if (u == t || !ctl_in_cut(d, tgt, i) || u->state == DBG_T_DONE) continue;
        int su = ctl_unit_start(u, u->hist_top);
        int ok = (tgt[i] == su) &&
                 (u->state == DBG_T_PAUSE || u->state == DBG_T_WAITCOMM || u->state == DBG_T_END) &&
                 !u->opaque_pause;
        if (ok) continue;
        /* il rendez-vous che lega t e u, se c'e' */
        DbgSync *y = NULL;
        for (int e = 0; e < d->nsync && !y; e++) {
            DbgSync *c = &d->sync[e];
            if (!c->live) continue;
            if ((c->s == t && c->si >= s && c->r == u) || (c->r == t && c->ri >= s && c->s == u))
                y = c;
        }
        if (y) {
            int mine_s = (y->s == t);
            int pidx = mine_s ? y->ri : y->si;
            sb_printf(&why, "step back refused: the %s at line %d of thread %s is a rendez-vous "
                            "with the %s at line %d of thread %s, which has gone further; "
                            "undo first, in thread %s, line%s ",
                      mine_s ? "ssend" : "srecv", mine_s ? y->line_s : y->line_r, t->name,
                      mine_s ? "srecv" : "ssend", mine_s ? y->line_r : y->line_s, u->name,
                      u->name, (u->hist_top - pidx > 1) ? "s" : "");
            sb_lines(&why, u, pidx + 1, u->hist_top);
            sb_printf(&why, " (or use causal undo)");
        } else {
            sb_printf(&why, "step back refused: the last action of thread %s depends on actions "
                            "of thread %s that must be undone first (line%s ",
                      t->name, u->name, (u->hist_top - tgt[i] > 0) ? "s" : "");
            sb_lines(&why, u, tgt[i], u->hist_top);
            sb_printf(&why, "); use causal undo");
        }
        free(tgt);
        goto refuse;
    }
    if (!ctl_check_cut(d, tgt, &why)) { free(tgt); goto refuse; }
    if (!ctl_run_cut(d, tgt, &why)) { free(tgt); goto refuse; }
    {
        int joint = 0;
        for (int i = 0; i < d->nthr; i++)
            if (d->thr[i] != t && tgt[i] != INT_MAX && !d->thr[i]->dead) joint = 1;
        if (joint) {
            Sb b = { 0 };
            sb_printf(&b, "step back: rendez-vous undone in both threads (");
            int first = 1;
            for (int i = 0; i < d->nthr; i++)
                if (tgt[i] != INT_MAX && !d->thr[i]->dead) {
                    sb_printf(&b, first ? "%s" : ", %s", d->thr[i]->name);
                    first = 0;
                }
            sb_printf(&b, ")");
            ctl_set_report(d, sb_str(&b));
            free(b.p);
        }
    }
    free(tgt);
    ctl_refocus(d, t);
    free(why.p);
    return;
refuse:
    dbg_set_error(d, sb_str(&why));
    free(why.p);
    ctl_refocus(d, t);
}

int vm_debug_step_back_thread(VMDebugState *dbg, int tid)
{
    if (!dbg || dbg->mode == VM_MODE_DONE) return -1;
    pthread_mutex_lock(&dbg->pause_mtx);
    ctl_wait_quiet(dbg);
    dbg_set_error(dbg, NULL);
    ctl_set_report(dbg, NULL);
    if (dbg->mode != VM_MODE_DONE) ctl_step_back(dbg, dbg_thr_find(dbg, tid));
    int r = ctl_result(dbg);
    pthread_mutex_unlock(&dbg->pause_mtx);
    return r;
}

/* Passo indietro del thread mostrato. Se il passo non e' possibile resta
 * dov'e' e il motivo si legge con vm_debug_error_ext. */
int vm_debug_step_back(VMDebugState *dbg)
{
    if (!dbg || dbg->mode == VM_MODE_DONE) return -1;
    pthread_mutex_lock(&dbg->pause_mtx);
    ctl_wait_quiet(dbg);
    dbg_set_error(dbg, NULL);
    ctl_set_report(dbg, NULL);
    if (dbg->mode != VM_MODE_DONE) {
        if (!ctl_live(dbg->focus)) ctl_refocus(dbg, NULL);
        ctl_step_back(dbg, dbg->focus);
    }
    int r = ctl_result(dbg);
    pthread_mutex_unlock(&dbg->pause_mtx);
    return r;
}

/* Indietro fino al breakpoint precedente: passi indietro ripetuti del thread
 * mostrato, finche' si arriva su una riga con breakpoint o un passo non e' piu'
 * possibile. */
int vm_debug_continue_inverse(VMDebugState *dbg)
{
    if (!dbg) return -1;
    int line = dbg->current_line;
    for (;;) {
        DbgThr *f = dbg->focus;
        int before = f ? f->hist_top : -1;
        line = vm_debug_step_back(dbg);
        if (line < 0) return line;
        if (dbg->last_error && dbg->last_error[0]) return line;
        if (dbg->focus != f || !f || f->hist_top >= before) return line;
        if (dbg_is_breakpoint(dbg, line)) return line;
    }
}

/* ======================================================================
 *  Undo causale
 * ====================================================================== */

/* Disfa l'azione idx del thread tid e tutto cio' che ne dipende; ogni altro
 * thread resta dov'e'. */
int vm_debug_undo_causal(VMDebugState *dbg, int tid, int idx)
{
    if (!dbg || dbg->mode == VM_MODE_DONE) return -1;
    pthread_mutex_lock(&dbg->pause_mtx);
    ctl_wait_quiet(dbg);
    dbg_set_error(dbg, NULL);
    ctl_set_report(dbg, NULL);
    Sb why = { 0 };
    DbgThr *t = dbg_thr_find(dbg, tid);
    if (dbg->mode == VM_MODE_DONE) goto out;
    if (!t || t->dead) { sb_printf(&why, "causal undo: no such thread"); goto refuse; }
    if (idx < 0 || idx > t->hist_top) {
        sb_printf(&why, "causal undo: thread %s has no action %d", t->name, idx);
        goto refuse;
    }
    {
        int *tgt = ctl_cut_new(dbg);
        tgt[t->id - 1] = idx;
        ctl_closure(dbg, tgt);
        if (!ctl_check_cut(dbg, tgt, &why)) { free(tgt); goto refuse; }
        Sb rep = { 0 };
        sb_printf(&rep, "causal undo of line %d in thread %s: ", t->hist[idx].line, t->name);
        ctl_describe_cut(dbg, tgt, &rep);
        int ok = ctl_run_cut(dbg, tgt, &why);
        free(tgt);
        if (!ok) { free(rep.p); goto refuse; }
        ctl_set_report(dbg, sb_str(&rep));
        free(rep.p);
    }
    ctl_refocus(dbg, t);
    goto out;
refuse:
    dbg_set_error(dbg, sb_str(&why));
    ctl_refocus(dbg, t);
out:
    free(why.p);
    {
        int r = ctl_result(dbg);
        pthread_mutex_unlock(&dbg->pause_mtx);
        return r;
    }
}

/* L'ultima azione del thread tid alla riga sorgente line (-1: nessuna). */
static int ctl_find_action(DbgThr *t, int line)
{
    if (!t || t->dead) return -1;
    for (int k = t->hist_top; k >= 0; k--)
        if (t->hist[k].line == line) return k;
    return -1;
}

int vm_debug_find_action(VMDebugState *dbg, int tid, int line)
{
    if (!dbg) return -1;
    pthread_mutex_lock(&dbg->pause_mtx);
    int r = ctl_find_action(dbg_thr_find(dbg, tid), line);
    pthread_mutex_unlock(&dbg->pause_mtx);
    return r;
}

/* Il thread che ha eseguito un'azione alla riga line: tid se ce l'ha,
 * altrimenti il primo thread vivo che ce l'ha (0: nessuno). */
int vm_debug_find_action_thread(VMDebugState *dbg, int tid, int line)
{
    if (!dbg) return 0;
    pthread_mutex_lock(&dbg->pause_mtx);
    int r = 0;
    DbgThr *t = dbg_thr_find(dbg, tid);
    if (ctl_live(t) && ctl_find_action(t, line) >= 0) r = t->id;
    for (int i = 0; !r && i < dbg->nthr; i++)
        if (ctl_live(dbg->thr[i]) && ctl_find_action(dbg->thr[i], line) >= 0) r = dbg->thr[i]->id;
    pthread_mutex_unlock(&dbg->pause_mtx);
    return r;
}

/* Undo causale dell'ultima azione alla riga line (nel thread tid, o nel primo
 * thread che l'ha eseguita). */
int vm_debug_undo_causal_line(VMDebugState *dbg, int tid, int line)
{
    if (!dbg || dbg->mode == VM_MODE_DONE) return -1;
    int th = vm_debug_find_action_thread(dbg, tid, line);
    if (!th) {
        pthread_mutex_lock(&dbg->pause_mtx);
        char msg[160];
        snprintf(msg, sizeof msg, "causal undo: no executed action at line %d", line);
        dbg_set_error(dbg, msg);
        ctl_set_report(dbg, NULL);
        int r = ctl_result(dbg);
        pthread_mutex_unlock(&dbg->pause_mtx);
        return r;
    }
    return vm_debug_undo_causal(dbg, th, vm_debug_find_action(dbg, th, line));
}

/* Che cosa disferebbe l'undo causale dell'azione idx del thread tid, in JSON,
 * senza disfare nulla:
 *   {"ok":true,"thread":2,"idx":3,"line":9,
 *    "undo":[{"id":2,"name":"main/1","from":3,"to":5,"lines":[9,10,11]}],
 *    "unchanged":[{"id":3,"name":"main/2"}]}
 * oppure {"ok":false,"error":"..."}. */
int vm_debug_causal_preview_json_ext(VMDebugState *dbg, int tid, int idx, char *out, int outsz)
{
    if (!dbg) return 0;
    if (!out) outsz = 0;
    int n = 0;
#define JWRITE(...) do { \
        int _k = snprintf(out && n < outsz ? out + n : NULL, \
                          out && n < outsz ? (size_t)(outsz - n) : 0, __VA_ARGS__); \
        if (_k > 0) n += _k; \
    } while (0)
#define JSTR(str) do { \
        n += dbg_json_str(out && n < outsz ? out + n : NULL, \
                          out && n < outsz ? outsz - n : 0, (str)); \
    } while (0)
    pthread_mutex_lock(&dbg->pause_mtx);
    ctl_wait_quiet(dbg);
    DbgThr *t = dbg_thr_find(dbg, tid);
    Sb why = { 0 };
    if (!t || t->dead || idx < 0 || idx > t->hist_top) {
        JWRITE("{\"ok\":false,\"error\":\"no such action\"}");
    } else {
        int *tgt = ctl_cut_new(dbg);
        tgt[t->id - 1] = idx;
        ctl_closure(dbg, tgt);
        int ok = ctl_check_cut(dbg, tgt, &why);
        JWRITE("{\"ok\":%s,", ok ? "true" : "false");
        if (!ok) { JWRITE("\"error\":"); JSTR(sb_str(&why)); JWRITE(","); }
        JWRITE("\"thread\":%d,\"idx\":%d,\"line\":%d,\"undo\":[", t->id, idx, t->hist[idx].line);
        int first = 1;
        for (int i = 0; i < dbg->nthr; i++) {
            if (!ctl_in_cut(dbg, tgt, i)) continue;
            DbgThr *u = dbg->thr[i];
            if (!first) JWRITE(",");
            first = 0;
            JWRITE("{\"id\":%d,\"name\":", u->id);
            JSTR(u->name);
            JWRITE(",\"from\":%d,\"to\":%d,\"inside_completed_par\":%s,\"lines\":[",
                   tgt[i], u->hist_top, u->state == DBG_T_DONE ? "true" : "false");
            for (int k = tgt[i]; k <= u->hist_top; k++) JWRITE(k > tgt[i] ? ",%d" : "%d", u->hist[k].line);
            JWRITE("]}");
        }
        JWRITE("],\"unchanged\":[");
        first = 1;
        for (int i = 0; i < dbg->nthr; i++) {
            DbgThr *u = dbg->thr[i];
            if (!ctl_live(u) || ctl_in_cut(dbg, tgt, i)) continue;
            if (u->group && u->group->parent && tgt[u->group->parent->id - 1] <= u->group->rec) continue;
            if (!first) JWRITE(",");
            first = 0;
            JWRITE("{\"id\":%d,\"name\":", u->id);
            JSTR(u->name);
            JWRITE("}");
        }
        JWRITE("]}");
        free(tgt);
    }
    pthread_mutex_unlock(&dbg->pause_mtx);
    free(why.p);
    return n;
}

/* ======================================================================
 *  Stato in JSON
 * ====================================================================== */

int vm_debug_threads_json_ext(VMDebugState *dbg, char *out, int outsz)
{
    if (!dbg) return 0;
    if (!out) outsz = 0;
    return dbg_threads_json(dbg, out, outsz);
}

/* Storia di un thread: le sue azioni, con i rendez-vous di ciascuna.
 *   {"id":2,"name":"main/1","actions":[{"idx":0,"line":8,"depth":0,
 *     "instr":"SSEND x c","sync":[{"thread":3,"idx":1,"line":11}]}]} */
int vm_debug_history_json_ext(VMDebugState *dbg, int tid, char *out, int outsz)
{
    if (!dbg) return 0;
    if (!out) outsz = 0;
    int n = 0;
    pthread_mutex_lock(&dbg->pause_mtx);
    DbgThr *t = dbg_thr_find(dbg, tid);
    if (!t) {
        JWRITE("null");
    } else {
        JWRITE("{\"id\":%d,\"name\":", t->id);
        JSTR(t->name);
        JWRITE(",\"actions\":[");
        for (int k = 0; k <= t->hist_top; k++) {
            ExecRecord *r = &t->hist[k];
            if (k) JWRITE(",");
            JWRITE("{\"idx\":%d,\"line\":%d,\"depth\":%d,\"kind\":\"%s\",\"instr\":",
                   k, r->line, r->depth, r->kind == DBG_REC_PAR ? "par" : "plain");
            JSTR(dbg_instr_text(r->instr));
            JWRITE(",\"sync\":[");
            int first = 1;
            for (int e = 0; e < dbg->nsync; e++) {
                DbgSync *y = &dbg->sync[e];
                if (!y->live) continue;
                DbgThr *p = NULL; int pi = 0, pl = 0;
                if (y->s == t && y->si == k) { p = y->r; pi = y->ri; pl = y->line_r; }
                else if (y->r == t && y->ri == k) { p = y->s; pi = y->si; pl = y->line_s; }
                if (!p) continue;
                if (!first) JWRITE(",");
                first = 0;
                JWRITE("{\"thread\":%d,\"idx\":%d,\"line\":%d}", p->id, pi, pl);
            }
            JWRITE("]");
            if (r->kind == DBG_REC_PAR && r->par) {
                JWRITE(",\"branches\":[");
                for (int j = 0; j < r->par->nkids; j++)
                    JWRITE(j ? ",%d" : "%d", r->par->kids[j]->id);
                JWRITE("]");
            }
            JWRITE("}");
        }
        JWRITE("]}");
    }
    pthread_mutex_unlock(&dbg->pause_mtx);
    return n;
#undef JSTR
#undef JWRITE
}

int vm_debug_dump_json_ext(VMDebugState *dbg, char *out, int outsz)
{
    /* out == NULL (con outsz 0) chiede solo la lunghezza necessaria. */
    if (!g_debug_vm) return 0;
    if (!out) outsz = 0;
    (void)dbg;
    return vm_debug_dump_json(g_debug_vm, out, outsz);
}

int vm_debug_vars_json_ext(VMDebugState *dbg, char *out, int outsz)
{
    if (!g_debug_vm || !dbg) return 0;
    if (!out) outsz = 0;
    return vm_debug_vars_json(g_debug_vm, vm_name_get(dbg->current_frame), out, outsz);
}

/* Le variabili del frame in cui si trova il thread tid. */
int vm_debug_vars_json_thread_ext(VMDebugState *dbg, int tid, char *out, int outsz)
{
    if (!g_debug_vm || !dbg) return 0;
    if (!out) outsz = 0;
    pthread_mutex_lock(&dbg->pause_mtx);
    DbgThr *t = dbg_thr_find(dbg, tid);
    const char *src = t ? vm_name_get(t->frame) : vm_name_get(dbg->current_frame);
    VM_LINE_COPY(frame, src);
    pthread_mutex_unlock(&dbg->pause_mtx);
    return vm_debug_vars_json(g_debug_vm, frame, out, outsz);
}

int vm_debug_focus_thread(VMDebugState *dbg)
{
    if (!dbg) return 0;
    pthread_mutex_lock(&dbg->pause_mtx);
    int r = dbg->focus ? dbg->focus->id : 0;
    pthread_mutex_unlock(&dbg->pause_mtx);
    return r;
}

/* Resoconto dell'ultimo comando (che cosa ha disfatto un undo causale, un
 * thread che aspetta il partner, ...): 0 se non c'e'. */
int vm_debug_report_ext(VMDebugState *dbg, char *out, int outsz)
{
    if (!dbg || !out || outsz <= 0) return 0;
    pthread_mutex_lock(&dbg->pause_mtx);
    int n = 0;
    if (dbg->report) {
        n = (int)strlen(dbg->report);
        if (n >= outsz) n = outsz - 1;
        memcpy(out, dbg->report, (size_t)n);
    }
    out[n] = '\0';
    pthread_mutex_unlock(&dbg->pause_mtx);
    return n;
}

int vm_debug_goto_line(VMDebugState *dbg, int target_line)
{
    if (!dbg) return -1;
    _vm_debug_set_breakpoint(dbg, target_line);
    int result = vm_debug_continue(dbg);
    _vm_debug_clear_breakpoint(dbg, target_line);
    return result;
}

void vm_debug_stop(VMDebugState *dbg)
{
    if (!dbg) return;
    pthread_mutex_lock(&dbg->pause_mtx);
    dbg->shutting_down = 1;
    if (dbg->mode == VM_MODE_DONE) {
        dbg->mode = VM_MODE_IDLE;
    } else {
        dbg->mode = VM_MODE_DONE;
    }
    pthread_cond_broadcast(&dbg->pause_cond);
    pthread_mutex_unlock(&dbg->pause_mtx);
    pthread_join(g_debug_tid, NULL);

    if (dbg->output_pipe_fd > 0) { close(dbg->output_pipe_fd); dbg->output_pipe_fd = -1; }
    if (dbg->output_pipe_rd > 0) { close(dbg->output_pipe_rd); dbg->output_pipe_rd = -1; }

    free(g_debug_buf);
    g_debug_buf = NULL;
    vm_free(g_debug_vm);
    free(g_debug_vm);
    g_debug_vm  = NULL;
    g_debug_dbg = NULL;
}

int vm_debug_get_output_fd(VMDebugState *dbg)
{
    return dbg ? dbg->output_pipe_rd : -1;
}

void vm_debug_set_breakpoint(VMDebugState *dbg, int line)
{
    _vm_debug_set_breakpoint(dbg, line);
}

void vm_debug_clear_breakpoint(VMDebugState *dbg, int line)
{
    _vm_debug_clear_breakpoint(dbg, line);
}

void vm_debug_ignore_breakpoint_once(VMDebugState *dbg, int line)
{
    if (!dbg) return;
    dbg->ignore_breakpoint_once_line = line;
}

void vm_debug_clear_all_breakpoints(VMDebugState *dbg)
{
    if (dbg) dbg->bp_count = 0;
}

int vm_debug_output_ext(VMDebugState *dbg, char *out, int outsz)
{
    if (!dbg || !out || outsz <= 0) return 0;
    pthread_mutex_lock(&dbg->out_mtx);
    if (dbg->out_len == 0) { pthread_mutex_unlock(&dbg->out_mtx); return 0; }
    int n = dbg->out_len < outsz - 1 ? dbg->out_len : outsz - 1;
    memcpy(out, dbg->out_buf, n);
    out[n] = '\0';
    /* Quel che non entra nel buffer del chiamante resta per la lettura dopo,
       invece di andare perso. */
    dbg->out_len -= n;
    if (dbg->out_len > 0) memmove(dbg->out_buf, dbg->out_buf + n, (size_t)dbg->out_len);
    dbg->out_buf[dbg->out_len] = '\0';
    pthread_mutex_unlock(&dbg->out_mtx);
    return n;
}

int vm_debug_error_ext(VMDebugState *dbg, char *out, int outsz)
{
    if (!dbg || !dbg->last_error || dbg->last_error[0] == '\0') return 0;
    int n = (int)strlen(dbg->last_error);
    if (n >= outsz) n = outsz - 1;
    memcpy(out, dbg->last_error, n);
    out[n] = '\0';
    return n;
}
