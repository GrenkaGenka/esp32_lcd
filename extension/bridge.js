// Мост «страница трансляции (localhost) -> расширение». Страница пишет window.postMessage({source: "espd-page", ...}),
// мост передаёт команды в background и возвращает ответы тем же способом ({source: "espd-ext", ...}).
const VERSION = chrome.runtime.getManifest().version;
const reply = (msg) => window.postMessage({ source: "espd-ext", ...msg }, location.origin);

window.addEventListener("message", async (e) => {
  if (e.source !== window || e.data?.source !== "espd-page") return;
  const { type, action, value } = e.data;
  if (type === "ping") {
    reply({ type: "hello", version: VERSION });
  } else if (type === "cmd") {
    try {
      const r = await chrome.runtime.sendMessage({ type: "cmd", action, value });
      reply({ type: "result", action, ok: !!r?.ok, title: r?.title, tried: r?.tried });
    } catch {
      // расширение перезагрузили, пока страница была открыта — странице нужно обновиться
      reply({ type: "result", action, ok: false, error: "reload" });
    }
  }
});
