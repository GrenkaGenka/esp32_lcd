// Управление плеером во вкладке: пауза, перемотка, громкость, листание коротких видео, прокрутка.
// Работает с самим <video>, поэтому не зависит от фокуса и раскладки интерфейса сайта
// (YouTube, Twitch, VK и любой другой HTML5-плеер).
// Скрипт может быть внедрён повторно (background.js внедряет его в вкладки, открытые до установки расширения):
// флаг в изолированном мире и IIFE не дают повесить обработчик дважды.
(() => {
  if (globalThis.__espdJoystick) return;
  globalThis.__espdJoystick = true;

  function findVideo() {
    const videos = [...document.querySelectorAll("video")].filter((v) => v.readyState > 0 && v.duration !== 0);
    if (!videos.length) return null;
    const area = (v) => { const r = v.getBoundingClientRect(); return r.width * r.height; };
    // играющее важнее; из равных — самое большое (на YouTube рядом бывают превью-ролики)
    return videos.sort((a, b) => (!a.paused - !b.paused) * -1 || area(b) - area(a))[0];
  }

  let toastEl = null, toastTimer = 0;
  function toast(text) {
    if (!toastEl) {
      toastEl = document.createElement("div");
      toastEl.style.cssText = "position:fixed;top:12%;left:50%;transform:translateX(-50%);z-index:2147483647;" +
        "padding:8px 18px;border-radius:8px;background:rgba(0,0,0,.72);color:#fff;font:600 20px system-ui,sans-serif;" +
        "pointer-events:none;transition:opacity .2s";
      document.documentElement.append(toastEl);
    }
    toastEl.textContent = text;
    toastEl.style.opacity = "1";
    clearTimeout(toastTimer);
    toastTimer = setTimeout(() => { toastEl.style.opacity = "0"; }, 900);
  }

  // Короткие видео (Shorts, Reels, TikTok): у YouTube есть кнопки навигации; иначе — стрелки вверх/вниз,
  // которыми те же сайты листают ленту с клавиатуры.
  function shortVideo(dir) {
    const btn = document.querySelector(dir > 0 ? "#navigation-button-down button" : "#navigation-button-up button");
    if (btn) { btn.click(); return true; }
    const key = dir > 0 ? "ArrowDown" : "ArrowUp";
    const target = document.activeElement || document.body;
    for (const type of ["keydown", "keyup"]) {
      target.dispatchEvent(new KeyboardEvent(type, { key, code: key, keyCode: dir > 0 ? 40 : 38, bubbles: true, cancelable: true }));
    }
    return true;
  }

  chrome.runtime.onMessage.addListener((msg, _sender, sendResponse) => {
    if (msg?.type !== "cmd") return false;
    // Прокрутка и листание ленты — это про страницу, а не про плеер: отвечает только верхний фрейм
    if (msg.action === "scroll" || msg.action === "short") {
      if (window !== window.top) return false;
      if (msg.action === "scroll") {
        (document.scrollingElement || document.documentElement).scrollBy({ top: msg.value });
      } else {
        shortVideo(msg.value);
        toast(msg.value > 0 ? "⏭" : "⏮");
      }
      sendResponse({ ok: true });
      return false;
    }
    const v = findVideo();
    if (!v) return false;  // нет ответа — background спросит следующую вкладку (или другой фрейм этой)
    if (msg.action === "toggle") {
      if (v.paused) { v.play().catch(() => {}); toast("▶"); } else { v.pause(); toast("⏸"); }
    } else if (msg.action === "seek") {
      const end = Number.isFinite(v.duration) ? v.duration : Infinity;
      v.currentTime = Math.max(0, Math.min(end, v.currentTime + msg.value));
      toast(`${msg.value < 0 ? "⏪" : "⏩"} ${Math.abs(msg.value)} с`);
    } else if (msg.action === "volume") {
      v.muted = false;
      v.volume = Math.max(0, Math.min(1, v.volume + msg.value));
      toast(`🔊 ${Math.round(v.volume * 100)}%`);
    } else {
      return false;
    }
    sendResponse({ ok: true });
    return false;
  });
})();
