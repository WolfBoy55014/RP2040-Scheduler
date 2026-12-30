#include <stdlib.h>
#include <stdio.h>

#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "pico/time.h"
#include "hardware/sync.h"
#include "hardware/structs/systick.h"
#include "pico/multicore.h"

#include "scheduler_internal.h"
#include "scheduler.h"

#include <string.h>

#include "channel_internal.h"
#include "governor.h"
#include "spinlock_internal.h"
#include "kernel_config.h"
#include "RP2040.h"

/* Scheduler Variables */
scheduler_t schedulers[CORE_COUNT];
uint32_t num_tasks;
task_t tasks[MAX_TASKS];
#if PROFILE_SCHEDULER
scheduler_profile_t profile;
#endif

/* Public Assembly Functions */
__attribute__((noinline))
extern void set_spsel(uint32_t control);

extern void get_next_task();

void heap_dump() {
    printf("\nStack Dump: (Time: %llu ", time_us_64() / 1000LLU);
    // go through all tasks and dump their stack locations and sizes as well as some other memory data
    for (uint32_t t = 0; t < MAX_TASKS; t++) {
        task_t* task = &tasks[t];
        if (task->state == TASK_FREE) {
            continue;
        }
        printf("(Task: %lu, Top: %p, Base: %p, SP: %p)", task->id, task->stack, task->stack_base, task->stack_pointer);
    }
    printf(")\n");
}

// ---------------------------+
// Internal Functions
// ---------------------------+

__attribute__((noinline))
scheduler_t *get_scheduler() {
    return &schedulers[CORE_NUM];
}

__attribute__((noinline))
task_t *get_current_task() {
    scheduler_t* scheduler = get_scheduler();
    return scheduler->current_task;
}

__attribute__((noinline))
bool scheduler_is_started() {
    return get_scheduler()->started;
}

__attribute__((noinline))
void set_scheduler_started(bool started) {
    get_scheduler()->started = started;
}

static uint32_t resize_stack(task_t* task, uint32_t new_size) {
#if PROFILE_SCHEDULER
    profile.ran_stack_resize = true;
#endif
#if DUMP_STACKS
    heap_dump();
#endif
#if DYNAMIC_STACK

    if (new_size > MAX_STACK_SIZE) {
        new_size = MAX_STACK_SIZE;
    }

    if (new_size < MIN_STACK_SIZE) {
        new_size = MIN_STACK_SIZE;
    }

    uint32_t stack_pointer_offset = task->stack_base - task->stack_pointer;
    uint32_t old_size = task->stack_size;

    uint32_t* reallocated_stack = NULL;

    if (new_size > old_size) {
        reallocated_stack = realloc(task->stack, new_size * sizeof(uint32_t));

        if (reallocated_stack == NULL) {
            return old_size; // if its null, that means there was no more room
        }

        task->stack = reallocated_stack;
        task->stack_size = new_size;

        const uint32_t additional_space = new_size - old_size;

        memmove(&task->stack[additional_space], &task->stack[0], old_size * sizeof(uint32_t));

        // fill the rest of the new stack with the filler
        for (uint32_t i = 0; i < additional_space; i++) {
            task->stack[i] = STACK_FILLER;
        }
    } else if (new_size < old_size) {
        reallocated_stack = malloc(new_size * sizeof(uint32_t));

        if (reallocated_stack == NULL) {
            return old_size; // if its null, that means there was no more room
        }

        const uint32_t reduction = old_size - new_size;

        memmove(reallocated_stack, &task->stack[reduction], new_size * sizeof(uint32_t));

        free(task->stack);
        task->stack = reallocated_stack;
        task->stack_size = new_size;
    }

    task->stack_base = task->stack + task->stack_size - 1;
    task->stack_pointer = task->stack_base - stack_pointer_offset;
#if OPTIMIZE_STACK_MONITORING
    task->stack_hwm = 0;
#endif

#if DUMP_STACKS
    heap_dump();
#endif
    return new_size;

#else
    return task->stack_size;
#endif
}

