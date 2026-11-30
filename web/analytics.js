// SPDX-License-Identifier: GPL-2.0-or-later
// Usage analytics with PostHog (vendored, self-contained build: web/vendor/posthog.js, MIT).
// Off until POSTHOG_KEY is set. Records which built-in game is played, start-up and speed, renderer
// fallbacks and crashes; never the name of a visitor's own game file. Honours Do Not Track.
const POSTHOG_KEY = 'phc_ATAjDHDZVp4JVDNBJVYYKAxR3p6BbfFdtZCwBJExuQZx';                        // project API key (phc_...), public by design
const POSTHOG_HOST = 'https://us.i.posthog.com';

const queue = [];
let ready = false;
window.gcwTrack = (event, props = {}) => {
  if (!POSTHOG_KEY) return;
  if (ready) window.posthog.capture(event, props); else queue.push([event, props]);
};

if (POSTHOG_KEY && !/localhost|127\.0\.0\.1/.test(location.hostname)) {
  const s = document.createElement('script');
  s.src = 'web/vendor/posthog.js';
  s.onload = () => {
    window.posthog.init(POSTHOG_KEY, {
      api_host: POSTHOG_HOST,
      autocapture: false,              // only the events below, no clicks or form contents
      capture_pageview: true,
      disable_session_recording: true,
      respect_dnt: true,
      persistence: 'localStorage',
    });
    ready = true;
    for (const [e, p] of queue.splice(0)) window.posthog.capture(e, p);
  };
  document.head.appendChild(s);
}
