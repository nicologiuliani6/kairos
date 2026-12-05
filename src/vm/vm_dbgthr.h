#ifndef VM_DBGTHR_H
#define VM_DBGTHR_H

/*
 * vm_dbgthr.h: registro dei thread del debugger
 *
 * Ogni thread del programma sotto debugger (il principale e ogni ramo di un
 * par) ha un DbgThr: posizione, stato, comando corrente e la sua storia di
 * azioni. Qui ci sono solo i dati e le operazioni elementari, sotto il mutex
 * del debugger (pause_mtx): il gancio prima di ogni istruzione e' in
 * vm_debug.h, l'inversa di un'azione in vm_invert.h (dbg_undo_unit), i
 * comandi (passo, passo indietro, undo causale) in Janus_dap.c.
 *
 * Le dipendenze fra azioni, quelle della teoria del debugging reversibile
 * causal-consistent: l'ordine delle azioni in un thread; un rendez-vous (la
 * coppia ssend/srecv) che lega le due azioni dei due thread (DbgSync, si
 * disfa solo insieme); il fork di un par, da cui dipende tutto cio' che fanno
 * i rami; il join, che dipende dall'ultima azione di ogni ramo.
 *
 * Senza debugger (g_debug_dbg == NULL, oppure thread fuori dal registro) ogni
 * funzione qui torna subito.
 */

#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include "vm_types.h"
#include "vm_helpers.h"

extern VMDebugState *g_debug_dbg;

/* Il thread nel registro (NULL: nessun debugger, o ramo lanciato dentro
 * un'inversione); a chi si attribuiscono i rendez-vous del thread (il ramo
 * stesso, o il thread registrato che lo ha lanciato); profondita' delle
 * inversioni in corso: dentro un'inversione (uncall in avanti, undo del
 * debugger) le istruzioni non sono azioni separate della storia. Valgono per
 * il solo Janus.c, che le imposta (vm_dbg_set_self). */
static __thread DbgThr *tl_dbg_thr    = NULL;
static __thread DbgThr *tl_dbg_owner __attribute__((unused)) = NULL;
static __thread int     tl_dbg_opaque = 0;

/* Il thread corrente, se le sue istruzioni sono azioni della storia. */
static inline DbgThr *dbg_me(void)
{
    return (tl_dbg_thr && !tl_dbg_opaque) ? tl_dbg_thr : NULL;
}

/* ======================================================================
 *  Registro (tutto sotto pause_mtx)
 * ====================================================================== */

static inline DbgThr *dbg_thr_new(VMDebugState *d, DbgThr *parent, const char *name)
{
    if (d->nthr == d->thr_cap) {
        int nc = d->thr_cap ? d->thr_cap * 2 : 16;
        DbgThr **n = (DbgThr **)realloc(d->thr, sizeof(DbgThr *) * (size_t)nc);
        if (!n) return NULL;
        d->thr = n;
        d->thr_cap = nc;
    }
    DbgThr *t = (DbgThr *)calloc(1, sizeof(DbgThr));
    if (!t) return NULL;
    t->id       = d->nthr + 1;
    t->name     = strdup(name);
    t->parent   = parent;
    t->state    = DBG_T_RUN;
    t->cmd      = DBG_C_NONE;
    t->hist_top = -1;
    vm_name_set(&t->frame, &t->frame_cap, "");
    d->thr[d->nthr++] = t;
    return t;
}

static inline DbgThr *dbg_thr_find(VMDebugState *d, int id)
{
    if (!d || id < 1 || id > d->nthr) return NULL;
    return d->thr[id - 1];
}

static inline void dbg_registry_free(VMDebugState *d)
{
    for (int i = 0; i < d->nthr; i++) {
        DbgThr *t = d->thr[i];
        for (int k = 0; k < t->hist_cap; k++) {
            free(t->hist[k].frame);
            free(t->hist[k].instr);
        }
        /* il gruppo appartiene al record PAR del padre: lo libera il padre */
        for (int k = 0; k <= t->hist_top && k < t->hist_cap; k++)
            if (t->hist[k].kind == DBG_REC_PAR && t->hist[k].par) {
                free(t->hist[k].par->kids);
                free(t->hist[k].par);
            }
        free(t->hist);
        free(t->name);
        vm_grow_free(t->frame);
        free(t);
    }
    free(d->thr);
    free(d->sync);
    free(d->report);
    d->thr = NULL; d->nthr = d->thr_cap = 0;
    d->sync = NULL; d->nsync = d->sync_cap = 0;
    d->focus = d->stop_thr = NULL;
    d->report = NULL;
}

/* Un'azione nuova in cima alla storia del thread. */
static inline void dbg_thr_push(DbgThr *t, int line, const char *frame,
                                const char *instr, int kind)
{
    int idx = t->hist_top + 1;
    if (idx >= t->hist_cap) {
        int nc = t->hist_cap ? t->hist_cap * 2 : DBG_HISTORY_INIT_CAP;
        ExecRecord *n = (ExecRecord *)realloc(t->hist, sizeof(ExecRecord) * (size_t)nc);
        if (!n) return;
        memset(n + t->hist_cap, 0, sizeof(ExecRecord) * (size_t)(nc - t->hist_cap));
        t->hist = n;
        t->hist_cap = nc;
    }
    ExecRecord *r = &t->hist[idx];
    /* un record oltre la cima e' di un'azione disfatta: si riusa */
    if (r->kind == DBG_REC_PAR && r->par) { free(r->par->kids); free(r->par); }
    r->line  = line;
    r->depth = t->depth;
    r->kind  = kind;
    r->par   = NULL;
    vm_str_replace(&r->frame, frame);
    vm_str_replace(&r->instr, instr);
    t->hist_top = idx;
}