static void refresh_systick_on_clock_change() {
    const uint32_t clock_hz = clock_get_hz(clk_sys);
    const uint32_t ticks = (clock_hz * LOOP_TIME) / 1000;

    // set when the timer should fire based on new clock speed
    systick_hw->rvr = ticks - 1;

    // reset systick to zero
    systick_hw->cvr = 0;
}

void refresh_systick_all_cores() {
    // update the systick on this core
    refresh_systick_on_clock_change();

#if CORE_COUNT > 1
    // signal the other core to do the same
    multicore_fifo_push_blocking(MULTICORE_SIG_UPDATE_SYSTICK);

    // wait for a response from the other core
    multicore_fifo_pop_blocking();
#endif
}

static void start_systick() {
    const uint32_t clock_hz = clock_get_hz(clk_sys);
    const uint32_t ticks = (clock_hz * LOOP_TIME) / 1000; // loop time in ms

    // configure SysTick
    systick_hw->rvr = ticks - 1; // set ticks until fire
    systick_hw->cvr = 0; // clear current value
    systick_hw->csr = M0PLUS_SYST_CSR_CLKSOURCE_BITS | // use system clock
                      M0PLUS_SYST_CSR_TICKINT_BITS | // enable interrupt
                      M0PLUS_SYST_CSR_ENABLE_BITS; // enable SysTick
}

void scheduler_raise_pendsv() {
    (*(volatile uint32_t *) (PPB_BASE + M0PLUS_ICSR_OFFSET)) |= M0PLUS_ICSR_PENDSVSET_BITS;
}

#if CORE_COUNT > 1
static void check_multicore_signals() {
    if (multicore_fifo_rvalid()) {
        uint32_t cmd = multicore_fifo_pop_blocking();

        if (cmd == MULTICORE_SIG_UPDATE_SYSTICK) {
            refresh_systick_on_clock_change();
            // acknowledge
            multicore_fifo_push_blocking(MULTICORE_SIG_ACKNOWLEDGE);
        }
    }
}
#endif

__attribute__((noinline))
static void remove_task(task_t* task) {
    const uint32_t saved_irq = scheduler_spin_lock();

    // we make it a zombie until it stops running to prevent from freeing
    // the stack from another core while it is still running
    if (task->state == TASK_RUNNING) {
        task->state = TASK_ZOMBIE;
    } else {
        task->state = TASK_DEAD;
    }
    scheduler_spin_unlock(saved_irq);

    scheduler_raise_pendsv();
}

// TODO: I think we could make tasks return int and have it passed to here
__attribute__((noinline))
static void task_return() {
    remove_task(get_current_task());
}

__attribute__((noinline))
static void idle_task(uint32_t pid, uint32_t* signals, char* args) {
    while (true) {
        pico_default_asm_volatile("wfi");
    }
}

static void scheduler_start_this_core() {
    KERNEL_DEBUG("Starting scheduler on core %u", get_core_num());
    task_add(idle_task, 0 + CORE_NUM, 0);
    scheduler_t* scheduler = get_scheduler();
#if CPU_FANCY_USAGE_MONITORING
    scheduler->us_executing = 0;
#else
    scheduler->ticks_executing = 0;
#endif
    scheduler->ticks_since_start = 0;

    NVIC_SetPriority(PendSV_IRQn, 3);
    NVIC_SetPriority(SysTick_IRQn, 2);

    if (num_tasks == 0) {
        KERNEL_DEBUG("No tasks to run");
        return; // no tasks
    }

    get_next_task();

    start_systick();

    set_spsel(2);
}

static bool task_exists_no_lock(uint32_t pid) {
    for (uint32_t i = 0; i < MAX_TASKS; i++) {
        if (tasks[i].id == pid && tasks[i].state != TASK_FREE) {
            return true; // id exists
        }
    }

    return false;
}

// ---------------------------+
// Internal Monitoring Functions
// ---------------------------+

