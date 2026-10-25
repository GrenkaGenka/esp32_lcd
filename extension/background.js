// Куда слать команду: вкладка, в которой что-то играет (audible), затем та, что управляли в прошлый раз,
// затем активные вкладки окон. Берём первую, где content.js нашёл <video> (или, для прокрутки и листания, ответил
// верхний фрейм) и выполнил команду.
let lastTarget = null;

async function candidates(senderTabId) {
  const tabs = (await chrome.tabs.query({})).filter((t) => t.id !== senderTabId && !/^(chrome|edge|about):/.test(t.url || ""));
  const ids = [];
  const add = (t) => t && !ids.includes(t.id) && ids.push(t.id);
  tabs.filter((t) => t.audible).forEach(add);
  add(tabs.find((t) => t.id === lastTarget));
  tabs.filter((t) => t.active).forEach(add);
  return { ids, byId: new Map(tabs.map((t) => [t.id, t])) };
}

// Content-скрипты из манифеста подключаются только к вкладкам, загруженным после установки расширения.
// Для остальных (YouTube, открытый заранее) внедряем скрипт сами: при установке и по требованию.
const inject = (tabId) => chrome.scripting.executeScript({ target: { tabId, allFrames: true }, files: ["content.js"] });

chrome.runtime.onInstalled.addListener(async () => {
  for (const t of await chrome.tabs.query({})) {
    if (t.id && /^https?:/.test(t.url || "")) inject(t.id).catch(() => {});  // localhost-страницы и закрытые — пропускаем
  }
});

async function send(id, msg) {
  try {
    return await chrome.tabs.sendMessage(id, msg);
  } catch {
    try {
      await inject(id);  // скрипта во вкладке не было
      return await chrome.tabs.sendMessage(id, msg);
    } catch {
      return null;  // служебная страница или вкладка без доступа
    }
  }
}

chrome.runtime.onMessage.addListener((msg, sender, sendResponse) => {
  if (msg?.type !== "cmd") return false;
  (async () => {
    const { ids, byId } = await candidates(sender.tab?.id);
    for (const id of ids) {
      const r = await send(id, { type: "cmd", action: msg.action, value: msg.value });
      if (r?.ok) {
        lastTarget = id;
        sendResponse({ ok: true, title: byId.get(id)?.title });
        return;
      }
    }
    sendResponse({ ok: false, tried: ids.length });
  })();
  return true;  // ответ асинхронный
});
