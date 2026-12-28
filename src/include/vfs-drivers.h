/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <vfs.h>
#include <wanted-api.h>
#include <wanted-autoconf.h>

#ifndef SECURE_SOCKETS
#define SECURE_SOCKETS 0
#endif

enum vfs_socket_type_t {
    VFS_SKT_TCP,
    VFS_SKT_UDP,
    VFS_SKT_STCP,   /* secure tcp */
    VFS_SKT_SUDP,   /* secure udp */
    VFS_SKT_SERIAL, /* point-to-point byte-stream device (UART, USB-CDC, an
                     * AT-command bridge), e.g. "serial:///dev/ttyACM0", no
                     * port. Assumes a reliable, ordered stream. */
    VFS_SKT_UNIX,   /* AF_UNIX stream socket over the filesystem, e.g.
                     * "unix:///run/some.sock", no port. Opt-in
                     * (CONFIG_WANTED_VFS_SOCKET_UNIX), hosted only. */
};

/* An init that fails returns NULL and sets errno to the reason. The install
 * reports that errno, or EINVAL when the init leaves errno at 0. */
typedef vfs_driver_t *(*VfsInitFunction_t)(const wapp_t *wapp,
                                           const char *options);

typedef struct vfs_driver_table_t {
    char *name;
    VfsInitFunction_t init;
} vfs_driver_table_t;

/* Driver table contributed by an out-of-tree source tree, NULL-terminated; NULL
 * or empty is valid. Searched last, so it can never shadow a core name, but it
 * runs at engine privilege. Wire one in with -DWANTED_EXTRA_DRIVERS_DIR. */
const vfs_driver_table_t *ExtraDriverTable(void);

/* Always compiled in. */
vfs_driver_t *VfsNullInit(const wapp_t *wapp, const char *options);
vfs_driver_t *VfsLogInit(const wapp_t *wapp, const char *options);
vfs_driver_t *VfsPlatformFsInit(const wapp_t *wapp, const char *options,
                                bool readonly);
vfs_driver_t *VfsVirtualInit(const wapp_t *wapp, const char *options);
vfs_driver_t *VfsPipeInit(const wapp_t *wapp, const char *options);

/* Configurable. Each declaration is gated with its source so a call from a
 * build that deselected the driver fails at compile time, naming the symbol,
 * rather than at link time. */
#ifdef CONFIG_WANTED_VFS_LOGMOUNT
vfs_driver_t *VfsLogMountInit(const wapp_t *wapp, const char *options);
#endif
#ifdef CONFIG_WANTED_VFS_9P
vfs_driver_t *Vfs9PInit(const wapp_t *wapp, const char *options);
#endif
#ifdef CONFIG_WANTED_VFS_CONFIG
vfs_driver_t *VfsConfigInit(const wapp_t *wapp, const char *options);
#endif
#ifdef CONFIG_WANTED_VFS_SOCKET
vfs_driver_t *VfsSocketInit(const wapp_t *wapp, const char *options);

#ifdef CONFIG_WANTED_BLE_L2CAP
/* A "ble://<name>" entry: the L2CAP channel the board registered as `name`,
 * as a byte stream. Fails with errno set: ENOENT for an unknown channel, EBUSY
 * when another view holds it. */
vfs_driver_t *VfsBleSocketInit(const wapp_t *wapp, const char *name,
                               bool listening);

/* 1 when the entry holds an open connection, 0 when not, -EINVAL when `drv` is
 * not a ble:// socket. For /proc/net/<name>. */
int VfsBleSocketConnected(const vfs_driver_t *drv);
#endif

/* Local endpoint of a socket driver's connected socket as "<addr>:<port>" in
 * `buf`. Returns the byte count, -EINVAL when `drv` is not a socket driver, or
 * -ENOTCONN without a live connection. For /proc/net/<name> only. */
int VfsSocketLocalAddr(const vfs_driver_t *drv, char *buf, size_t buflen);

/* The scheme a socket driver was configured with: "tcp", "udp", "tcps", "udps",
 * "serial" or "unix". Known from config alone. NULL when `drv` is not a socket
 * driver. For /proc/net/<name>. */
const char *VfsSocketLinkType(const vfs_driver_t *drv);
#endif
#ifdef CONFIG_WANTED_VFS_SHA256
vfs_driver_t *VfsSha256Init(const wapp_t *wapp, const char *options);
#endif
#ifdef CONFIG_WANTED_VFS_ED25519
vfs_driver_t *VfsEd25519Init(const wapp_t *wapp, const char *options);
#endif
#ifdef CONFIG_WANTED_VFS_CRYPTO
vfs_driver_t *VfsCryptoInit(const wapp_t *wapp, const char *options);
#endif
#ifdef CONFIG_WANTED_VFS_INFLATE
vfs_driver_t *VfsInflateInit(const wapp_t *wapp, const char *options);
#endif
#ifdef CONFIG_WANTED_VFS_GPIO
vfs_driver_t *VfsGpioInit(const wapp_t *wapp, const char *options);
#endif
#ifdef CONFIG_WANTED_VFS_UART
vfs_driver_t *VfsUartInit(const wapp_t *wapp, const char *options);
#endif
#ifdef CONFIG_WANTED_VFS_FB
vfs_driver_t *VfsFbInit(const wapp_t *wapp, const char *options);
#endif
#ifdef CONFIG_WANTED_VFS_GRAPH
vfs_driver_t *VfsGraphInit(const wapp_t *wapp, const char *options);
#endif
#ifdef CONFIG_WANTED_VFS_INPUT
vfs_driver_t *VfsInputInit(const wapp_t *wapp, const char *options);
#endif
#ifdef CONFIG_WANTED_VFS_LED
vfs_driver_t *VfsLedInit(const wapp_t *wapp, const char *options);
#endif
#ifdef CONFIG_WANTED_VFS_HAPTIC
vfs_driver_t *VfsHapticInit(const wapp_t *wapp, const char *options);
#endif
#ifdef CONFIG_WANTED_VFS_POWER
vfs_driver_t *VfsPowerInit(const wapp_t *wapp, const char *options);
#endif
#ifdef CONFIG_WANTED_VFS_RTC
vfs_driver_t *VfsRtcInit(const wapp_t *wapp, const char *options);
#endif
#ifdef CONFIG_WANTED_VFS_LORA
vfs_driver_t *VfsLoraInit(const wapp_t *wapp, const char *options);
#endif
#ifdef CONFIG_WANTED_VFS_BLE
vfs_driver_t *VfsBleInit(const wapp_t *wapp, const char *options);
#endif
#ifdef CONFIG_WANTED_VFS_WBUS
vfs_driver_t *VfsWbusInit(const wapp_t *wapp, const char *options);
#endif
vfs_driver_t *VfsWifiInit(const wapp_t *wapp, const char *options);
#ifdef CONFIG_WANTED_VFS_OTA
vfs_driver_t *VfsOtaInit(const wapp_t *wapp, const char *options);
#endif
vfs_driver_t *VfsWantedInit(const wapp_t *wapp, const char *options);
/* Make the lock of the launch-config reservations. 0 or -ENOMEM. */
int WantedWappsInit(void);
