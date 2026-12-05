#ifndef VM_PAR_H
#define VM_PAR_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>
#include <time.h>
#include "vm_types.h"
#include "vm_session.h"
#include "vm_helpers.h"
#include "vm_frames.h"
#include "vm_ops.h"
#include "vm_debug.h"

static inline int par_extract_srcline(const char *raw_line)
{
    const char *at = strchr(raw_line, '@');
    if (!at) return 0;
    return atoi(at + 1);
}

/* Ramo di par che si sta invertendo (righe [lo, hi] del frame base
 * g_inv_branch_frame); lo = 0: nessuno. L'inverter non salta il par che lo
 * racchiude e non svuota lo stack dei local di quel frame, condiviso con gli
 * altri rami. Vale per il solo thread del ramo. */
static __thread uint g_inv_branch_lo = 0;
static __thread uint g_inv_branch_hi = 0;
static __thread uint g_inv_branch_frame = 0;

/* Forward declarations — definite rispettivamente in vm_par.h (thread_entry)
   e in Kairos.c (vm_run_BT, invert_op_to_line). */
static void *thread_entry(void *arg);
static void vm_invert_free_cache(void);   /* vm_invert.h: cache __thread dell'inversione */
void vm_run_BT(VM *vm, char *buffer, char *frame_name_init);
void invert_op_to_line(VM *vm, const char *frame_name, char *buffer,
                       uint start, uint stop, int honor_if_line_skip);
static int  dbg_undo_unit(VM *vm, char *buf, const char *fname, char *cur_ptr, char **newptr);
static void dbg_pop_last_action(VMDebugState *d, DbgThr *t);   /* vm_invert.h */

/* ======================================================================
 *  PAR — struttura di un blocco parallelo
 * ====================================================================== */

/* Inizio di ciascun ramo: quanti sono i rami, tanti sono i thread. Il vettore
 * cresce (prima ne teneva 16 e i rami in più venivano ignorati in silenzio);
 * lo libera par_block_free. */
typedef struct {
    char **starts;
    int    count;
    int    cap;
    char  *after_end;   /* puntatore dopo PAR_END + '\n' */
} ParBlock;

static inline void par_block_free(ParBlock *pb)
{
    free(pb->starts);
    pb->starts = NULL;
    pb->count = pb->cap = 0;
}

static inline ParBlock scan_par_block(char *par_ptr)
{
    ParBlock pb = { .starts = NULL, .count = 0, .cap = 0, .after_end = NULL };
    int   depth = 1;
    char *scan  = par_ptr;

    while (*scan && depth > 0) {
        char *nl = strchr(scan, '\n');
        if (!nl) break;
        VM_LINE_DUP(tmp, scan, nl);
        char *fw = strtok(skip_lineno(tmp), " \t");
        if (fw) {
            if      (strcmp(fw, "PAR_START") == 0) depth++;
            else if (strcmp(fw, "PAR_END")   == 0) {
                depth--;
                if (depth == 0) { pb.after_end = nl + 1; break; }
            } else if (strncmp(fw, "THREAD_", 7) == 0 && depth == 1) {
                if (pb.count == pb.cap) {
                    pb.cap = pb.cap ? pb.cap * 2 : 8;
                    char **n = (char **)realloc(pb.starts, sizeof(char *) * (size_t)pb.cap);
                    if (!n) vm_debug_panic("[VM] PAR: out of memory\n");
                    pb.starts = n;
                }
                pb.starts[pb.count++] = nl + 1;
            }
        }
        scan = nl + 1;
    }
    return pb;
}

/* Riga fisica dell'ultima riga del ramo t (quella prima di THREAD_ o PAR_END). */
static inline int par_branch_last_line(ParBlock *pb, int t)
{
    if (t + 1 < pb->count) return atoi(pb->starts[t + 1]) - 2;
    /* l'ultimo ramo finisce prima di PAR_END, la riga che precede after_end */
    if (!pb->after_end) return atoi(pb->starts[t]);
    const char *e = pb->after_end - 1;            /* '\n' di PAR_END */
    const char *b = e;
    while (b > pb->starts[t] && b[-1] != '\n') b--;
    return atoi(b) - 1;
}

