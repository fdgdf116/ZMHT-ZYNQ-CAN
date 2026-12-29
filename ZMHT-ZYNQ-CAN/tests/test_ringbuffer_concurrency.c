#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ringbuffer_channels.h"

typedef struct {
    uint32_t sequence;
    uint32_t words[5];
    uint32_t complement;
} test_element_t;

typedef struct {
    RingBuffer32ChSet *set;
    uint32_t iterations;
    unsigned int started;
    unsigned int completed;
} test_context_t;

static void make_element(test_element_t *element, uint32_t sequence)
{
    element->sequence = sequence;
    for (unsigned int i = 0; i < 5; ++i)
        element->words[i] = sequence * 2654435761u ^ (i + 1) * 2246822519u;
    element->complement = ~sequence;
}

static void wait_for_start(test_context_t *context)
{
    while (!__atomic_load_n(&context->started, __ATOMIC_ACQUIRE)) sched_yield();
}

static void *produce(void *argument)
{
    test_context_t *context = argument;
    wait_for_start(context);
    for (uint32_t sequence = 0; sequence < context->iterations; ++sequence) {
        test_element_t element;
        make_element(&element, sequence);
        while (ringbuffer_32ch_put(context->set, 0, &element, 32) != 1) sched_yield();
    }
    __atomic_add_fetch(&context->completed, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void *consume(void *argument)
{
    test_context_t *context = argument;
    wait_for_start(context);
    for (uint32_t sequence = 0; sequence < context->iterations; ++sequence) {
        test_element_t received;
        test_element_t expected;
        while (ringbuffer_32ch_get(context->set, 0, &received, 32) != 1) sched_yield();
        make_element(&expected, sequence);
        assert(memcmp(&received, &expected, sizeof(received)) == 0);
    }
    __atomic_add_fetch(&context->completed, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void *observe_capacity(void *argument)
{
    test_context_t *context = argument;
    uint32_t capacity = ringbuffer_cap(context->set->channels[0]);
    wait_for_start(context);
    do {
        assert(ringbuffer_32ch_len(context->set, 0, 32) <= capacity);
        assert(ringbuffer_32ch_avail(context->set, 0, 32) <= capacity);
        (void)ringbuffer_is_empty(context->set->channels[0]);
        (void)ringbuffer_is_full(context->set->channels[0]);
    } while (__atomic_load_n(&context->completed, __ATOMIC_ACQUIRE) != 2);
    return NULL;
}

static void run_concurrent_transfer(uint32_t capacity, uint32_t initial_index)
{
    RingBuffer32ChSet set = {0};
    test_context_t context = {0};
    pthread_t producer;
    pthread_t consumer;
    pthread_t observer;
    assert(ringbuffer_32ch_init(&set, sizeof(test_element_t), capacity, 1) == 0);
    assert(ringbuffer_cap(set.channels[0]) == capacity);
    context.set = &set;
    context.iterations = 500000;
    /* Initialize before launching workers to exercise unsigned index wrap. */
    __atomic_store_n(&set.channels[0]->in, initial_index, __ATOMIC_RELAXED);
    __atomic_store_n(&set.channels[0]->out, initial_index, __ATOMIC_RELAXED);
    assert(pthread_create(&producer, NULL, produce, &context) == 0);
    assert(pthread_create(&consumer, NULL, consume, &context) == 0);
    assert(pthread_create(&observer, NULL, observe_capacity, &context) == 0);
    __atomic_store_n(&context.started, 1, __ATOMIC_RELEASE);
    assert(pthread_join(producer, NULL) == 0);
    assert(pthread_join(consumer, NULL) == 0);
    assert(pthread_join(observer, NULL) == 0);
    assert(ringbuffer_32ch_len(&set, 0, 32) == 0);
    assert(ringbuffer_32ch_avail(&set, 0, 32) == capacity);
    ringbuffer_32ch_destory(&set, 32);
}

static void test_legacy_count_and_minimum_capacity(void)
{
    test_element_t element;
    test_element_t output;
    ring_buffer_t *queue = ringbuffer_create(1, sizeof(element));
    assert(queue && ringbuffer_cap(queue) == 1);
    make_element(&element, 1234);
    assert(ringbuffer_put(queue, &element, 0) == 0);
    assert(ringbuffer_put(queue, &element, 1) == 1);
    assert(ringbuffer_put(queue, &element, 1) == 0);
    assert(ringbuffer_get(queue, &output, 0) == 0);
    assert(ringbuffer_get(queue, &output, 1) == 1);
    assert(memcmp(&output, &element, sizeof(element)) == 0);
    assert(ringbuffer_get(queue, &output, 1) == 0);
    assert(ringbuffer_put(queue, &element, 2) == 1);
    assert(ringbuffer_len(queue) == 1);
    ringbuffer_reset(queue);
    assert(ringbuffer_len(queue) == 0 && ringbuffer_avail(queue) == 1);
    ringbuffer_destory(queue);
}

int main(void)
{
    test_legacy_count_and_minimum_capacity();
    run_concurrent_transfer(1, UINT32_MAX - 15u);
    run_concurrent_transfer(8, UINT32_MAX - 15u);
    run_concurrent_transfer(1024, 0);
    puts("CAN ringbuffer concurrency passed: 1,500,000 ordered elements, wrap and capacity snapshots");
    return 0;
}
