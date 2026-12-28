// Plays the answer to "Who do we love?" once, as it arrives. See easter_egg.py.
(() => {
  const played = new Set();
  const look = () => document.querySelectorAll('audio[src*="/static/who-do-we-love.mp3?at="]').forEach(player => {
    const at = new URL(player.src, location.href).searchParams.get('at');
    if (played.has(at) || !player.isConnected) return;
    played.add(at);
    if (Math.abs(Date.now() / 1000 - at) < 90) player.play().catch(() => {});
  });
  new MutationObserver(look).observe(document.documentElement, { childList: true, subtree: true, attributes: true, attributeFilter: ['src'] });
})();
