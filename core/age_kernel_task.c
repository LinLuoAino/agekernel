#include "age/kernel_task.h"

#define AGE_KERNEL_TASK_WALK_LIMIT 32768U

static bool age_kernel_range_contains(uint64_t start,
                                        uint64_t size,
                                        uint64_t address,
                                        size_t length)
{
    if (!size || start > UINT64_MAX - size || address < start ||
        address - start >= size)
        return false;
    return length <= size - (address - start);
}

static bool age_kernel_add_offset(uint64_t base,
                                    uint32_t offset,
                                    uint64_t *address_out)
{
    if (!address_out || base > UINT64_MAX - offset)
        return false;
    *address_out = base + offset;
    return true;
}

age_status_t age_kernel_profile_va_to_pa(
    const struct age_kernel_profile *profile,
    uint64_t virtual_address,
    uint64_t *physical_out)
{
    uint64_t physical_size;

    if (age_kernel_profile_validate(profile) != AGE_OK ||
        !physical_out || !profile->physical_end ||
        profile->physical_end <= profile->physical_start)
        return AGE_EINVAL;
    physical_size = profile->physical_end - profile->physical_start;
    if ((profile->flags & AGE_KERNEL_PROFILE_HAS_PAGE_OFFSET) &&
        age_kernel_range_contains(profile->page_offset, physical_size,
                                    virtual_address, 1U)) {
        *physical_out = profile->physical_start +
                        (virtual_address - profile->page_offset);
        return AGE_OK;
    }
    if (profile->kimage_vaddr && profile->kimage_voffset &&
        age_kernel_range_contains(profile->kimage_vaddr, physical_size,
                                    virtual_address, 1U)) {
        if (virtual_address < profile->kimage_voffset)
            return AGE_EINVAL;
        *physical_out = virtual_address - profile->kimage_voffset;
        if (*physical_out < profile->physical_start ||
            *physical_out >= profile->physical_end)
            return AGE_EINVAL;
        return AGE_OK;
    }
    return AGE_ENOENT;
}

static age_status_t age_kernel_read_va(
    const struct age_kernel_profile *profile,
    age_phys_read_fn read,
    void *context,
    uint64_t virtual_address,
    void *buffer,
    size_t size)
{
    uint64_t physical;
    uint64_t physical_size;

    if (!profile || profile->physical_end <= profile->physical_start ||
        !read || (!buffer && size) ||
        virtual_address > UINT64_MAX - size)
        return AGE_EINVAL;
    if (!size)
        return AGE_OK;
    physical_size = profile->physical_end - profile->physical_start;
    if (!age_kernel_range_contains(profile->page_offset, physical_size,
                                     virtual_address, size) &&
        (!profile->kimage_vaddr ||
         !age_kernel_range_contains(profile->kimage_vaddr, physical_size,
                                      virtual_address, size)))
        return AGE_EINVAL;
    if (age_kernel_profile_va_to_pa(profile, virtual_address,
                                      &physical) != AGE_OK)
        return AGE_ENOENT;
    return read(context, physical, buffer, size);
}

age_status_t age_kernel_find_process(
    const struct age_kernel_profile *profile,
    age_phys_read_fn read,
    void *context,
    uint32_t pid,
    uint64_t process_start_time,
    struct age_kernel_process *process_out)
{
    uint64_t first_task;
    uint64_t current_task;
    uint64_t first_node;
    uint32_t iteration;

