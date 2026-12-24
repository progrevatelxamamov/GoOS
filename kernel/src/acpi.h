/* ACPI (uACPI glue). */
#ifndef GOOS_ACPI_H
#define GOOS_ACPI_H

#include <base.h>

#ifdef __cplusplus
extern "C" {
#endif

void acpi_init(void *rsdp_response);
phys_addr_t acpi_rsdp(void);
const char *acpi_firmware_model(void);
u32 acpi_madt_gsi_count(void);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_ACPI_H */
