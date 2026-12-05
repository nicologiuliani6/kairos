#ifndef VM_DEBUG_H
#define VM_DEBUG_H

/*
 * vm_debug.h — infrastruttura di debug della VM Kairos
 *
 * Include:
 *   - dbg_init / dbg_destroy
 *   - dbg_hook: chiamato da ogni thread prima di ogni sua istruzione
 *     (vm_run_BT, thread_entry): comando del thread, storia delle azioni,
 *     attesa del partner prima di ssend/srecv
 *   - vm_debug_dump_json: serializza lo stato corrente in JSON
 *   - vm_debug_set/clear_breakpoint
 *
 * Nessuna dipendenza ciclica: include solo vm_types.h e vm_helpers.h.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vm_types.h"
#include "vm_helpers.h"
#include "vm_dbgthr.h"
/* Trace VM verboso (`/tmp/kairos-vm.log`). Default OFF perché ogni VMLOG
   apre+chiude il file (3 syscall) → ~1M syscall su programmi lunghi.
   Enable: `KAIROS_VM_TRACE=1 python -m src.kairos ...`. */
#define VMLOG(...) do { \
    static int _vm_log_enabled = -1; \
    if (_vm_log_enabled < 0) _vm_log_enabled = getenv("KAIROS_VM_TRACE") ? 1 : 0; \
    if (_vm_log_enabled) { \
        FILE *_f = fopen("/tmp/kairos-vm.log", "a"); \
        if (_f) { fprintf(_f, __VA_ARGS__); fclose(_f); } \
    } \
} while(0)

/* ======================================================================
 *  Inizializzazione / distruzione
 * ====================================================================== */

static inline void dbg_init(VMDebugState *dbg)
{
    memset(dbg, 0, sizeof(VMDebugState));
    dbg->mode        = VM_MODE_RUN;
    dbg->ignore_breakpoint_once_line = -1;
    dbg->bp_count    = 0;
    vm_name_set(&dbg->current_frame, &dbg->current_frame_cap, "");
    pthread_mutex_init(&dbg->pause_mtx, NULL);
    pthread_cond_init (&dbg->pause_cond, NULL);
    pthread_mutex_init(&dbg->out_mtx, NULL);
    dbg->initialized = 1;
}

static inline void dbg_destroy(VMDebugState *dbg)
{
    if (!dbg || !dbg->initialized) return;
    pthread_mutex_destroy(&dbg->pause_mtx);
    pthread_cond_destroy (&dbg->pause_cond);
    pthread_mutex_destroy(&dbg->out_mtx);
    dbg_registry_free(dbg);
    free(dbg->breakpoints);
    free(dbg->out_buf);
    free(dbg->last_error);
    vm_grow_free(dbg->current_frame);
    dbg->breakpoints = NULL; dbg->out_buf = NULL;
    dbg->last_error = NULL; dbg->current_frame = NULL;
    dbg->bp_cap = dbg->out_cap = 0;
    dbg->current_frame_cap = 0;
    dbg->initialized = 0;
}

/* ======================================================================
 *  Breakpoint management
 * ====================================================================== */

static inline void _vm_debug_set_breakpoint(VMDebugState *dbg, int line)
{
    if (!dbg) return;
    for (int i = 0; i < dbg->bp_count; i++)
        if (dbg->breakpoints[i] == line) return;  /* già presente */
    if (dbg->bp_count >= dbg->bp_cap) {           /* nessun numero massimo */
        int nc = dbg->bp_cap ? dbg->bp_cap * 2 : DBG_BP_INIT_CAP;
        int *n = (int *)realloc(dbg->breakpoints, sizeof(int) * (size_t)nc);
        if (!n) return;
        dbg->breakpoints = n;
        dbg->bp_cap = nc;
    }
    dbg->breakpoints[dbg->bp_count++] = line;
}

static inline void _vm_debug_clear_breakpoint(VMDebugState *dbg, int line)
{
    if (!dbg) return;
    for (int i = 0; i < dbg->bp_count; i++) {
        if (dbg->breakpoints[i] == line) {
            dbg->breakpoints[i] = dbg->breakpoints[--dbg->bp_count];
            return;
        }
    }
}

void vm_debug_clear_all_breakpoints(VMDebugState *dbg);

