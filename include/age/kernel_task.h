#ifndef AGE_KERNEL_TASK_H
#define AGE_KERNEL_TASK_H

#include "age/kernel_profile.h"
#include "age/physmem.h"

struct age_kernel_process {
    uint32_t pid;
    uint32_t tgid;
    uint64_t task_va;
    uint64_t mm_va;
    uint64_t pgd_pa;
    uint64_t start_boottime;
};

enum age_kernel_task_filter_flag {
    AGE_KERNEL_TASK_FILTER_PID = 1U << 0,
    AGE_KERNEL_TASK_FILTER_TGID = 1U << 1,
    AGE_KERNEL_TASK_FILTER_COMM = 1U << 2,
    AGE_KERNEL_TASK_FILTER_CMDLINE = 1U << 3,
    AGE_KERNEL_TASK_FILTER_UID = 1U << 4,
};

struct age_kernel_task_filter {
    uint32_t flags;
    uint32_t pid;
    uint32_t tgid;
    uint32_t uid;
    const char *comm;
    const char *cmdline;
};

age_status_t age_kernel_profile_va_to_pa(
    const struct age_kernel_profile *profile,
    uint64_t virtual_address,
    uint64_t *physical_out);
age_status_t age_kernel_find_process(
    const struct age_kernel_profile *profile,
    age_phys_read_fn read,
    void *context,
    uint32_t pid,
    uint64_t process_start_time,
    struct age_kernel_process *process_out);
age_status_t age_kernel_find_process_by_comm(
    const struct age_kernel_profile *profile,
    age_phys_read_fn read,
    void *context,
    const char *comm,
    struct age_kernel_process *process_out);
age_status_t age_kernel_find_task(
    const struct age_kernel_profile *profile,
    age_phys_read_fn read,
    void *context,
    const struct age_kernel_task_filter *filter,
    struct age_kernel_process *process_out);
age_status_t age_kernel_profile_probe(
    const struct age_kernel_profile *profile,
    age_phys_read_fn read,
    void *context);

#endif
