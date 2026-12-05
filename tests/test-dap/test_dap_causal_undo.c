/* Undo causale nel debugger, thread per thread.
 *
 * Fixture: tests/fixtures/dap_causal.kairos (tre rami, rendez-vous fra i primi
 * due, il terzo indipendente), dap_causal_deleg.kairos (delega di un canale
 * dentro un par) e dap_causal_nested.kairos (par annidato che comunica col
 * par esterno). Si controlla:
 *   - il passo indietro locale in un ramo;
 *   - il passo indietro su un rendez-vous, che si disfa nei due thread insieme;
 *   - il rifiuto quando il partner e' andato oltre, con le righe da disfare;
 *   - l'undo causale di un ssend: si disfano esattamente le azioni che ne
 *     dipendono, il ramo indipendente resta com'era;
 *   - la delega: disfatta, il canale torna a chi lo aveva e si puo' rifare;
 *   - disfacendo tutto si torna allo store iniziale, con il par in corso e
 *     con il par completato, e poi il programma arriva in fondo senza errori;
 *   - il par annidato, in corso e completato. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vm_types.h"

VMDebugState *vm_debug_new(void);
void vm_debug_free(VMDebugState *dbg);
void vm_debug_start(const char *bytecode, VMDebugState *dbg);
void vm_debug_stop(VMDebugState *dbg);
int  vm_debug_step_thread(VMDebugState *dbg, int tid);
int  vm_debug_step_back_thread(VMDebugState *dbg, int tid);
int  vm_debug_continue(VMDebugState *dbg);
int  vm_debug_undo_causal_line(VMDebugState *dbg, int tid, int line);
int  vm_debug_find_action(VMDebugState *dbg, int tid, int line);
int  vm_debug_causal_preview_json_ext(VMDebugState *dbg, int tid, int idx, char *out, int outsz);
int  vm_debug_threads_json_ext(VMDebugState *dbg, char *out, int outsz);
int  vm_debug_dump_json_ext(VMDebugState *dbg, char *out, int outsz);
int  vm_debug_error_ext(VMDebugState *dbg, char *out, int outsz);
int  vm_debug_report_ext(VMDebugState *dbg, char *out, int outsz);
void vm_debug_set_breakpoint(VMDebugState *dbg, int line);

static int g_fail = 0, g_checks = 0;

static void check(int ok, const char *what)
{
    g_checks++;
    if (!ok) g_fail++;
    printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
}

static char *compile(const char *f)
{
    char cmd[512];
    snprintf(cmd, sizeof cmd,
             "./venv/bin/python -m src.kairos \"%s\" --dump-bytecode >/dev/null 2>&1; cat bytecode.txt; rm -f bytecode.txt", f);
    FILE *fp = popen(cmd, "r");
    if (!fp) return NULL;
    size_t cap = 1 << 16, len = 0;
    char *b = malloc(cap);
    int c;
    while ((c = fgetc(fp)) != EOF) {
        if (len + 1 >= cap) b = realloc(b, cap *= 2);
        b[len++] = (char)c;
    }
    b[len] = '\0';
    pclose(fp);
    return len ? b : NULL;
}

static VMDebugState *open_fixture(const char *f, char **bc)
{
    printf("== %s\n", f);
    *bc = compile(f);
    if (!*bc) { fprintf(stderr, "compilation failed\n"); exit(1); }
    VMDebugState *d = vm_debug_new();
    vm_debug_start(*bc, d);
    return d;
}

static void close_fixture(VMDebugState *d, char *bc)
{
    vm_debug_stop(d);
    vm_debug_free(d);
    free(bc);
}

static char g_err[4096], g_rep[4096];

static void msgs(VMDebugState *d)
{
    g_err[0] = g_rep[0] = '\0';
    vm_debug_error_ext(d, g_err, sizeof g_err);
    vm_debug_report_ext(d, g_rep, sizeof g_rep);
}

static int step(VMDebugState *d, int tid, int n)
{
    int r = 0;
    for (int i = 0; i < n; i++) r = vm_debug_step_thread(d, tid);
    msgs(d);
    return r;
}

static int back(VMDebugState *d, int tid)
{
    int r = vm_debug_step_back_thread(d, tid);
    msgs(d);
    return r;
}

static int undo(VMDebugState *d, int tid, int line)
{
    int r = vm_debug_undo_causal_line(d, tid, line);
    msgs(d);
    return r;
}

static char *dump(VMDebugState *d)
{
    int n = vm_debug_dump_json_ext(d, NULL, 0) + 1;
    char *s = calloc((size_t)n + 1, 1);
    vm_debug_dump_json_ext(d, s, n);
    return s;
}

/* Lo store: le variabili di tutti i frame, senza riga ne' thread. */
static char *store(VMDebugState *d)
{
    char *s = dump(d);
    char *v = strstr(s, "\"frames\"");
    char *out = strdup(v ? v : s);
    free(s);
    return out;
}

