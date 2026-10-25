// Джойстик платы (пакет INPUT): сырой АЦП -> направления и события для расширения браузера.
// Логика без DOM — проверяется node web/tests/joystick.test.mjs.
// Ось Y экранная: вниз — положительное. Время идёт от самих пакетов (плата шлёт INPUT при изменении и раз в
// ~200 мс), а не от таймеров: страница обычно в фоне, а у фоновой вкладки Chrome урезает таймеры до 1 раза в секунду.

export const ACTIONS = {
  none: { label: "— ничего —" },
  toggle: { label: "Пауза / пуск", cmd: { action: "toggle" } },
  "seek-5": { label: "Назад 5 с", cmd: { action: "seek", value: -5 } },
  "seek+5": { label: "Вперёд 5 с", cmd: { action: "seek", value: 5 } },
  "seek-10": { label: "Назад 10 с", cmd: { action: "seek", value: -10 } },
  "seek+10": { label: "Вперёд 10 с", cmd: { action: "seek", value: 10 } },
  "short-prev": { label: "Предыдущее короткое видео", cmd: { action: "short", value: -1 } },
  "short-next": { label: "Следующее короткое видео", cmd: { action: "short", value: 1 } },
  "scroll-up": { label: "Прокрутка вверх", cmd: { action: "scroll", value: -150 } },
  "scroll-down": { label: "Прокрутка вниз", cmd: { action: "scroll", value: 150 } },
  "vol+": { label: "Громче", cmd: { action: "volume", value: 0.05 } },
  "vol-": { label: "Тише", cmd: { action: "volume", value: -0.05 } },
};

export const INPUTS = ["left", "right", "up", "down", "sw"];
export const INPUT_LABELS = { left: "Влево", right: "Вправо", up: "Вверх", down: "Вниз", sw: "Кнопка" };
export const DEFAULT_MAP = { left: "seek-5", right: "seek+5", up: "short-prev", down: "short-next", sw: "toggle" };

const FIRST_REPEAT_MS = 400;  // удержание: первое повторение
const REPEAT_MS = 150;        // дальше — не чаще (по факту — по ритму пакетов, ~200 мс)
const SPAN = 0.85;            // стики редко доходят до краёв АЦП: ±85% хода считаем полным отклонением

const clamp = (v, lo, hi) => Math.max(lo, Math.min(hi, v));

export class JoyState {
  constructor() {
    this.center = { x: 2048, y: 2048 };
    this.enter = 0.5;   // отклонение (доля полного хода), с которого направление включается
    this.leave = 0.35;  // и до которого падает, чтобы выключиться (гистерезис)
    this.invX = false;
    this.invY = false;
    this.dir = null;
    this.sw = false;
    this.firedAt = 0;
    this.repeating = false;
  }

  /** Отклонение по оси, −1..1. */
  norm(v, c) {
    const side = v >= c ? 4095 - c : c;
    return clamp((v - c) / Math.max(1, side * SPAN), -1, 1);
  }

  /** raw {x, y, sw}, now — мс. Возвращает {nx, ny, dir, fire: [...]}; fire — сработавшие входы (left…sw). */
  update(raw, now) {
    let nx = this.norm(raw.x, this.center.x), ny = this.norm(raw.y, this.center.y);
    if (this.invX) nx = -nx;
    if (this.invY) ny = -ny;
    const along = (d) => (d === "left" ? -nx : d === "right" ? nx : d === "up" ? -ny : ny);

    let dir = this.dir;
    if (dir && along(dir) < this.leave) dir = null;
    if (!dir) {
      const ax = Math.abs(nx), ay = Math.abs(ny);
      if (Math.max(ax, ay) >= this.enter) dir = ax >= ay ? (nx < 0 ? "left" : "right") : (ny < 0 ? "up" : "down");
    }

    const fire = [];
    if (dir !== this.dir) {
      this.dir = dir;
      if (dir) { fire.push(dir); this.firedAt = now; this.repeating = false; }
    } else if (dir && now - this.firedAt >= (this.repeating ? REPEAT_MS : FIRST_REPEAT_MS)) {
      fire.push(dir); this.firedAt = now; this.repeating = true;
    }
    if (raw.sw && !this.sw) fire.push("sw");
    this.sw = raw.sw;
    return { nx, ny, dir: this.dir, fire };
  }
}