static void calculate_cpu_usage() {
    const uint32_t saved_irq = scheduler_spin_lock();

#if CPU_FANCY_USAGE_MONITORING
    uint32_t total_us_executing = 0;
    uint32_t total_us_idling = 0;

    // calculate core usage
    for (uint8_t s = 0; s < CORE_COUNT; s++) {
        scheduler_t* scheduler = &schedulers[s];

        uint32_t us_executing = scheduler->us_executing;
        uint32_t us_idling = scheduler->us_idling;

        total_us_executing += us_executing;
        total_us_idling += us_idling;

        if (us_executing <= 0) {
            scheduler->core_usage = 0;
        } else {
            scheduler->core_usage = ((us_executing - us_idling) * 100) / us_executing;
        }

        scheduler->us_idling = 0;
        scheduler->us_executing = 0;
    }

    // calculate task cpu usage
    for (int t = 0; t < MAX_TASKS; t++) {
        task_t* task = &tasks[t];

        if (task->state == TASK_FREE) {
            continue;
        }

        task->cpu_usage = (task->us_executing * 100) / total_us_executing;
        task->us_executing = 0;
    }
#else
    uint32_t total_ticks_executing = 0;
    uint32_t total_ticks_idling = 0;

    // calculate core usage
    for (uint8_t s = 0; s < CORE_COUNT; s++) {
        scheduler_t* scheduler = &schedulers[s];

        uint32_t ticks_executing = scheduler->ticks_executing;
        uint32_t ticks_idling = scheduler->ticks_idling;

        total_ticks_executing += ticks_executing;
        total_ticks_idling += ticks_idling;

        if (ticks_executing <= 0) {
            scheduler->core_usage = 0;
        }
        else {
            scheduler->core_usage = ((ticks_executing - ticks_idling) * 100) / ticks_executing;
        }

        scheduler->ticks_idling = 0;
        scheduler->ticks_executing = 0;
    }

    // calculate task cpu usage
    for (int t = 0; t < MAX_TASKS; t++) {
        task_t* task = &tasks[t];

        if (task->state == TASK_FREE) {
            continue;
        }

        task->cpu_usage = (task->ticks_executing * 100) / total_ticks_executing;
        task->ticks_executing = 0;
    }
#endif

    scheduler_spin_unlock(saved_irq);
}

static bool find_and_flag_stack_overflow(task_t* task) {
    uint32_t* check_point = task->stack + STACK_OVERFLOW_THRESHOLD - 1;

    if (*check_point != STACK_FILLER) {
#if DYNAMIC_STACK
        task->state = TASK_STACK_OVERFLOWED;
#else
        task->state = TASK_SUSPENDED;
#endif
        return false;
    }

    return true;
}

static void calculate_stack_usage() {
    const uint32_t saved_irq = scheduler_spin_lock();

    for (uint32_t t = 0; t < MAX_TASKS; t++) {
        task_t* task = &tasks[t];

        if (task->state == TASK_FREE || task->state == TASK_RUNNING) {
            continue;
        }

#if OPTIMIZE_STACK_MONITORING
        if (task->state == TASK_SUSPENDED) {
            continue;
        }

        if (task->stack_recalculate_cooldown > 0) {
            task->stack_recalculate_cooldown--;
            continue;
        }
#endif

        uint32_t total_stack = task->stack_size;
#if OPTIMIZE_STACK_MONITORING
        uint32_t starting_index = task->stack_hwm;
#else
        uint32_t starting_index = 0;
#endif
        uint32_t stack_unused = starting_index;

        for (uint32_t i = starting_index; i < total_stack; i++) {
            // remember, the ARM stack grows downwards!
            if (task->stack[i] == STACK_FILLER) {
                stack_unused++;
            } else {
#if OPTIMIZE_STACK_MONITORING
                task->stack_hwm = i - 1;
#endif
                break;  // we started from the side that will be touched last
                        // so if this word was used so will all the rest
            }
        }

        uint32_t stack_used = total_stack - stack_unused;

        task->stack_usage = (stack_used * 100) / total_stack;

#if OPTIMIZE_STACK_MONITORING
        task->stack_recalculate_cooldown = OPTIMIZE_STACK_MONITORING_FACTOR * (stack_unused / STACK_OVERFLOW_THRESHOLD);
        if (task->state == TASK_WAIT_US) {
            task->stack_recalculate_cooldown++;
        }
#endif

        if (stack_unused < STACK_OVERFLOW_THRESHOLD) {
#if DYNAMIC_STACK
            if (task->stack_size < MAX_STACK_SIZE) {
                resize_stack(task, task->stack_size + STACK_STEP_SIZE);
            } else {
                task->state = TASK_SUSPENDED;
            }
#else
            task->state = TASK_SUSPENDED;
#endif
        }
    }

    scheduler_spin_unlock(saved_irq);
}

