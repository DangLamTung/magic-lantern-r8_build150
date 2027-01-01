#ifndef _core_lock_h_
#define _core_lock_h_

/** A short lock for data that tasks and interrupts on both CPU cores change.
 *
 * cli() only stops the interrupts of the core it runs on. On the R8 compress_task runs on core 1, the card
 * writer and most of Canon on core 0. With cli() alone the slot table lost half of the memory in the middle
 * of a clip. The instructions are written as numbers because modules are built for ARMv5; they only run
 * if core_lock_on is set (R8).
 */

#include <stdint.h>
#include <dryos.h>

struct core_lock { volatile uint32_t taken; uint32_t waited; };

extern int core_lock_on;

/* Sets a word from 0 to 1. Returns 0 if it was not 0. */
static inline int core_try_take(volatile uint32_t *word)
{
    register uint32_t failed asm("r0");
    register volatile uint32_t *address asm("r1") = word;
    register uint32_t one asm("r2") = 1;
    register uint32_t value asm("r3");
    do
    {
        asm volatile(".inst 0xE1913F9F" : "=r"(value) : "r"(address) : "memory");                   /* ldrex r3, [r1] */
        if (value) return 0;
        asm volatile(".inst 0xE1810F92" : "=&r"(failed) : "r"(address), "r"(one) : "memory", "cc"); /* strex r0, r2, [r1] */
    }
    while (failed);
    asm volatile(".inst 0xF57FF05F" : : : "memory");                                                /* dmb sy */
    return 1;
}

/* Do the instructions work in the memory of this word? Never waits for ever. */
static inline int core_lock_works(volatile uint32_t *word)
{
    register uint32_t failed asm("r0") = 1;
    register volatile uint32_t *address asm("r1") = word;
    register uint32_t one asm("r2") = 1;
    register uint32_t value asm("r3");
    *word = 0;
    for (int i = 0; i < 1000 && failed; i++)
    {
        asm volatile(".inst 0xE1913F9F" : "=r"(value) : "r"(address) : "memory");
        asm volatile(".inst 0xE1810F92" : "=&r"(failed) : "r"(address), "r"(one) : "memory", "cc");
    }
    (void) value;
    int works = !failed && *word == 1;
    *word = 0;
    return works;
}

static inline void core_barrier(void)
{
    if (core_lock_on) asm volatile(".inst 0xF57FF05F" : : : "memory");                              /* dmb sy */
}

/* Interrupts off and the lock taken. Not twice on the same path. Returns what core_unlock() needs. */
static inline uint32_t core_lock(struct core_lock *lock)
{
    uint32_t old_int = cli();
    if (core_lock_on && !core_try_take(&lock->taken))
    {
        while (!core_try_take(&lock->taken)) {}
        lock->waited++;
    }
    return old_int;
}

static inline void core_unlock(struct core_lock *lock, uint32_t old_int)
{
    core_barrier();
    lock->taken = 0;
    sei(old_int);
}

#endif
