// SPDX-License-Identifier: GPL-2.0-or-later
// gc-webgpu: JavaScript functions callable from C++.
addToLibrary({
  gcw_state_io__proxy: 'sync',
  gcw_state_io: function (file, mode, offset, ptr, size) {
    return Module.onStateIO?.(file, mode, offset, ptr, size) | 0;
  },
  // Tell the page something (runs on whatever thread calls it; ends up at the host worker's onmessage relay).
  gcw_notify__proxy: 'sync',
  gcw_notify: function (kind, text) {
    if (Module.onNotify) Module.onNotify(UTF8ToString(kind), UTF8ToString(text));
  },
});