static void scheduler_garbage_collect() {
    for (uint32_t t = 0; t < MAX_TASKS; t++) {
        task_t* task = &tasks[t];

        // if this task is free, skip
        if (task->state == TASK_FREE) {
            continue;
        }

        // if task is dead, remove it
        if (task->state == TASK_DEAD) {
            free(task->stack);
            task->state = TASK_FREE;
            num_tasks--;
            continue;
        }

        // if the stack wants more memory, allocate more
        if (task->state == TASK_STACK_OVERFLOWED) {
#if DYNAMIC_STACK
            if (task->stack_size < MAX_STACK_SIZE) {
                uint32_t desired_size = task->stack_size + STACK_STEP_SIZE;
                // if the task has specified an amount:
                if (task->requested_stack_size != 0) {
                    desired_size = task->requested_stack_size;
                    task->requested_stack_size = 0;
                }
                uint32_t old_size = task->stack_size;
                uint32_t new_size = resize_stack(task, desired_size);
                if (new_size == desired_size) {
                    task->state = TASK_READY;
                } else {
                    task->state = TASK_SUSPENDED;
                }
            } else {
                task->state = TASK_SUSPENDED;
            }
#else
            task->state = TASK_SUSPENDED;
#endif
        }
    }
}

// ---------------------------+
// Task Scheduling Functions
// ---------------------------+

// TODO: optimize by making it so it only has to loop through existing tasks, not all possible tasks
__attribute__((noinline))
void get_next_task() {
#if PRINT
    uint32_t start_time = time_us_32();
#endif

    scheduler_t* scheduler = get_scheduler();
    task_t* current_task = scheduler->current_task;
#if CPU_FANCY_USAGE_MONITORING
    uint32_t time_passed = time_us_32() - scheduler->loop_start_us;
    current_task->us_executing += time_passed;
    scheduler->us_executing += time_passed;
    if (current_task->id < CORE_COUNT) {
        scheduler->us_idling += time_passed;
    }
#endif

    int16_t highest_priority = -1;

    if (current_task->state == TASK_RUNNING) {
        current_task->state = TASK_READY; // tell scheduler that the old task is not running anymore
        // when we move to dual-core, this will be useful
    }

    // do not make the wait wakeable until this core has saved the task context
    if (current_task->state == TASK_WAIT_CHANNEL_PENDING) {
        current_task->state = TASK_WAIT_CHANNEL;
    }

    if (current_task->state == TASK_ZOMBIE) {
        current_task->state = TASK_DEAD;
    }

    uint32_t potential_index = scheduler->current_task_index;
    absolute_time_t now = get_absolute_time();

    for (uint32_t t = 0; t < MAX_TASKS; t++) {
        potential_index++;

        if (potential_index >= MAX_TASKS) {
            potential_index = 0;
        }

        task_t* potential_task = &tasks[potential_index];

        // if this task is not usable, skip
        if (potential_task->state == TASK_FREE ||
            potential_task->state == TASK_DEAD ||
            potential_task->state == TASK_STACK_OVERFLOWED ||
            potential_task->state == TASK_SUSPENDED) {
            continue;
        }

        // see if the required time has passed for this task, if it was waiting
        if (potential_task->state == TASK_WAIT_US) {
            if (absolute_time_diff_us(now, potential_task->resume_us) <= 0) {
                potential_task->state = TASK_READY;
            }
        }

        if (potential_task->state == TASK_WAIT_CHANNEL &&
            (channel_wait_satisfied(potential_task) ||
             absolute_time_diff_us(now, potential_task->resume_us) <= 0)) {
            potential_task->state = TASK_READY;
            // TODO maybe we just give tasks a 5-10 point priority boost instead
            scheduler->current_task_index = potential_index;
            scheduler->current_task = potential_task;
            break;
        }

        // if this task has the highest priority found so far, select it
        if ((potential_task->state == TASK_READY) && (potential_task->priority > highest_priority)) {
            if (find_and_flag_stack_overflow(potential_task)) {
                highest_priority = potential_task->priority;
                scheduler->current_task_index = potential_index;
                scheduler->current_task = potential_task;
            }
        }

        // if this task was yielding, reset it to ready
        // this is done after the task is chosen, as if a high priority task yields
        // we want to run a lower priority task before running the high priority one again
        if (potential_task->state == TASK_YIELDING) {
            potential_task->state = TASK_READY;
        }
    }
#if PRINT
    printf("\ntime: %lu\n", time_us_32() - start_time);
    printf("Loading task id: %lu\n", scheduler->current_task->id);
#endif
    scheduler->current_task->state = TASK_RUNNING; // tell scheduler that the new task is running
#if CPU_FANCY_USAGE_MONITORING
    scheduler->loop_start_us = time_us_32();
#endif
}

