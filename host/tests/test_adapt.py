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

    def test_limits(self):
        c = AdaptiveQuality(30, q_start=45, q_min=40)
        for _ in range(5):
            c.update(acked_fps=5, busy=1.0)
        self.assertEqual(c.q, 40)


if __name__ == "__main__":
    unittest.main()
