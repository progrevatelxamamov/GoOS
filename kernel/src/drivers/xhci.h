/* USB xHCI host controller driver (bring-up scaffold). */
#ifndef GOOS_DRIVERS_XHCI_H
#define GOOS_DRIVERS_XHCI_H

#ifdef __cplusplus
extern "C" {
#endif

void xhci_driver_init(void);

/* Start HID poll threads; call once after sched_init() (driver
 * probing runs earlier, when threads cannot be created yet). */
void xhci_after_sched_init(void);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_DRIVERS_XHCI_H */