static long var(VMDebugState *d, const char *name)
{
    char *s = dump(d);
    char key[128];
    snprintf(key, sizeof key, "{\"name\":\"%s\",\"type\":\"int\",\"value\":", name);
    char *p = strstr(s, key);
    long v = p ? strtol(p + strlen(key), NULL, 10) : -999999;
    free(s);
    return v;
}

/* Numero di azioni nella storia del thread (dal JSON dei thread). */
static int actions(VMDebugState *d, int tid)
{
    char *s = dump(d);
    char key[64];
    snprintf(key, sizeof key, "{\"id\":%d,", tid);
    char *p = strstr(s, key);
    int n = -1;
    if (p) {
        char *a = strstr(p, "\"actions\":");
        if (a) n = atoi(a + 10);
    }
    free(s);
    return n;
}

static int has(const char *hay, const char *needle) { return strstr(hay, needle) != NULL; }

/* ---------------------------------------------------------------------- */

/* dap_causal.kairos: main=1, main/1=2 (a, x, ssend), main/2=3 (b, srecv),
 * main/3=4 (z, indipendente). */
static void test_causal(void)
{
    char *bc;
    VMDebugState *d = open_fixture("tests/fixtures/dap_causal.kairos", &bc);
    char *initial = store(d);

    step(d, 1, 7);   /* i local e il fork del par */

    printf("-- local step back in a branch\n");
    step(d, 4, 1);
    check(var(d, "z") == 7, "main/3 ran z += 7");
    back(d, 4);
    check(!g_err[0] && var(d, "z") == 0 && actions(d, 4) == 0,
          "step back in main/3 undoes z += 7, nothing else");
    step(d, 4, 1);

    printf("-- joint undo of a rendez-vous\n");
    step(d, 2, 3);   /* a += 1, x += 5, ssend: aspetta il partner */
    step(d, 3, 2);   /* b += 1, srecv: rendez-vous */
    check(var(d, "y") == 5 && var(d, "x") == 0, "rendez-vous done: y = 5, x = 0");
    back(d, 2);
    check(!g_err[0] && has(g_rep, "rendez-vous"), "step back on the ssend is accepted");
    check(var(d, "y") == 0 && var(d, "x") == 5 && actions(d, 2) == 2 && actions(d, 3) == 1,
          "both halves undone: x back to the sender, y back to 0");

    printf("-- refusal when the partner went further\n");
    step(d, 2, 1);
    step(d, 3, 2);   /* srecv e b += y */
    check(var(d, "b") == 6, "main/2 went past the rendez-vous (b = 6)");
    char *before = store(d);
    back(d, 2);
    check(has(g_err, "refused") && has(g_err, "main/2") && has(g_err, "line 18"),
          "step back refused, naming main/2 and line 18");
    char *after = store(d);
    check(!strcmp(before, after), "store unchanged by the refusal");
    free(before); free(after);

    printf("-- causal undo of the ssend\n");
    char pv[4096];
    vm_debug_causal_preview_json_ext(d, 2, vm_debug_find_action(d, 2, 13), pv, sizeof pv);
    check(has(pv, "\"unchanged\":[{\"id\":1,\"name\":\"main\"},{\"id\":4,\"name\":\"main/3\"}]"),
          "preview: main and main/3 unchanged");
    undo(d, 2, 13);
    check(!g_err[0], "causal undo accepted");
    check(var(d, "x") == 5 && var(d, "y") == 0 && var(d, "b") == 1 && var(d, "a") == 1,
          "dependents undone: srecv and b += y; a += 1, x += 5, b += 1 kept");
    check(var(d, "z") == 7 && actions(d, 4) == 1, "independent branch main/3 untouched");

    printf("-- undo everything while the par runs\n");
    undo(d, 1, 4);
    char *s1 = store(d);
    check(!g_err[0] && !strcmp(s1, initial), "back to the initial store");
    free(s1);
    int l = vm_debug_continue(d);
    msgs(d);
    check(l < 0 && !g_err[0], "then the program runs to the end without errors");
    close_fixture(d, bc);

    printf("-- undo everything after the par completed\n");
    d = open_fixture("tests/fixtures/dap_causal.kairos", &bc);
    vm_debug_set_breakpoint(d, 23);
    l = vm_debug_continue(d);
    check(l == 23 && var(d, "a") == 3 && var(d, "b") == 6 && var(d, "z") == 8,
          "stopped at line 23 after the par");
    /* dopo il join i rami non ci sono piu': il par si disfa per intero dal
     * padre, con la sua riga */
    undo(d, 1, 10);
    check(!g_err[0] && var(d, "a") == 0 && var(d, "b") == 0 && var(d, "x") == 0 &&
          var(d, "y") == 0 && var(d, "z") == 0 && actions(d, 1) == 6,
          "undo of the completed par inverts all its branches at once");
    undo(d, 1, 4);
    s1 = store(d);
    check(!g_err[0] && !strcmp(s1, initial), "back to the initial store");
    free(s1);
    l = vm_debug_continue(d);   /* si ferma di nuovo sul breakpoint */
    l = vm_debug_continue(d);
    msgs(d);
    check(l < 0 && !g_err[0], "then the program runs to the end without errors");
    free(initial);
    close_fixture(d, bc);
}