    if (age_kernel_profile_validate(profile) != AGE_OK || !read ||
        !pid || !process_out ||
        !(profile->flags & AGE_KERNEL_PROFILE_HAS_INIT_TASK) ||
        !(profile->flags & AGE_KERNEL_PROFILE_HAS_KERNEL_ROOT) ||
        !profile->offsets.task_tasks || !profile->offsets.task_pid ||
        !profile->offsets.task_mm || !profile->offsets.mm_pgd)
        return AGE_EINVAL;
    if (process_start_time &&
        (!profile->clock_hz || !profile->offsets.task_start_boottime))
        return AGE_EINVAL;
    first_task = profile->init_task_va;
    if (first_task > UINT64_MAX - profile->offsets.task_tasks)
        return AGE_ECORRUPT;
    first_node = first_task + profile->offsets.task_tasks;
    current_task = first_task;
    for (iteration = 0; iteration < AGE_KERNEL_TASK_WALK_LIMIT;
         ++iteration) {
        int32_t task_pid;
        int32_t task_tgid;
        uint64_t task_start_boottime = 0U;
        uint64_t mm_va;
        uint64_t next_node;
        uint64_t pgd_va;
        uint64_t pgd_pa;
        uint64_t field_va;
        age_status_t status;

        if (!age_kernel_add_offset(current_task,
                                     profile->offsets.task_pid,
                                     &field_va))
            return AGE_ECORRUPT;
        status = age_kernel_read_va(
            profile, read, context, field_va,
            &task_pid, sizeof(task_pid));
        if (status != AGE_OK)
            return status;
        if (task_pid == (int32_t)pid) {
            bool identity_match = true;

            if (profile->clock_hz && profile->offsets.task_start_boottime) {
                uint64_t quantum;

                quantum = 1000000000ULL / profile->clock_hz;

                if (!age_kernel_add_offset(
                        current_task, profile->offsets.task_start_boottime,
                        &field_va))
                    return AGE_ECORRUPT;
                status = age_kernel_read_va(
                    profile, read, context, field_va, &task_start_boottime,
                    sizeof(task_start_boottime));
                if (status != AGE_OK)
                    return status;
                if (process_start_time)
                    identity_match = task_start_boottime / quantum ==
                                     process_start_time;
            }
            if (!identity_match)
                goto next_task;
            if (!age_kernel_add_offset(current_task,
                                         profile->offsets.task_mm,
                                         &field_va))
                return AGE_ECORRUPT;
            status = age_kernel_read_va(profile, read, context, field_va,
                                          &mm_va, sizeof(mm_va));
            if (status != AGE_OK || !mm_va)
                return status == AGE_OK ? AGE_ENOENT : status;
            if (!age_kernel_add_offset(mm_va, profile->offsets.mm_pgd,
                                         &field_va))
                return AGE_ECORRUPT;
            status = age_kernel_read_va(profile, read, context, field_va,
                                          &pgd_va, sizeof(pgd_va));
            if (status != AGE_OK)
                return status;
            status = age_kernel_profile_va_to_pa(profile, pgd_va, &pgd_pa);
            if (status != AGE_OK ||
                (pgd_pa & ((1ULL << profile->page_shift) - 1U)))
                return status == AGE_OK ? AGE_ECORRUPT : status;
            process_out->pid = (uint32_t)task_pid;
            process_out->tgid = 0;
            if (profile->offsets.task_tgid) {
                if (!age_kernel_add_offset(current_task,
                                             profile->offsets.task_tgid,
                                             &field_va))
                    return AGE_ECORRUPT;
                status = age_kernel_read_va(profile, read, context, field_va,
                                              &task_tgid, sizeof(task_tgid));
                if (status != AGE_OK)
                    return status;
                process_out->tgid = (uint32_t)task_tgid;
            }
            process_out->task_va = current_task;
            process_out->mm_va = mm_va;
            process_out->pgd_pa = pgd_pa;
            process_out->start_boottime = task_start_boottime;
            return AGE_OK;
        }
next_task:
        if (current_task > UINT64_MAX - profile->offsets.task_tasks)
            return AGE_ECORRUPT;
        if (!age_kernel_add_offset(current_task,
                                     profile->offsets.task_tasks,
                                     &field_va))
            return AGE_ECORRUPT;
        status = age_kernel_read_va(profile, read, context, field_va,
                                      &next_node, sizeof(next_node));
        if (status != AGE_OK || !next_node)
            return status == AGE_OK ? AGE_ECORRUPT : status;
        if (next_node == first_node)
            break;
        if (next_node < profile->offsets.task_tasks)
            return AGE_ECORRUPT;
        current_task = next_node - profile->offsets.task_tasks;
    }
    return AGE_ENOENT;
}

static bool age_kernel_comm_matches(const uint8_t comm[16],
                                      const char *target)
{
    size_t index;

    if (!target || !target[0])
        return false;
    for (index = 0; index < 16U; ++index) {
        char expected = target[index];

        if (!expected)
            return comm[index] == 0;
        if ((char)comm[index] != expected)
            return false;
    }
    return false;
}