static inline void dbg_thr_truncate(VMDebugState *d, DbgThr *t, int newtop);

/* Il thread non e' piu' nel registro: un ramo di un par disfatto. La sua
 * storia (e quella dei suoi par annidati) e' disfatta con lui. */
static inline void dbg_thr_kill(VMDebugState *d, DbgThr *t)
{
    if (t->dead) return;
    dbg_thr_truncate(d, t, -1);
    t->dead  = 1;
    t->state = DBG_T_DONE;
}

/* La storia del thread torna a newtop: i rendez-vous delle azioni tolte non
 * valgono piu', i rami dei par tolti escono dal registro. */
static inline void dbg_thr_truncate(VMDebugState *d, DbgThr *t, int newtop)
{
    for (int k = t->hist_top; k > newtop; k--) {
        ExecRecord *r = &t->hist[k];
        if (r->kind == DBG_REC_PAR && r->par) {
            for (int j = 0; j < r->par->nkids; j++)
                dbg_thr_kill(d, r->par->kids[j]);
            free(r->par->kids);
            free(r->par);
            r->par = NULL;
            r->kind = DBG_REC_PLAIN;
        }
    }
    if (t->hist_top > newtop) t->hist_top = newtop;
    for (int i = 0; i < d->nsync; i++) {
        DbgSync *e = &d->sync[i];
        if (!e->live) continue;
        if ((e->s == t && e->si > newtop) || (e->r == t && e->ri > newtop))
            e->live = 0;
    }
}

/* ======================================================================
 *  Canali: stato bloccato e rendez-vous (chiamati da vm_channel.h, vm_ops.h)
 * ====================================================================== */

/* Il thread sta per aspettare dentro un'operazione su canale (anche un ramo
 * fuori dal registro: chi aspetta un partner prima di ssend/srecv,
 * DBG_T_WAITCOMM, deve sapere che ora c'e' qualcuno in coda). */
static inline void dbg_chan_block(ThreadArgs *ta)
{
    VMDebugState *d = g_debug_dbg;
    if (!d || !ta) return;
    pthread_mutex_lock(&d->pause_mtx);
    if (ta->dbg_thr && ta->dbg_thr->state == DBG_T_RUN) ta->dbg_thr->state = DBG_T_BLOCKED;
    pthread_cond_broadcast(&d->pause_cond);
    pthread_mutex_unlock(&d->pause_mtx);
}

/* Chi sveglia un thread fermo su un canale lo segna subito come in esecuzione:
 * cosi' il debugger non vede mai tutti i thread fermi mentre uno sta per
 * ripartire. */
static inline void dbg_chan_wake(ThreadArgs *ta)
{
    VMDebugState *d = g_debug_dbg;
    if (!d || !ta || !ta->dbg_thr) return;
    pthread_mutex_lock(&d->pause_mtx);
    if (ta->dbg_thr->state == DBG_T_BLOCKED) ta->dbg_thr->state = DBG_T_RUN;
    pthread_mutex_unlock(&d->pause_mtx);
}

/* Rendez-vous concluso fra sender e receiver (chiamata dal ricevente, mentre il
 * mittente e' ancora fermo). Lo si annota sull'azione in corso di ciascuno:
 * ssend/srecv, oppure la uncall dentro cui e' avvenuto. Le inverse eseguite dal
 * debugger non sono rendez-vous nuovi. */
static inline void dbg_sync_log(ThreadArgs *sender, ThreadArgs *receiver)
{
    VMDebugState *d = g_debug_dbg;
    if (!d || !sender || !receiver) return;
    DbgThr *s = sender->dbg_owner, *r = receiver->dbg_owner;
    if (!s || !r) return;
    pthread_mutex_lock(&d->pause_mtx);
    if (!s->undoing && !r->undoing && !s->dead && !r->dead &&
        s->hist_top >= 0 && r->hist_top >= 0) {
        if (d->nsync == d->sync_cap) {
            int nc = d->sync_cap ? d->sync_cap * 2 : 64;
            DbgSync *n = (DbgSync *)realloc(d->sync, sizeof(DbgSync) * (size_t)nc);
            if (!n) { pthread_mutex_unlock(&d->pause_mtx); return; }
            d->sync = n;
            d->sync_cap = nc;
        }
        DbgSync *e = &d->sync[d->nsync++];
        e->s = s; e->si = s->hist_top; e->line_s = s->hist[s->hist_top].line;
        e->r = r; e->ri = r->hist_top; e->line_r = r->hist[r->hist_top].line;
        e->live = 1;
    }
    pthread_mutex_unlock(&d->pause_mtx);
}

#endif /* VM_DBGTHR_H */
