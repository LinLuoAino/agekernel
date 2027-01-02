#ifndef DFM_CORE_H
#define DFM_CORE_H

#include "age/xox_format.h"

age_status_t dfm_entry(const struct age_xox_runtime *runtime,
                       age_module_id_t module_id, uint32_t event,
                       const void *payload, size_t payload_size);

#endif
