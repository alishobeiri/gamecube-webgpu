// SPDX-License-Identifier: GPL-2.0-or-later
// gc-webgpu: two libc functions Dolphin's generic-UNIX code paths call that Emscripten lacks.
#include <pthread.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysinfo.h>

int sysinfo(struct sysinfo* info)
{
  memset(info, 0, sizeof(*info));
  info->totalram = 1024u * 1024u * 1024u;
  info->freeram = 512u * 1024u * 1024u;
  info->mem_unit = 1;
  return 0;
}

int pthread_setname_np(pthread_t thread, const char* name)
{
  (void)thread;
  (void)name;
  return 0;
}

// Emscripten's mmap cannot remap over an existing address (MAP_FIXED). Dolphin only does that to
// wipe an anonymous region back to zero (LazyMemoryRegion::Clear), so do exactly that instead.
// Linked with -Wl,--wrap=mmap.
void* __real_mmap(void* addr, size_t len, int prot, int flags, int fd, off_t off);
void* __wrap_mmap(void* addr, size_t len, int prot, int flags, int fd, off_t off)
{
  if ((flags & MAP_FIXED) && (flags & MAP_ANONYMOUS) && addr)
  {
    memset(addr, 0, len);
    return addr;
  }
  return __real_mmap(addr, len, prot, flags, fd, off);
}