// ---------------------------+
// ISR Handlders
// ---------------------------+

// Called from the HardFault_Handler trampoline in context.s with a pointer to the
// hardware-stacked exception frame: {R0, R1, R2, R3, R12, LR, PC, xPSR}.
//
// ARMv6-M (Cortex-M0/M0+, used on the RP2040) has no CFSR/HFSR/BFAR fault status
// registers, so this stacked frame is the *only* ground-truth information the CPU
// gives us about a fault. In particular:
//   - frame[6] (PC)  is the address of the instruction that was executing/faulted.
//   - frame[5] (LR)  is the return address of the function that PC was in
//                    (i.e. who called it), recovered directly from hardware,
//                    not guessed by a debugger's stack unwinder.
// Anything an IDE's "Call Stack" view shows *beyond* these two values is
// heuristic frame-pointer walking and can easily wander into uninitialized/
// filler stack memory once it runs out of real unwind info - so don't trust
// it past this point. Use `arm-none-eabi-addr2line -e <elf> <pc>` (and same
// for lr) to map these addresses back to real source lines.
__attribute__((noinline))
void hard_fault_handler_c(uint32_t* fault_stack) {
    const uint32_t r0 = fault_stack[0];
    const uint32_t r1 = fault_stack[1];
    const uint32_t r2 = fault_stack[2];
    const uint32_t r3 = fault_stack[3];
    const uint32_t r12 = fault_stack[4];
    const uint32_t lr = fault_stack[5];
    const uint32_t pc = fault_stack[6];
    const uint32_t psr = fault_stack[7];

    uint32_t task_id = 0xFFFFFFFF;
    void* task_stack_base = NULL;
    void* task_stack_top = NULL;
    if (scheduler_is_started()) {
        task_t* current_task = get_current_task();
        if (current_task) {
            task_id = current_task->id;
            task_stack_base = current_task->stack_base;
            task_stack_top = current_task->stack;
        }
    }

    printf("\n\n!!! HARD FAULT on core %u !!!\n", CORE_NUM);
    printf("  Running task id: %lu\n", task_id);
    printf("  PC : 0x%08lx  <-- faulting instruction (use addr2line on this)\n", pc);
    printf("  LR : 0x%08lx  <-- caller of the faulting function\n", lr);
    printf("  PSR: 0x%08lx\n", psr);
    printf("  R0 : 0x%08lx   R1 : 0x%08lx   R2 : 0x%08lx   R3 : 0x%08lx\n", r0, r1, r2, r3);
    printf("  R12: 0x%08lx\n", r12);
    if (task_stack_base) {
        printf("  Task stack: top=%p base=%p faulted_sp=%p\n",
               task_stack_top, task_stack_base, (void *) fault_stack);
    }
    printf("!!! Anything below this in an IDE call-stack view past PC/LR above\n");
    printf("!!! is heuristic unwinding and may not be trustworthy.\n\n");

#if DUMP_STACKS
    heap_dump();
#endif
#if STATUS_LED
    gpio_init(STATUS_LED_PIN);
    gpio_set_dir(STATUS_LED_PIN, GPIO_OUT);
    gpio_put(STATUS_LED_PIN, false);
    busy_wait_ms(250);
    gpio_put(STATUS_LED_PIN, true);
    busy_wait_ms(250);
    gpio_put(STATUS_LED_PIN, false);
#endif
    asm("bkpt");
}