age_status_t age_kernel_find_process_by_comm(
    const struct age_kernel_profile *profile,
    age_phys_read_fn read,
    void *context,
    const char *comm,
    struct age_kernel_process *process_out)
{
    uint64_t first_task;
    uint64_t current_task;
    uint64_t first_node;
    uint32_t iteration;

    if (age_kernel_profile_validate(profile) != AGE_OK || !read ||
        !comm || !comm[0] || !process_out ||
        !(profile->flags & AGE_KERNEL_PROFILE_HAS_INIT_TASK) ||
        !(profile->flags & AGE_KERNEL_PROFILE_HAS_KERNEL_ROOT) ||
        !profile->offsets.task_tasks || !profile->offsets.task_pid ||
        !profile->offsets.task_mm || !profile->offsets.mm_pgd ||
        !profile->offsets.task_comm)
        return AGE_EINVAL;
    first_task = profile->init_task_va;
    if (first_task > UINT64_MAX - profile->offsets.task_tasks)
        return AGE_ECORRUPT;
    first_node = first_task + profile->offsets.task_tasks;
    current_task = first_task;
    for (iteration = 0; iteration < AGE_KERNEL_TASK_WALK_LIMIT;
         ++iteration) {
        uint8_t task_comm[16];
        uint64_t field_va;
        uint64_t next_node;
        age_status_t status;

        if (!age_kernel_add_offset(current_task,
                                     profile->offsets.task_comm,
                                     &field_va))
            return AGE_ECORRUPT;
        status = age_kernel_read_va(profile, read, context, field_va,
                                      task_comm, sizeof(task_comm));
        if (status != AGE_OK)
            return status;
        if (age_kernel_comm_matches(task_comm, comm)) {
            uint64_t mm_va;
            uint64_t pgd_va;
            uint64_t pgd_pa;
            uint64_t task_start_boottime = 0U;
            int32_t task_pid;
            int32_t task_tgid = 0;

            if (!age_kernel_add_offset(current_task,
                                         profile->offsets.task_pid,
                                         &field_va))
                return AGE_ECORRUPT;
            status = age_kernel_read_va(profile, read, context, field_va,
                                          &task_pid, sizeof(task_pid));
            if (status != AGE_OK)
                return status;
            if (!age_kernel_add_offset(current_task,
                                         profile->offsets.task_mm,
                                         &field_va))
                return AGE_ECORRUPT;
            status = age_kernel_read_va(profile, read, context, field_va,
                                          &mm_va, sizeof(mm_va));
            if (status != AGE_OK || !mm_va)
                return status == AGE_OK ? AGE_ENOENT : status;
            if (!age_kernel_add_offset(mm_va, profile->offsets.mm_pgd,
                                         &field_va))
                return AGE_ECORRUPT;
            status = age_kernel_read_va(profile, read, context, field_va,
                                          &pgd_va, sizeof(pgd_va));
            if (status != AGE_OK)
                return status;
            status = age_kernel_profile_va_to_pa(profile, pgd_va, &pgd_pa);
            if (status != AGE_OK ||
                (pgd_pa & ((1ULL << profile->page_shift) - 1U)))
                return status == AGE_OK ? AGE_ECORRUPT : status;
            if (profile->offsets.task_tgid) {
                if (!age_kernel_add_offset(current_task,
                                             profile->offsets.task_tgid,
                                             &field_va))
                    return AGE_ECORRUPT;
                status = age_kernel_read_va(profile, read, context, field_va,
                                              &task_tgid, sizeof(task_tgid));
                if (status != AGE_OK)
                    return status;
            }
            if (profile->offsets.task_start_boottime) {
                if (!age_kernel_add_offset(
                        current_task, profile->offsets.task_start_boottime,
                        &field_va))
                    return AGE_ECORRUPT;
                status = age_kernel_read_va(
                    profile, read, context, field_va,
                    &task_start_boottime, sizeof(task_start_boottime));
                if (status != AGE_OK)
                    return status;
            }
            process_out->pid = (uint32_t)task_pid;
            process_out->tgid = (uint32_t)task_tgid;
            process_out->task_va = current_task;
            process_out->mm_va = mm_va;
            process_out->pgd_pa = pgd_pa;
            process_out->start_boottime = task_start_boottime;
            return AGE_OK;
        }
        if (!age_kernel_add_offset(current_task,
                                     profile->offsets.task_tasks,
                                     &field_va))
            return AGE_ECORRUPT;
        status = age_kernel_read_va(profile, read, context, field_va,
                                      &next_node, sizeof(next_node));
        if (status != AGE_OK || !next_node)
            return status == AGE_OK ? AGE_ECORRUPT : status;
        if (next_node == first_node)
            break;
        if (next_node < profile->offsets.task_tasks)
            return AGE_ECORRUPT;
        current_task = next_node - profile->offsets.task_tasks;
    }
    return AGE_ENOENT;
}