static inline int dbg_is_breakpoint(VMDebugState *dbg, int line)
{
    if (!dbg) return 0;
    for (int i = 0; i < dbg->bp_count; i++)
        if (dbg->breakpoints[i] == line) return 1;
    return 0;
}

/* ======================================================================
 *  Azioni della storia e gancio per thread
 *
 *  Ogni thread (il principale e ogni ramo di par) chiama dbg_hook prima di
 *  ogni sua istruzione. Il gancio guarda il comando del thread (vm_dbgthr.h):
 *    - STEP: esegue l'istruzione corrente e si ferma alla successiva;
 *    - CONT: esegue fino a un breakpoint (e allora ferma anche gli altri);
 *    - UNDO: finche' la storia del thread arriva oltre undo_target, chiede
 *      all'interprete di disfare l'azione precedente (DBG_BACK);
 *    - ABORT: il ramo esce senza eseguire (fork di un par disfatto).
 *  Prima di ssend/srecv il thread aspetta che anche il partner voglia
 *  eseguire (DBG_T_WAITCOMM): cosi' un thread fermo non e' mai a meta' di un
 *  rendez-vous, e lo si puo' sempre disfare. Le istruzioni eseguite si
 *  annotano nella storia del thread (solo quelle che cambiano lo store; il
 *  fork di un par e' un record a parte). Dentro un'inversione (uncall in
 *  avanti) il thread puo' fermarsi, ma le istruzioni non sono azioni della
 *  storia: lo e' la uncall intera.
 * ====================================================================== */

enum { DBG_GO = 0, DBG_BACK = 1, DBG_LEAVE = 2 };
#define DBG_AT_END 1      /* fine del ramo: il thread aspetta i fratelli */

/* Esito di dbg_undo_unit (vm_invert.h). */
#define DBG_U_OK   0
#define DBG_U_EXIT 1      /* inizio della procedura: si esce all'indietro dalla call */
#define DBG_U_FAIL 2

static inline void dbg_set_error(VMDebugState *dbg, const char *msg)
{
    free(dbg->last_error);
    dbg->last_error = msg ? strdup(msg) : NULL;
}

/* Prima parola di una riga di bytecode (dopo numero fisico e @SRC). */
static inline const char *dbg_op_of(const char *raw, size_t *len)
{
    const char *p = skip_lineno((char *)raw);
    const char *e = p;
    while (*e && *e != ' ' && *e != '\t' && *e != '\n') e++;
    *len = (size_t)(e - p);
    return p;
}
#define DBG_OP_IS(p, n, s) ((n) == sizeof(s) - 1 && !memcmp((p), (s), (n)))

/* -1: non e' un'azione della storia (non cambia lo store); altrimenti il tipo
 * del record. */
static inline int dbg_action_kind(const char *raw)
{
    size_t n;
    const char *op = dbg_op_of(raw, &n);
    if (n == 0) return -1;
    if (DBG_OP_IS(op, n, "PAR_START")) return DBG_REC_PAR;
    if (DBG_OP_IS(op, n, "EVAL")   || DBG_OP_IS(op, n, "JMPF")    || DBG_OP_IS(op, n, "JMP")   ||
        DBG_OP_IS(op, n, "ASSERT") || DBG_OP_IS(op, n, "LABEL")   || DBG_OP_IS(op, n, "DECL")  ||
        DBG_OP_IS(op, n, "PARAM")  || DBG_OP_IS(op, n, "HALT")    || DBG_OP_IS(op, n, "PAR_END") ||
        DBG_OP_IS(op, n, "PROC")   || DBG_OP_IS(op, n, "END_PROC") || DBG_OP_IS(op, n, "START") ||
        (n > 7 && !memcmp(op, "THREAD_", 7)))
        return -1;
    return DBG_REC_PLAIN;
}