/* Registra i rami nel debugger: un DbgThr per ramo, figli del thread corrente
 * e legati al record PAR che il gancio ha appena messo nella sua storia. Un
 * ramo parte col comando del padre: CONT se il padre continuava, altrimenti
 * si ferma alla sua prima istruzione. Dentro un'inversione i rami non sono nel
 * registro: i loro rendez-vous vanno a chi li ha lanciati. */
static inline DbgParGroup *par_dbg_register(VM *vm, ParBlock *pb, ThreadArgs **args)
{
    DbgThr *me = dbg_me();
    VMDebugState *d = vm->dbg;
    if (!me || !d || !d->initialized || pb->count == 0) {
        for (int t = 0; t < pb->count; t++) { args[t]->dbg_thr = NULL; args[t]->dbg_owner = tl_dbg_owner; }
        return NULL;
    }
    pthread_mutex_lock(&d->pause_mtx);
    DbgParGroup *g = (DbgParGroup *)calloc(1, sizeof(DbgParGroup));
    g->kids = (DbgThr **)calloc((size_t)pb->count, sizeof(DbgThr *));
    g->parent = me;
    g->rec = me->hist_top;
    g->start_line = me->phys;
    g->nkids = pb->count;
    if (g->rec >= 0 && me->hist[g->rec].kind == DBG_REC_PAR) me->hist[g->rec].par = g;
    for (int t = 0; t < pb->count; t++) {
        size_t nl = strlen(me->name) + 16;
        char nm[nl];
        snprintf(nm, nl, "%s/%d", me->name, t + 1);
        DbgThr *k = dbg_thr_new(d, me, nm);
        if (!k) { pthread_mutex_unlock(&d->pause_mtx); vm_debug_panic("[DAP] out of memory\n"); }
        k->group = g;
        k->cmd = (me->cmd == DBG_C_CONT) ? DBG_C_CONT : DBG_C_STEP;
        k->branch_lo = atoi(pb->starts[t]);
        k->branch_hi = par_branch_last_line(pb, t);
        k->line = me->line;
        g->kids[t] = k;
        args[t]->dbg_thr = k;
        args[t]->dbg_owner = k;
    }
    pthread_mutex_unlock(&d->pause_mtx);
    return g;
}

/* Ritorna 1 se il debugger ha disfatto il fork (i rami sono usciti senza
 * eseguire nulla): il chiamante resta sulla riga di PAR_START. */