age_status_t age_kernel_profile_probe(
    const struct age_kernel_profile *profile,
    age_phys_read_fn read,
    void *context)
{
    uint64_t first_task;
    uint64_t current_task;
    uint64_t first_node;
    uint32_t iteration;
    uint32_t seen = 0;

    if (age_kernel_profile_validate(profile) != AGE_OK || !read ||
        !(profile->flags & AGE_KERNEL_PROFILE_HAS_INIT_TASK) ||
        !(profile->flags & AGE_KERNEL_PROFILE_HAS_KERNEL_ROOT) ||
        !profile->offsets.task_tasks || !profile->offsets.task_pid ||
        !profile->offsets.task_mm || !profile->offsets.mm_pgd)
        return AGE_EINVAL;
    first_task = profile->init_task_va;
    if (first_task > UINT64_MAX - profile->offsets.task_tasks)
        return AGE_ECORRUPT;
    first_node = first_task + profile->offsets.task_tasks;
    current_task = first_task;
    for (iteration = 0; iteration < 512U; ++iteration) {
        uint64_t field_va;
        uint64_t next_node;
        uint64_t mm_va;
        int32_t pid;
        age_status_t status;

        if (!age_kernel_add_offset(current_task,
                                     profile->offsets.task_pid,
                                     &field_va))
            return AGE_ECORRUPT;
        status = age_kernel_read_va(profile, read, context, field_va,
                                      &pid, sizeof(pid));
        if (status != AGE_OK)
            return status;
        if (iteration == 0U && pid != 0)
            return AGE_ECORRUPT;
        if (!age_kernel_add_offset(current_task,
                                     profile->offsets.task_mm,
                                     &field_va))
            return AGE_ECORRUPT;
        status = age_kernel_read_va(profile, read, context, field_va,
                                      &mm_va, sizeof(mm_va));
        if (status != AGE_OK)
            return status;
        if (mm_va) {
            uint64_t pgd_va;
            uint64_t pgd_pa;

            if (!age_kernel_add_offset(mm_va, profile->offsets.mm_pgd,
                                         &field_va))
                return AGE_ECORRUPT;
            status = age_kernel_read_va(profile, read, context, field_va,
                                          &pgd_va, sizeof(pgd_va));
            if (status != AGE_OK)
                return status;
            status = age_kernel_profile_va_to_pa(profile, pgd_va, &pgd_pa);
            if (status != AGE_OK ||
                (pgd_pa & ((1ULL << profile->page_shift) - 1U)))
                return status == AGE_OK ? AGE_ECORRUPT : status;
            /* A valid user mm and aligned pgd proves the task walk and page
             * table geometry; no need to walk further on every retry. */
            return AGE_OK;
        }
        ++seen;
        if (!age_kernel_add_offset(current_task,
                                     profile->offsets.task_tasks,
                                     &field_va))
            return AGE_ECORRUPT;
        status = age_kernel_read_va(profile, read, context, field_va,
                                      &next_node, sizeof(next_node));
        if (status != AGE_OK || !next_node)
            return status == AGE_OK ? AGE_ECORRUPT : status;
        if (next_node == first_node)
            break;
        if (next_node < profile->offsets.task_tasks)
            return AGE_ECORRUPT;
        current_task = next_node - profile->offsets.task_tasks;
    }
    return seen ? AGE_OK : AGE_ENOENT;
}

