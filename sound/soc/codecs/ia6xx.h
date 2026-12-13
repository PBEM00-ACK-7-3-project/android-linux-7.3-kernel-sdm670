/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOUND_SOC_IA6XX_H
#define __SOUND_SOC_IA6XX_H

#include <linux/errno.h>
#include <linux/kconfig.h>

struct snd_soc_component;

/* Non-sleeping check after DAPM for both shared-pin microphone paths. */
/* Returns 0 if unrequested or ready, otherwise a requested path's errno. */
#if IS_REACHABLE(CONFIG_SND_SOC_IA6XX_UART)
int ia6xx_pdm_status(struct snd_soc_component *component);
#else
static inline int ia6xx_pdm_status(struct snd_soc_component *component)
{
	return -ENODEV;
}
#endif

#endif