static inline int exec_par_threads(VM *vm, char *buffer, const char *frame_name,
                                   ParBlock *pb, int is_inverse)
{
    pthread_mutex_t done_mtx  = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t  done_cond = PTHREAD_COND_INITIALIZER;

    ThreadArgs **args = (ThreadArgs **)calloc((size_t)(pb->count ? pb->count : 1),
                                              sizeof(ThreadArgs *));
    if (!args) vm_debug_panic("[VM] PAR: out of memory\n");
    for (int t = 0; t < pb->count; t++) {
        args[t] = calloc(1, sizeof(ThreadArgs));
        args[t]->vm        = vm;
        args[t]->buffer    = buffer;          /* bytecode condiviso, sola lettura */
        args[t]->start_ptr = pb->starts[t];
        args[t]->done_mtx    = &done_mtx;
        args[t]->done_cond   = &done_cond;
        args[t]->is_inverse  = is_inverse;
        args[t]->frame_name  = char_id_strdup(frame_name);
        size_t pl = strlen(g_branch_path) + 24;
        args[t]->branch_path = (char *)malloc(pl);
        if (!args[t]->branch_path) vm_debug_panic("[VM] PAR: out of memory\n");
        snprintf(args[t]->branch_path, pl, "%s/%d", g_branch_path, t);
        args[t]->inversion_depth = g_inversion_depth;
    }

    DbgParGroup *grp = par_dbg_register(vm, pb, args);

    /* Tutti i thread partono insieme; canali e lock sui parametri serializzano
       gli accessi condivisi dove serve. */
    /* i rami partono eseguibili; chi li lancia smette di esserlo finche' aspetta */
    __atomic_add_fetch(&g_runnable, pb->count, __ATOMIC_SEQ_CST);
    run_dec();
    for (int t = 0; t < pb->count; t++)
        if (pthread_create(&args[t]->tid, NULL, thread_entry, args[t]) != 0)
            vm_debug_panic("[VM] PAR: cannot create the thread of branch %d of %d "
                           "(system out of memory)\n", t, pb->count);

    if (grp) {
        /* il padre aspetta i rami; lo rimette in esecuzione l'ultimo che esce */
        pthread_mutex_lock(&vm->dbg->pause_mtx);
        if (!grp->done) grp->parent->state = DBG_T_JOIN;
        pthread_cond_broadcast(&vm->dbg->pause_cond);
        pthread_mutex_unlock(&vm->dbg->pause_mtx);
    }

    pthread_mutex_lock(&done_mtx);
    for (;;) {
        int done = 0, blocked = 0;
        for (int t = 0; t < pb->count; t++) {
            if (args[t]->finished) done++;
            else if (args[t]->blocked) blocked++;
        }
        if (done == pb->count) break;

        /* Diagnosi di stallo. Se ogni thread del blocco o ha finito o e' fermo
           in attesa su un canale, nessuno potra' piu' sbloccare nessun altro:
           il blocco e' definitivo. Sostituisce il vecchio controllo statico
           "canale con un solo endpoint", che indovinava dal testo del programma
           cio' che qui si osserva. Si conferma dopo un'attesa, perche' lo stato
           "tutti fermi" e' anche transitorio durante un rendez-vous. */
        if (done + blocked == pb->count) {
            unsigned prog = __atomic_load_n(&g_progress, __ATOMIC_SEQ_CST);
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 200L * 1000L * 1000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            if (pthread_cond_timedwait(&done_cond, &done_mtx, &ts) == ETIMEDOUT) {
                int done2 = 0, blocked2 = 0;
                for (int t = 0; t < pb->count; t++) {
                    if (args[t]->finished) done2++;
                    else if (args[t]->blocked) blocked2++;
                }
                if (done2 == done && done2 + blocked2 == pb->count && blocked2 > 0 &&
                    __atomic_load_n(&g_runnable, __ATOMIC_SEQ_CST) <= 0 &&
                    __atomic_load_n(&g_progress, __ATOMIC_SEQ_CST) == prog) {
                    pthread_mutex_unlock(&done_mtx);
                    vm_debug_panic(
                        "[VM] SESSION: deadlock, every thread of the par is waiting "
                        "on a channel and no partner can arrive any more; the thread to synchronize "
                        "with is missing, or both sides offer the same direction\n");
                }
            }
            continue;
        }
        pthread_cond_wait(&done_cond, &done_mtx);
    }
    pthread_mutex_unlock(&done_mtx);
    run_inc();   /* i rami sono finiti: chi li ha lanciati riparte */

    for (int t = 0; t < pb->count; t++) {
        pthread_join(args[t]->tid, NULL);
        session_serial_kill(args[t]->session_serial);
        free(args[t]->frame_name);
        free(args[t]->branch_path);
        free(args[t]);
    }
    free(args);
    return grp ? grp->cancel : 0;
}

/* ======================================================================
 *  thread_entry
 * ====================================================================== */

