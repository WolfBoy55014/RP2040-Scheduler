//
// Created by wolfboy on 8/6/25.
//

#ifndef SCHEDULER_INTERNAL_H
#define SCHEDULER_INTERNAL_H

#include "error_codes.h"
#include "pico/types.h"
#include "kernel_config.h"

#define CORE_NUM get_core_num() // just a macro for ease

/* Multicore Signals */
#define MULTICORE_SIG_UPDATE_SYSTICK 0x53595354     // send to fifo to signal to other cores that
                                                    // systick should be updated
#define MULTICORE_SIG_ACKNOWLEDGE 0xAC              // send after responding to a signal
                                                    // to signal acknowledgement

typedef enum {
    TASK_FREE,
    TASK_CLAIMED,
    TASK_RUNNING,
    TASK_READY,
    TASK_SUSPENDED,
    TASK_STACK_OVERFLOWED,
    TASK_WAIT_US,
    TASK_WAIT_CHANNEL_PENDING,
    TASK_WAIT_CHANNEL,
    TASK_YIELDING,
    TASK_ZOMBIE,
    TASK_DEAD
} task_state_t;

typedef struct {
    // --- Stack Properties ---
    uint32_t *stack_pointer;    // Current stack pointer, also points to the top of the stack
    uint32_t *stack;            // Pointer to the stack
    uint32_t stack_size;        // Stack size
    uint32_t *stack_base;       // Base of stack memory

    // --- Task Properties ---
    uint32_t id;                // Task identifier
    uint8_t priority;           // Task priority (higher is more priority)
    uint32_t wait_read_mask;
    uint32_t wait_write_mask;
    uint32_t signals;
    uint32_t requested_stack_size;

    // --- State Properties ---
    volatile task_state_t state;// State of the task
    absolute_time_t resume_us;  // When the task will be done sleeping (in absolute time)

    // --- System Usage Properties ---
#if CPU_FANCY_USAGE_MONITORING
    uint32_t us_executing;
#else
    uint32_t ticks_executing;   // How many ticks this task was seen running
#endif
    uint8_t cpu_usage;          // CPU utilization (0 - 100)
    uint8_t stack_usage;        // Stack utilization (0 - 100)
#if OPTIMIZE_STACK_MONITORING
    uint8_t stack_recalculate_cooldown; // loops until next stack usage recalculation
    uint32_t stack_hwm;         // Stack highest watermark (index, not address)
#endif
} task_t;

typedef struct {
    task_t* current_task;
    uint32_t current_task_index;
    uint32_t started;
#if CPU_FANCY_USAGE_MONITORING
    uint32_t us_executing;
    uint32_t us_idling;
    uint32_t loop_start_us;
#else
    uint32_t ticks_executing;
    uint32_t ticks_idling;
#endif
    uint64_t ticks_since_start;
    uint8_t core_usage;
} scheduler_t;

#if PROFILE_SCHEDULER
typedef struct {
    uint64_t start_us;
    uint64_t end_us;
    bool ran_cpu_usage;
    bool ran_stack_usage;
    bool ran_stack_resize;
    bool ran_channel_collection;
    bool ran_schedular_collection;
    bool ran_governor;
} scheduler_profile_t;

extern scheduler_profile_t profile;
#endif

/* Scheduler Variables */
extern scheduler_t schedulers[CORE_COUNT];
extern uint32_t num_tasks;
extern task_t tasks[MAX_TASKS];

extern bool is_privileged();
extern bool is_kernel();

scheduler_t *get_scheduler();
task_t *get_current_task();

bool scheduler_is_started();

void scheduler_raise_pendsv();
void refresh_systick_all_cores();

/**
 * @brief Get the utilization of the scheduler belonging to a core.
 * @param core_num id of the core to get the usage from
 * @return the core usage in whole numbers 0 - 100
 */
uint8_t get_core_usage(uint8_t core_num);

/**
 * Override the signals being sent to a task
 * @param pid the id of the task
 * @param signals the signals
 */
void task_set_signals(uint32_t pid, uint32_t signals);

// TODO: name these better ^^^ vvv

/**
 * Get the signals being sent to a task
 * @param pid the id of the task
 * @return the contents of the signals on the task
 */
uint32_t task_get_signals(uint32_t pid);

#endif //SCHEDULER_INTERNAL_H
