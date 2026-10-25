// Логика джойстика: node web/tests/joystick.test.mjs
import assert from "node:assert/strict";
import { JoyState } from "../joystick.js";

const mk = () => new JoyState();
const at = (j, x, y, sw, t) => j.update({ x, y, sw }, t);

// центр — тишина; шум в мёртвой зоне ничего не запускает
let j = mk();
assert.deepEqual(at(j, 2048, 2048, false, 0).fire, []);
assert.deepEqual(at(j, 2100, 2000, false, 20).fire, []);

// отклонение вправо: срабатывает один раз, повтор — только через 400 мс, потом каждые 150 мс
j = mk();
assert.deepEqual(at(j, 4095, 2048, false, 1000).fire, ["right"]);
assert.deepEqual(at(j, 4095, 2048, false, 1200).fire, []);
assert.deepEqual(at(j, 4095, 2048, false, 1400).fire, ["right"]);
assert.deepEqual(at(j, 4095, 2048, false, 1500).fire, []);
assert.deepEqual(at(j, 4095, 2048, false, 1550).fire, ["right"]);

// гистерезис: ниже enter, но выше leave — направление держится; ниже leave — отпускает
j = mk();
at(j, 4095, 2048, false, 0);
assert.equal(at(j, 2048 + 800, 2048, false, 10).dir, "right");  // ~0.46 полного хода: ещё держим
assert.equal(at(j, 2048 + 400, 2048, false, 20).dir, null);
assert.deepEqual(at(j, 4095, 2048, false, 30).fire, ["right"]);  // снова — новый запуск

// по диагонали — одна ось, большая
j = mk();
assert.deepEqual(at(j, 4095, 3300, false, 0).fire, ["right"]);

// кнопка — по нажатию, без повторов
j = mk();
assert.deepEqual(at(j, 2048, 2048, true, 0).fire, ["sw"]);
assert.deepEqual(at(j, 2048, 2048, true, 500).fire, []);
assert.deepEqual(at(j, 2048, 2048, false, 520).fire, []);
assert.deepEqual(at(j, 2048, 2048, true, 540).fire, ["sw"]);

// инверсия и сдвинутый центр
j = mk(); j.invX = true;
assert.deepEqual(at(j, 4095, 2048, false, 0).fire, ["left"]);
j = mk(); j.center = { x: 1800, y: 1800 };
assert.deepEqual(at(j, 1850, 1750, false, 0).fire, []);
assert.deepEqual(at(j, 100, 1800, false, 10).fire, ["left"]);
// y вниз — положительное
j = mk();
assert.deepEqual(at(j, 2048, 4095, false, 0).fire, ["down"]);

console.log("joystick: ok");
