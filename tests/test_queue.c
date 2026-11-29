/* Two producers fill one ring at the same time: the main thread with
 * "a0".."a63" (single enqueues and one bulk enqueue) and a worker with
 * "A0".."A63".  How the two interleave is up to the scheduler, so the test
 * only checks what the ring promises whatever the timing:
 *
 *   - a ring of size 128 holds 127 items, so exactly one of the 128
 *     enqueues fails and 127 come back out;
 *   - every item that was accepted is dequeued exactly once;
 *   - the items of one producer come out in the order it enqueued them. */
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "queue.h"

#define PER_PRODUCER 64
#define RING_SIZE 128

static int worker_failed;

static char *
make_item(char tag, int i)
{
    char *k = calloc(1, 4);
    if (k) {
        snprintf(k, 4, "%c%d", tag, i);
    }
    return k;
}

static void *
test_enqueue(void *arg)
{
    struct ring_queue *rq = (struct ring_queue *)arg;
    for (int i = 0; i < PER_PRODUCER; i++) {
        char *k = make_item('A', i);
        if (!k || !ring_enqueue(rq, k)) {
            worker_failed++;
            free(k);
        }
    }
    return NULL;
}

int
main(void)
{
    struct ring_queue *rq = ring_alloc(RING_SIZE);
    if (!rq) {
        return -1;
    }

    pthread_t tid;
    if (pthread_create(&tid, NULL, test_enqueue, (void *)rq)) {
        ring_free(rq);
        return -1;
    }
    int main_failed = 0;
    for (int i = 0; i < 4; i++) {
        char *k = make_item('a', i);
        if (!k || !ring_enqueue(rq, k)) {
            main_failed++;
            free(k);
        }
    }
    /* at most 4 + 64 items are in by now, so the 28 always fit */
    void *blk[28];
    for (int i = 4; i < 32; i++) {
        blk[i - 4] = make_item('a', i);
        if (!blk[i - 4]) {
            return -1;
        }
    }
    if (!ring_enqueue_bulk(rq, blk, 28)) {
        printf("enqueue bulk failed\n");
        return -1;
    }
    for (int i = 32; i < PER_PRODUCER; i++) {
        char *k = make_item('a', i);
        if (!k || !ring_enqueue(rq, k)) {
            main_failed++;
            free(k);
        }
    }
    pthread_join(tid, NULL);

    if (main_failed + worker_failed != 2 * PER_PRODUCER - (RING_SIZE - 1)) {
        printf("%d + %d enqueues failed\n", main_failed, worker_failed);
        return -1;
    }
    if (ring_count(rq) != RING_SIZE - 1) {
        printf("ring count %d\n", ring_count(rq));
        return -1;
    }

    int next_a = 0, next_A = 0, got = 0;
    char *c;
    while ((c = ring_dequeue(rq)) != NULL) {
        int *next = c[0] == 'a' ? &next_a : &next_A;
        int n = atoi(c + 1);
        /* a failed enqueue only ever drops a producer's last items */
        if ((c[0] != 'a' && c[0] != 'A') || n != *next) {
            printf("dequeued %s, expected %c%d\n", c, c[0], *next);
            free(c);
            return -1;
        }
        (*next)++;
        got++;
        free(c);
    }
    if (got != RING_SIZE - 1 || next_a != PER_PRODUCER - main_failed ||
        next_A != PER_PRODUCER - worker_failed) {
        printf("dequeued %d items (%d a, %d A)\n", got, next_a, next_A);
        return -1;
    }
    ring_free(rq);
    return 0;
}