__attribute__((noinline))
void SysTick_Handler(void) {
#if PROFILE_SCHEDULER
    profile.ran_channel_collection = false;
    profile.ran_schedular_collection = false;
    profile.ran_cpu_usage = false;
    profile.ran_governor = false;
    profile.ran_stack_resize = false;
    profile.ran_stack_usage = false;

    profile.start_us = time_us_64();
#endif

#if CORE_COUNT > 1
    // read and handle signals from other core
    check_multicore_signals();
#endif

    scheduler_t* scheduler = get_scheduler();
#if !CPU_FANCY_USAGE_MONITORING
    scheduler->ticks_executing++;
    task_t* task = get_current_task();

    if (task->id < CORE_COUNT) {
        scheduler->ticks_idling++;
    }

    task->ticks_executing++;
#endif

    if (CORE_NUM == 0) {
        if ((scheduler->ticks_since_start % STACK_MONITOR_PERIOD) == 0) {
#if PROFILE_SCHEDULER
            profile.ran_stack_usage = true;
#endif
            calculate_stack_usage();
        }
        if ((scheduler->ticks_since_start % CHANNEL_GARBAGE_COLLECT_PERIOD) == 0) {
#if PROFILE_SCHEDULER
            profile.ran_channel_collection = true;
#endif
            channel_garbage_collect();
        }
        if ((scheduler->ticks_since_start % CPU_USAGE_PERIOD) == 0) {
#if PROFILE_SCHEDULER
            profile.ran_cpu_usage = true;
#endif
            calculate_cpu_usage();
        }
        if ((scheduler->ticks_since_start % SCHEDULER_GARBAGE_COLLECT_PERIOD) == 0) {
#if PROFILE_SCHEDULER
            profile.ran_schedular_collection = true;
#endif
            scheduler_garbage_collect();
        }
#if USE_GOVERNOR
        if ((scheduler->ticks_since_start % GOVERNOR_PERIOD) == 0) {
#if PROFILE_SCHEDULER
            profile.ran_governor = true;
#endif
            governor_update();
        }
#endif
    }

#if PROFILE_SCHEDULER
    profile.end_us = time_us_64();

    printf("\ntime: %llu, su: %u, sr: %u, sc: %u, cc: %u, cu: %u, cg: %u\n", profile.end_us - profile.start_us,
           profile.ran_stack_usage, profile.ran_stack_resize, profile.ran_schedular_collection,
           profile.ran_channel_collection, profile.ran_cpu_usage, profile.ran_governor);
#endif

    scheduler->ticks_since_start++;

    // raise PendSV interrupt (handler in assembly!)
    scheduler_raise_pendsv();
}

// ---------------------------+
// External Utility Functions
// ---------------------------+

uint8_t get_core_usage(const uint8_t core_num) {
    if (core_num >= NUM_CORES) {
        return 0; // it doesn't exist, thus it has no usage
    }

    uint32_t saved_irq = scheduler_spin_lock();

    scheduler_t* scheduler = &schedulers[core_num];
    const uint8_t usage = scheduler->core_usage;

    scheduler_spin_unlock(saved_irq);

    return usage;
}

bool task_exists(uint32_t pid) {
    const uint32_t saved_irq = scheduler_spin_lock();

    bool exists = task_exists_no_lock(pid);

    scheduler_spin_unlock(saved_irq);
    return exists;
}

kelp_error_t kernel_start() {
    KERNEL_DEBUG("Starting kernel!");
#if STATUS_LED
    gpio_init(STATUS_LED_PIN);
    gpio_set_dir(STATUS_LED_PIN, GPIO_OUT);
    gpio_put(STATUS_LED_PIN, true);
#endif
    spin_locks_init();
    kelp_error_t error = init_channels();
    KELP_RETURN_ON_ERROR(error);
#if USE_GOVERNOR
    governor_init();
#endif
#if CORE_COUNT > 1
    multicore_reset_core1();
    multicore_launch_core1(scheduler_start_this_core);
#endif
    scheduler_start_this_core();
    return 0;
}

// ---------------------------+
// External Task API
// ---------------------------+

