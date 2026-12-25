/* virtio-input keyboard: event queue translated into the shared
 * console stdin queue (same injection point as PS/2 and USB HID). */
#ifndef GOOS_DRIVERS_VIRTIO_INPUT_H
#define GOOS_DRIVERS_VIRTIO_INPUT_H

#ifdef __cplusplus
extern "C" {
#endif

void virtio_input_driver_init(void);
/* Start the event threads; call after sched_init(). */
void virtio_input_after_sched_init(void);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_DRIVERS_VIRTIO_INPUT_H */
