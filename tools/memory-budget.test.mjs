import assert from 'node:assert/strict';
import test from 'node:test';
import { emulatorMemoryBudget } from '../web/memory-budget.js';

test('iPadOS holds a fixed 384 MiB heap with mobile or desktop user agents', () => {
  for (const env of [
    { userAgent: 'Mozilla/5.0 (iPad; CPU OS 26_0 like Mac OS X)', platform: 'iPad', coarse: true, maxTouchPoints: 5 },
    { userAgent: 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7)', platform: 'MacIntel', coarse: false, maxTouchPoints: 5 },
  ]) assert.deepEqual(emulatorMemoryBudget(env), { initialMiB: 384, fixed: true });
});

test('phones retain their smaller fixed heap and desktop keeps growth', () => {
  assert.deepEqual(emulatorMemoryBudget({ coarse: true, userAgent: 'iPhone', platform: 'iPhone', maxTouchPoints: 5 }), { initialMiB: 384, fixed: true });
  assert.deepEqual(emulatorMemoryBudget({ coarse: false, userAgent: 'Macintosh', platform: 'MacIntel', maxTouchPoints: 0 }), { initialMiB: 640, fixed: false });
});

test('honors an explicit memory override', () => {
  assert.deepEqual(emulatorMemoryBudget({ coarse: true, userAgent: 'iPad', platform: 'iPad', maxTouchPoints: 5, override: 384 }), { initialMiB: 384, fixed: true });
});
