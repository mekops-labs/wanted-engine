/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <platform-config.h>

#ifdef __NuttX__
#include <nuttx/config.h>
#endif

/* With flash split into two filesystems, images live on the one sized for
 * them, so wapp state cannot take the registry's space. A board has no CWD
 * for the relative default to resolve against. */
#ifdef CONFIG_RP23XX_FLASH_MTD_REGISTRY_MOUNTPOINT
#undef REGISTRY_ROOT
#define REGISTRY_ROOT CONFIG_RP23XX_FLASH_MTD_REGISTRY_MOUNTPOINT
#endif
