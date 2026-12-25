/* Intel ICH AC'97 audio codec driver (PCM playback). */
#ifndef GOOS_DRIVERS_AC97_H
#define GOOS_DRIVERS_AC97_H

#include <base.h>

#ifdef __cplusplus
extern "C" {
#endif

void ac97_driver_init(void);
bool ac97_present(void);

/* Play interleaved signed-16-bit PCM at 48 kHz until it has been
 * played out (interrupt-driven when the scheduler is up, polled
 * before).  channels is 1 (mono, duplicated to stereo) or 2.
 * Returns 0 on success, -1 on error/no device. */
int ac97_play(const s16 *pcm, u32 frames, u32 channels);

/* Master/PCM volume: 0 = loudest .. 31 = quietest (-31.5 dB). */
int ac97_set_volume(u32 left, u32 right);

/* Called after sched_init(): plays a short startup blip thread when
 * a codec is present. */
void ac97_after_sched_init(void);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_DRIVERS_AC97_H */
