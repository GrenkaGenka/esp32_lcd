"""Адаптивное качество JPEG: держать целевой fps, снижая q, когда упираемся в канал/устройство.

Сигнал перегрузки — занятость канала (busy): доля времени, которую цикл провёл в отправке кадра
(pyserial.write блокирует, пока USB не примет данные) и в ожидании ACK-окна.
Если ПК сам не успевает (медленный захват), busy мала — снижать q бесполезно, его не трогаем.

Упор в плату (декод + вывод) busy тоже поднимает — окно забито кадрами, которые плата ещё рисует.
Его отличает загрузка платы dev_load = ACK fps × время декода из ACK: ≈1 — плата работает без простоя.
Помогает ли тогда снижать q, зависит от платы: на ESP32 + 480x320 декод от q почти не зависит (110 мс при q95,
100 мс при q40), на ESP32-C6 — зависит (`test` 79 мс при q40 и 99 мс при q95, экран — 79 и 119 мс), причём
неравномерно: у `test` между q85 и q90 разница меньше 2%, соседние q сравнивать бесполезно. Поэтому при упоре
в плату и отставании от цели q подбирается по декоду (время кадра на плате = dev_load / ACK fps) относительно
опорного — на q_min:
- опорного замера нет (или он старше dec_ttl) — одна секунда на q_min, затем обратно;
- декод дольше опорного больше чем на dec_tol — q на 5 ниже;
- иначе раз в calm_secs — на 5 выше, если канал свободен (send — доля времени в самой отправке; на UART при упоре
  в канал она ≈ busy, на Wi-Fi мала — время уходит на ожидание ACK) и известный декод на q+5 укладывается в допуск.
На ESP32 (декод от q не зависит) это одна секунда пробы на q_min раз в dec_ttl. Без отставания от цели — как
раньше: +2 после calm_secs спокойных секунд при свободном канале.
"""


class AdaptiveQuality:
    def __init__(self, target_fps, q_start=95, q_min=40, q_max=95, busy_hi=0.85, busy_lo=0.6, calm_secs=3,
                 dev_hi=0.85, dec_tol=0.05, dec_ttl=30):
        self.target = target_fps
        self.q = q_start
        self.q_min, self.q_max = q_min, q_max
        self.busy_hi, self.busy_lo = busy_hi, busy_lo
        self.calm_secs = calm_secs  # сколько спокойных секунд подряд нужно для повышения
        self.dev_hi = dev_hi  # загрузка платы, с которой считаем, что упор в неё, а не в канал
        self.dec_tol = dec_tol  # насколько декод может быть дольше, чем на q_min, ради качества
        self.dec_ttl = dec_ttl  # замер декода на q устаревает: время зависит и от содержимого кадра
        self._calm = 0
        self._t = 0
        self._dec = {}  # q -> (время декода на плате, с, EMA; секунда замера)
        self._back = None  # q, на которое вернуться после секунды пробы на q_min

    def _fresh(self, q):
        s = self._dec.get(q)
        return s[0] if s and self._t - s[1] <= self.dec_ttl else None

    def update(self, acked_fps, busy, dev_load=0.0, send=None):
        """Вызывать раз в секунду. dev_load — ACK fps × среднее время декода, с; send — доля времени
        в отправке (None — считать равной busy). Возвращает новое качество."""
        self._t += 1
        if acked_fps == 0:
            # ни одного ACK — связь оборвалась (перезагрузка, сеть), это не перегрузка: q не трогать
            self._calm = 0
            return self.q
        behind = self.target > 0 and acked_fps < 0.9 * self.target
        if dev_load >= self.dev_hi:
            return self._device_bound(dev_load / acked_fps, behind, busy if send is None else send)
        self._back = None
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

    def _device_bound(self, dec, behind, send):
        prev = self._fresh(self.q)
        self._dec[self.q] = (dec if prev is None else 0.5 * prev + 0.5 * dec, self._t)
        dec = self._dec[self.q][0]
        idle = send < self.busy_lo
        if self._back is not None:  # секунда пробы на q_min прошла — обратно
            self.q, self._back = self._back, None
            self._calm = 0
            return self.q
        if not behind:
            # плата загружена, но цель достигнута: повышать при свободном канале
            self._calm = self._calm + 1 if idle else 0
            if self._calm >= self.calm_secs and self.q < self.q_max:
                self.q = min(self.q_max, self.q + 2)
            return self.q
        base = self._fresh(self.q_min)
        if base is None:
            self._back, self.q = self.q, self.q_min  # опорный замер
            self._calm = 0
            return self.q
        lim = (1 + self.dec_tol) * base
        if dec > lim and self.q > self.q_min:
            self.q = max(self.q_min, self.q - 5)
            self._calm = 0
            return self.q
        self._calm = self._calm + 1 if idle else 0
        up = self._fresh(min(self.q_max, self.q + 5))
        if self._calm >= self.calm_secs and self.q < self.q_max and (up is None or up <= lim):
            self.q = min(self.q_max, self.q + 5)
            self._calm = 0
        return self.q
