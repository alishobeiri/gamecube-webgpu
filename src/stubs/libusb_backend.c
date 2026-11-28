// SPDX-License-Identifier: GPL-2.0-or-later
// gc-webgpu: libusb has no backend for this platform. Provide one that reports "not supported",
// so Dolphin's USB passthrough / GameCube-adapter code simply finds no USB.
#include "libusbi.h"

static int web_init(struct libusb_context* ctx)
{
  (void)ctx;
  return LIBUSB_ERROR_NOT_SUPPORTED;
}

const struct usbi_os_backend usbi_backend = {
    .name = "none (WebAssembly)",
    .caps = 0,
    .init = web_init,
};
