#include <assert.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ringbuffer.h"

typedef struct {
    uint32_t sequence;
    uint32_t words[16];
    uint32_t complement;
} test_element_t;

typedef struct {
    ring_buffer_t *queue;
    uint32_t iterations;
    unsigned int started;
    unsigned int completed;
} stress_context_t;

static void make_element(test_element_t *element, uint32_t sequence)
{
    unsigned int i;
    element->sequence = sequence;
    for (i = 0; i < sizeof(element->words) / sizeof(element->words[0]); ++i)
        element->words[i] = sequence * 2654435761u ^ (i + 1) * 2246822519u;
    element->complement = ~sequence;
}

static void wait_for_start(stress_context_t *context)
{
    while (!__atomic_load_n(&context->started, __ATOMIC_ACQUIRE))
        sched_yield();
}

static void *produce(void *argument)
{
    stress_context_t *context = argument;
    uint32_t sequence;
    wait_for_start(context);
    for (sequence = 0; sequence < context->iterations; ++sequence) {
        test_element_t element;
        make_element(&element, sequence);
        while (ringbuffer_put(context->queue, &element, sizeof(element)) == 0)
            sched_yield();
    }
    __atomic_add_fetch(&context->completed, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void *consume(void *argument)
{
    stress_context_t *context = argument;
    uint32_t sequence;
    wait_for_start(context);
    for (sequence = 0; sequence < context->iterations; ++sequence) {
        test_element_t received;
        test_element_t expected;
        while (ringbuffer_get(context->queue, &received, sizeof(received)) == 0)
            sched_yield();
        make_element(&expected, sequence);
        assert(memcmp(&received, &expected, sizeof(received)) == 0);
    }
    __atomic_add_fetch(&context->completed, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void *observe_capacity(void *argument)
{
    stress_context_t *context = argument;
    uint32_t capacity = ringbuffer_cap(context->queue);
    wait_for_start(context);
    do {
        assert(ringbuffer_len(context->queue) <= capacity);
        assert(ringbuffer_avail(context->queue) <= capacity);
        (void)ringbuffer_is_empty(context->queue);
        (void)ringbuffer_is_full(context->queue);
    } while (__atomic_load_n(&context->completed, __ATOMIC_ACQUIRE) != 2);
    return NULL;
}

static void test_concurrent_transfer(uint32_t initial_index, uint32_t capacity)
{
    stress_context_t context = {0};
    pthread_t producer;
    pthread_t consumer;
    pthread_t observer;
    context.queue = ringbuffer_create(capacity * sizeof(test_element_t),
                                     sizeof(test_element_t));
    assert(context.queue);
    context.iterations = 1000000;
    /* Initialize before starting workers to exercise unsigned index wrap.
     * 在线程启动前初始化索引，覆盖 uint32_t 回绕场景。 */
    __atomic_store_n(&context.queue->in, initial_index, __ATOMIC_RELAXED);
    __atomic_store_n(&context.queue->out, initial_index, __ATOMIC_RELAXED);
    assert(pthread_create(&producer, NULL, produce, &context) == 0);
    assert(pthread_create(&consumer, NULL, consume, &context) == 0);
    assert(pthread_create(&observer, NULL, observe_capacity, &context) == 0);
    __atomic_store_n(&context.started, 1, __ATOMIC_RELEASE);
    assert(pthread_join(producer, NULL) == 0);
    assert(pthread_join(consumer, NULL) == 0);
    assert(pthread_join(observer, NULL) == 0);
    assert(ringbuffer_is_empty(context.queue));
    assert(ringbuffer_avail(context.queue) == capacity);
    ringbuffer_deinit(context.queue);
}

static void test_bounds(void)
{
    ring_buffer_t *queue;
    test_element_t element;
    test_element_t output;
    test_element_t unchanged;
    uint32_t i;
    assert(ringbuffer_create(64, 0) == NULL);
    assert(ringbuffer_create(0, 1) == NULL);
    assert(ringbuffer_create(1, 1) == NULL);
    assert(ringbuffer_put(NULL, NULL, 0) == 0);
    assert(ringbuffer_get(NULL, NULL, 0) == 0);
    assert(ringbuffer_avail(NULL) == 0);
    ringbuffer_reset(NULL);
    ringbuffer_deinit(NULL);

    queue = ringbuffer_create(15 * sizeof(element), sizeof(element));
    assert(queue && ringbuffer_cap(queue) == 8);
    make_element(&element, 1234);
    memset(&output, 0xA5, sizeof(output));
    unchanged = output;
    assert(ringbuffer_put(queue, NULL, sizeof(element)) == 0);
    assert(ringbuffer_put(queue, &element, sizeof(element) - 1) == 0);
    assert(ringbuffer_len(queue) == 0);
    for (i = 0; i < 8; ++i)
        assert(ringbuffer_put(queue, &element, sizeof(element)) == 1);
    assert(ringbuffer_is_full(queue));
    assert(ringbuffer_put(queue, &element, sizeof(element)) == 0);
    assert(ringbuffer_get(queue, &output, sizeof(output) - 1) == 0);
    assert(memcmp(&output, &unchanged, sizeof(output)) == 0);
    assert(ringbuffer_len(queue) == 8);
    for (i = 0; i < 8; ++i) {
        assert(ringbuffer_get(queue, &output, sizeof(output)) == 1);
        assert(memcmp(&output, &element, sizeof(output)) == 0);
    }
    assert(ringbuffer_get(queue, &output, sizeof(output)) == 0);
    assert(ringbuffer_put(queue, &element, sizeof(element)) == 1);
    ringbuffer_reset(queue);
    assert(ringbuffer_is_empty(queue));
    assert(ringbuffer_avail(queue) == ringbuffer_cap(queue));
    ringbuffer_deinit(queue);
}

static void test_full_preserves_order(void)
{
    ring_buffer_t *queue = ringbuffer_create(2 * sizeof(image_frame_info_t),
                                           sizeof(image_frame_info_t));
    image_frame_info_t first = {1, 1};
    image_frame_info_t second = {2, 2};
    image_frame_info_t third = {3, 3};
    image_frame_info_t output;
    assert(queue);
    assert(ringbuffer_put(queue, &first, sizeof(first)) == 1);
    assert(ringbuffer_put(queue, &second, sizeof(second)) == 1);
    assert(ringbuffer_put(queue, &third, sizeof(third)) == 0);
    assert(ringbuffer_get(queue, &output, sizeof(output)) == 1);
    assert(output.frame_size == 1 && output.frame_offset == 1);
    assert(ringbuffer_get(queue, &output, sizeof(output)) == 1);
    assert(output.frame_size == 2 && output.frame_offset == 2);
    ringbuffer_deinit(queue);
}

int main(void)
{
    test_bounds();
    test_full_preserves_order();
    test_concurrent_transfer(0, 1024);
    test_concurrent_transfer(UINT_MAX - 15u, 8);
    puts("Ringbuffer stress test passed: 2,000,000 ordered elements and capacity snapshots");
    return 0;
}
