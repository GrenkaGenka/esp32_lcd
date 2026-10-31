"""Юнит-тесты контроллера адаптивного качества."""

import unittest

from espdisp.adapt import AdaptiveQuality


class AdaptTest(unittest.TestCase):
    def test_drops_under_congestion(self):
        c = AdaptiveQuality(50, q_start=95)
        qs = [c.update(acked_fps=30, busy=0.9) for _ in range(3)]
        self.assertEqual(qs, [85, 75, 65])  # 30 < 0.7·50 — сильное отставание, шаг 10
        qs = [c.update(acked_fps=40, busy=0.9) for _ in range(2)]
        self.assertEqual(qs, [60, 55])  # отставание меньше 30% — шаг 5

    def test_holds_in_dead_band(self):
        c = AdaptiveQuality(30, q_start=80)
        for _ in range(10):
            self.assertEqual(c.update(acked_fps=30, busy=0.7), 80)

    def test_recovers_slowly(self):
        c = AdaptiveQuality(30, q_start=95)
        c.q = 75
        qs = [c.update(acked_fps=30, busy=0.3) for _ in range(6)]
        self.assertEqual(qs, [75, 75, 77, 79, 81, 83])  # 3 спокойные секунды, затем +2/с

    def test_host_bound_does_not_lower(self):
        # медленный захват: fps ниже цели, но канал свободен — q не трогать
        c = AdaptiveQuality(30, q_start=95)
        for _ in range(5):
            self.assertEqual(c.update(acked_fps=16, busy=0.2), 95)

    def test_outage_is_not_congestion(self):
        # перезагрузка устройства: ACK нет, окно забито — качество не снижать
        c = AdaptiveQuality(30, q_start=95)
        for _ in range(4):
            self.assertEqual(c.update(acked_fps=0, busy=0.97), 95)

    def test_device_bound_does_not_lower(self):
        # упор в декод на плате (ESP32 + 480x320, ~100 мс/кадр): окно забито, но снижать q бесполезно —
        # одна секунда опорного замера на q_min (декод там не быстрее), затем q95 до его устаревания
        c = AdaptiveQuality(30, q_start=95)
        qs = [c.update(acked_fps=9.0, busy=0.97, dev_load=0.95, send=0.95) for _ in range(25)]
        self.assertEqual(qs[:2], [40, 95])
        self.assertEqual(set(qs[1:]), {95})

    def test_device_bound_lowers_when_decode_depends_on_q(self):
        # ESP32-C6: декод быстрее на низком q (экран 119 мс при q95, 79 при q40) — снижать, пока декод дольше
        # опорного (q_min) больше чем на dec_tol. Почти вся разница — на верхних q, соседние q у вершины не различить
        def dec(q):
            return 0.0786 + 0.0204 * ((q - 40) / 55) ** 2

        c = AdaptiveQuality(30, q_start=95)
        for _ in range(30):
            d = dec(c.q)
            c.update(acked_fps=0.97 / d, busy=0.97, dev_load=0.97, send=0.3)
        self.assertLessEqual(c.q, 70)
        self.assertGreater(c.q, 40)
        self.assertLessEqual(dec(c.q), 1.05 * dec(40))

    def test_channel_bound_still_lowers(self):
        # тот же busy, но плата простаивает (UART, q95: 3.7 fps × 110 мс) — упор в канал
        c = AdaptiveQuality(30, q_start=95)
        self.assertEqual(c.update(acked_fps=3.7, busy=0.98, dev_load=0.41, send=0.98), 85)

    def test_device_bound_recovers_when_channel_idle(self):
        # Wi-Fi: после провала q снижен, плата снова загружена, отправка занимает мало — q возвращается
        # (декод от q не зависит: секунда опорного замера на q_min, затем +5 раз в calm_secs до q_max)
        c = AdaptiveQuality(30, q_start=95)
        c.q = 60
        qs = [c.update(acked_fps=9.5, busy=0.95, dev_load=0.95, send=0.2) for _ in range(25)]
        self.assertEqual(qs[:8], [40, 60, 60, 60, 65, 65, 65, 70])
        self.assertEqual(qs[-1], 95)
        # UART: канал тоже на пределе — держать
        c = AdaptiveQuality(30, q_start=95)
        c.q = 60
        qs = [c.update(acked_fps=9.5, busy=0.95, dev_load=0.95, send=0.95) for _ in range(7)]
        self.assertEqual(qs[:2], [40, 60])
        self.assertEqual(set(qs[1:]), {60})

    def test_limits(self):
        c = AdaptiveQuality(30, q_start=45, q_min=40)
        for _ in range(5):
            c.update(acked_fps=5, busy=1.0)
        self.assertEqual(c.q, 40)


if __name__ == "__main__":
    unittest.main()