__attribute__((noinline))
kelp_error_t task_add_args(void (*task_function)(uint32_t, uint32_t*, char*), const uint32_t id, char* args,
                           const uint8_t priority) {
    // Acquire lock for initial checks
    const uint32_t saved_irq = scheduler_spin_lock();

    if (num_tasks >= MAX_TASKS) {
        KERNEL_DEBUG("No more open tasks.\n");
        scheduler_spin_unlock(saved_irq);
        return KELP_NONE_FREE; // no more slots empty
    }

    if (task_exists_no_lock(id)) {
        KERNEL_DEBUG("Task id already taken.\n");
        scheduler_spin_unlock(saved_irq);
        return KELP_ID_TAKEN; // id taken
    }

    task_t* task = NULL;

    // find available task slot
    for (int t = 0; t < MAX_TASKS; t++) {
        if (tasks[t].state == TASK_FREE) {
            task = &tasks[t];
            break;
        }
    }

    if (task == NULL) {
        scheduler_spin_unlock(saved_irq);
        return KELP_NONE_FREE; // mo more room for tasks
    }

    task->state = TASK_CLAIMED;

    // release lock before expensive operations
    scheduler_spin_unlock(saved_irq);

    task->stack_usage = 0;
    task->cpu_usage = 0;
#if CPU_FANCY_USAGE_MONITORING
    task->us_executing = 0;
#else
    task->ticks_executing = 0;
#endif
#if OPTIMIZE_STACK_MONITORING
    task->stack_recalculate_cooldown = 0;
#endif
    task->id = id;
    task->priority = priority;

#if DYNAMIC_STACK
    // TODO: should we add the arg length to the stack size every time we resize?
    // That would make the stack size the same regardless of arg length
    const uint32_t stack_size = STARTING_STACK_SIZE;
#else
    const uint32_t stack_size = STACK_SIZE;
#endif
    task->stack = (uint32_t *) malloc(stack_size * sizeof(uint32_t)); // dynamically get stack from heap

    if (task->stack == NULL) {
        return KELP_MEMORY;
    }

    task->stack_size = stack_size; // in 32bit words
    task->stack_base = task->stack + task->stack_size - 1; // highest value in stack (where the sp starts)
#if OPTIMIZE_STACK_MONITORING
    task->stack_hwm = 0;
#endif

    // fill stack with known values for stack monitoring
    for (uint32_t i = 0; i < stack_size; i++) {
        task->stack[i] = STACK_FILLER;
    }

    // save current stack pointer position
    task->stack_pointer = task->stack_base;

    // insert arguments
    uint32_t args_size = strlen(args) + 1;
    uint32_t args_size_uint32 = (args_size + 3) / 4;
    char* args_in_stack = (char *) (task->stack_base - args_size_uint32);

    args_in_stack[args_size] = '\0';
    for (uint32_t i = 0; i < args_size; i++) {
        args_in_stack[i] = args[i];
    }

    task->stack_pointer -= args_size_uint32 + 1;

    // set up initial stack frame for context switching
    *(task->stack_pointer--) = (uint32_t) 0x01000000; // PSR (Thumb bit set)
    *(task->stack_pointer--) = (uint32_t) task_function; // PC (where to start)
    *(task->stack_pointer--) = (uint32_t) task_return; // LR (return address)
    *(task->stack_pointer--) = 12; // R12
    *(task->stack_pointer--) = args_size; // R3
    *(task->stack_pointer--) = (uint32_t) args_in_stack; // R2 (pointer to args)
    // TODO: passing a pointer to a value in the task struct prevents MPU usage
    *(task->stack_pointer--) = (uint32_t) &task->signals; // R1 (pass signals to task)
    *(task->stack_pointer--) = task->id; // R0 (pass id to task)

    // I'm leaving these here as a testimony of frustration
    // These are pushed by C onto the stack upon entering the interrupt handler.
    // They would be an issue, except for the fact I'm now using the dual-stack-pointer
    // functionality of the Cortex-M0, so they are pushed onto the MSP stack, not the process stack.
    // I hope...
    // *(task.stack_pointer--) = (uint32_t)task_function; // LR (C decided to push these! :( )
    // *(task.stack_pointer--) = 0;           // R4

    *(task->stack_pointer--) = 7; // R7
    *(task->stack_pointer--) = 6; // R6
    *(task->stack_pointer--) = 5; // R5
    *(task->stack_pointer--) = 4; // R4
    *(task->stack_pointer--) = 11; // R11
    *(task->stack_pointer--) = 10; // R10
    *(task->stack_pointer--) = 9; // R9
    *(task->stack_pointer) = 8; // R8

    task->state = TASK_READY;

    num_tasks++;
    return KELP_OK;
}