/* dap_causal_deleg.kairos: main=1, main/1=2 (ssend <c2> c1), main/2=3 (d,
 * srecv d, ssend x su d, delocal d), main/3=4 (srecv y su c2), main/4=5 (w). */
static void deleg_prefix(VMDebugState *d)
{
    step(d, 1, 6);   /* i local e il fork */
    step(d, 2, 1);   /* ssend <c2>: aspetta */
    step(d, 3, 2);   /* local d, srecv <d>: delega */
    step(d, 3, 1);   /* ssend <x> su d: aspetta */
    step(d, 4, 1);   /* srecv <y> su c2 */
    step(d, 3, 1);   /* delocal d */
    step(d, 5, 1);   /* w += 1 */
}

static void test_delegation(void)
{
    char *bc;
    printf("-- delegation restored\n");
    VMDebugState *d = open_fixture("tests/fixtures/dap_causal_deleg.kairos", &bc);
    deleg_prefix(d);
    check(var(d, "y") == 7 && var(d, "x") == 0 && var(d, "w") == 1, "x went to y through the delegated c2");
    undo(d, 2, 11);
    check(!g_err[0] && has(g_rep, "main/3") && has(g_rep, "unchanged: main, main/4"),
          "causal undo of the delegation reaches main/2 and main/3, not main/4");
    check(var(d, "y") == 0 && var(d, "x") == 7 && var(d, "w") == 1 &&
          actions(d, 2) == 0 && actions(d, 3) == 1 && actions(d, 4) == 0,
          "x is back, y is 0, main/2 keeps only its local d");
    vm_debug_set_breakpoint(d, 23);
    int l = vm_debug_continue(d);
    msgs(d);
    check(l == 23 && !g_err[0] && var(d, "y") == 7, "redo: the delegation happens again, y = 7");
    l = vm_debug_continue(d);
    msgs(d);
    check(l < 0 && !g_err[0], "program ends without session errors");
    close_fixture(d, bc);

    printf("-- partial undo inside the delegation\n");
    d = open_fixture("tests/fixtures/dap_causal_deleg.kairos", &bc);
    deleg_prefix(d);
    undo(d, 4, 18);
    check(!g_err[0] && var(d, "y") == 0 && var(d, "x") == 7 && actions(d, 3) == 2,
          "undo of the srecv on c2 undoes the ssend on d and the delocal of d");
    vm_debug_set_breakpoint(d, 23);
    l = vm_debug_continue(d);
    msgs(d);
    check(l == 23 && !g_err[0] && var(d, "y") == 7, "redo through the restored channel d, y = 7");
    l = vm_debug_continue(d);
    msgs(d);
    check(l < 0 && !g_err[0], "program ends without session errors");
    close_fixture(d, bc);
}

