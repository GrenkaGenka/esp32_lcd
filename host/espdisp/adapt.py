"""Адаптивное качество JPEG: держать целевой fps, снижая q, когда упираемся в канал/устройство.

Сигнал перегрузки — занятость канала (busy): доля времени, которую цикл провёл в отправке кадра
(pyserial.write блокирует, пока USB не примет данные) и в ожидании ACK-окна.
Если ПК сам не успевает (медленный захват), busy мала — снижать q бесполезно, его не трогаем.
"""


class AdaptiveQuality:
    def __init__(self, target_fps, q_start=95, q_min=40, q_max=95, busy_hi=0.85, busy_lo=0.6, calm_secs=3):
        self.target = target_fps
        self.q = q_start
        self.q_min, self.q_max = q_min, q_max
        self.busy_hi, self.busy_lo = busy_hi, busy_lo
        self.calm_secs = calm_secs  # сколько спокойных секунд подряд нужно для повышения
        self._calm = 0

    def update(self, acked_fps, busy):
        """Вызывать раз в секунду. Возвращает новое качество."""
        if acked_fps == 0:
            # ни одного ACK — связь оборвалась (перезагрузка, сеть), это не перегрузка: q не трогать
            self._calm = 0
            return self.q
        behind = self.target > 0 and acked_fps < 0.9 * self.target
        if busy > self.busy_hi or (behind and busy > self.busy_lo):
            # мультипликативно-подобное снижение: сильнее, если отстаём сильно
            step = 10 if (self.target and acked_fps < 0.7 * self.target) else 5
            self.q = max(self.q_min, self.q - step)
            self._calm = 0
        elif busy < self.busy_lo:
            self._calm += 1
            if self._calm >= self.calm_secs and self.q < self.q_max:
                self.q = min(self.q_max, self.q + 2)  # аддитивное повышение
        else:
            self._calm = 0
        return self.q