kelp_error_t task_add(void (*task_function)(uint32_t, uint32_t*, char*), const uint32_t id, const uint8_t priority) {
    return task_add_args(task_function, id, "\0", priority);
}

void task_sleep_ms(uint32_t ms) {
    if (ms > (UINT32_MAX / 1000)) {
        task_sleep_us(UINT32_MAX);
        return;
    }

    task_sleep_us(ms * 1000);
}

void task_sleep_us(uint64_t us) {
    if (us == 0) {
        task_yield();
        return;
    }

    const uint32_t saved_irq = scheduler_spin_lock();
    task_t* current_task = get_current_task();
    current_task->state = TASK_WAIT_US;
    current_task->resume_us = make_timeout_time_us(us);
    scheduler_spin_unlock(saved_irq);
    scheduler_raise_pendsv();
}

void task_yield() {
    const uint32_t saved_irq = scheduler_spin_lock();
    task_t* current_task = get_current_task();
    current_task->state = TASK_YIELDING;
    scheduler_spin_unlock(saved_irq);
    scheduler_raise_pendsv();
}

void task_wait_channels(uint32_t read_mask, uint32_t write_mask, uint32_t timeout_ms) {
    const uint32_t irq = scheduler_spin_lock();
    task_t* t = get_current_task();
    t->wait_read_mask = read_mask;
    t->wait_write_mask = write_mask;
    t->resume_us = make_timeout_time_ms(timeout_ms);
    t->state = TASK_WAIT_CHANNEL_PENDING;
    scheduler_spin_unlock(irq);
    scheduler_raise_pendsv();
}

kelp_error_t task_request_stack(uint32_t stack_size) {
#if DYNAMIC_STACK
    const uint32_t saved_irq = scheduler_spin_lock();
    task_t* current_task = get_current_task();
    current_task->state = TASK_STACK_OVERFLOWED;
    current_task->requested_stack_size = stack_size;
    scheduler_spin_unlock(saved_irq);
    scheduler_raise_pendsv();

    current_task = get_current_task();
    if (current_task->stack_size == stack_size) {
        return KELP_OK;
    }
#endif
    return KELP_ERROR;
}

kelp_error_t task_stack_fit_buffer(const uint32_t headroom, const uint32_t buffer_bytes, const bool shrink) {
#if DYNAMIC_STACK
    // convert bytes to 32-bit words, rounding up
    const uint32_t buffer_words = (buffer_bytes + 3) / 4;
    // headroom for all other locals and call frames
    const uint32_t needed_words = buffer_words + headroom + STACK_OVERFLOW_THRESHOLD;

    if (!shrink) {
        // skip if stack is already big enough
        task_t* current_task = get_current_task();
        uint32_t current_stack_size = current_task->stack_size;
        if (current_stack_size >= needed_words) {
            return KELP_OK;
        }
    }

    if (needed_words > MAX_STACK_SIZE) {
        return KELP_MEMORY;
    }

    return task_request_stack(needed_words);
#else
    return KELP_ERROR;
#endif
}

void task_end(int32_t code) {
    task_return();
}

void task_signal(uint32_t pid, uint32_t signals) {
    task_t* task = NULL;

    // TODO: create function to get task pointer from pid
    const uint32_t saved_irq = scheduler_spin_lock();
    for (uint32_t i = 0; i < MAX_TASKS; i++) {
        if (tasks[i].id == pid && tasks[i].state != TASK_FREE) {
            task = &tasks[i];
            break;
        }
    }

    if (task == NULL) {
        scheduler_spin_unlock(saved_irq);
        return;
    }

    task->signals |= signals;

    scheduler_spin_unlock(saved_irq);
}