static bool age_kernel_string_contains(const char *haystack, size_t haystack_len,
                                       const char *needle)
{
    size_t needle_len;
    size_t index;

    if (!haystack || !needle || !needle[0])
        return false;
    needle_len = 0U;
    while (needle[needle_len])
        ++needle_len;
    if (needle_len > haystack_len)
        return false;
    for (index = 0U; index + needle_len <= haystack_len; ++index) {
        size_t offset = 0U;

        while (offset < needle_len &&
               haystack[index + offset] == needle[offset])
            ++offset;
        if (offset == needle_len)
            return true;
    }
    return false;
}

static age_status_t age_kernel_read_user(
    const struct age_kernel_profile *profile,
    age_phys_read_fn read,
    void *context,
    uint64_t pgd_pa,
    uint64_t virtual_address,
    void *buffer,
    size_t size)
{
    struct age_arm64_pt_config config;
    uint8_t *destination = buffer;

    config.page_shift = profile->page_shift;
    config.levels = profile->levels;
    config.va_bits = profile->va_bits;
    config.pa_bits = profile->pa_bits;
    if (age_arm64_pt_validate_config(&config) != AGE_OK)
        return AGE_EINVAL;
    while (size) {
        struct age_arm64_translation translation;
        size_t offset;
        size_t chunk;
        age_status_t status = age_arm64_pt_translate(
            &config, read, context, pgd_pa, virtual_address, &translation);

        if (status != AGE_OK)
            return status;
        offset = (size_t)(virtual_address & (translation.page_size - 1U));
        chunk = (size_t)translation.page_size - offset;
        if (chunk > size)
            chunk = size;
        status = read(context, translation.physical, destination, chunk);
        if (status != AGE_OK)
            return status;
        virtual_address += chunk;
        destination += chunk;
        size -= chunk;
    }
    return AGE_OK;
}

static age_status_t age_kernel_read_task_cmdline(
    const struct age_kernel_profile *profile,
    age_phys_read_fn read,
    void *context,
    uint64_t mm_va,
    uint64_t pgd_pa,
    char *cmdline,
    size_t capacity)
{
    uint64_t arg_start;
    uint64_t arg_end;
    uint64_t field_va;
    size_t length;
    age_status_t status;

    if (!profile->offsets.mm_arg_start || !profile->offsets.mm_arg_end ||
        !capacity)
        return AGE_ENOTSUP;
    if (!age_kernel_add_offset(mm_va, profile->offsets.mm_arg_start,
                                 &field_va))
        return AGE_ECORRUPT;
    status = age_kernel_read_va(profile, read, context, field_va,
                                  &arg_start, sizeof(arg_start));
    if (status != AGE_OK)
        return status;
    if (!age_kernel_add_offset(mm_va, profile->offsets.mm_arg_end,
                                 &field_va))
        return AGE_ECORRUPT;
    status = age_kernel_read_va(profile, read, context, field_va,
                                  &arg_end, sizeof(arg_end));
    if (status != AGE_OK)
        return status;
    if (arg_start >= arg_end || !arg_start)
        return AGE_ENOENT;
    length = (size_t)(arg_end - arg_start);
    if (length > capacity - 1U)
        length = capacity - 1U;
    status = age_kernel_read_user(profile, read, context, pgd_pa,
                                    arg_start, cmdline, length);
    if (status != AGE_OK)
        return status;
    cmdline[length] = '\0';
    {
        size_t index;

        for (index = 0U; index < length; ++index) {
            if (cmdline[index] == '\0')
                cmdline[index] = ' ';
        }
    }
    return AGE_OK;
}

age_status_t age_kernel_find_task(
    const struct age_kernel_profile *profile,
    age_phys_read_fn read,
    void *context,
    const struct age_kernel_task_filter *filter,
    struct age_kernel_process *process_out)
{
    uint64_t first_task;
    uint64_t current_task;
    uint64_t first_node;
    uint32_t iteration;
    bool need_tgid;
    bool need_cred;
    bool need_cmdline;

