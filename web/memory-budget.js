// SPDX-License-Identifier: GPL-2.0-or-later
// Mobile Safari can reserve a shared heap's full maximum even before it grows.
// Keep phones at 384 MiB. iPadOS needs more snapshot scratch space, including
// when Safari presents a desktop user agent or a mouse is the primary pointer.
export function emulatorMemoryBudget({ coarse, userAgent, platform, maxTouchPoints, override }) {
  const iPad = /\biPad\b/.test(userAgent) || (platform === 'MacIntel' && maxTouchPoints > 1);
  return {
    initialMiB: override ?? (iPad ? 640 : coarse ? 384 : 640),
    fixed: iPad || coarse,
  };
}
