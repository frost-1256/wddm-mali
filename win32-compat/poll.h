/* SPDX-License-Identifier: GPL-2.0 */
/* Waiting on fences goes through the Mali driver; poll() only waits on the
 * shim's sync files (malikm_poll_hook, below). */
#pragma once
#include <errno.h>
#include "posix_time.h"
/* winsock.h (v1, from <windows.h>) has no struct pollfd; winsock2 has. */
#if !defined(_WINSOCK2API_)
struct pollfd { int fd; short events; short revents; };
#define POLLIN   0x0001
#define POLLPRI  0x0002
#define POLLOUT  0x0004
#define POLLERR  0x0008
#define POLLHUP  0x0010
#define POLLNVAL 0x0020
#endif
/* The shim (malikm_drm.c) sets this once it has handed out a sync file it
 * can wait on (DMA_BUF_IOCTL_EXPORT_SYNC_FILE, for Panthor's implicit sync);
 * sync_wait() polls those. One variable for every unit of the DLL. */
typedef int (*malikm_poll_fn)(struct pollfd *fds, unsigned long nfds, int timeout);
__declspec(selectany) malikm_poll_fn malikm_poll_hook = 0;

static inline int poll(struct pollfd *fds, unsigned long nfds, int timeout)
{
   if (malikm_poll_hook)
      return malikm_poll_hook(fds, nfds, timeout);
   errno = ENOSYS;
   return -1;
}