    if (age_kernel_profile_validate(profile) != AGE_OK || !read ||
        !filter || !process_out ||
        !(profile->flags & AGE_KERNEL_PROFILE_HAS_INIT_TASK) ||
        !(profile->flags & AGE_KERNEL_PROFILE_HAS_KERNEL_ROOT) ||
        !profile->offsets.task_tasks || !profile->offsets.task_pid ||
        !profile->offsets.task_mm || !profile->offsets.mm_pgd ||
        !(filter->flags & (AGE_KERNEL_TASK_FILTER_PID |
                           AGE_KERNEL_TASK_FILTER_TGID |
                           AGE_KERNEL_TASK_FILTER_COMM |
                           AGE_KERNEL_TASK_FILTER_CMDLINE |
                           AGE_KERNEL_TASK_FILTER_UID)) ||
        (filter->flags & ~(AGE_KERNEL_TASK_FILTER_PID |
                           AGE_KERNEL_TASK_FILTER_TGID |
                           AGE_KERNEL_TASK_FILTER_COMM |
                           AGE_KERNEL_TASK_FILTER_CMDLINE |
                           AGE_KERNEL_TASK_FILTER_UID)))
        return AGE_EINVAL;
    need_tgid = (filter->flags & AGE_KERNEL_TASK_FILTER_TGID) ||
                (profile->offsets.task_tgid && filter->flags);
    need_cred = !!(filter->flags & AGE_KERNEL_TASK_FILTER_UID);
    need_cmdline = !!(filter->flags & AGE_KERNEL_TASK_FILTER_CMDLINE);
    if ((filter->flags & AGE_KERNEL_TASK_FILTER_COMM) && !profile->offsets.task_comm)
        return AGE_ENOTSUP;
    if ((filter->flags & AGE_KERNEL_TASK_FILTER_TGID) &&
        !profile->offsets.task_tgid)
        return AGE_ENOTSUP;
    if (need_cred &&
        (!(profile->flags & AGE_KERNEL_PROFILE_HAS_CRED) ||
         !profile->ext.task_cred || !profile->ext.cred_uid))
        return AGE_ENOTSUP;
    if (need_cmdline &&
        (!profile->offsets.mm_arg_start || !profile->offsets.mm_arg_end))
        return AGE_ENOTSUP;
    if ((filter->flags & AGE_KERNEL_TASK_FILTER_COMM) &&
        (!filter->comm || !filter->comm[0]))
        return AGE_EINVAL;
    if (need_cmdline && (!filter->cmdline || !filter->cmdline[0]))
        return AGE_EINVAL;
    first_task = profile->init_task_va;
    if (first_task > UINT64_MAX - profile->offsets.task_tasks)
        return AGE_ECORRUPT;
    first_node = first_task + profile->offsets.task_tasks;
    current_task = first_task;
    for (iteration = 0; iteration < AGE_KERNEL_TASK_WALK_LIMIT;
         ++iteration) {
        int32_t task_pid;
        int32_t task_tgid = 0;
        uint64_t field_va;
        uint64_t next_node;
        uint64_t mm_va;
        uint64_t pgd_va;
        uint64_t pgd_pa;
        uint64_t task_start_boottime = 0U;
        age_status_t status;
        bool match = true;

        if (!age_kernel_add_offset(current_task, profile->offsets.task_pid,
                                     &field_va))
            return AGE_ECORRUPT;
        status = age_kernel_read_va(profile, read, context, field_va,
                                      &task_pid, sizeof(task_pid));
        if (status != AGE_OK)
            return status;
        if ((filter->flags & AGE_KERNEL_TASK_FILTER_PID) &&
            task_pid != (int32_t)filter->pid)
            match = false;
        if (need_tgid) {
            if (!age_kernel_add_offset(current_task,
                                         profile->offsets.task_tgid,
                                         &field_va))
                return AGE_ECORRUPT;
            status = age_kernel_read_va(profile, read, context, field_va,
                                          &task_tgid, sizeof(task_tgid));
            if (status != AGE_OK)
                return status;
            if ((filter->flags & AGE_KERNEL_TASK_FILTER_TGID) &&
                task_tgid != (int32_t)filter->tgid)
                match = false;
        }
        if (match && (filter->flags & AGE_KERNEL_TASK_FILTER_COMM)) {
            uint8_t comm[16];
            size_t index;

            if (!age_kernel_add_offset(current_task,
                                         profile->offsets.task_comm,
                                         &field_va))
                return AGE_ECORRUPT;
            status = age_kernel_read_va(profile, read, context, field_va,
                                          comm, sizeof(comm));
            if (status != AGE_OK)
                return status;
            match = false;
            for (index = 0U; index < sizeof(comm); ++index) {
                char expected = filter->comm[index];

                if (!expected) {
                    match = comm[index] == 0U;
                    break;
                }
                if ((char)comm[index] != expected)
                    break;
            }
            if (!match && !filter->comm[0])
                match = false;
        }
        if (match && need_cred) {
            uint64_t cred_va;
            uint32_t uid = 0U;

            if (!age_kernel_add_offset(current_task,
                                         profile->ext.task_cred, &field_va))
                return AGE_ECORRUPT;
            status = age_kernel_read_va(profile, read, context, field_va,
                                          &cred_va, sizeof(cred_va));
            if (status != AGE_OK)
                return status;
            if (cred_va &&
                age_kernel_add_offset(cred_va, profile->ext.cred_uid,
                                        &field_va)) {
                status = age_kernel_read_va(profile, read, context, field_va,
                                              &uid, sizeof(uid));
                if (status != AGE_OK)
                    return status;
            }
            if (uid != filter->uid)
                match = false;
        }
        if (!match)
            goto next_task;
        if (!age_kernel_add_offset(current_task, profile->offsets.task_mm,
                                     &field_va))
            return AGE_ECORRUPT;
        status = age_kernel_read_va(profile, read, context, field_va,
                                      &mm_va, sizeof(mm_va));
        if (status != AGE_OK)
            return status;
        if (!mm_va)
            goto next_task;
        if (!age_kernel_add_offset(mm_va, profile->offsets.mm_pgd,
                                     &field_va))
            return AGE_ECORRUPT;
        status = age_kernel_read_va(profile, read, context, field_va,
                                      &pgd_va, sizeof(pgd_va));
        if (status != AGE_OK)
            return status;
        status = age_kernel_profile_va_to_pa(profile, pgd_va, &pgd_pa);
        if (status != AGE_OK ||
            (pgd_pa & ((1ULL << profile->page_shift) - 1U)))
            return status == AGE_OK ? AGE_ECORRUPT : status;
        if (need_cmdline) {
            char cmdline[256];

            status = age_kernel_read_task_cmdline(
                profile, read, context, mm_va, pgd_pa, cmdline,
                sizeof(cmdline));
            if (status != AGE_OK)
                return status;
            {
                size_t length = 0U;

                while (length + 1U < sizeof(cmdline) &&
                       cmdline[length])
                    ++length;
                if (!age_kernel_string_contains(
                        cmdline, length, filter->cmdline))
                    goto next_task;
            }
        }
        if (profile->offsets.task_start_boottime) {
            if (!age_kernel_add_offset(
                    current_task, profile->offsets.task_start_boottime,
                    &field_va))
                return AGE_ECORRUPT;
            status = age_kernel_read_va(
                profile, read, context, field_va, &task_start_boottime,
                sizeof(task_start_boottime));
            if (status != AGE_OK)
                return status;
        }
        process_out->pid = (uint32_t)task_pid;
        process_out->tgid = (uint32_t)task_tgid;
        process_out->task_va = current_task;
        process_out->mm_va = mm_va;
        process_out->pgd_pa = pgd_pa;
        process_out->start_boottime = task_start_boottime;
        return AGE_OK;

next_task:
        if (!age_kernel_add_offset(current_task,
                                     profile->offsets.task_tasks,
                                     &field_va))
            return AGE_ECORRUPT;
        status = age_kernel_read_va(profile, read, context, field_va,
                                      &next_node, sizeof(next_node));
        if (status != AGE_OK || !next_node)
            return status == AGE_OK ? AGE_ECORRUPT : status;
        if (next_node == first_node)
            break;
        if (next_node < profile->offsets.task_tasks)
            return AGE_ECORRUPT;
        current_task = next_node - profile->offsets.task_tasks;
    }
    return AGE_ENOENT;
}