/* dap_causal_nested.kairos: main=1, main/1=2 (p, par interno, p += 10),
 * main/2=3 (srecv s, s += 1), main/1/1=4 (q, ssend), main/1/2=5 (r). */
static void test_nested(void)
{
    char *bc;
    printf("-- nested par, inner par running\n");
    VMDebugState *d = open_fixture("tests/fixtures/dap_causal_nested.kairos", &bc);
    step(d, 1, 5);   /* i local */
    char *initial = store(d);
    step(d, 1, 1);   /* fork del par esterno */
    step(d, 2, 2);   /* p += 1 e fork del par interno */
    step(d, 4, 2);   /* q += 2, ssend: aspetta */
    step(d, 3, 3);   /* srecv, s += 1 */
    check(var(d, "s") == 3 && var(d, "p") == 1, "rendez-vous between the inner and the outer par");
    undo(d, 2, 10);
    char *s1 = store(d);
    check(!g_err[0] && !strcmp(s1, initial) && has(g_rep, "unchanged: main"),
          "undo of p += 1 cancels the inner par and undoes main/2");
    free(s1);
    int l = vm_debug_continue(d);
    msgs(d);
    check(l < 0 && !g_err[0], "then the program runs to the end without errors");
    close_fixture(d, bc);

    printf("-- nested par, inner par completed\n");
    d = open_fixture("tests/fixtures/dap_causal_nested.kairos", &bc);
    step(d, 1, 6);
    step(d, 2, 2);
    step(d, 4, 1);
    step(d, 3, 1);   /* srecv: aspetta */
    step(d, 4, 1);   /* ssend: rendez-vous */
    step(d, 5, 2);   /* r += 3, fine ramo: join del par interno */
    step(d, 2, 1);   /* p += 10 */
    check(var(d, "p") == 11 && var(d, "r") == 3 && var(d, "s") == 2, "inner par completed");
    undo(d, 3, 19);
    check(!g_err[0] && var(d, "p") == 1 && var(d, "q") == 0 && var(d, "r") == 0 &&
          var(d, "s") == 0 && actions(d, 2) == 1,
          "undo of the srecv inverts the completed inner par once, p += 1 kept");
    l = vm_debug_continue(d);
    msgs(d);
    check(l < 0 && !g_err[0], "then the program runs to the end without errors");
    free(initial);
    close_fixture(d, bc);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    test_causal();
    test_delegation();
    test_nested();
    printf("checks: %d, failed: %d\n", g_checks, g_fail);
    printf("RESULT: %s\n", g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
