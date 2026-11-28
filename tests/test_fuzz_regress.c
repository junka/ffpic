/* Regression inputs found by mutation fuzzing (tests/fuzz_decode.py).
 *
 * Every file in tests/data/fuzz is a damaged image that used to crash, hang,
 * or trip the address / undefined behaviour sanitizers in a decoder.  The
 * file name says which bug it reproduced.  There is no expected output: the
 * decoder may refuse the file or decode garbage, it just has to come back.
 * Each file gets a wall clock budget, so a decoder that loops forever fails
 * the test instead of stalling the suite.  Run the sanitizer build
 * (-DFFPIC_ENABLE_SANITIZERS=ON) to catch the memory errors themselves. */

#include <dirent.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "file.h"

#define BUDGET_SECONDS 20

static sigjmp_buf g_alarm_env;

static void on_alarm(int sig)
{
    (void)sig;
    siglongjmp(g_alarm_env, 1);
}

static int cmp_names(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* probe, load and dump one file; the result does not matter */
static void decode_one(const char *path, FILE *sink)
{
    struct file_ops *ops = file_probe(path);
    if (!ops) {
        return;
    }
    struct pic *p = file_load(ops, path, 0);
    if (p) {
        if (ops->info) {
            ops->info(sink, p);
        }
        file_free(ops, p);
    }
    /* animations hand their frames (and sometimes the container itself)
     * to the frame queue instead of returning them; drain it the way
     * picinfo and sdlshow do, or every animated input looks like a leak */
    while ((p = file_dequeue_pic()) != NULL) {
        if (p->pic && ops->info) {
            ops->info(sink, p);
        }
        file_free(ops, p);
    }
}

/* with arguments, decode just those files (to chase one failure) */
int main(int argc, char *argv[])
{
    const char *dir = TEST_DATA_DIR "/fuzz";
    if (argc > 1) {
        file_ops_init();
        for (int i = 1; i < argc; i++) {
            decode_one(argv[i], stderr);
            printf("%s: ok\n", argv[i]);
        }
        file_ops_deinit();
        return 0;
    }
    DIR *d = opendir(dir);
    if (!d) {
        printf("cannot open %s\n", dir);
        return 1;
    }
    char **names = NULL;
    size_t n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') {
            continue;
        }
        char **grown = realloc(names, (n + 1) * sizeof(*names));
        if (!grown) {
            closedir(d);
            return 1;
        }
        names = grown;
        names[n++] = strdup(e->d_name);
    }
    closedir(d);
    qsort(names, n, sizeof(*names), cmp_names);

    FILE *sink = fopen("/dev/null", "w");
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_alarm;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, NULL);

    file_ops_init();
    int failed = 0;
    for (size_t i = 0; i < n; i++) {
        char path[1024];
        snprintf(path, sizeof(path), "%s/%s", dir, names[i]);
        if (sigsetjmp(g_alarm_env, 1) == 0) {
            alarm(BUDGET_SECONDS);
            decode_one(path, sink ? sink : stderr);
            alarm(0);
            printf("%s: ok\n", names[i]);
        } else {
            /* the decoder state is abandoned mid-flight; that leaks, which
             * is fine for a test that is failing anyway */
            printf("%s: still decoding after %d s, a hang\n", names[i],
                   BUDGET_SECONDS);
            failed++;
        }
        free(names[i]);
    }
    free(names);
    file_ops_deinit();
    if (sink) {
        fclose(sink);
    }
    if (n == 0) {
        printf("no inputs in %s\n", dir);
        return 1;
    }
    printf("%zu inputs, %d failed\n", n, failed);
    return failed ? 1 : 0;
}