/* Canale di un ssend/srecv (l'ultimo operando), visto dal frame del thread. */
static inline Channel *dbg_comm_channel(VM *vm, const char *frame, const char *raw, int *is_send)
{
    size_t n;
    const char *op = dbg_op_of(raw, &n);
    if (DBG_OP_IS(op, n, "SSEND"))      *is_send = 1;
    else if (DBG_OP_IS(op, n, "SRECV")) *is_send = 0;
    else return NULL;
    const char *e = op + strlen(op);
    while (e > op && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\n' || e[-1] == '\r')) e--;
    const char *b = e;
    while (b > op && b[-1] != ' ' && b[-1] != '\t') b--;
    if (b >= e || b == op) return NULL;
    size_t ln = (size_t)(e - b);
    char name[ln + 1];
    memcpy(name, b, ln);
    name[ln] = '\0';
    int fi = char_id_map_lookup(&FrameIndexer, frame);
    if (fi < 0 || !vm->frames[fi]) return NULL;
    int vi = char_id_map_lookup(&vm->frames[fi]->VarIndexer, name);
    if (vi < 0 || vi >= vm->frames[fi]->var_count) return NULL;
    Var *v = vm->frames[fi]->vars[vi];
    return (v && v->T == TYPE_CHANNEL) ? v->channel : NULL;
}

/* Il partner del rendez-vous c'e'? Un thread fermo prima dell'operazione
 * opposta sullo stesso canale, che vuole eseguire (lo si sblocca), oppure un
 * thread gia' in coda sul canale (una uncall in corso). Sotto pause_mtx. */
static inline int dbg_gate(VMDebugState *d, DbgThr *t, Channel *ch, int is_send)
{
    for (int i = 0; i < d->nthr; i++) {
        DbgThr *p = d->thr[i];
        if (p == t || p->dead || p->state != DBG_T_WAITCOMM || p->comm_go) continue;
        if (p->comm_ch != ch || p->comm_send == is_send) continue;
        if (p->cmd != DBG_C_STEP && p->cmd != DBG_C_CONT) continue;
        p->comm_go = 1;
        p->state = DBG_T_RUN;
        pthread_cond_broadcast(&d->pause_cond);
        return 1;
    }
    Waiter *q = is_send ? __atomic_load_n(&ch->recv_q_head, __ATOMIC_ACQUIRE)
                        : __atomic_load_n(&ch->send_q_head, __ATOMIC_ACQUIRE);
    return q != NULL;
}

/* All-stop: un thread si ferma su un breakpoint, chi stava continuando si
 * ferma alla sua prossima istruzione. */
static inline void dbg_all_stop(VMDebugState *d, DbgThr *me)
{
    if (!d->stop_thr) d->stop_thr = me;
    for (int i = 0; i < d->nthr; i++) {
        DbgThr *t = d->thr[i];
        if (t != me && !t->dead && t->cmd == DBG_C_CONT) t->cmd = DBG_C_PAUSE;
    }
}

static inline int dbg_hook(VM *vm, int line, const char *frame, const char *raw, int flags)
{
    VMDebugState *d = vm->dbg;
    if (!d || !d->initialized) return DBG_GO;
    DbgThr *t = tl_dbg_thr;
    if (!t || t->undoing) return DBG_GO;   /* fuori dal registro, o dentro un undo */
    int opaque = tl_dbg_opaque > 0;
    int at_end = flags & DBG_AT_END;
    int is_send = 0;
    Channel *ch = (opaque || at_end) ? NULL : dbg_comm_channel(vm, frame, raw, &is_send);

    pthread_mutex_lock(&d->pause_mtx);
    t->line = line;
    t->phys = atoi(raw);
    vm_name_set(&t->frame, &t->frame_cap, frame);
    t->opaque_pause = opaque;
    /* recheck_bp: fermo qui da un all-stop, prima di aver guardato il
     * breakpoint di questa riga; continuando lo si guarda (come gdb). */
    int exec_ok = 0, recheck_bp = 0, rc = DBG_GO;
    for (;;) {
        if (d->shutting_down || d->mode == VM_MODE_DONE) { rc = DBG_LEAVE; break; }
        if (t->comm_go) { t->comm_go = 0; goto record; }   /* il partner c'e' */
        if (t->go) {                                         /* comando nuovo, dato qui */
            t->go = 0;
            exec_ok = 1;
            if (recheck_bp && t->cmd == DBG_C_CONT && dbg_is_breakpoint(d, line)) {
                recheck_bp = 0;
                dbg_all_stop(d, t);
                t->cmd = DBG_C_PAUSE;
                exec_ok = 0;
                goto stop;
            }
            recheck_bp = 0;
        }
        DbgCmd c = t->cmd;
        if (c == DBG_C_ABORT) { rc = DBG_LEAVE; break; }
        if (c == DBG_C_UNDO) {
            if (!opaque && t->hist_top >= t->undo_target) { rc = DBG_BACK; break; }
            t->cmd = DBG_C_NONE;   /* arrivato: ci si ferma qui */
            exec_ok = 0;
            goto stop;
        }
        if (at_end) {
            /* Ramo finito: si aspetta che lo siano tutti i fratelli (join).
             * Fermo qui, il ramo si puo' ancora disfare all'indietro. */
            DbgParGroup *g = t->group;
            if (!g || g->joined) { rc = DBG_GO; break; }
            if (t->state != DBG_T_END) {
                t->state = DBG_T_END;
                int all = 1;
                for (int k = 0; k < g->nkids; k++)
                    if (g->kids[k]->state != DBG_T_END) { all = 0; break; }
                if (all) {
                    g->joined = 1;
                    for (int k = 0; k < g->nkids; k++) g->kids[k]->state = DBG_T_RUN;
                }
                pthread_cond_broadcast(&d->pause_cond);
                continue;
            }
            pthread_cond_wait(&d->pause_cond, &d->pause_mtx);
            continue;
        }
        if (c == DBG_C_PAUSE || c == DBG_C_NONE) {
            if (c == DBG_C_PAUSE && t->state != DBG_T_PAUSE) recheck_bp = 1;
            exec_ok = 0;
            goto stop;
        }
        if (!exec_ok) {
            if (c == DBG_C_STEP) goto stop;
            if (dbg_is_breakpoint(d, line)) { dbg_all_stop(d, t); goto stop; }
            exec_ok = 1;
        }
        if (ch && !dbg_gate(d, t, ch, is_send)) {
            /* ssend/srecv: si aspetta il partner prima di cominciare */
            t->comm_ch = ch;
            t->comm_send = is_send;
            if (t->state != DBG_T_WAITCOMM) {
                t->state = DBG_T_WAITCOMM;
                pthread_cond_broadcast(&d->pause_cond);
            }
            pthread_cond_wait(&d->pause_cond, &d->pause_mtx);
            continue;
        }
    record:
        t->comm_ch = NULL;
        if (!opaque) {
            int k = dbg_action_kind(raw);
            if (k >= 0) dbg_thr_push(t, line, frame, raw, k);
        }
        rc = DBG_GO;
        break;
    stop:
        if (t->state != DBG_T_PAUSE) {
            t->state = DBG_T_PAUSE;
            t->comm_ch = NULL;
            if (d->on_pause) d->on_pause(line, frame, d->userdata);
            pthread_cond_broadcast(&d->pause_cond);
        }
        pthread_cond_wait(&d->pause_cond, &d->pause_mtx);
    }
    t->state = DBG_T_RUN;
    pthread_mutex_unlock(&d->pause_mtx);
    return rc;
}


/* ======================================================================
 *  vm_debug_dump_json — serializza lo stato della VM in JSON
 *
 *  Formato:
 *  {
 *    "line": 42,
 *    "frame": "main",
 *    "mode": "PAUSE",
 *    "frames": [
 *      {
 *        "name": "main",
 *        "vars": [
 *          { "name": "x", "type": "int",   "value": 5 },
 *          { "name": "s", "type": "stack", "value": [1,2,3] }
 *        ]
 *      }
 *    ]
 *  }
 *
 *  Il buffer out deve essere pre-allocato (suggerito: 64 KB).
 *  Ritorna il numero di byte scritti (senza '\0').
 * ====================================================================== */

static const char *mode_name(VMExecMode m) {
    switch (m) {
        case VM_MODE_RUN:          return "RUN";
        case VM_MODE_PAUSE:        return "PAUSE";
        case VM_MODE_STEP:         return "STEP";
        case VM_MODE_STEP_BACK:    return "STEP_BACK";
        case VM_MODE_CONTINUE:     return "CONTINUE";
        case VM_MODE_CONTINUE_INV: return "CONTINUE_INV";
        case VM_MODE_DONE:         return "DONE";
        default:                   return "UNKNOWN";
    }
}

static const char *dbg_state_name(DbgThrState s)
{
    switch (s) {
        case DBG_T_RUN:      return "running";
        case DBG_T_PAUSE:    return "paused";
        case DBG_T_WAITCOMM: return "waiting-partner";
        case DBG_T_BLOCKED:  return "blocked";
        case DBG_T_JOIN:     return "joining";
        case DBG_T_END:      return "branch-finished";
        case DBG_T_DONE:     return "done";
        default:             return "unknown";
    }
}

/* Testo JSON di una stringa (virgolette, barre e controlli escapati). Scrive
 * come snprintf e ritorna la lunghezza completa. */
static inline int dbg_json_str(char *out, int outsz, const char *s)
{
    int n = 0;
#define JPUT(c) do { if (out && n < outsz - 1) out[n] = (c); n++; } while (0)
    JPUT('"');
    for (const unsigned char *p = (const unsigned char *)s; p && *p; p++) {
        if (*p == '"' || *p == '\\') { JPUT('\\'); JPUT((char)*p); }
        else if (*p < 0x20) { JPUT(' '); }
        else JPUT((char)*p);
    }
    JPUT('"');
#undef JPUT
    if (out && outsz > 0) out[n < outsz ? n : outsz - 1] = '\0';
    return n;
}

/* Il testo di un'istruzione senza numero di riga e @SRC. */
static inline const char *dbg_instr_text(const char *raw)
{
    return raw ? skip_lineno((char *)raw) : "";
}

/* Lunghezza del nome base di un frame ("proc@t123" -> "proc"). */
static inline int dbg_frame_base_len(const char *f)
{
    return f ? (int)strcspn(f, "@") : 0;
}

/* I thread vivi, in JSON (prende pause_mtx). */
static inline int dbg_threads_json(VMDebugState *d, char *out, int outsz)
{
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
    pthread_mutex_lock(&d->pause_mtx);
    JWRITE("[");
    int first = 1;
    for (int i = 0; i < d->nthr; i++) {
        DbgThr *t = d->thr[i];
        if (t->dead || t->state == DBG_T_DONE) continue;
        if (!first) JWRITE(",");
        first = 0;
        const char *fr = vm_name_get(t->frame);
        JWRITE("{\"id\":%d,\"name\":", t->id);
        JSTR(t->name);
        JWRITE(",\"state\":\"%s\",\"line\":%d,\"frame\":\"%.*s\",\"parent\":%d,"
               "\"actions\":%d,\"inside_uncall\":%s",
               dbg_state_name(t->state), t->line, dbg_frame_base_len(fr), fr,
               t->parent ? t->parent->id : 0, t->hist_top + 1,
               t->opaque_pause ? "true" : "false");
        JWRITE("}");
    }
    JWRITE("]");
    pthread_mutex_unlock(&d->pause_mtx);
#undef JSTR
#undef JWRITE
    return n;
}

static inline int vm_debug_dump_json(VM *vm, char *out, int outsz)
{
    VMDebugState *dbg = vm->dbg;
    int n = 0;

/* Come snprintf: si scrive finche' c'e' spazio, ma si conta tutto. Il valore
   restituito e' la lunghezza completa del JSON; se e' >= outsz il buffer non
   bastava e il chiamante puo' riprovare con uno di (valore + 1) byte, invece di
   ricevere un JSON troncato. */
#define JWRITE(...) do { \
        int _k = snprintf(out && n < outsz ? out + n : NULL, \
                          out && n < outsz ? (size_t)(outsz - n) : 0, __VA_ARGS__); \
        if (_k > 0) n += _k; \
    } while (0)

    JWRITE("{");
    if (dbg) {
        JWRITE("\"line\":%d,", dbg->current_line);
        JWRITE("\"frame\":\"%s\",", vm_name_get(dbg->current_frame));
        JWRITE("\"mode\":\"%s\",", mode_name(dbg->mode));
        JWRITE("\"focus\":%d,", dbg->focus ? dbg->focus->id : 0);
        /* i thread prima dei frame: chi confronta lo store legge da "frames" */
        JWRITE("\"threads\":");
        n += dbg_threads_json(dbg, out && n < outsz ? out + n : NULL,
                              out && n < outsz ? outsz - n : 0);
        JWRITE(",");
    } else {
        JWRITE("\"line\":0,\"frame\":\"\",\"mode\":\"RUN\",");
    }

    JWRITE("\"frames\":[");
    int first_frame = 1;
    for (int fi = 0; fi <= vm->frame_top; fi++) {
        Frame *f = vm->frames[fi];
        if (!f || !f->name || f->name[0] == '\0') continue;

        if (!first_frame) JWRITE(",");
        first_frame = 0;

        JWRITE("{\"name\":\"%s\",\"vars\":[", f->name);
        int first_var = 1;
        for (int vi = 0; vi < f->var_count; vi++) {
            Var *v = f->vars[vi];
            if (!v) continue;
            if (v->T == TYPE_PARAM && !v->value) continue;

            if (!first_var) JWRITE(",");
            first_var = 0;

            JWRITE("{\"name\":\"%s\",", v->name);

            if (v->T == TYPE_INT) {
                JWRITE("\"type\":\"int\",\"value\":%lld}", (long long)*(v->value));
            } else if (v->T == TYPE_STACK || v->T == TYPE_ARRAY) {
                JWRITE(v->T == TYPE_ARRAY ? "\"type\":\"array\",\"value\":[" : "\"type\":\"stack\",\"value\":[");
                for (size_t k = 0; k < v->stack_len; k++) {
                    if (k) JWRITE(",");
                    JWRITE("%lld", (long long)v->value[k]);
                }
                JWRITE("]}");
            } else if (v->T == TYPE_CHANNEL) {
                JWRITE("\"type\":\"channel\",\"value\":[");
                for (size_t k = 0; k < v->channel->buf_len; k++) {
                    if (k) JWRITE(",");
                    JWRITE("%lld", (long long)v->channel->buf[k]);
                }
                JWRITE("]}");
            } else {
                JWRITE("\"type\":\"param\",\"value\":null}");
            }
        }
        JWRITE("]}");
    }
    JWRITE("]}");

#undef JWRITE
    return n;
}