static void *thread_entry(void *arg)
{
    ThreadArgs *args = (ThreadArgs *)arg;
    //fprintf(stderr, "[THREAD_ENTRY] ptr=%p is_inverse=%d\n", (void*)args, args->is_inverse);
    VM         *vm   = args->vm;
    const char *fname = args->frame_name;   /* vive quanto il thread */
    __atomic_add_fetch(&g_par_attivi, 1, __ATOMIC_SEQ_CST);   /* prima di current_thread_args */
    current_thread_args = args;
    tl_dbg_thr    = args->dbg_thr;     /* debugger: il ramo nel registro, o NULL */
    tl_dbg_owner  = args->dbg_owner;
    tl_dbg_opaque = 0;
    g_branch_path = args->branch_path;
    g_inversion_depth = args->inversion_depth;
    session_thread_begin();   /* vm_session.h */
    args->session_serial = session_thread_serial();
    //fprintf(stderr, "[THREAD] avviato is_inverse=%d\n", args->is_inverse);
    Stack branch_locals;
    stack_init(&branch_locals);
    g_branch_locals_fi = get_findex(fname);
    g_branch_locals = &branch_locals;

    if (args->is_inverse) {
        /* Le righe del ramo, quante sono: il vettore cresce su richiesta. */
        int    lines_cap = 64;
        char **lines = malloc(sizeof(char *) * (size_t)lines_cap);
        int nlines = 0;
        int has_complex = 0;
        char *scan = args->start_ptr;
        int pdepth = 0;   /* par annidati nel ramo: i loro THREAD_ e PAR_END non lo chiudono */
        while (scan && *scan) {
            char *nl = strchr(scan, '\n');
            if (!nl) break;
            VM_LINE_DUP(lb, scan, nl);
            char *fw = strtok(skip_lineno(lb), " \t");
            if (!fw) break;
            if (pdepth == 0 && (strncmp(fw, "THREAD_", 7) == 0 || !strcmp(fw, "PAR_END"))) break;
            if (!strcmp(fw, "PAR_START")) pdepth++;
            else if (!strcmp(fw, "PAR_END")) pdepth--;
            if (!strcmp(fw, "CALL") || !strcmp(fw, "UNCALL") ||
                !strcmp(fw, "JMP") || !strcmp(fw, "JMPF") ||
                !strcmp(fw, "EVAL") || !strcmp(fw, "ASSERT") ||
                !strcmp(fw, "PAR_START")) {
                has_complex = 1;
            }
            if (nlines == lines_cap) {
                lines_cap *= 2;
                lines = realloc(lines, sizeof(char *) * (size_t)lines_cap);
            }
            lines[nlines++] = strndup(scan, (size_t)(nl - scan));
            scan = nl + 1;
        }

        if (!has_complex) {
            for (int i = nlines - 1; i >= 0; i--) {
                VM_LINE_COPY(lb, lines[i]);
                char *fw = strtok(skip_lineno(lb), " \t");
                if (!fw) continue;
                if      (!strcmp(fw, "PUSHEQ")) op_pusheq_inv(vm, fname);
                else if (!strcmp(fw, "MINEQ"))  op_mineq_inv (vm, fname);
                else if (!strcmp(fw, "XOREQ"))  op_xoreq_inv (vm, fname);
                else if (!strcmp(fw, "SWAP"))   op_swap_inv  (vm, fname);
                else if (!strcmp(fw, "PUSH"))   op_pop       (vm, fname);
                else if (!strcmp(fw, "POP"))    op_push      (vm, fname);
                else if (!strcmp(fw, "SSEND"))  op_srecv     (vm, fname);
                else if (!strcmp(fw, "SRECV"))  op_ssend     (vm, fname);
                else if (!strcmp(fw, "LOCAL"))  op_delocal   (vm, fname);
                else if (!strcmp(fw, "DELOCAL"))op_local     (vm, fname);
                else if (!strcmp(fw, "SHOW"))   op_show(vm, fname);
                else if (!strcmp(fw, "START") || !strcmp(fw, "PARAM") ||
                         !strcmp(fw, "LABEL") || !strcmp(fw, "DECL")) { /* skip */ }
                else { vm_debug_panic("[THREAD-INV] unknown op: '%s'\n", fw); }
            }
            for (int k = 0; k < nlines; k++) free(lines[k]);
            free(lines);
            goto thread_exit;
        }
        /* Ramo con chiamate, condizionali, cicli o par annidati: lo si inverte
         * come qualunque sequenza, I(c1;...;cn) = I(cn);...;I(c1), con
         * l'inverter sull'intervallo di righe del ramo. */
        uint lo = (uint)atoi(args->start_ptr);
        uint hi = nlines ? (uint)atoi(lines[nlines - 1]) : 0;
        for (int k = 0; k < nlines; k++) free(lines[k]);
        free(lines);
        if (nlines) {
            VM_FRAME_BASE(bbase, fname);
            g_inv_branch_frame = char_id_map_get(&FrameIndexer, bbase);
            g_inv_branch_lo = lo;
            g_inv_branch_hi = hi;
            invert_op_to_line(vm, fname, args->buffer, hi, lo - 1, 1);
            g_inv_branch_lo = g_inv_branch_hi = 0;
        }
        goto thread_exit;
    }

    char *ptr = args->start_ptr;
    /* debugger: il ramo e' nel registro (vm_dbgthr.h) */
    DbgThr *dt = (vm->dbg && vm->dbg->initialized && !args->is_inverse) ? args->dbg_thr : NULL;

    while (ptr && *ptr) {
        char *nl = strchr(ptr, '\n'); if (!nl) break;
        VM_LINE_DUP(lb, ptr, nl);
        char *fw = strtok(skip_lineno(lb), " \t");
        int at_end = (!fw || strncmp(fw, "THREAD_", 7) == 0 || !strcmp(fw, "PAR_END"));

        if (dt && (at_end || (strcmp(fw, "DECL") && strcmp(fw, "LABEL") && strcmp(fw, "PARAM")))) {
            /* In fondo al ramo il gancio aspetta i fratelli (join); da li' il
             * ramo si puo' ancora disfare all'indietro. */
            VM_LINE_DUP(raw, ptr, nl);
            int h = dbg_hook(vm, par_extract_srcline(ptr), fname, raw, at_end ? DBG_AT_END : 0);
            if (h == DBG_LEAVE) goto thread_exit;
            if (h == DBG_BACK) {
                char *np = ptr;
                if (dbg_undo_unit(vm, args->buffer, fname, ptr, &np) == DBG_U_OK) ptr = np;
                continue;
            }
        }
        if (at_end) break;

        if (!strcmp(fw, "PAR_START")) {
            ParBlock pb = scan_par_block(nl + 1);
            int annullato = exec_par_threads(vm, args->buffer, fname, &pb, args->is_inverse);
            par_block_free(&pb);
            if (annullato) {        /* debugger: fork disfatto, si resta su PAR_START */
                dbg_pop_last_action(vm->dbg, dt);
                continue;
            }
            ptr = pb.after_end ? pb.after_end : nl + 1;
            continue;
        }
        else if (!strcmp(fw, "SHOW"))   op_show(vm, fname);
        else if (!strcmp(fw, "PUSHEQ")) op_pusheq (vm, fname);
        else if (!strcmp(fw, "MINEQ"))  op_mineq  (vm, fname);
        else if (!strcmp(fw, "XOREQ"))  op_xoreq  (vm, fname);
        else if (!strcmp(fw, "SWAP"))   op_swap   (vm, fname);
        else if (!strcmp(fw, "PUSH"))
            { if (args->is_inverse) op_pop(vm, fname); else op_push(vm, fname); }
        else if (!strcmp(fw, "POP"))
            { if (args->is_inverse) op_push(vm, fname); else op_pop(vm, fname); }
        else if (!strcmp(fw, "SSEND"))
            { if (args->is_inverse) op_srecv(vm, fname); else op_ssend(vm, fname); }
        else if (!strcmp(fw, "SRECV"))
            { if (args->is_inverse) op_ssend(vm, fname); else op_srecv(vm, fname); }
        else if (!strcmp(fw, "LOCAL"))
            { if (args->is_inverse) op_delocal(vm, fname); else op_local(vm, fname); }
        else if (!strcmp(fw, "DELOCAL"))
            { if (args->is_inverse) op_local(vm, fname); else op_delocal(vm, fname); }
        else if (!strcmp(fw, "EVAL"))    op_eval   (vm, fname);
        else if (!strcmp(fw, "ASSERT"))  op_assert (vm, fname);
        else if (!strcmp(fw, "JMPF")) {
            char *np = op_jmpf(vm, fname, args->buffer);
            ptr = np ? np : nl + 1;
            continue;
        }
        else if (!strcmp(fw, "JMP")) {
            ptr = op_jmp(vm, fname, args->buffer);
            continue;
        }
        else if (!strcmp(fw, "CALL") || !strcmp(fw, "UNCALL")) {
            /* Quando is_inverse=1, CALL e UNCALL si scambiano di ruolo:
               CALL  → esegue invert_op_to_line  (come UNCALL)
               UNCALL→ esegue vm_run_BT           (come CALL)
               Quando is_inverse=0 il comportamento è quello canonico. */
            int do_invert = ((!strcmp(fw, "CALL")   &&  args->is_inverse) ||
                             (!strcmp(fw, "UNCALL")  && !args->is_inverse));
            char *pn      = strtok(NULL, " \t");
            uint  cfi_cur = get_findex(fname);
            uint cfi = clone_frame_for_thread(vm, pn);
            int  pc = vm->frames[cfi]->param_count, *pi = vm->frames[cfi]->param_indices;
            VM_PARAM_SAVE(sv, pc); for (int k = 0; k < pc; k++) sv[k] = vm->frames[cfi]->vars[pi[k]];
            Stack slv = vm->frames[cfi]->LocalVariables; stack_init(&vm->frames[cfi]->LocalVariables);
            VM_FRAME_KEY_BUF(thread_key, pn); make_thread_frame_key(pn, thread_key, sizeof(thread_key));
            char *p = NULL; int ii = 0;
            while ((p = strtok(NULL, " \t")) && ii < pc) {
                int si = char_id_map_get(&vm->frames[cfi_cur]->VarIndexer, p);
                vm->frames[cfi]->vars[pi[ii++]] = vm->frames[cfi_cur]->vars[si];
            }
            /* Restore '\n' before any recursive scan on args->buffer (collect_ifs /
               vm_run_BT scan it line-by-line; an active '\0' would short-circuit strchr). */
            vm->frames[cfi]->active++;   /* per la rientranza mutua (Janus.c CALL) */
            DbgThr *me = dbg_me();
            if (do_invert) {
                tl_dbg_opaque++;    /* la uncall e' un'azione sola per il debugger */
                invert_op_to_line(vm, thread_key, args->buffer,
                                  vm->frames[cfi]->end_addr - 1, vm->frames[cfi]->addr + 1, 1);
                tl_dbg_opaque--;
            } else {
                if (me) me->depth++;
                vm_run_BT(vm, args->buffer, thread_key);
                if (me) me->depth--;
            }
            vm->frames[cfi]->active--;
            for (int k = 0; k < pc; k++) vm->frames[cfi]->vars[pi[k]] = sv[k];
            stack_restore(&vm->frames[cfi]->LocalVariables, slv);
            VM_PARAM_SAVE_FREE(sv);
            if (me && me->exit_back) {
                /* debugger: uscito all'indietro dalla procedura, si torna sulla
                 * riga della call */
                me->exit_back = 0;
                dbg_pop_last_action(vm->dbg, me);
                continue;
            }
            if (vm->dbg && vm->dbg->initialized && dt &&
                (vm->dbg->shutting_down || vm->dbg->mode == VM_MODE_DONE))
                goto thread_exit;
        }
        else if (!strcmp(fw, "LABEL"))  op_label(vm, fname, args->buffer);
        else if (!strcmp(fw, "START") ||
                 !strcmp(fw, "DECL") || !strcmp(fw, "PARAM")) { /* skip */ }
        else { vm_debug_panic("[THREAD] unknown op: '%s'\n", fw); }

        ptr = nl + 1;
    }
thread_exit:
    if (args->dbg_thr && vm->dbg) {
        /* debugger: il ramo e' finito; l'ultimo dei fratelli rimette in
         * esecuzione il padre, prima che questo si svegli dal join */
        VMDebugState *d = vm->dbg;
        pthread_mutex_lock(&d->pause_mtx);
        DbgThr *me = args->dbg_thr;
        me->state = DBG_T_DONE;
        DbgParGroup *g = me->group;
        if (g) {
            int all = 1;
            for (int k = 0; k < g->nkids; k++)
                if (g->kids[k]->state != DBG_T_DONE) { all = 0; break; }
            if (all) {
                g->done = 1;
                if (g->parent && g->parent->state == DBG_T_JOIN) g->parent->state = DBG_T_RUN;
            }
        }
        pthread_cond_broadcast(&d->pause_cond);
        pthread_mutex_unlock(&d->pause_mtx);
    }
    tl_dbg_thr = NULL;
    tl_dbg_owner = NULL;
    session_thread_end();
    g_branch_locals = NULL;
    stack_release(&branch_locals);
    vm_if_free_branch_stack();   /* vettori __thread di questo thread */
    vm_invert_free_cache();
    vm_cexpr_free_cache();
    vm_dec_free_cache();
    vm_var_scorta_libera();
    /* Sveglia sender pendente prima di terminare */
    __atomic_sub_fetch(&g_par_attivi, 1, __ATOMIC_SEQ_CST);   /* niente piu' istruzioni qui */
    if (args->sender_to_notify) {
        ThreadArgs *s = args->sender_to_notify;
        args->sender_to_notify = NULL;
        notify_sender_turn_done(s);
    }
    pthread_mutex_lock(args->done_mtx);
    args->finished = 1;
    run_dec();
    __atomic_add_fetch(&g_progress, 1, __ATOMIC_SEQ_CST);
    pthread_cond_broadcast(args->done_cond);
    pthread_mutex_unlock(args->done_mtx);
    return NULL;
}


#endif /* VM_PAR_H */