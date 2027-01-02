#include "dfm_core.h"

__attribute__((section(".text.entry")))
age_status_t age_xox_entry(const struct age_xox_runtime *runtime,
                           age_module_id_t module_id, uint32_t event,
                           const void *payload, size_t payload_size)
{
    return dfm_entry(runtime, module_id, event, payload, payload_size);
}