/* ======================================================================
 *  vm_debug_vars_json — solo le variabili del frame corrente
 *  (versione compatta per il watch panel del DAP)
 * ====================================================================== */

static inline int vm_debug_vars_json(VM *vm, const char *frame_name,
                                     char *out, int outsz)
{
    int n = 0;
/* Come snprintf: si scrive finche' c'e' spazio, ma si conta tutto. Il valore
   restituito e' la lunghezza completa del JSON; se e' >= outsz il buffer non
   bastava e il chiamante puo' riprovare con uno di (valore + 1) byte, invece di
   ricevere un JSON troncato. */
#define JWRITE(...) do { \
        int _k = snprintf(out && n < outsz ? out + n : NULL, \
                          out && n < outsz ? (size_t)(outsz - n) : 0, __VA_ARGS__); \
        if (_k > 0) n += _k; \
    } while (0)

    if (!char_id_map_exists(&FrameIndexer, frame_name)) {
        JWRITE("[]");
        return n;
    }
    uint fi = char_id_map_get(&FrameIndexer, frame_name);
    Frame *f = vm->frames[fi];

    JWRITE("[");
    int first = 1;
    for (int vi = 0; vi < f->var_count; vi++) {
        Var *v = f->vars[vi];
        if (!v) continue;
        if (v->T == TYPE_PARAM && !v->value) continue;

        if (!first) JWRITE(",");
        first = 0;

        JWRITE("{\"name\":\"%s\",", v->name);
        if (v->T == TYPE_INT) {
            JWRITE("\"type\":\"int\",\"value\":%lld}", (long long)*(v->value));
        } else if (v->T == TYPE_STACK || v->T == TYPE_ARRAY || v->T == TYPE_CHANNEL) {
            JWRITE("\"type\":\"%s\",\"value\":[",
                   v->T == TYPE_STACK ? "stack" : v->T == TYPE_ARRAY ? "array" : "channel");
            /* NB: NON chiamare questa lunghezza `n` — `n` è il cursore di
             * output usato da JWRITE, che la incrementa a ogni scrittura.
             * Usarla come bound del for la trasformava in un loop runaway
             * (k oltre stack_len → lettura OOB → segfault, e JSON corrotto
             * → pannello variabili vuoto nel DAP). */
            int seq = (v->T == TYPE_STACK || v->T == TYPE_ARRAY);
            size_t slen = seq ? v->stack_len : v->channel->buf_len;
            int64_t *arr = seq ? v->value : v->channel->buf;
            for (size_t k = 0; k < slen; k++) {
                if (k) JWRITE(",");
                JWRITE("%lld", (long long)arr[k]);
            }
            JWRITE("]}");
        } else {
            JWRITE("\"type\":\"param\",\"value\":null}");
        }
    }
    JWRITE("]");
#undef JWRITE
    return n;
}

#endif /* VM_DEBUG_H */