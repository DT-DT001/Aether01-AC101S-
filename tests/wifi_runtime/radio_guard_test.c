#include "aether_radio_guard.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>

enum { STARTS = 100 };
static pthread_barrier_t pair;
static atomic_uint in_startup, completed, waits;

int64_t esp_timer_get_time(void)
{
    struct timespec now;
    assert(clock_gettime(CLOCK_MONOTONIC,&now)==0);
    return (int64_t)now.tv_sec*1000000 + now.tv_nsec/1000;
}

void vTaskDelay(TickType_t ticks)
{
    assert(ticks==1);
    ++waits;
    nanosleep(&(struct timespec){.tv_nsec=1000000},NULL);
}

static void *start_owner(void *arg)
{
    (void)arg;
    for(unsigned i=0;i<STARTS;++i) {
        int rc=pthread_barrier_wait(&pair);
        assert(rc==0 || rc==PTHREAD_BARRIER_SERIAL_THREAD);
        assert(aether_radio_begin_startup());
        assert(atomic_fetch_add(&in_startup,1)==0);
        nanosleep(&(struct timespec){.tv_nsec=250000},NULL);
        assert(atomic_fetch_sub(&in_startup,1)==1);
        ++completed;
        aether_radio_end_startup();
    }
    return NULL;
}

int main(void)
{
    assert(pthread_barrier_init(&pair,NULL,2)==0);
    pthread_t station,controller;
    assert(pthread_create(&station,NULL,start_owner,NULL)==0);
    assert(pthread_create(&controller,NULL,start_owner,NULL)==0);
    assert(pthread_join(station,NULL)==0 && pthread_join(controller,NULL)==0);
    assert(pthread_barrier_destroy(&pair)==0 && completed==STARTS*2 && in_startup==0);

    /* A contender which times out cannot release the current owner's guard. */
    assert(aether_radio_begin_startup());
    const unsigned previous=waits;
    const int64_t started=esp_timer_get_time();
    assert(!aether_radio_begin_startup());
    assert(waits>previous && esp_timer_get_time()-started>=1000000);
    aether_radio_end_startup();
    assert(aether_radio_begin_startup());
    aether_radio_end_startup();
    printf("PASS %u simultaneous radio startup pairs, no overlap, bounded timeout and recovery\n",STARTS);
    return 0;
}
